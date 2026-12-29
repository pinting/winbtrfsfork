/* Copyright (c) 2026 Dénes Tornyi
 *
 * This file is part of WinBtrfs.
 *
 * WinBtrfs is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public Licence as published by
 * the Free Software Foundation, either version 3 of the Licence, or
 * (at your option) any later version.
 *
 * WinBtrfs is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public Licence for more details.
 *
 * You should have received a copy of the GNU Lesser General Public Licence
 * along with WinBtrfs.  If not, see <http://www.gnu.org/licenses/>. */

// btrfs.exe is a command line interface to WinBtrfs, modelled on the Linux btrfs command. The commands,
// options, output and exit codes follow btrfs-progs, but none of its code is used here. Most commands only
// need one or two requests to the driver. Sending, receiving and cloning use the same functions in
// shellbtrfs.dll as the Explorer menus.

#undef WINVER
#undef _WIN32_WINNT
#define WINVER 0x0A00 // Windows 10
#define _WIN32_WINNT 0x0A00

#include <windows.h>
#include <winternl.h>
#include <winioctl.h>
#include <stddef.h>
#include <stdint.h>
#include <algorithm>
#include <functional>
#include <string>
#include <vector>
#include "../btrfs.h"
#include "../btrfsioctl.h"

using namespace std;

#define STATUS_SUCCESS                  (NTSTATUS)0x00000000
#define STATUS_BUFFER_OVERFLOW          (NTSTATUS)0x80000005
#define STATUS_INVALID_PARAMETER_       (NTSTATUS)0xc000000d
#define STATUS_MORE_PROCESSING_REQUIRED (NTSTATUS)0xc0000016
#define STATUS_BUFFER_TOO_SMALL         (NTSTATUS)0xc0000023
#define STATUS_OBJECT_NAME_COLLISION    (NTSTATUS)0xc0000035
#define STATUS_PRIVILEGE_NOT_HELD       (NTSTATUS)0xc0000061
#define STATUS_DEVICE_NOT_READY         (NTSTATUS)0xc00000a3
#define STATUS_NOT_SUPPORTED            (NTSTATUS)0xc00000bb
#define STATUS_CANNOT_DELETE            (NTSTATUS)0xc0000121

#define SUBVOL_ROOT_INODE 0x100

typedef BOOL (CALLBACK* send_stream_t)(HANDLE stream, LPCWSTR subvol, LPCWSTR parent, const LPCWSTR* clones, ULONG num_clones,
                                       BOOL first, BOOL last, LPWSTR error, ULONG error_len);
typedef BOOL (CALLBACK* receive_stream_t)(HANDLE stream, LPCWSTR path, BOOL once, void (CALLBACK* on_subvol)(LPCWSTR name, BOOL snapshot),
                                          LPWSTR error, ULONG error_len);
typedef BOOL (CALLBACK* reflink_file_t)(LPCWSTR source, LPCWSTR destdir, LPCWSTR destname, LPWSTR error, ULONG error_len);

// Output

static bool quiet = false, verbose = false, dry_run = false;

static wstring format_args(const wchar_t* fmt, va_list args) {
    va_list args2;

    va_copy(args2, args);
    int len = _vscwprintf(fmt, args2);
    va_end(args2);

    wstring s(len > 0 ? len : 0, 0);

    if (len > 0)
        _vsnwprintf(s.data(), len, fmt, args);

    return s;
}

static wstring format(const wchar_t* fmt, ...) {
    va_list args;

    va_start(args, fmt);
    auto s = format_args(fmt, args);
    va_end(args);

    return s;
}

// Consoles get UTF-16, anything else gets the console's encoding, which is what PowerShell and cmd expect.
static void write_text(DWORD handle, const wstring& s) {
    HANDLE h = GetStdHandle(handle);
    DWORD mode, written;
    UINT cp = GetConsoleOutputCP();

    if (s.empty())
        return;

    if (GetConsoleMode(h, &mode)) {
        WriteConsoleW(h, s.data(), (DWORD)s.length(), &written, nullptr);
        return;
    }

    if (cp == 0)
        cp = CP_UTF8;

    string b(WideCharToMultiByte(cp, 0, s.data(), (int)s.length(), nullptr, 0, nullptr, nullptr), 0);

    WideCharToMultiByte(cp, 0, s.data(), (int)s.length(), b.data(), (int)b.length(), nullptr, nullptr);
    WriteFile(h, b.data(), (DWORD)b.length(), &written, nullptr);
}

static void print(const wchar_t* fmt, ...) {
    va_list args;

    va_start(args, fmt);
    write_text(STD_OUTPUT_HANDLE, format_args(fmt, args));
    va_end(args);
}

static void complain(const wchar_t* fmt, ...) {
    va_list args;

    va_start(args, fmt);
    write_text(STD_ERROR_HANDLE, format_args(fmt, args));
    va_end(args);
}

// Errors

struct failure {
    wstring message;
    int code;
};

struct usage_error {
    wstring message;
};

[[noreturn]] static void fail(const wchar_t* fmt, ...) {
    va_list args;

    va_start(args, fmt);
    auto s = format_args(fmt, args);
    va_end(args);

    throw failure{ s, 1 };
}

static bool is_elevated() {
    HANDLE token;
    TOKEN_ELEVATION e = { 0 };
    DWORD len;

    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        GetTokenInformation(token, TokenElevation, &e, sizeof(e), &len);
        CloseHandle(token);
    }

    return e.TokenIsElevated;
}

static wstring describe(DWORD error) {
    WCHAR* buf;

    if (FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr,
                       error, 0, (WCHAR*)&buf, 0, nullptr) == 0)
        return format(L"error %lu", error);

    wstring s = buf;
    LocalFree(buf);

    while (!s.empty() && (iswspace(s.back()) || s.back() == '.')) {
        s.pop_back();
    }

    if ((error == ERROR_ACCESS_DENIED || error == ERROR_PRIVILEGE_NOT_HELD) && !is_elevated())
        s += L" (run it from an elevated prompt)";

    return s;
}

static wstring describe_status(NTSTATUS Status) {
    return describe(RtlNtStatusToDosError(Status));
}

// Handles, paths and requests

class handle {
public:
    handle(HANDLE h = INVALID_HANDLE_VALUE) : h(h) { }
    handle(handle&& o) : h(o.h) { o.h = INVALID_HANDLE_VALUE; }
    handle(const handle&) = delete;
    handle& operator=(const handle&) = delete;

    ~handle() {
        if (h != INVALID_HANDLE_VALUE)
            CloseHandle(h);
    }

    operator HANDLE() const { return h; }
    bool valid() const { return h != INVALID_HANDLE_VALUE; }

    HANDLE h;
};

static bool is_drive(const wstring& s) {
    return s.length() == 2 && iswalpha(s[0]) && s[1] == ':';
}

static bool same(const wstring& a, const wstring& b) {
    return CompareStringOrdinal(a.data(), (int)a.length(), b.data(), (int)b.length(), true) == CSTR_EQUAL;
}

static bool starts_with(const wstring& s, const wstring& start) {
    return s.length() >= start.length() && same(s.substr(0, start.length()), start);
}

// Returns the absolute path, without a trailing backslash unless it's the root of a drive.
static wstring absolute(wstring path) {
    if (path.empty())
        fail(L"the path is empty");

    if (starts_with(path, L"\\\\?\\"))
        return path;

    if (is_drive(path)) // use the root of the drive, rather than the current directory on it
        path += L"\\";

    replace(path.begin(), path.end(), L'/', L'\\');

    wstring s(GetFullPathNameW(path.c_str(), 0, nullptr, nullptr), 0);

    s.resize(GetFullPathNameW(path.c_str(), (DWORD)s.length(), s.data(), nullptr));

    if (s.empty())
        fail(L"not a path: %ls", path.c_str());

    while (s.length() > 3 && s.back() == '\\') {
        s.pop_back();
    }

    return s;
}

// Like absolute, but also works for paths longer than 260 characters or ones that Win32 would change.
static wstring raw_path(const wstring& path) {
    auto s = absolute(path);

    if (starts_with(s, L"\\\\?\\") || starts_with(s, L"\\\\.\\"))
        return s;

    return s.starts_with(L"\\\\") ? L"\\\\?\\UNC" + s.substr(1) : L"\\\\?\\" + s;
}

struct place {
    wstring dir;  // includes trailing backslash
    wstring name;
};

static place split(const wstring& path) {
    auto s = raw_path(path);
    auto n = s.rfind('\\');

    if (n == wstring::npos || n + 1 == s.length())
        fail(L"not the path of a file or folder: %ls", path.c_str());

    return { s.substr(0, n + 1), s.substr(n + 1) };
}

static NTSTATUS request(HANDLE h, ULONG code, void* in = nullptr, ULONG inlen = 0, void* out = nullptr, ULONG outlen = 0) {
    IO_STATUS_BLOCK iosb;

    return NtFsControlFile(h, nullptr, nullptr, nullptr, &iosb, code, in, inlen, out, outlen);
}

static bool is_btrfs(HANDLE h) {
    WCHAR fs[MAX_PATH + 1];

    return GetVolumeInformationByHandleW(h, nullptr, 0, nullptr, nullptr, nullptr, fs, MAX_PATH + 1) && !wcscmp(fs, L"Btrfs");
}

static handle open_path(const wstring& path, DWORD access = FILE_READ_ATTRIBUTES) {
    handle h = CreateFileW(raw_path(path).c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);

    if (!h.valid())
        fail(L"cannot access '%ls': %ls", path.c_str(), describe(GetLastError()).c_str());

    if (!is_btrfs(h))
        fail(L"not a btrfs filesystem: %ls", path.c_str());

    return h;
}

static void enable_privileges(initializer_list<const wchar_t*> names) {
    HANDLE token;

    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token))
        return;

    for (auto name : names) {
        TOKEN_PRIVILEGES tp;

        tp.PrivilegeCount = 1;
        tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;

        if (LookupPrivilegeValueW(nullptr, name, &tp.Privileges[0].Luid)) // if this fails, the driver will return an error later on
            AdjustTokenPrivileges(token, false, &tp, sizeof(tp), nullptr, nullptr);
    }

    CloseHandle(token);
}

static wstring uuid_string(const uint8_t* u) {
    wstring s;

    for (int i = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10)
            s += '-';

        s += format(L"%02x", u[i]);
    }

    return s;
}

static wstring get_uuid(HANDLE h) {
    uint8_t uuid[16];
    auto Status = request(h, FSCTL_BTRFS_GET_UUID, nullptr, 0, uuid, sizeof(uuid));

    if (!NT_SUCCESS(Status))
        fail(L"cannot get the filesystem's UUID: %ls", describe_status(Status).c_str());

    return uuid_string(uuid);
}

static btrfs_get_file_ids get_ids(HANDLE h, const wstring& path) {
    btrfs_get_file_ids ids;
    auto Status = request(h, FSCTL_BTRFS_GET_FILE_IDS, nullptr, 0, &ids, sizeof(ids));

    if (!NT_SUCCESS(Status))
        fail(L"cannot get the inode number of '%ls': %ls", path.c_str(), describe_status(Status).c_str());

    return ids;
}

static bool is_subvol(HANDLE h, const wstring& path) {
    return get_ids(h, path).inode == SUBVOL_ROOT_INODE;
}

static bool is_readonly(HANDLE h, const wstring& path) {
    BY_HANDLE_FILE_INFORMATION info;

    if (!GetFileInformationByHandle(h, &info))
        fail(L"cannot get the flags of '%ls': %ls", path.c_str(), describe(GetLastError()).c_str());

    return info.dwFileAttributes & FILE_ATTRIBUTE_READONLY;
}

// Options

struct option {
    wchar_t id;             // short option letter, or some other value if there isn't one
    const wchar_t* name;    // long name, or nullptr
    enum { none, value, attached } arg = none;
};

struct options {
    vector<pair<wchar_t, wstring>> found;
    vector<wstring> args;

    const wstring* get(wchar_t id) const {
        const wstring* v = nullptr;

        for (const auto& f : found) {
            if (f.first == id)
                v = &f.second;
        }

        return v;
    }

    bool has(wchar_t id) const { return get(id); }

    void expect(size_t min, size_t max = SIZE_MAX) const {
        if (args.size() < min)
            throw usage_error{ L"too few arguments" };

        if (args.size() > max)
            throw usage_error{ L"too many arguments" };
    }
};

struct help_wanted { };

// As on Linux, options can appear anywhere. If numbers is set, something like "-1g" isn't treated as an
// option.
static options parse(const vector<wstring>& args, vector<option> known, bool numbers = false) {
    options o;

    known.push_back({ 'v', L"verbose" });
    known.push_back({ 'q', L"quiet" });

    for (size_t i = 0; i < args.size(); i++) {
        const auto& a = args[i];

        if (a.length() < 2 || a[0] != '-' || (numbers && iswdigit(a[1]))) {
            o.args.push_back(a);
            continue;
        }

        if (a == L"--") {
            o.args.insert(o.args.end(), args.begin() + i + 1, args.end());
            break;
        }

        if (a == L"--help")
            throw help_wanted{ };

        if (a[1] == '-') {
            auto eq = a.find('=');
            auto name = a.substr(2, eq == wstring::npos ? wstring::npos : eq - 2);
            auto k = find_if(known.begin(), known.end(), [&](const option& k) { return k.name && name == k.name; });

            if (k == known.end() || (eq != wstring::npos && k->arg == option::none))
                throw usage_error{ L"unrecognized option '" + a + L"'" };

            if (eq != wstring::npos)
                o.found.push_back({ k->id, a.substr(eq + 1) });
            else if (k->arg == option::value) {
                if (i + 1 == args.size())
                    throw usage_error{ L"option '" + a + L"' requires an argument" };

                o.found.push_back({ k->id, args[++i] });
            } else
                o.found.push_back({ k->id, L"" });

            continue;
        }

        for (size_t j = 1; j < a.length(); j++) {
            auto k = find_if(known.begin(), known.end(), [&](const option& k) { return k.id == a[j]; });

            if (k == known.end())
                throw usage_error{ format(L"invalid option -- '%lc'", a[j]) };

            if (k->arg == option::none) {
                o.found.push_back({ k->id, L"" });
                continue;
            }

            auto rest = a.substr(j + 1);

            if (k->arg == option::value && rest.empty()) {
                if (i + 1 == args.size())
                    throw usage_error{ format(L"option requires an argument -- '%lc'", a[j]) };

                rest = args[++i];
            }

            o.found.push_back({ k->id, rest });
            break;
        }
    }

    verbose |= o.has('v');
    quiet |= o.has('q');

    return o;
}

// Numbers and sizes

static bool parse_number(const wstring& s, uint64_t& n) {
    n = 0;

    if (s.empty())
        return false;

    for (auto c : s) {
        if (c < '0' || c > '9' || n > (UINT64_MAX - (c - '0')) / 10)
            return false;

        n = n * 10 + (c - '0');
    }

    return true;
}

// Accepts "10", "10k" and "10GiB", but not "1.5G".
static uint64_t parse_size(const wstring& s) {
    size_t digits = 0;
    uint64_t n;
    unsigned int shift = 0;

    while (digits < s.length() && iswdigit(s[digits])) {
        digits++;
    }

    auto suffix = s.substr(digits);

    if (!suffix.empty() && !same(suffix, L"b")) {
        static const wstring letters = L"kmgtpe";
        auto p = letters.find((wchar_t)towlower(suffix[0]));
        auto rest = suffix.substr(1);

        if (p == wstring::npos || (!rest.empty() && !same(rest, L"b") && !same(rest, L"ib")))
            fail(L"not a valid size: %ls", s.c_str());

        shift = ((unsigned int)p + 1) * 10;
    }

    if (!parse_number(s.substr(0, digits), n) || n > (UINT64_MAX >> shift))
        fail(L"not a valid size: %ls", s.c_str());

    return n << shift;
}

struct units {
    bool raw = false;
    unsigned int base = 1024;
    int fixed = -1; // power of base to use, or -1 to choose automatically
};

static const vector<option> unit_options = {
    { 'b', L"raw" }, { 'h', L"human-readable" }, { 'H', nullptr }, { 'k', L"kbytes" }, { 'm', L"mbytes" }, { 'g', L"gbytes" },
    { 't', L"tbytes" }, { 1, L"iec" }, { 2, L"si" }
};

static vector<option> with_units(vector<option> o) {
    o.insert(o.end(), unit_options.begin(), unit_options.end());
    return o;
}

static units get_units(const options& o) {
    units u;

    for (const auto& f : o.found) {
        switch (f.first) {
            case 'b': u.raw = true; break;
            case 'h': u = units(); break;
            case 'H': u = units(); u.base = 1000; break;
            case 1: u.base = 1024; break;
            case 2: u.base = 1000; break;
            case 'k': u.raw = false; u.fixed = 1; break;
            case 'm': u.raw = false; u.fixed = 2; break;
            case 'g': u.raw = false; u.fixed = 3; break;
            case 't': u.raw = false; u.fixed = 4; break;
        }
    }

    return u;
}

static wstring pretty(uint64_t n, const units& u = units()) {
    static const wchar_t* iec[] = { L"B", L"KiB", L"MiB", L"GiB", L"TiB", L"PiB", L"EiB" };
    static const wchar_t* si[] = { L"B", L"kB", L"MB", L"GB", L"TB", L"PB", L"EB" };
    double d = (double)n;
    int p = 0;

    if (u.raw)
        return format(L"%llu", n);

    while (u.fixed >= 0 ? p < u.fixed : (d >= u.base && p < 6)) {
        d /= u.base;
        p++;
    }

    return format(L"%.2f%ls", d, u.base == 1000 ? si[p] : iec[p]);
}

// Devices and volumes

struct device {
    uint64_t id, size, max_size;
    bool readonly, missing;
    uint64_t stats[5];
    wstring path, name; // the path we use, and the kernel's name
};

struct usage {
    uint64_t type, size, used;
    vector<pair<uint64_t, uint64_t>> devices; // ID and size in bytes
};

static vector<uint8_t> query(HANDLE h, ULONG code, const wchar_t* what) {
    vector<uint8_t> buf(4096);
    NTSTATUS Status;

    while ((Status = request(h, code, nullptr, 0, buf.data(), (ULONG)buf.size())) == STATUS_BUFFER_OVERFLOW && buf.size() < 16 << 20) {
        buf.assign(buf.size() * 2, 0);
    }

    if (!NT_SUCCESS(Status))
        fail(L"cannot get the filesystem's %ls: %ls", what, describe_status(Status).c_str());

    return buf;
}

static vector<device> get_devices(HANDLE h) {
    auto buf = query(h, FSCTL_BTRFS_GET_DEVICES, L"devices");
    auto bd = (const btrfs_device*)buf.data();
    vector<device> devices;

    while (true) {
        device d;

        d.id = bd->dev_id;
        d.size = bd->size;
        d.max_size = bd->max_size;
        d.readonly = bd->readonly;
        d.missing = bd->missing;
        copy(begin(bd->stats), end(bd->stats), d.stats);
        d.name = wstring(bd->name, bd->namelen / sizeof(WCHAR));

        if (d.missing)
            d.path = L"<missing disk>";
        else if (bd->device_number != 0xffffffff)
            d.path = format(L"\\Device\\Harddisk%lu\\Partition%lu", bd->device_number, bd->partition_number); // partition 0 is the whole disk
        else
            d.path = d.name;

        devices.push_back(d);

        if (bd->next_entry == 0)
            break;

        bd = (const btrfs_device*)((const uint8_t*)bd + bd->next_entry);
    }

    sort(devices.begin(), devices.end(), [](const device& a, const device& b) { return a.id < b.id; });

    return devices;
}

static vector<usage> get_usage(HANDLE h) {
    auto buf = query(h, FSCTL_BTRFS_GET_USAGE, L"usage");
    auto bu = (const btrfs_usage*)buf.data();
    vector<usage> usages;

    while (true) {
        usage u = { bu->type, bu->size, bu->used, { } };

        for (uint64_t i = 0; i < bu->num_devices; i++) {
            u.devices.push_back({ bu->devices[i].dev_id, bu->devices[i].alloc });
        }

        usages.push_back(u);

        if (bu->next_entry == 0)
            break;

        bu = (const btrfs_usage*)((const uint8_t*)bu + bu->next_entry);
    }

    auto order = [](uint64_t type) { return type & BTRFS_BLOCK_GROUP_DATA ? 0 : type & BTRFS_BLOCK_GROUP_METADATA ? 1 : 2; };

    stable_sort(usages.begin(), usages.end(), [&](const usage& a, const usage& b) { return order(a.type) < order(b.type); });

    return usages;
}

static const struct {
    uint64_t flag;
    const wchar_t* name;
    unsigned int min_devices;
} profiles[] = {
    { BTRFS_AVAIL_ALLOC_BIT_SINGLE, L"single", 1 }, { BTRFS_BLOCK_GROUP_DUP, L"DUP", 1 }, { BTRFS_BLOCK_GROUP_RAID0, L"RAID0", 2 },
    { BTRFS_BLOCK_GROUP_RAID1, L"RAID1", 2 }, { BTRFS_BLOCK_GROUP_RAID1C3, L"RAID1C3", 3 }, { BTRFS_BLOCK_GROUP_RAID1C4, L"RAID1C4", 4 },
    { BTRFS_BLOCK_GROUP_RAID10, L"RAID10", 4 }, { BTRFS_BLOCK_GROUP_RAID5, L"RAID5", 3 }, { BTRFS_BLOCK_GROUP_RAID6, L"RAID6", 4 }
};

static uint64_t profile_of(uint64_t type) {
    for (const auto& p : profiles) {
        if (type & p.flag)
            return p.flag;
    }

    return BTRFS_AVAIL_ALLOC_BIT_SINGLE;
}

static const wchar_t* profile_name(uint64_t type) {
    auto profile = profile_of(type);

    for (const auto& p : profiles) {
        if (p.flag == profile)
            return p.name;
    }

    return L"unknown";
}

static uint64_t parse_profile(const wstring& s, unsigned int* min_devices = nullptr) {
    for (const auto& p : profiles) {
        if (same(s, p.name)) {
            if (min_devices)
                *min_devices = p.min_devices;

            return p.flag;
        }
    }

    fail(L"unknown profile: %ls", s.c_str());
}

static const wchar_t* type_name(uint64_t type) {
    if ((type & (BTRFS_BLOCK_GROUP_DATA | BTRFS_BLOCK_GROUP_METADATA)) == (BTRFS_BLOCK_GROUP_DATA | BTRFS_BLOCK_GROUP_METADATA))
        return L"Data+Metadata";

    return type & BTRFS_BLOCK_GROUP_DATA ? L"Data" : type & BTRFS_BLOCK_GROUP_METADATA ? L"Metadata" : L"System";
}

static uint64_t allocated_on(const vector<usage>& usages, uint64_t id) {
    uint64_t n = 0;

    for (const auto& u : usages) {
        for (const auto& d : u.devices) {
            if (d.first == id)
                n += d.second;
        }
    }

    return n;
}

// Returns the mounted volumes, in the form "\\?\Volume{...}\".
static vector<wstring> btrfs_volumes() {
    vector<wstring> volumes;
    WCHAR name[MAX_PATH], fs[MAX_PATH + 1];
    HANDLE f = FindFirstVolumeW(name, MAX_PATH);
    DWORD old;

    if (f == INVALID_HANDLE_VALUE)
        return volumes;

    SetThreadErrorMode(SEM_FAILCRITICALERRORS, &old);

    do {
        if (GetVolumeInformationW(name, nullptr, 0, nullptr, nullptr, nullptr, fs, MAX_PATH + 1) && !wcscmp(fs, L"Btrfs"))
            volumes.push_back(name);
    } while (FindNextVolumeW(f, name, MAX_PATH));

    FindVolumeClose(f);

    return volumes;
}

// Returns the root of the volume containing path, including the trailing backslash.
static wstring volume_root(const wstring& path) {
    WCHAR root[MAX_PATH + 1];

    if (path.starts_with(L"\\\\?\\Volume{"))
        return path;

    if (!GetVolumePathNameW(absolute(path).c_str(), root, MAX_PATH + 1))
        fail(L"cannot find the volume of '%ls': %ls", path.c_str(), describe(GetLastError()).c_str());

    return root;
}

static wstring get_label(const wstring& root) {
    WCHAR label[MAX_PATH + 1];

    if (!GetVolumeInformationW(root.c_str(), label, MAX_PATH + 1, nullptr, nullptr, nullptr, nullptr, 0))
        fail(L"cannot get the label of '%ls': %ls", root.c_str(), describe(GetLastError()).c_str());

    return label;
}

// Converts a device name to the form \Device\Harddisk1\Partition2. Accepts disk1p2, \\.\PhysicalDrive1, E:
// and so on.
static wstring kernel_name(const wstring& s) {
    unsigned int disk, part = 0;
    int n = 0;

    if (is_drive(s)) {
        WCHAR target[MAX_PATH];

        if (!QueryDosDeviceW(s.c_str(), target, MAX_PATH))
            fail(L"no such drive: %ls", s.c_str());

        return target;
    }

    if (starts_with(s, L"\\\\.\\PhysicalDrive") && swscanf(s.c_str() + 17, L"%u%n", &disk, &n) == 1 && !s[17 + n])
        return format(L"\\Device\\Harddisk%u\\Partition0", disk);

    if (starts_with(s, L"disk") && ((swscanf(s.c_str() + 4, L"%up%u%n", &disk, &part, &n) == 2 && !s[4 + n]) ||
                                    (part = 0, swscanf(s.c_str() + 4, L"%u%n", &disk, &n) == 1 && !s[4 + n])))
        return format(L"\\Device\\Harddisk%u\\Partition%u", disk, part);

    if (starts_with(s, L"\\\\?\\") || starts_with(s, L"\\\\.\\"))
        return L"\\??\\" + s.substr(4);

    if (starts_with(s, L"\\Device\\"))
        return s;

    fail(L"not a device: %ls (use a drive, disk1, disk1p2, \\\\.\\PhysicalDrive1 or \\Device\\Harddisk1\\Partition2)", s.c_str());
}

static handle open_device(const wstring& name, ACCESS_MASK access, ULONG share) {
    auto path = kernel_name(name);
    UNICODE_STRING us;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE h;

    us.Buffer = path.data();
    us.Length = us.MaximumLength = (USHORT)(path.length() * sizeof(WCHAR));
    InitializeObjectAttributes(&oa, &us, OBJ_CASE_INSENSITIVE, nullptr, nullptr);

    auto Status = NtOpenFile(&h, access, &oa, &iosb, share, FILE_SYNCHRONOUS_IO_NONALERT);
    if (!NT_SUCCESS(Status))
        fail(L"cannot open '%ls': %ls", name.c_str(), describe_status(Status).c_str());

    return h;
}

static device find_device(const vector<device>& devices, const wstring& s) {
    uint64_t id;

    if (parse_number(s, id)) {
        for (const auto& d : devices) {
            if (d.id == id)
                return d;
        }

        fail(L"the filesystem has no device with the id %llu", id);
    }

    if (s == L"missing") {
        for (const auto& d : devices) {
            if (d.missing)
                return d;
        }

        fail(L"no device is missing");
    }

    auto name = kernel_name(s);

    for (const auto& d : devices) {
        if (!d.missing && (same(d.path, name) || same(d.name, name)))
            return d;
    }

    fail(L"the filesystem isn't on '%ls'", s.c_str());
}

// subvolume

static int subvolume_create(const vector<wstring>& argv) {
    auto o = parse(argv, { { 'p', L"parents" } });

    o.expect(1);

    for (const auto& path : o.args) {
        auto p = split(path);

        if (o.has('p')) {
            for (auto n = p.dir.find('\\', starts_with(p.dir, L"\\\\?\\UNC\\") ? 8 : 7); n != wstring::npos; n = p.dir.find('\\', n + 1)) {
                CreateDirectoryW(p.dir.substr(0, n).c_str(), nullptr); // if this fails, so will opening it
            }
        }

        auto h = open_path(p.dir, FILE_ADD_SUBDIRECTORY);
        vector<uint8_t> buf(offsetof(btrfs_create_subvol, name[0]) + p.name.length() * sizeof(WCHAR));
        auto bcs = (btrfs_create_subvol*)buf.data();

        bcs->namelen = (uint16_t)(p.name.length() * sizeof(WCHAR));
        copy(p.name.begin(), p.name.end(), bcs->name);

        auto Status = request(h, FSCTL_BTRFS_CREATE_SUBVOL, bcs, (ULONG)buf.size());
        if (Status == STATUS_OBJECT_NAME_COLLISION)
            fail(L"target path already exists: %ls", path.c_str());
        else if (!NT_SUCCESS(Status))
            fail(L"cannot create subvolume '%ls': %ls", path.c_str(), describe_status(Status).c_str());

        if (!quiet)
            print(L"Create subvolume '%ls'\n", path.c_str());
    }

    return 0;
}

static int subvolume_snapshot(const vector<wstring>& argv) {
    auto o = parse(argv, { { 'r', nullptr } });

    o.expect(2, 2);

    auto src = open_path(o.args[0], FILE_TRAVERSE | FILE_READ_ATTRIBUTES);
    if (!is_subvol(src, o.args[0]))
        fail(L"not a subvolume: %ls", o.args[0].c_str());

    // if the destination is an existing directory, create it in there using the name of the source
    auto dest = raw_path(o.args[1]);
    auto atts = GetFileAttributesW(dest.c_str());

    if (atts != INVALID_FILE_ATTRIBUTES) {
        if (!(atts & FILE_ATTRIBUTE_DIRECTORY))
            fail(L"'%ls' exists and it is not a directory", o.args[1].c_str());

        if (absolute(o.args[0]).back() == '\\')
            fail(L"a snapshot of a volume's root needs a name: %ls", o.args[1].c_str());

        dest += (dest.back() == '\\' ? L"" : L"\\") + split(o.args[0]).name;
    }

    auto p = split(dest);
    auto h = open_path(p.dir, FILE_ADD_SUBDIRECTORY);
    vector<uint8_t> buf(offsetof(btrfs_create_snapshot, name[0]) + p.name.length() * sizeof(WCHAR));
    auto bcs = (btrfs_create_snapshot*)buf.data();

    bcs->subvol = src;
    bcs->readonly = o.has('r');
    bcs->namelen = (uint16_t)(p.name.length() * sizeof(WCHAR));
    copy(p.name.begin(), p.name.end(), bcs->name);

    auto Status = request(h, FSCTL_BTRFS_CREATE_SNAPSHOT, bcs, (ULONG)buf.size());
    if (Status == STATUS_OBJECT_NAME_COLLISION)
        fail(L"target path already exists: %ls", dest.c_str() + 4);
    else if (!NT_SUCCESS(Status))
        fail(L"cannot snapshot '%ls': %ls", o.args[0].c_str(), describe_status(Status).c_str());

    if (!quiet)
        print(L"Create %lssnapshot of '%ls' in '%ls'\n", o.has('r') ? L"readonly " : L"", o.args[0].c_str(), o.args[1].c_str());

    return 0;
}

// Calls f for each entry of a directory.
static void each_entry(const wstring& dir, const function<void(const wstring& path, DWORD atts)>& f) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW((dir + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                                FIND_FIRST_EX_CASE_SENSITIVE | FIND_FIRST_EX_LARGE_FETCH);

    if (h == INVALID_HANDLE_VALUE) {
        auto le = GetLastError();

        if (le == ERROR_FILE_NOT_FOUND)
            return;

        fail(L"cannot read the directory '%ls': %ls", dir.c_str(), describe(le).c_str());
    }

    vector<pair<wstring, DWORD>> entries;
    bool more;

    do {
        if (wcscmp(fd.cFileName, L".") && wcscmp(fd.cFileName, L".."))
            entries.push_back({ dir + L"\\" + fd.cFileName, fd.dwFileAttributes });

        more = FindNextFileW(h, &fd);
    } while (more);

    auto le = GetLastError();
    FindClose(h);

    if (le != ERROR_NO_MORE_FILES)
        fail(L"cannot read the directory '%ls': %ls", dir.c_str(), describe(le).c_str());

    for (const auto& e : entries) {
        f(e.first, e.second);
    }
}

static bool is_real_directory(DWORD atts) {
    return atts & FILE_ATTRIBUTE_DIRECTORY && !(atts & FILE_ATTRIBUTE_REPARSE_POINT);
}

static handle open_entry(const wstring& path, DWORD access) {
    handle h = CreateFileW(path.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_POSIX_SEMANTICS, nullptr);

    if (!h.valid())
        fail(L"cannot open '%ls': %ls", path.c_str(), describe(GetLastError()).c_str());

    return h;
}

// Returns all directories in this one, each of them after the one that it's in. Directories can be nested
// thousands of levels deep, so nothing here can call itself for each level.
static vector<pair<wstring, DWORD>> find_directories(const wstring& dir) {
    vector<pair<wstring, DWORD>> found;

    auto add = [&](const wstring& path, DWORD atts) {
        if (is_real_directory(atts))
            found.push_back({ path, atts });
    };

    each_entry(dir, add);

    for (size_t i = 0; i < found.size(); i++) {
        each_entry(wstring(found[i].first), add); // a copy, as this changes found
    }

    return found;
}

static void find_subvols(const wstring& dir, vector<wstring>& subvols) {
    for (const auto& d : find_directories(dir)) {
        if (is_subvol(open_entry(d.first, FILE_READ_ATTRIBUTES), d.first))
            subvols.push_back(d.first);
    }
}

static void set_readonly(const wstring& path, bool readonly) {
    auto atts = GetFileAttributesW(path.c_str());

    if (atts == INVALID_FILE_ATTRIBUTES)
        fail(L"cannot get the flags of '%ls': %ls", path.c_str(), describe(GetLastError()).c_str());

    auto wanted = readonly ? atts | FILE_ATTRIBUTE_READONLY : atts & ~FILE_ATTRIBUTE_READONLY;

    if (atts != wanted && !SetFileAttributesW(path.c_str(), wanted ? wanted : FILE_ATTRIBUTE_NORMAL)) {
        auto le = GetLastError();

        if (le == ERROR_NOT_READY)
            fail(L"'%ls' is being sent", path.c_str());

        fail(L"cannot change the flags of '%ls': %ls", path.c_str(), describe(le).c_str());
    }
}

static void remove_one(const wstring& path) {
    FILE_DISPOSITION_INFO_EX fdi;
    auto h = open_entry(path, DELETE);

    fdi.Flags = FILE_DISPOSITION_FLAG_DELETE | FILE_DISPOSITION_FLAG_POSIX_SEMANTICS | FILE_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE;

    if (!SetFileInformationByHandle(h, FileDispositionInfoEx, &fdi, sizeof(fdi)))
        fail(L"cannot delete '%ls': %ls", path.c_str(), describe(GetLastError()).c_str());
}

// Deletes a directory with everything in it.
static void remove_directory(const wstring& dir, DWORD atts) {
    auto dirs = find_directories(dir);

    dirs.insert(dirs.begin(), { dir, atts });

    for (const auto& d : dirs) {
        if (d.second & FILE_ATTRIBUTE_READONLY && is_subvol(open_entry(d.first, FILE_READ_ATTRIBUTES), d.first))
            set_readonly(d.first, false); // otherwise nothing in it can be deleted
    }

    for (auto d = dirs.rbegin(); d != dirs.rend(); d++) {
        each_entry(d->first, [](const wstring& path, DWORD atts) {
            if (!is_real_directory(atts))
                remove_one(path);
        });

        remove_one(d->first);
    }
}

static void sync_volume(const wstring& path) {
    WCHAR name[MAX_PATH];

    if (!GetVolumeNameForVolumeMountPointW(volume_root(path).c_str(), name, MAX_PATH))
        fail(L"cannot find the volume of '%ls': %ls", path.c_str(), describe(GetLastError()).c_str());

    name[wcslen(name) - 1] = 0; // opens the volume rather than its root directory

    handle h = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);

    if (!h.valid() || !FlushFileBuffers(h))
        fail(L"sync of '%ls' failed: %ls", path.c_str(), describe(GetLastError()).c_str());
}

static int subvolume_delete(const vector<wstring>& argv) {
    auto o = parse(argv, { { 'c', L"commit-after" }, { 'C', L"commit-each" }, { 'R', L"recursive" } });
    bool commit = o.has('c') || o.has('C');
    int ret = 0;

    o.expect(1);
    enable_privileges({ L"SeBackupPrivilege", L"SeRestorePrivilege" });

    for (const auto& path : o.args) {
        try {
            auto raw = raw_path(path);
            vector<wstring> nested;
            uint64_t id;

            {
                auto h = open_path(path);
                auto ids = get_ids(h, path);

                if (ids.inode != SUBVOL_ROOT_INODE)
                    fail(L"not a subvolume: %ls", path.c_str());

                if (ids.top || raw.back() == '\\')
                    fail(L"cannot delete the root of a volume: %ls", path.c_str());

                id = ids.subvol;
            }

            find_subvols(raw, nested);

            if (!nested.empty() && !o.has('R'))
                fail(L"cannot delete '%ls': there is another subvolume in it (see -R): %ls", path.c_str(), nested[0].c_str() + 4);

            if (!quiet)
                print(L"Delete subvolume %llu (%ls): '%ls'\n", id, commit ? L"commit" : L"no-commit", path.c_str());

            if (dry_run)
                continue;

            remove_directory(raw, GetFileAttributesW(raw.c_str()));

            if (commit)
                sync_volume(split(path).dir);
        } catch (const failure& f) { // carry on with the others
            complain(L"ERROR: %ls\n", f.message.c_str());
            ret = 1;
        }
    }

    return ret;
}

struct subvol {
    uint64_t id, parent, gen, ogen, otime;
    bool readonly;
    wstring uuid, parent_uuid, received_uuid, path;
};

static wstring uuid_or_dash(const uint8_t* u) {
    return all_of(u, u + BTRFS_UUID_SIZE, [](uint8_t b) { return !b; }) ? L"-" : uuid_string(u);
}

// Returns all subvolumes except for the top-level one. Sets ok to false if some couldn't be found.
static vector<subvol> get_subvols(HANDLE h, bool& ok) {
    auto buf = query(h, FSCTL_BTRFS_GET_SUBVOLS, L"subvolumes");
    vector<subvol> subvols;

    for (size_t off = 0;;) {
        auto& bs = *(const btrfs_subvol*)&buf[off];

        if (bs.id == 0)
            break;

        if (NT_SUCCESS(bs.Status)) {
            wstring path(bs.name, bs.namelen / sizeof(WCHAR));

            if (path.length() > 1) // for the subvolume mounted as the root this is just a backslash
                path.erase(0, 1);

            subvols.push_back({ bs.id, bs.parent, bs.generation, bs.otransid, bs.otime, (bool)bs.readonly, uuid_or_dash(bs.uuid),
                                uuid_or_dash(bs.parent_uuid), uuid_or_dash(bs.received_uuid), path });
        } else {
            complain(L"ERROR: cannot find the path of subvolume %llu: %ls\n", bs.id, describe_status(bs.Status).c_str());
            ok = false;
        }

        if (!bs.next_entry)
            break;

        off += bs.next_entry;
    }

    return subvols;
}

// Parses "10", "+10" or "-10", meaning exactly, at least and at most.
static function<bool(uint64_t)> generation_filter(const wstring& s) {
    bool sign = !s.empty() && (s[0] == '+' || s[0] == '-');
    uint64_t n;

    if (!parse_number(s.substr(sign), n))
        fail(L"not a generation: %ls", s.c_str());

    return [n, c = sign ? s[0] : L'='](uint64_t gen) { return c == '+' ? gen >= n : c == '-' ? gen <= n : gen == n; };
}

static void sort_subvols(vector<subvol>& subvols, const wstring& keys) {
    vector<pair<wstring, bool>> order; // true for descending
    size_t pos = 0;

    while (pos <= keys.length()) {
        auto end = min(keys.find(',', pos), keys.length());
        auto key = keys.substr(pos, end - pos);
        bool sign = !key.empty() && (key[0] == '+' || key[0] == '-'), descending = sign && key[0] == '-';

        key.erase(0, sign);

        if (key != L"rootid" && key != L"gen" && key != L"ogen" && key != L"path")
            fail(L"unrecognized sort key: %ls", key.c_str());

        order.push_back({ key, descending });
        pos = end + 1;
    }

    stable_sort(subvols.begin(), subvols.end(), [&](const subvol& a, const subvol& b) {
        for (const auto& [key, descending] : order) {
            auto c = key == L"path" ? a.path <=> b.path : key == L"gen" ? a.gen <=> b.gen : key == L"ogen" ? a.ogen <=> b.ogen : a.id <=> b.id;

            if (c != 0)
                return descending ? c > 0 : c < 0;
        }

        return false;
    });
}

static wstring creation_time(uint64_t t) {
    FILETIME ft = { (DWORD)t, (DWORD)(t >> 32) };
    SYSTEMTIME utc, st;

    if (!FileTimeToSystemTime(&ft, &utc) || !SystemTimeToTzSpecificLocalTime(nullptr, &utc, &st))
        return L"-";

    return format(L"%04u-%02u-%02u %02u:%02u:%02u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
}

static int subvolume_list(const vector<wstring>& argv) {
    enum { sort_option = 1 };
    auto o = parse(argv, { { 'p', nullptr }, { 'c', nullptr }, { 'g', nullptr }, { 'u', nullptr }, { 'q', nullptr }, { 'R', nullptr },
                           { 'o', nullptr }, { 's', nullptr }, { 'r', nullptr }, { 't', nullptr }, { 'G', nullptr, option::value },
                           { 'C', nullptr, option::value }, { sort_option, L"sort", option::value } });
    bool ok = true;

    o.expect(1, 1);
    enable_privileges({ L"SeManageVolumePrivilege" });

    auto h = open_path(o.args[0]);
    auto here = get_ids(h, o.args[0]).subvol;
    auto subvols = get_subvols(h, ok);

    erase_if(subvols, [&](const subvol& s) {
        return (o.has('o') && s.parent != here) || (o.has('r') && !s.readonly) || (o.has('s') && s.parent_uuid == L"-") ||
               (o.has('G') && !generation_filter(*o.get('G'))(s.gen)) || (o.has('C') && !generation_filter(*o.get('C'))(s.ogen));
    });
    sort_subvols(subvols, o.has(sort_option) ? *o.get(sort_option) : L"rootid");

    vector<vector<pair<const wchar_t*, wstring>>> rows;
    auto columns = [&](const subvol& s) {
        vector<pair<const wchar_t*, wstring>> row = { { L"ID", to_wstring(s.id) }, { L"gen", to_wstring(s.gen) } };

        if (o.has('c') || o.has('s'))
            row.push_back({ L"cgen", to_wstring(s.ogen) });
        if (o.has('p'))
            row.push_back({ L"parent", to_wstring(s.parent) });
        row.push_back({ L"top level", to_wstring(s.parent) });
        if (o.has('s'))
            row.push_back({ L"otime", creation_time(s.otime) });
        if (o.has('q'))
            row.push_back({ L"parent_uuid", s.parent_uuid });
        if (o.has('R'))
            row.push_back({ L"received_uuid", s.received_uuid });
        if (o.has('u'))
            row.push_back({ L"uuid", s.uuid });
        row.push_back({ L"path", s.path });

        return row;
    };

    if (o.has('t')) {
        wstring names, lines;

        for (const auto& c : columns(subvol{ })) {
            names += c.first + wstring(L"\t");
            lines += wstring(wcslen(c.first), '-') + L"\t";
        }

        print(L"%ls\n%ls\n", names.c_str(), lines.c_str());
    }

    for (const auto& s : subvols) {
        wstring line;

        for (const auto& c : columns(s)) {
            if (!line.empty())
                line += o.has('t') ? L"\t" : L" ";

            line += o.has('t') ? c.second : c.first + (L" " + c.second);
        }

        print(L"%ls\n", line.c_str());
    }

    return ok ? 0 : 1;
}

// filesystem

static int filesystem_df(const vector<wstring>& argv) {
    auto o = parse(argv, unit_options);
    auto u = get_units(o);

    o.expect(1, 1);

    for (const auto& x : get_usage(open_path(o.args[0]))) {
        print(L"%ls, %ls: total=%ls, used=%ls\n", type_name(x.type), profile_name(x.type), pretty(x.size, u).c_str(), pretty(x.used, u).c_str());
    }

    return 0;
}

static int filesystem_usage(const vector<wstring>& argv) {
    auto o = parse(argv, unit_options);
    auto u = get_units(o);

    o.expect(1);

    for (size_t i = 0; i < o.args.size(); i++) {
        auto h = open_path(o.args[i]);
        auto devices = get_devices(h);
        auto usages = get_usage(h);
        uint64_t size = 0, missing = 0, slack = 0, allocated = 0, data_size = 0, data_used = 0, data_raw = 0, meta_size = 0, meta_raw = 0;
        double used = 0;

        for (const auto& d : devices) {
            size += d.size;
            missing += d.missing ? d.size : 0;
            slack += d.max_size > d.size ? d.max_size - d.size : 0;
        }

        for (const auto& x : usages) {
            uint64_t raw = 0;

            for (const auto& d : x.devices) {
                raw += d.second;
            }

            allocated += raw;

            if (x.size > 0)
                used += (double)x.used * (double)raw / (double)x.size;

            if (x.type & BTRFS_BLOCK_GROUP_DATA) {
                data_size += x.size;
                data_used += x.used;
                data_raw += raw;
            } else if (x.type & BTRFS_BLOCK_GROUP_METADATA) {
                meta_size += x.size;
                meta_raw += raw;
            }
        }

        double data_ratio = data_size > 0 ? (double)data_raw / (double)data_size : 1;
        double meta_ratio = meta_size > 0 ? (double)meta_raw / (double)meta_size : data_ratio;
        uint64_t unallocated = size > allocated ? size - allocated : 0;
        uint64_t free = data_size - data_used + (uint64_t)((double)unallocated / data_ratio);
        uint64_t least = data_size - data_used + (uint64_t)((double)unallocated / max(data_ratio, meta_ratio));

        if (i > 0)
            print(L"\n");

        if (o.args.size() > 1)
            print(L"%ls:\n", o.args[i].c_str());

        print(L"Overall:\n");

        auto row = [](const wchar_t* name, const wstring& value) { print(L"    %-24ls %12ls\n", name, value.c_str()); };

        row(L"Device size:", pretty(size, u));
        row(L"Device allocated:", pretty(allocated, u));
        row(L"Device unallocated:", pretty(unallocated, u));
        row(L"Device missing:", pretty(missing, u));
        row(L"Device slack:", pretty(slack, u));
        row(L"Used:", pretty((uint64_t)used, u));
        row(L"Free (estimated):", pretty(free, u) + L"\t(min: " + pretty(least, u) + L")");
        row(L"Data ratio:", format(L"%.2f", data_ratio));
        row(L"Metadata ratio:", format(L"%.2f", meta_ratio));

        for (const auto& x : usages) {
            print(L"\n%ls,%ls: Size:%ls, Used:%ls (%.2f%%)\n", type_name(x.type), profile_name(x.type), pretty(x.size, u).c_str(),
                  pretty(x.used, u).c_str(), x.size > 0 ? (double)x.used * 100 / (double)x.size : 0.0);

            for (const auto& d : devices) {
                for (const auto& y : x.devices) {
                    if (y.first == d.id)
                        print(L"   %ls\t%12ls\n", d.path.c_str(), pretty(y.second, u).c_str());
                }
            }
        }

        print(L"\nUnallocated:\n");

        for (const auto& d : devices) {
            auto a = allocated_on(usages, d.id);

            print(L"   %ls\t%12ls\n", d.path.c_str(), pretty(d.size > a ? d.size - a : 0, u).c_str());
        }
    }

    return 0;
}

static int filesystem_show(const vector<wstring>& argv) {
    auto o = parse(argv, with_units({ { 'd', L"all-devices" }, { 'm', L"mounted" } }));
    auto u = get_units(o);
    bool found = false;

    if (o.has('m')) // here this means "mounted" rather than MiB, which is all that this command shows anyway
        u.fixed = -1;

    o.expect(0, 1);

    wstring wanted = o.args.empty() ? L"" : o.args[0];

    for (const auto& root : btrfs_volumes()) {
        uint64_t used = 0;

        auto h = open_path(root);
        auto uuid = get_uuid(h);
        auto label = get_label(root);
        auto devices = get_devices(h);
        auto usages = get_usage(h);

        if (!wanted.empty() && !same(wanted, uuid) && wanted != label) {
            bool match = false;
            handle p = CreateFileW(raw_path(wanted).c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);

            if (p.valid() && is_btrfs(p))
                match = get_uuid(p) == uuid;
            else {
                for (const auto& d : devices) {
                    try {
                        auto name = kernel_name(wanted);

                        match |= same(d.path, name) || same(d.name, name);
                    } catch (const failure&) { // not the name of a device
                        break;
                    }
                }
            }

            if (!match)
                continue;
        }

        found = true;

        for (const auto& x : usages) {
            used += x.used;
        }

        print(label.empty() ? L"Label: none%ls  uuid: %ls\n" : L"Label: '%ls'  uuid: %ls\n", label.c_str(), uuid.c_str());
        print(L"\tTotal devices %llu FS bytes used %ls\n", (uint64_t)devices.size(), pretty(used, u).c_str());

        for (const auto& d : devices) {
            print(L"\tdevid %4llu size %ls used %ls path %ls\n", d.id, pretty(d.size, u).c_str(),
                  pretty(allocated_on(usages, d.id), u).c_str(), d.path.c_str());
        }

        print(L"\n");
    }

    if (!found && !wanted.empty())
        fail(L"not a mounted btrfs filesystem: %ls", wanted.c_str());

    return 0;
}

static int filesystem_label(const vector<wstring>& argv) {
    auto o = parse(argv, { });

    o.expect(1, 2);
    open_path(o.args[0]);

    auto root = volume_root(o.args[0]);

    if (o.args.size() == 1)
        print(L"%ls\n", get_label(root).c_str());
    else if (!SetVolumeLabelW(root.c_str(), o.args[1].c_str()))
        fail(L"cannot set the label of '%ls': %ls", o.args[0].c_str(), describe(GetLastError()).c_str());

    return 0;
}

static int filesystem_sync(const vector<wstring>& argv) {
    auto o = parse(argv, { });

    o.expect(1, 1);
    open_path(o.args[0]);
    sync_volume(o.args[0]);

    return 0;
}

// balance, plus removing and shrinking devices, which the driver treats as balances

static btrfs_query_balance query_balance(HANDLE h) {
    btrfs_query_balance bqb = { };
    auto Status = request(h, FSCTL_BTRFS_QUERY_BALANCE, nullptr, 0, &bqb, sizeof(bqb));

    if (!NT_SUCCESS(Status))
        fail(L"cannot get the balance's status: %ls", describe_status(Status).c_str());

    return bqb;
}

// Waits for the balance to finish and returns its status, i.e. whether it was paused, stopped or failed.
// chunks is set to the total number of chunks.
static NTSTATUS wait_for_balance(HANDLE h, uint64_t& chunks, bool& paused) {
    paused = false;

    while (true) {
        auto bqb = query_balance(h);

        chunks = max(chunks, bqb.total_chunks);

        if (!(bqb.status & (BTRFS_BALANCE_RUNNING | BTRFS_BALANCE_PAUSED)))
            return bqb.status & BTRFS_BALANCE_ERROR ? bqb.error : STATUS_SUCCESS;

        if (bqb.status & BTRFS_BALANCE_PAUSED) {
            paused = true;
            return STATUS_SUCCESS;
        }

        Sleep(100);
    }
}

static wstring busy_or(NTSTATUS Status) {
    return Status == STATUS_DEVICE_NOT_READY ? L"a balance, a scrub or the removal of a device is in progress" : describe_status(Status);
}

static void parse_range(const wstring& s, bool open_ends, uint64_t most, uint64_t& from, uint64_t& to) {
    auto dots = s.find(L"..");

    from = 0;
    to = most;

    if (dots == wstring::npos) {
        if (open_ends || !parse_number(s, to))
            fail(L"not a range: %ls", s.c_str());

        return;
    }

    auto a = s.substr(0, dots), b = s.substr(dots + 2);

    if ((!a.empty() && !parse_number(a, from)) || (!b.empty() && !parse_number(b, to)) || (a.empty() && b.empty()) || from > to)
        fail(L"not a range: %ls", s.c_str());
}

static btrfs_balance_opts parse_filters(const wstring& s, unsigned int& min_devices) {
    btrfs_balance_opts b = { };
    size_t pos = 0;

    b.flags = BTRFS_BALANCE_OPTS_ENABLED;

    while (pos < s.length()) {
        auto comma = min(s.find(',', pos), s.length());
        auto filter = s.substr(pos, comma - pos);
        auto eq = filter.find('=');
        auto name = filter.substr(0, eq);
        auto value = eq == wstring::npos ? L"" : filter.substr(eq + 1);
        uint64_t from, to;

        pos = comma + 1;

        if (name == L"soft" && eq == wstring::npos) {
            b.flags |= BTRFS_BALANCE_OPTS_SOFT;
            continue;
        }

        if (value.empty())
            fail(L"the balance filter '%ls' is unknown or needs a value", name.c_str());

        if (name == L"profiles") {
            b.flags |= BTRFS_BALANCE_OPTS_PROFILES;

            for (size_t p = 0; p <= value.length();) {
                auto bar = min(value.find('|', p), value.length());

                b.profiles |= parse_profile(value.substr(p, bar - p));
                p = bar + 1;
            }
        } else if (name == L"usage") {
            parse_range(value, false, 100, from, to);

            if (to > 100)
                fail(L"not a percentage: %ls", value.c_str());

            b.flags |= BTRFS_BALANCE_OPTS_USAGE;
            b.usage_start = (uint8_t)from;
            b.usage_end = (uint8_t)to;
        } else if (name == L"devid") {
            if (!parse_number(value, b.devid) || b.devid == 0)
                fail(L"not a device id: %ls", value.c_str());

            b.flags |= BTRFS_BALANCE_OPTS_DEVID;
        } else if (name == L"drange") {
            b.flags |= BTRFS_BALANCE_OPTS_DRANGE;
            parse_range(value, true, UINT64_MAX, b.drange_start, b.drange_end);
        } else if (name == L"vrange") {
            b.flags |= BTRFS_BALANCE_OPTS_VRANGE;
            parse_range(value, true, UINT64_MAX, b.vrange_start, b.vrange_end);
        } else if (name == L"limit") {
            b.flags |= BTRFS_BALANCE_OPTS_LIMIT;
            parse_range(value, false, UINT32_MAX, b.limit_start, b.limit_end);
        } else if (name == L"stripes") {
            parse_range(value, false, UINT16_MAX, from, to);

            if (value.find(L"..") == wstring::npos)
                from = to;

            if (to > UINT16_MAX)
                fail(L"not a number of stripes: %ls", value.c_str());

            b.flags |= BTRFS_BALANCE_OPTS_STRIPES;
            b.stripes_start = (uint16_t)from;
            b.stripes_end = (uint16_t)to;
        } else if (name == L"convert") {
            b.flags |= BTRFS_BALANCE_OPTS_CONVERT;
            b.convert = parse_profile(value, &min_devices);
        } else
            fail(L"unknown balance filter: %ls", name.c_str());
    }

    if (b.flags & BTRFS_BALANCE_OPTS_SOFT && !(b.flags & BTRFS_BALANCE_OPTS_CONVERT))
        fail(L"the balance filter 'soft' can be used only together with 'convert'");

    if (b.flags & BTRFS_BALANCE_OPTS_DRANGE && !(b.flags & BTRFS_BALANCE_OPTS_DEVID))
        fail(L"the balance filter 'drange' can be used only together with 'devid'");

    return b;
}

static int finish_balance(HANDLE h, const wstring& path) {
    uint64_t chunks = 0;
    bool paused;
    auto Status = wait_for_balance(h, chunks, paused);

    if (!NT_SUCCESS(Status))
        fail(L"error during balancing '%ls': %ls", path.c_str(), describe_status(Status).c_str());

    if (paused)
        print(L"balance paused by user\n");
    else if (!quiet) {
        if (chunks > 0)
            print(L"Done, had to relocate %llu chunk%ls\n", chunks, chunks == 1 ? L"" : L"s");
        else
            print(L"Done\n");
    }

    return 0;
}

static int balance_start(const vector<wstring>& argv) {
    auto o = parse(argv, { { 'd', nullptr, option::attached }, { 'm', nullptr, option::attached }, { 's', nullptr, option::attached },
                           { 'f', L"force" }, { 1, L"full-balance" }, { 2, L"background" }, { 2, L"bg" } });
    btrfs_start_balance b = { };
    static const struct {
        wchar_t id;
        uint64_t type;
    } types[] = { { 'd', BTRFS_BLOCK_GROUP_DATA }, { 'm', BTRFS_BLOCK_GROUP_METADATA }, { 's', BTRFS_BLOCK_GROUP_SYSTEM } };

    o.expect(1, 1);
    enable_privileges({ L"SeManageVolumePrivilege" });

    auto h = open_path(o.args[0]);
    auto devices = get_devices(h);
    auto usages = get_usage(h);
    auto writable = count_if(devices.begin(), devices.end(), [](const device& d) { return !d.missing && !d.readonly; });

    if (o.has('s') && !o.has('f'))
        fail(L"refusing to explicitly operate on system chunks, pass -f if you really want to do that");

    for (int i = 0; i < 3; i++) {
        auto id = types[i].id;
        unsigned int min_devices = 0;

        if (id == 's' && !o.has('s') && o.has('m'))
            id = 'm'; // as on Linux, system chunks are balanced along with metadata

        if (auto filters = o.get(id))
            b.opts[i] = parse_filters(*filters, min_devices);

        if (writable < min_devices)
            fail(L"%ls needs at least %u devices", profile_name(b.opts[i].convert), min_devices);

        auto safe = [](uint64_t profile) { return profile != BTRFS_AVAIL_ALLOC_BIT_SINGLE && profile != BTRFS_BLOCK_GROUP_RAID0; };

        for (const auto& x : usages) {
            if (i > 0 && b.opts[i].convert && x.type & types[i].type && safe(profile_of(x.type)) && !safe(b.opts[i].convert) && !o.has('f'))
                fail(L"%ls would leave a single copy of the metadata, pass -f if you really want that", profile_name(b.opts[i].convert));
        }
    }

    if (!o.has('d') && !o.has('m') && !o.has('s')) {
        for (auto& x : b.opts) {
            x.flags = BTRFS_BALANCE_OPTS_ENABLED;
        }

        if (!o.has(1) && !quiet) {
            print(L"WARNING:\n\n\tFull balance without filters requested. This moves everything that is on\n"
                  L"\tthe filesystem, which can take very long. Filters limit it: see\n"
                  L"\t'btrfs balance start --help'. --full-balance skips this warning.\n\n"
                  L"\tIt starts in 10 seconds. Press Ctrl-C to stop it.\n");
            Sleep(10000);
        }
    }

    auto Status = request(h, FSCTL_BTRFS_START_BALANCE, &b, sizeof(b));
    if (!NT_SUCCESS(Status))
        fail(L"error during balancing '%ls': %ls", o.args[0].c_str(), busy_or(Status).c_str());

    return o.has(2) ? 0 : finish_balance(h, o.args[0]);
}

static int balance_control(const vector<wstring>& argv, ULONG code, const wchar_t* what) {
    auto o = parse(argv, { });

    o.expect(1, 1);
    enable_privileges({ L"SeManageVolumePrivilege" });

    auto h = open_path(o.args[0]);
    auto Status = request(h, code);

    if (Status == STATUS_DEVICE_NOT_READY)
        throw failure{ format(L"balance %ls on '%ls' failed: %ls", what, o.args[0].c_str(),
                              code == FSCTL_BTRFS_RESUME_BALANCE ? L"none is paused" : L"none is in progress"), 2 };
    else if (!NT_SUCCESS(Status))
        fail(L"balance %ls on '%ls' failed: %ls", what, o.args[0].c_str(), describe_status(Status).c_str());

    if (code == FSCTL_BTRFS_RESUME_BALANCE)
        return finish_balance(h, o.args[0]);

    if (code == FSCTL_BTRFS_STOP_BALANCE) {
        uint64_t chunks = 0;
        bool paused;

        wait_for_balance(h, chunks, paused);
    }

    return 0;
}

static int balance_pause(const vector<wstring>& argv) {
    return balance_control(argv, FSCTL_BTRFS_PAUSE_BALANCE, L"pause");
}

static int balance_cancel(const vector<wstring>& argv) {
    return balance_control(argv, FSCTL_BTRFS_STOP_BALANCE, L"cancel");
}

static int balance_resume(const vector<wstring>& argv) {
    return balance_control(argv, FSCTL_BTRFS_RESUME_BALANCE, L"resume");
}

static wstring filter_string(const btrfs_balance_opts& b) {
    vector<wstring> f;
    wstring s;

    if (b.flags & BTRFS_BALANCE_OPTS_PROFILES) {
        wstring p;

        for (const auto& x : profiles) {
            if (b.profiles & x.flag)
                p += (p.empty() ? L"" : L"|") + wstring(x.name);
        }

        f.push_back(L"profiles=" + p);
    }

    if (b.flags & BTRFS_BALANCE_OPTS_USAGE)
        f.push_back(format(L"usage=%u..%u", b.usage_start, b.usage_end));

    if (b.flags & BTRFS_BALANCE_OPTS_DEVID)
        f.push_back(format(L"devid=%llu", b.devid));

    if (b.flags & BTRFS_BALANCE_OPTS_DRANGE)
        f.push_back(format(L"drange=%llu..%llu", b.drange_start, b.drange_end));

    if (b.flags & BTRFS_BALANCE_OPTS_VRANGE)
        f.push_back(format(L"vrange=%llu..%llu", b.vrange_start, b.vrange_end));

    if (b.flags & BTRFS_BALANCE_OPTS_LIMIT)
        f.push_back(format(L"limit=%llu..%llu", b.limit_start, b.limit_end));

    if (b.flags & BTRFS_BALANCE_OPTS_STRIPES)
        f.push_back(format(L"stripes=%u..%u", b.stripes_start, b.stripes_end));

    if (b.flags & BTRFS_BALANCE_OPTS_CONVERT)
        f.push_back(L"convert=" + wstring(profile_name(b.convert)));

    if (b.flags & BTRFS_BALANCE_OPTS_SOFT)
        f.push_back(L"soft");

    for (const auto& x : f) {
        s += (s.empty() ? L"" : L", ") + x;
    }

    return s.empty() ? L"none" : s;
}

static int balance_status(const vector<wstring>& argv) {
    auto o = parse(argv, { });

    o.expect(1, 1);

    auto h = open_path(o.args[0]);
    auto bqb = query_balance(h);
    const auto& path = o.args[0];

    if (!(bqb.status & (BTRFS_BALANCE_RUNNING | BTRFS_BALANCE_PAUSED))) {
        print(L"No balance found on '%ls'\n", path.c_str());

        if (bqb.status & BTRFS_BALANCE_ERROR)
            print(L"The last one failed: %ls\n", describe_status(bqb.error).c_str());

        return 0;
    }

    if (bqb.status & BTRFS_BALANCE_REMOVAL)
        print(L"Device %llu is being removed from '%ls'%ls\n", bqb.data_opts.devid, path.c_str(), bqb.status & BTRFS_BALANCE_PAUSED ? L", paused" : L"");
    else if (bqb.status & BTRFS_BALANCE_SHRINKING)
        print(L"Device %llu of '%ls' is being shrunk%ls\n", bqb.data_opts.devid, path.c_str(), bqb.status & BTRFS_BALANCE_PAUSED ? L", paused" : L"");
    else
        print(L"Balance on '%ls' is %ls\n", path.c_str(), bqb.status & BTRFS_BALANCE_PAUSED ? L"paused" : L"running");

    print(L"%llu out of about %llu chunks balanced, %3llu%% left\n", bqb.total_chunks - bqb.chunks_left, bqb.total_chunks,
          bqb.total_chunks > 0 ? bqb.chunks_left * 100 / bqb.total_chunks : 100);

    if (verbose) {
        const pair<const wchar_t*, const btrfs_balance_opts*> types[] = {
            { L"DATA", &bqb.data_opts }, { L"METADATA", &bqb.metadata_opts }, { L"SYSTEM", &bqb.system_opts }
        };

        for (const auto& t : types) {
            if (t.second->flags & BTRFS_BALANCE_OPTS_ENABLED)
                print(L"  %ls: %ls\n", t.first, filter_string(*t.second).c_str());
        }
    }

    return 1;
}

static int filesystem_resize(const vector<wstring>& argv) {
    auto o = parse(argv, { }, true);

    o.expect(2, 2);
    enable_privileges({ L"SeManageVolumePrivilege" });

    auto h = open_path(o.args[1]);
    auto size = o.args[0];
    uint64_t id = 1, chunks = 0;
    btrfs_resize br;
    bool paused;

    if (size == L"cancel") {
        if (!(query_balance(h).status & BTRFS_BALANCE_SHRINKING))
            fail(L"no resize is in progress on '%ls'", o.args[1].c_str());

        auto Status = request(h, FSCTL_BTRFS_STOP_BALANCE);
        if (!NT_SUCCESS(Status))
            fail(L"cannot cancel the resize: %ls", describe_status(Status).c_str());

        wait_for_balance(h, chunks, paused);
        return 0;
    }

    if (auto colon = size.find(':'); colon != wstring::npos) {
        if (!parse_number(size.substr(0, colon), id))
            fail(L"not a device id: %ls", size.substr(0, colon).c_str());

        size = size.substr(colon + 1);
    }

    auto d = find_device(get_devices(h), to_wstring(id));

    if (d.missing)
        fail(L"device %llu is missing", id);

    if (size == L"max")
        br.size = d.max_size;
    else if (!size.empty() && (size[0] == '+' || size[0] == '-')) {
        auto n = parse_size(size.substr(1));

        if (size[0] == '-' ? n >= d.size : n > UINT64_MAX - d.size)
            fail(L"unable to resize '%ls': %ls is too much", o.args[1].c_str(), size.c_str());

        br.size = size[0] == '-' ? d.size - n : d.size + n;
    } else
        br.size = parse_size(size);

    DWORD sectors, bytes, dummy;

    if (GetDiskFreeSpaceW(volume_root(o.args[1]).c_str(), &sectors, &bytes, &dummy, &dummy) && sectors * bytes > 0)
        br.size -= br.size % (sectors * bytes);

    if (br.size == 0)
        fail(L"unable to resize '%ls': the new size is too small", o.args[1].c_str());

    if (br.size > d.max_size)
        fail(L"unable to resize '%ls': the device has only %ls", o.args[1].c_str(), pretty(d.max_size).c_str());

    if (!quiet)
        print(L"Resize device id %llu (%ls) from %ls to %ls\n", id, d.path.c_str(), pretty(d.size).c_str(), pretty(br.size).c_str());

    br.device = id;

    auto Status = request(h, FSCTL_BTRFS_RESIZE, &br, sizeof(br));

    if (Status == STATUS_MORE_PROCESSING_REQUIRED) { // existing data is being moved
        Status = wait_for_balance(h, chunks, paused);

        if (paused)
            fail(L"the resize was paused: 'btrfs balance resume' goes on with it");
    }

    if (!NT_SUCCESS(Status))
        fail(L"unable to resize '%ls': %ls", o.args[1].c_str(), busy_or(Status).c_str());

    for (const auto& now : get_devices(h)) {
        if (now.id == id && now.size != br.size)
            fail(L"the resize of '%ls' was cancelled", o.args[1].c_str());
    }

    return 0;
}

// device

// Returns the name of whatever is already on a device, or nullptr.
static const wchar_t* find_signature(HANDLE h) {
    static const struct {
        size_t offset;
        const char* magic;
        size_t length;
        const wchar_t* name;
    } signatures[] = {
        { 0x10040, "_BHRfS_M", 8, L"btrfs" }, { 3, "NTFS    ", 8, L"ntfs" }, { 3, "EXFAT   ", 8, L"exfat" }, { 3, "ReFS", 4, L"refs" },
        { 0, "LUKS\xba\xbe", 6, L"LUKS" }, { 3, "-FVE-FS-", 8, L"BitLocker" }, { 0x438, "\x53\xef", 2, L"ext4" }, { 0, "XFSB", 4, L"xfs" },
        { 0x10034, "ReIsEr", 6, L"reiserfs" }, { 0x400, "\x10\x20\xf5\xf2", 4, L"f2fs" }, { 0x1fe, "\x55\xaa", 2, L"partitions, or fat" }
    };
    vector<char> buf(0x11000);
    DWORD read;

    if (!ReadFile(h, buf.data(), (DWORD)buf.size(), &read, nullptr))
        return L"something that can't be read";

    for (const auto& s : signatures) {
        if (!memcmp(buf.data() + s.offset, s.magic, s.length))
            return s.name;
    }

    return nullptr;
}

static int device_add(const vector<wstring>& argv) {
    auto o = parse(argv, { { 'K', L"nodiscard" }, { 'f', L"force" } });

    o.expect(2);
    enable_privileges({ L"SeManageVolumePrivilege" });

    auto path = o.args.back();
    auto h = open_path(path);

    for (size_t i = 0; i + 1 < o.args.size(); i++) {
        const auto& name = o.args[i];
        auto dev = open_device(name, FILE_GENERIC_READ | FILE_GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE);
        STORAGE_DEVICE_NUMBER sdn;
        DWORD ret;
        bool disk = DeviceIoControl(dev, IOCTL_STORAGE_GET_DEVICE_NUMBER, nullptr, 0, &sdn, sizeof(sdn), &ret, nullptr) && sdn.PartitionNumber == 0;

        if (auto what = find_signature(dev); what && !o.has('f'))
            fail(L"%ls appears to contain an existing filesystem (%ls), use the -f option to force overwrite", name.c_str(), what);

        // the volume's filesystem has to be dismounted first
        if (!disk && !DeviceIoControl(dev, FSCTL_LOCK_VOLUME, nullptr, 0, nullptr, 0, &ret, nullptr))
            fail(L"cannot add '%ls': it is in use (%ls)", name.c_str(), describe(GetLastError()).c_str());

        auto Status = request(h, FSCTL_BTRFS_ADD_DEVICE, &dev.h, sizeof(HANDLE));

        if (Status == STATUS_NOT_SUPPORTED)
            fail(L"cannot add '%ls': '%ls' is on a removable disk, which stays the only one", name.c_str(), path.c_str());
        else if (Status == STATUS_DEVICE_NOT_READY)
            fail(L"cannot add '%ls': there are partitions on it", name.c_str());
        else if (!NT_SUCCESS(Status))
            fail(L"cannot add '%ls': %ls", name.c_str(), describe_status(Status).c_str());

        if (!disk) {
            DeviceIoControl(dev, FSCTL_DISMOUNT_VOLUME, nullptr, 0, nullptr, 0, &ret, nullptr);
            DeviceIoControl(dev, FSCTL_UNLOCK_VOLUME, nullptr, 0, nullptr, 0, &ret, nullptr);
        }
    }

    return 0;
}

static int device_remove(const vector<wstring>& argv) {
    auto o = parse(argv, { });
    uint64_t chunks = 0;
    bool paused;

    o.expect(2);
    enable_privileges({ L"SeManageVolumePrivilege" });

    auto path = o.args.back();
    auto h = open_path(path);

    if (o.args.size() == 2 && o.args[0] == L"cancel") {
        if (!(query_balance(h).status & BTRFS_BALANCE_REMOVAL))
            fail(L"no device is being removed from '%ls'", path.c_str());

        auto Status = request(h, FSCTL_BTRFS_STOP_BALANCE);
        if (!NT_SUCCESS(Status))
            fail(L"cannot cancel the removal: %ls", describe_status(Status).c_str());

        wait_for_balance(h, chunks, paused);
        return 0;
    }

    for (size_t i = 0; i + 1 < o.args.size(); i++) {
        const auto& name = o.args[i];
        auto id = find_device(get_devices(h), name).id;
        auto Status = request(h, FSCTL_BTRFS_REMOVE_DEVICE, &id, sizeof(id));

        if (Status == STATUS_CANNOT_DELETE)
            fail(L"error removing device '%ls': the RAID profiles in use need it (see 'btrfs balance start --help')", name.c_str());
        else if (Status == STATUS_INVALID_PARAMETER_)
            fail(L"error removing device '%ls': it is the only one that can be written to", name.c_str());
        else if (!NT_SUCCESS(Status))
            fail(L"error removing device '%ls': %ls", name.c_str(), busy_or(Status).c_str());

        Status = wait_for_balance(h, chunks, paused);

        if (paused)
            fail(L"the removal of '%ls' was paused: 'btrfs balance resume' goes on with it", name.c_str());

        if (!NT_SUCCESS(Status))
            fail(L"error removing device '%ls': %ls", name.c_str(), describe_status(Status).c_str());

        for (const auto& d : get_devices(h)) {
            if (d.id == id)
                fail(L"the removal of '%ls' was cancelled", name.c_str());
        }
    }

    return 0;
}

static int device_stats(const vector<wstring>& argv) {
    auto o = parse(argv, { { 'c', L"check" }, { 'z', L"reset" } });
    static const wchar_t* names[] = { L"write_io_errs", L"read_io_errs", L"flush_io_errs", L"corruption_errs", L"generation_errs" };
    bool errors = false;

    o.expect(1, 1);

    auto h = open_path(o.args[0]);

    if (o.has('z'))
        enable_privileges({ L"SeManageVolumePrivilege" });

    for (auto& d : get_devices(h)) {
        for (int i = 0; i < 5; i++) {
            print(L"[%ls].%-16ls %llu\n", d.missing ? format(L"devid:%llu", d.id).c_str() : d.path.c_str(), names[i], d.stats[i]);
            errors |= d.stats[i] != 0;
        }

        if (o.has('z')) {
            auto Status = request(h, FSCTL_BTRFS_RESET_STATS, &d.id, sizeof(d.id));

            if (!NT_SUCCESS(Status))
                fail(L"cannot reset the stats of device %llu: %ls", d.id, describe_status(Status).c_str());
        }
    }

    return o.has('c') && errors ? 64 : 0;
}

static int device_usage(const vector<wstring>& argv) {
    auto o = parse(argv, unit_options);
    auto u = get_units(o);

    o.expect(1);

    for (const auto& path : o.args) {
        auto h = open_path(path);
        auto usages = get_usage(h);

        for (const auto& d : get_devices(h)) {
            auto a = allocated_on(usages, d.id);
            auto row = [](const wstring& name, const wstring& value) { print(L"   %-24ls %12ls\n", name.c_str(), value.c_str()); };

            print(L"%ls, ID: %llu\n", d.path.c_str(), d.id);
            row(L"Device size:", pretty(d.size, u));
            row(L"Device slack:", pretty(d.max_size > d.size ? d.max_size - d.size : 0, u));

            for (const auto& x : usages) {
                for (const auto& y : x.devices) {
                    if (y.first == d.id)
                        row(format(L"%ls,%ls:", type_name(x.type), profile_name(x.type)), pretty(y.second, u));
                }
            }

            row(L"Unallocated:", pretty(d.size > a ? d.size - a : 0, u));
            print(L"\n");
        }
    }

    return 0;
}

// scrub

static vector<uint8_t> query_scrub(HANDLE h) {
    vector<uint8_t> buf(65536);
    NTSTATUS Status;

    while ((Status = request(h, FSCTL_BTRFS_QUERY_SCRUB, nullptr, 0, buf.data(), (ULONG)buf.size())) == STATUS_BUFFER_OVERFLOW && buf.size() < 64 << 20) {
        buf.assign(buf.size() * 4, 0);
    }

    if (!NT_SUCCESS(Status) && Status != STATUS_BUFFER_OVERFLOW)
        fail(L"cannot get the scrub's status: %ls", describe_status(Status).c_str());

    return buf;
}

static wstring time_string(const LARGE_INTEGER& time) {
    static const wchar_t* days[] = { L"Sun", L"Mon", L"Tue", L"Wed", L"Thu", L"Fri", L"Sat" };
    static const wchar_t* months[] = { L"Jan", L"Feb", L"Mar", L"Apr", L"May", L"Jun", L"Jul", L"Aug", L"Sep", L"Oct", L"Nov", L"Dec" };
    FILETIME ft = { time.LowPart, (DWORD)time.HighPart };
    SYSTEMTIME utc, st;

    if (!FileTimeToSystemTime(&ft, &utc) || !SystemTimeToTzSpecificLocalTime(nullptr, &utc, &st))
        return L"unknown";

    return format(L"%ls %ls %2u %02u:%02u:%02u %u", days[st.wDayOfWeek], months[st.wMonth - 1], st.wDay, st.wHour, st.wMinute, st.wSecond, st.wYear);
}

// Returns the number of errors that couldn't be corrected.
static uint32_t print_scrub(HANDLE h, const units& u) {
    auto buf = query_scrub(h);
    auto bqs = (const btrfs_query_scrub*)buf.data();
    uint32_t corrected = 0, listed = 0;

    print(L"UUID:             %ls\n", get_uuid(h).c_str());

    if (bqs->start_time.QuadPart == 0) {
        print(L"\tno stats available\n");
        return 0;
    }

    auto seconds = bqs->duration / 10000000;

    print(L"Scrub started:    %ls\n", time_string(bqs->start_time).c_str());
    print(L"Status:           %ls\n", bqs->status == BTRFS_SCRUB_RUNNING ? L"running" : bqs->status == BTRFS_SCRUB_PAUSED ? L"paused" :
                                      !NT_SUCCESS(bqs->error) ? L"failed" : bqs->chunks_left > 0 ? L"aborted" : L"finished");
    print(L"Duration:         %llu:%02llu:%02llu\n", seconds / 3600, seconds / 60 % 60, seconds % 60);

    if (bqs->total_chunks > 0)
        print(L"Chunks scrubbed:  %llu of %llu\n", bqs->total_chunks - bqs->chunks_left, bqs->total_chunks);

    print(L"Data scrubbed:    %ls\n", pretty(bqs->data_scrubbed, u).c_str());

    if (bqs->duration > 0)
        print(L"Rate:             %ls/s\n", pretty((uint64_t)((double)bqs->data_scrubbed * 10000000 / (double)bqs->duration), u).c_str());

    if (!NT_SUCCESS(bqs->error))
        print(L"Error:            %ls\n", describe_status(bqs->error).c_str());

    if (bqs->num_errors == 0) {
        print(L"Error summary:    no errors found\n");
        return 0;
    }

    vector<wstring> places;
    auto e = &bqs->errors;

    while (listed < bqs->num_errors) {
        wstring s = format(L"%ls: address %llu, device %llu", e->recovered ? L"corrected" : L"uncorrectable", e->address, e->device);

        listed++;
        corrected += e->recovered ? 1 : 0;

        if (e->parity)
            s += L", parity";
        else if (e->is_metadata)
            s += format(L", metadata of tree %llu, level %u", e->metadata.root, e->metadata.level);
        else
            s += format(L", subvolume %llu, offset %llu, file %ls", e->data.subvol, e->data.offset,
                        wstring(e->data.filename, e->data.filename_length / sizeof(WCHAR)).c_str());

        places.push_back(s);

        if (e->next_entry == 0)
            break;

        e = (const btrfs_scrub_error*)((const uint8_t*)e + e->next_entry);
    }

    print(L"Error summary:    %u error%ls\n", bqs->num_errors, bqs->num_errors == 1 ? L"" : L"s");

    if (listed < bqs->num_errors) // the driver only keeps so many
        print(L"Of the %u that were kept:\n", listed);

    print(L"  Corrected:      %u\n  Uncorrectable:  %u\n", corrected, listed - corrected);

    for (const auto& s : places) { // Linux puts these in its log
        print(L"  %ls\n", s.c_str());
    }

    return listed - corrected;
}

static int finish_scrub(HANDLE h, const units& u) {
    while (((const btrfs_query_scrub*)query_scrub(h).data())->status == BTRFS_SCRUB_RUNNING) {
        Sleep(200);
    }

    if (quiet) {
        auto buf = query_scrub(h);
        auto bqs = (const btrfs_query_scrub*)buf.data();
        auto e = &bqs->errors;

        for (uint32_t i = 0; i < bqs->num_errors; i++) {
            if (!e->recovered)
                return 3;

            if (e->next_entry == 0)
                break;

            e = (const btrfs_scrub_error*)((const uint8_t*)e + e->next_entry);
        }

        return NT_SUCCESS(bqs->error) ? 0 : 1;
    }

    auto uncorrectable = print_scrub(h, u);
    auto buf = query_scrub(h);

    return uncorrectable > 0 ? 3 : NT_SUCCESS(((const btrfs_query_scrub*)buf.data())->error) ? 0 : 1;
}

static int scrub_run(const vector<wstring>& argv, ULONG code) {
    auto o = parse(argv, { { 'B', nullptr }, { 'd', nullptr }, { 'R', nullptr } });

    o.expect(1, 1);
    enable_privileges({ L"SeManageVolumePrivilege" });

    auto h = open_path(o.args[0]);
    auto Status = request(h, code);

    if (Status == STATUS_DEVICE_NOT_READY && code == FSCTL_BTRFS_RESUME_SCRUB)
        throw failure{ format(L"scrub: nothing to resume for %ls", o.args[0].c_str()), 2 };
    else if (!NT_SUCCESS(Status))
        fail(L"scrub on '%ls' failed: %ls", o.args[0].c_str(), busy_or(Status).c_str());

    if (o.has('B'))
        return finish_scrub(h, units());

    if (!quiet)
        print(L"scrub %ls on %ls, fsid %ls\n", code == FSCTL_BTRFS_RESUME_SCRUB ? L"resumed" : L"started", o.args[0].c_str(), get_uuid(h).c_str());

    return 0;
}

static int scrub_start(const vector<wstring>& argv) {
    return scrub_run(argv, FSCTL_BTRFS_START_SCRUB);
}

static int scrub_resume(const vector<wstring>& argv) {
    return scrub_run(argv, FSCTL_BTRFS_RESUME_SCRUB);
}

static int scrub_cancel(const vector<wstring>& argv) {
    auto o = parse(argv, { });

    o.expect(1, 1);
    enable_privileges({ L"SeManageVolumePrivilege" });

    auto h = open_path(o.args[0]);
    auto Status = request(h, FSCTL_BTRFS_STOP_SCRUB);

    if (Status == STATUS_DEVICE_NOT_READY)
        throw failure{ format(L"scrub cancel failed on %ls: not running", o.args[0].c_str()), 2 };
    else if (!NT_SUCCESS(Status))
        fail(L"scrub cancel failed on %ls: %ls", o.args[0].c_str(), describe_status(Status).c_str());

    while (((const btrfs_query_scrub*)query_scrub(h).data())->status != BTRFS_SCRUB_STOPPED) {
        Sleep(100);
    }

    if (!quiet)
        print(L"scrub cancelled\n");

    return 0;
}

static int scrub_status(const vector<wstring>& argv) {
    auto o = parse(argv, with_units({ { 'd', nullptr }, { 'R', nullptr } }));

    o.expect(1, 1);
    enable_privileges({ L"SeManageVolumePrivilege" });
    print_scrub(open_path(o.args[0]), get_units(o));

    return 0;
}

// send, receive and reflink, using functions in shellbtrfs.dll

static FARPROC dll_function(const char* name) {
    static HMODULE dll = LoadLibraryExW(L"shellbtrfs.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);

    if (!dll)
        fail(L"cannot load shellbtrfs.dll: %ls", describe(GetLastError()).c_str());

    auto f = GetProcAddress(dll, name);

    if (!f)
        fail(L"shellbtrfs.dll is older than this program: restart Windows");

    return f;
}

static wstring trim(wstring s) {
    while (!s.empty() && (iswspace(s.back()) || s.back() == '.')) {
        s.pop_back();
    }

    return s;
}

static int send(const vector<wstring>& argv) {
    auto o = parse(argv, { { 'e', nullptr }, { 'p', nullptr, option::value }, { 'c', nullptr, option::value }, { 'f', nullptr, option::value },
                           { 1, L"proto", option::value } });
    auto send_stream = (send_stream_t)(void*)dll_function("SendStreamW");
    vector<wstring> clones;
    vector<const wchar_t*> clone_names;
    wstring parent;
    WCHAR error[1024];
    DWORD mode;
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);

    o.expect(1);
    enable_privileges({ L"SeManageVolumePrivilege" });

    if (auto proto = o.get(1); proto && *proto != L"0" && *proto != L"1")
        fail(L"only version 1 of the send protocol is supported");

    auto check = [](const wstring& path) {
        auto h = open_path(path);

        if (!is_subvol(h, path))
            fail(L"not a subvolume: %ls", path.c_str());

        if (!is_readonly(h, path))
            fail(L"subvolume %ls is not read-only", path.c_str());

        return raw_path(path);
    };

    if (auto p = o.get('p'))
        parent = check(*p);

    for (const auto& f : o.found) {
        if (f.first == 'c')
            clones.push_back(check(f.second));
    }

    for (const auto& c : clones) {
        clone_names.push_back(c.c_str());
    }

    for (const auto& subvol : o.args) {
        check(subvol);
    }

    handle file;

    if (auto name = o.get('f')) {
        file.h = CreateFileW(raw_path(*name).c_str(), GENERIC_WRITE | DELETE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (!file.valid())
            fail(L"cannot create '%ls': %ls", name->c_str(), describe(GetLastError()).c_str());

        out = file;
    } else if (GetConsoleMode(out, &mode))
        fail(L"not dumping send stream into a terminal, redirect it into a file");

    for (size_t i = 0; i < o.args.size(); i++) {
        if (!quiet)
            complain(L"At subvol %ls\n", o.args[i].c_str());

        if (!send_stream(out, raw_path(o.args[i]).c_str(), parent.empty() ? nullptr : parent.c_str(), clone_names.data(), (ULONG)clone_names.size(),
                         i == 0 || !o.has('e'), i + 1 == o.args.size() || !o.has('e'), error, ARRAYSIZE(error))) {
            if (file.valid()) { // an incomplete stream is useless
                FILE_DISPOSITION_INFO fdi = { true };

                SetFileInformationByHandle(file, FileDispositionInfo, &fdi, sizeof(fdi));
            }

            fail(L"cannot send '%ls': %ls", o.args[i].c_str(), trim(error).c_str());
        }
    }

    return 0;
}

static void CALLBACK on_subvol(LPCWSTR name, BOOL snapshot) {
    if (!quiet)
        complain(L"At %ls %ls\n", snapshot ? L"snapshot" : L"subvol", name);
}

static int receive(const vector<wstring>& argv) {
    auto o = parse(argv, { { 'e', nullptr }, { 'f', nullptr, option::value } });
    auto receive_stream = (receive_stream_t)(void*)dll_function("ReceiveStreamW");
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    handle file;
    WCHAR error[1024];
    DWORD mode;

    o.expect(1, 1);
    enable_privileges({ L"SeManageVolumePrivilege", L"SeSecurityPrivilege", L"SeRestorePrivilege" });
    open_path(o.args[0]);

    if (auto name = o.get('f')) {
        file.h = CreateFileW(raw_path(*name).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (!file.valid())
            fail(L"cannot open '%ls': %ls", name->c_str(), describe(GetLastError()).c_str());

        in = file;
    } else if (GetConsoleMode(in, &mode))
        fail(L"no stream on the standard input: use a pipe, or -f");

    if (!receive_stream(in, absolute(o.args[0]).c_str(), o.has('e'), on_subvol, error, ARRAYSIZE(error)))
        fail(L"receive failed: %ls", trim(error).c_str());

    return 0;
}

static int reflink_clone(const vector<wstring>& argv) {
    auto o = parse(argv, { });
    auto reflink_file = (reflink_file_t)(void*)dll_function("ReflinkFileW");
    WCHAR error[1024];

    o.expect(2, 2);

    auto src = open_path(o.args[0]);
    auto dest = raw_path(o.args[1]);
    auto atts = GetFileAttributesW(dest.c_str());

    if (atts != INVALID_FILE_ATTRIBUTES && atts & FILE_ATTRIBUTE_DIRECTORY)
        dest += (dest.back() == '\\' ? L"" : L"\\") + split(o.args[0]).name;

    auto p = split(dest);

    if (get_uuid(src) != get_uuid(open_path(p.dir)))
        fail(L"cannot clone '%ls': '%ls' is on another filesystem", o.args[0].c_str(), o.args[1].c_str());

    if (GetFileAttributesW(dest.c_str()) != INVALID_FILE_ATTRIBUTES)
        fail(L"target path already exists: %ls", dest.c_str() + 4);

    if (!reflink_file(raw_path(o.args[0]).c_str(), p.dir.c_str(), p.name.c_str(), error, ARRAYSIZE(error)))
        fail(L"cannot clone '%ls': %ls", o.args[0].c_str(), trim(error).c_str());

    return 0;
}

// property

static const wchar_t* compression_names[] = { L"", L"zlib", L"lzo", L"zstd" };

struct property {
    const wchar_t* name;
    const wchar_t* about;
    wchar_t type; // type of object that has this property: subvol, filesystem or inode
};

static const property properties[] = {
    { L"ro", L"read-only flag of a subvolume", 's' },
    { L"label", L"label of the filesystem", 'f' },
    { L"compression", L"compression algorithm for the file or directory", 'i' }
};

struct object {
    wstring path;
    wstring types;
};

static object find_object(const options& o) {
    object x = { o.args[0], L"i" };
    auto h = open_path(x.path);

    if (is_subvol(h, x.path))
        x.types += L's';

    if (same(absolute(volume_root(x.path)), absolute(x.path)))
        x.types += L"fd";

    if (auto t = o.get('t')) {
        auto type = t->empty() ? L' ' : (*t)[0];

        if (x.types.find(type) == wstring::npos)
            fail(L"'%ls' isn't of the type '%ls'", x.path.c_str(), t->c_str());

        x.types = type == 'd' ? L'f' : type;
    }

    return x;
}

static bool get_property(const object& x, const property& p, wstring& value) {
    if (p.type == 's')
        value = is_readonly(open_path(x.path), x.path) ? L"true" : L"false";
    else if (p.type == 'f')
        value = get_label(volume_root(x.path));
    else {
        btrfs_inode_info bii;
        auto Status = request(open_path(x.path), FSCTL_BTRFS_GET_INODE_INFO, nullptr, 0, &bii, sizeof(bii));

        if (!NT_SUCCESS(Status))
            fail(L"cannot get the compression of '%ls': %ls", x.path.c_str(), describe_status(Status).c_str());

        value = bii.compression_type < ARRAYSIZE(compression_names) ? compression_names[bii.compression_type] : L"";

        return !value.empty();
    }

    return true;
}

static const property& find_property(const object& x, const wstring& name) {
    for (const auto& p : properties) {
        if (name == p.name) {
            if (x.types.find(p.type) == wstring::npos)
                fail(L"'%ls' has no property '%ls'", x.path.c_str(), name.c_str());

            return p;
        }
    }

    fail(L"unknown property: %ls", name.c_str());
}

static int property_get(const vector<wstring>& argv) {
    auto o = parse(argv, { { 't', nullptr, option::value } });
    wstring value;

    o.expect(1, 2);

    auto x = find_object(o);

    if (o.args.size() == 2) {
        const auto& p = find_property(x, o.args[1]);

        if (get_property(x, p, value))
            print(L"%ls=%ls\n", p.name, value.c_str());

        return 0;
    }

    for (const auto& p : properties) {
        if (x.types.find(p.type) != wstring::npos && get_property(x, p, value))
            print(L"%ls=%ls\n", p.name, value.c_str());
    }

    return 0;
}

static int property_list(const vector<wstring>& argv) {
    auto o = parse(argv, { { 't', nullptr, option::value } });

    o.expect(1, 1);

    auto x = find_object(o);

    for (const auto& p : properties) {
        if (x.types.find(p.type) != wstring::npos)
            print(L"%-20ls%ls\n", p.name, p.about);
    }

    return 0;
}

static int property_set(const vector<wstring>& argv) {
    auto o = parse(argv, { { 't', nullptr, option::value }, { 'f', nullptr } });

    o.expect(3, 3);

    auto x = find_object(o);
    const auto& p = find_property(x, o.args[1]);
    const auto& value = o.args[2];

    if (p.type == 's') {
        if (value != L"true" && value != L"false")
            fail(L"invalid value for property: %ls", value.c_str());

        set_readonly(raw_path(x.path), value == L"true");
    } else if (p.type == 'f') {
        if (!SetVolumeLabelW(volume_root(x.path).c_str(), value.c_str()))
            fail(L"cannot set the label of '%ls': %ls", x.path.c_str(), describe(GetLastError()).c_str());
    } else {
        btrfs_set_inode_info bsii = { };
        auto name = value == L"no" || value == L"none" ? L"" : value;
        int type = -1;

        for (int i = 0; i < (int)ARRAYSIZE(compression_names); i++) {
            if (same(name, compression_names[i]))
                type = i;
        }

        if (type < 0)
            fail(L"invalid value for property: %ls (zlib, lzo, zstd or none)", value.c_str());

        bsii.compression_type_changed = true;
        bsii.compression_type = (uint8_t)type;

        auto Status = request(open_path(x.path, FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES), FSCTL_BTRFS_SET_INODE_INFO, &bsii, sizeof(bsii));
        if (!NT_SUCCESS(Status))
            fail(L"cannot set the compression of '%ls': %ls", x.path.c_str(), describe_status(Status).c_str());
    }

    return 0;
}

// Everything else

static int inspect_rootid(const vector<wstring>& argv) {
    auto o = parse(argv, { });

    o.expect(1, 1);
    print(L"%llu\n", get_ids(open_path(o.args[0]), o.args[0]).subvol);

    return 0;
}

static int version(const vector<wstring>&) {
    print(L"btrfs, WinBtrfs v" BTRFS_VERSION L"\n");
    return 0;
}

static int help(const vector<wstring>& argv);

struct command {
    const wchar_t* group; // or nullptr
    const wchar_t* name;
    int (*run)(const vector<wstring>& argv); // nullptr if only supported on Linux
    const wchar_t* args;
    const wchar_t* about;
    const wchar_t* details;
};

#define UNITS \
    L"-b, --raw           in bytes\n" \
    L"-h, -H              the unit that fits, with a base of 1024 (the default) or 1000\n" \
    L"-k, -m, -g, -t      in KiB, MiB, GiB or TiB (with --si: kB, MB, GB, TB)\n"

static const pair<const wchar_t*, const wchar_t*> groups[] = {
    { L"balance", L"move data between devices, or change its RAID profile" },
    { L"device", L"add and remove devices, and see how they are" },
    { L"filesystem", L"show, resize, label and sync file systems" },
    { L"inspect-internal", L"query internal information" },
    { L"property", L"read-only subvolumes, compression, labels" },
    { L"quota", nullptr },
    { L"qgroup", nullptr },
    { L"reflink", L"clone files" },
    { L"replace", nullptr },
    { L"rescue", nullptr },
    { L"scrub", L"check everything against its checksums, and repair it" },
    { L"subvolume", L"create, snapshot, list and delete subvolumes" },
};

static const command commands[] = {
    { L"balance", L"start", balance_start, L"[options] <path>", L"move all chunks, or those that the filters choose",
      L"-d[filters]         data chunks\n"
      L"-m[filters]         metadata chunks, and system chunks with them\n"
      L"-s[filters]         system chunks (needs -f)\n"
      L"-f                  even if it leaves a single copy of the metadata\n"
      L"--full-balance      don't warn if there are no filters\n"
      L"--bg, --background  don't wait for its end\n"
      L"Filters, separated by commas: usage=<percent> or <from>..<to>, profiles=<a>|<b>, devid=<id>,\n"
      L"drange=<from>..<to> (with devid), vrange=<from>..<to>, limit=<chunks>, stripes=<from>..<to>,\n"
      L"convert=<profile>, soft (with convert: not what has the profile already). Profiles: single,\n"
      L"dup, raid0, raid1, raid1c3, raid1c4, raid10, raid5, raid6.\n" },
    { L"balance", L"pause", balance_pause, L"<path>", L"pause the running balance", nullptr },
    { L"balance", L"cancel", balance_cancel, L"<path>", L"cancel the balance", nullptr },
    { L"balance", L"resume", balance_resume, L"<path>", L"go on with a paused balance", nullptr },
    { L"balance", L"status", balance_status, L"[-v] <path>", L"show how far the balance is",
      L"-v                  its filters, too\nThe exit code is 1 while one is running or paused.\n" },
    { L"device", L"add", device_add, L"[-f] <device>... <path>", L"add devices to a file system",
      L"-f                  even if there is something on them: it will be lost\n"
      L"<device>: a drive (E:), disk1, disk1p2, \\\\.\\PhysicalDrive1 or \\Device\\Harddisk1\\Partition2\n" },
    { L"device", L"delete", device_remove, L"<device>|<devid>|missing... <path>", L"the same as device remove", nullptr },
    { L"device", L"ready", nullptr, nullptr, nullptr, nullptr },
    { L"device", L"remove", device_remove, L"<device>|<devid>|missing... <path>", L"move what is on devices to the others, and remove them",
      L"missing             a device that is gone\n"
      L"cancel <path>       stop a removal\n" },
    { L"device", L"replace", nullptr, nullptr, nullptr, nullptr },
    { L"device", L"scan", nullptr, nullptr, nullptr, nullptr },
    { L"device", L"stats", device_stats, L"[-c] [-z] <path>", L"show how many errors the devices had",
      L"-c, --check         the exit code is 64 if there were any\n"
      L"-z, --reset         set the counters to zero\n" },
    { L"device", L"usage", device_usage, L"[options] <path>...", L"show what the devices' space is used for", UNITS },
    { L"filesystem", L"commit-stats", nullptr, nullptr, nullptr, nullptr },
    { L"filesystem", L"defragment", nullptr, nullptr, nullptr, nullptr },
    { L"filesystem", L"df", filesystem_df, L"[options] <path>", L"show how much space each profile has and uses", UNITS },
    { L"filesystem", L"du", nullptr, nullptr, nullptr, nullptr },
    { L"filesystem", L"label", filesystem_label, L"<path> [<label>]", L"show or set the label", nullptr },
    { L"filesystem", L"mkswapfile", nullptr, nullptr, nullptr, nullptr },
    { L"filesystem", L"resize", filesystem_resize, L"[<devid>:][+|-]<size>|[<devid>:]max <path>", L"shrink or grow a device of a file system",
      L"<size> can end with K, M, G, T, P or E; max is all of the device; without <devid> it's device 1.\n"
      L"cancel <path>       stop a shrinking\n" },
    { L"filesystem", L"show", filesystem_show, L"[options] [<path>|<uuid>|<label>|<device>]", L"show the mounted file systems and their devices",
      L"-b, --raw           in bytes\n" },
    { L"filesystem", L"sync", filesystem_sync, L"<path>", L"write everything out to the disks", nullptr },
    { L"filesystem", L"usage", filesystem_usage, L"[options] <path>...", L"show in detail what the space is used for", UNITS },
    { L"inspect-internal", L"rootid", inspect_rootid, L"<path>", L"show the id of the subvolume that a path is in", nullptr },
    { L"property", L"get", property_get, L"[-t <type>] <object> [<name>]", L"show properties",
      L"-t <type>           subvol (ro), filesystem (label) or inode (compression)\n" },
    { L"property", L"list", property_list, L"[-t <type>] <object>", L"list the properties that an object has", nullptr },
    { L"property", L"set", property_set, L"[-t <type>] <object> <name> <value>", L"set a property",
      L"ro                  true or false: whether a subvolume is read-only\n"
      L"label               the label of the file system\n"
      L"compression         zlib, lzo, zstd or none: for what will be written to a file, or into a folder\n" },
    { L"reflink", L"clone", reflink_clone, L"<source> <destination>", L"copy a file or folder without copying its data", nullptr },
    { L"scrub", L"cancel", scrub_cancel, L"<path>", L"cancel the scrub", nullptr },
    { L"scrub", L"limit", nullptr, nullptr, nullptr, nullptr },
    { L"scrub", L"resume", scrub_resume, L"[-B] <path>", L"go on with a scrub that Explorer's window paused", nullptr },
    { L"scrub", L"start", scrub_start, L"[-B] <path>", L"start a scrub",
      L"-B                  wait for its end; the exit code is 3 if there are errors that can't be corrected\n" },
    { L"scrub", L"status", scrub_status, L"[options] <path>", L"show what the scrub, or the last one, found", UNITS },
    { L"subvolume", L"create", subvolume_create, L"[-p] <path>...", L"create subvolumes",
      L"-p, --parents       create the folders above them, too\n" },
    { L"subvolume", L"delete", subvolume_delete, L"[-c|-C] [-R] <path>...", L"delete subvolumes and what is in them",
      L"-c, -C              write it out to the disk before going on\n"
      L"-R, --recursive     delete the subvolumes in them, too\n" },
    { L"subvolume", L"find-new", nullptr, nullptr, nullptr, nullptr },
    { L"subvolume", L"get-default", nullptr, nullptr, nullptr, nullptr },
    { L"subvolume", L"get-flags", nullptr, nullptr, nullptr, nullptr },
    { L"subvolume", L"list", subvolume_list, L"[options] <path>", L"list all subvolumes and snapshots of a file system",
      L"-o                  only those directly in the subvolume that <path> is in\n"
      L"-s                  only snapshots, and when they were made\n"
      L"-r                  only read-only ones\n"
      L"-c, -p              the generation that created them, the ID of the subvolume they are in\n"
      L"-u, -q, -R          their UUID, their source's, that of the subvolume they were received from\n"
      L"-t                  as a table\n"
      L"-G, -C [+|-]<gen>   only those with this generation, or created in it (+: or a later, -: or an earlier one)\n"
      L"--sort=<keys>       by rootid (the default), gen, ogen or path, separated by commas; with - the other way round\n"
      L"Paths are those on the drive, from its root.\n" },
    { L"subvolume", L"set-default", nullptr, nullptr, nullptr, nullptr },
    { L"subvolume", L"set-flags", nullptr, nullptr, nullptr, nullptr },
    { L"subvolume", L"show", nullptr, nullptr, nullptr, nullptr },
    { L"subvolume", L"snapshot", subvolume_snapshot, L"[-r] <source> <destination>", L"make a snapshot of a subvolume",
      L"-r                  a read-only one, which can be sent\n"
      L"<destination>: its path, or a folder that it goes into by its source's name\n" },
    { L"subvolume", L"sync", nullptr, nullptr, nullptr, nullptr },
    { nullptr, L"check", nullptr, nullptr, nullptr, nullptr },
    { nullptr, L"help", help, L"[<command>...]", L"show this list, or the help for a command", nullptr },
    { nullptr, L"receive", receive, L"[-e] [-f <file>] <path>", L"receive subvolumes from a stream",
      L"-f <file>           read the stream from a file instead of the standard input\n"
      L"-e                  stop after the first stream\n" },
    { nullptr, L"restore", nullptr, nullptr, nullptr, nullptr },
    { nullptr, L"send", send, L"[-e] [-p <parent>] [-c <clone source>]... [-f <file>] <subvolume>...", L"write read-only subvolumes to a stream",
      L"-p <parent>         only what is different from this subvolume\n"
      L"-c <clone source>   refer to what this subvolume has, too\n"
      L"-f <file>           write to a file instead of the standard output\n"
      L"-e                  several subvolumes as one stream\n"
      L"Pipes: 'btrfs send ... | btrfs receive ...' works in cmd.exe. PowerShell damages the stream before\n"
      L"version 7.4: use -f there.\n" },
    { nullptr, L"version", version, L"", L"show the version", nullptr },
};

static wstring full_name(const command& c) {
    return c.group ? wstring(c.group) + L" " + c.name : c.name;
}

static void print_usage(DWORD handle, const command& c) {
    auto s = format(L"usage: btrfs %ls %ls\n\n    %ls\n", full_name(c).c_str(), c.args, c.about);
    wstring details = c.details ? c.details : L"";

    if (!details.empty())
        s += L"\n";

    for (size_t pos = 0; pos < details.length();) {
        auto end = details.find('\n', pos);

        s += L"    " + details.substr(pos, end + 1 - pos);
        pos = end + 1;
    }

    write_text(handle, s);
}

static void print_commands(DWORD handle, const wstring& group) {
    wstring s = L"usage: btrfs [-q] [-v] <command> [options] [<args>]\n\n";

    for (const auto& c : commands) {
        if (c.run && (group.empty() || (c.group && group == c.group)))
            s += format(L"    btrfs %ls %ls\n        %ls\n", full_name(c).c_str(), c.args, c.about);
    }

    s += L"\nCommands can be shortened as long as they are unambiguous. 'btrfs <command> --help' has more on each.\n";

    write_text(handle, s);
}

// Finds a word in names, allowing abbreviations.
static wstring complete(const wstring& word, const vector<wstring>& names) {
    vector<wstring> matches;

    for (const auto& n : names) {
        if (n == word)
            return n;

        if (n.starts_with(word))
            matches.push_back(n);
    }

    if (matches.empty())
        throw usage_error{ L"unknown command '" + word + L"'" };

    if (matches.size() > 1)
        throw usage_error{ L"ambiguous command '" + word + L"': " + matches[0] + L" or " + matches[1] + L"?" };

    return matches[0];
}

struct found_command {
    wstring group;
    const command* c = nullptr; // nullptr if only a group was given
};

// Removes the command's words from the beginning of argv.
static found_command find_command(vector<wstring>& argv) {
    found_command f;
    vector<wstring> names;
    wstring name;

    for (const auto& g : groups) {
        names.push_back(g.first);
    }

    for (const auto& c : commands) {
        if (!c.group)
            names.push_back(c.name);
    }

    name = complete(argv[0], names);
    argv.erase(argv.begin());

    for (const auto& g : groups) {
        if (name != g.first)
            continue;

        if (!g.second)
            fail(L"'btrfs %ls' is not supported by WinBtrfs", g.first);

        f.group = name;

        if (argv.empty() || argv[0] == L"--help")
            return f;

        names.clear();

        for (const auto& c : commands) {
            if (c.group && f.group == c.group)
                names.push_back(c.name);
        }

        name = complete(argv[0], names);
        argv.erase(argv.begin());
    }

    for (const auto& c : commands) {
        if (name == c.name && f.group == (c.group ? c.group : L"")) {
            if (!c.run)
                fail(L"'btrfs %ls' is not supported by WinBtrfs", full_name(c).c_str());

            f.c = &c;
        }
    }

    return f;
}

static int help(const vector<wstring>& argv) {
    auto words = argv;

    erase_if(words, [](const wstring& w) { return w.starts_with(L"-"); });

    if (words.empty()) {
        print_commands(STD_OUTPUT_HANDLE, L"");
        return 0;
    }

    auto f = find_command(words);

    if (f.c)
        print_usage(STD_OUTPUT_HANDLE, *f.c);
    else
        print_commands(STD_OUTPUT_HANDLE, f.group);

    return 0;
}

int wmain(int argc, wchar_t** argv) {
    vector<wstring> args(argv + 1, argv + argc);
    const command* c = nullptr;

    try {
        while (!args.empty() && args[0].starts_with(L"-")) { // global options
            auto a = args[0];

            args.erase(args.begin());

            if (a == L"--version")
                return version(args);
            else if (a == L"--help")
                return help({ });
            else if (a == L"-q" || a == L"--quiet")
                quiet = true;
            else if (a == L"-v" || a == L"--verbose")
                verbose = true;
            else if (a == L"--dry-run")
                dry_run = true;
            else
                throw usage_error{ L"unrecognized option '" + a + L"'" };
        }

        if (args.empty()) {
            print_commands(STD_ERROR_HANDLE, L"");
            return 1;
        }

        auto f = find_command(args);

        if (!f.c) {
            print_commands(args.empty() ? STD_ERROR_HANDLE : STD_OUTPUT_HANDLE, f.group);
            return args.empty() ? 1 : 0;
        }

        c = f.c;

        if (dry_run && c->run != subvolume_delete)
            fail(L"only 'btrfs subvolume delete' has --dry-run");

        return c->run(args);
    } catch (const help_wanted&) {
        print_usage(STD_OUTPUT_HANDLE, *c);
        return 0;
    } catch (const usage_error& e) {
        complain(L"btrfs%ls%ls: %ls\n", c ? L" " : L"", c ? full_name(*c).c_str() : L"", e.message.c_str());

        if (c)
            print_usage(STD_ERROR_HANDLE, *c);
        else
            complain(L"See 'btrfs help'.\n");

        return 1;
    } catch (const failure& f) {
        complain(L"ERROR: %ls\n", f.message.c_str());
        return f.code;
    } catch (const bad_alloc&) {
        complain(L"ERROR: out of memory\n");
        return 1;
    }
}
