/* Copyright (c) Mark Harmstone 2016-17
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

#include <windef.h>
#include <winbase.h>
#include <winternl.h>
#include <devioctl.h>
#include <ntdddisk.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stringapiset.h>
#include <wincon.h>
#include <shellapi.h>
#include "resource.h"
#include "device.h"
#include "../btrfs.h"

#define UBTRFS_DLL L"ubtrfs.dll"

// exit codes, the same as those of mkext4
#define EXIT_USAGE      1
#define EXIT_UNCHANGED  2
#define EXIT_ERROR      5

// These are undocumented, and what comes from format.exe
typedef struct {
    void* table;
    void* unk1;
    WCHAR* string;
} DSTRING;

typedef struct {
    void* table;
} STREAM_MESSAGE;

#define FORMAT_FLAG_QUICK_FORMAT        0x00000001
#define FORMAT_FLAG_UNKNOWN1            0x00000002
#define FORMAT_FLAG_DISMOUNT_FIRST      0x00000004
#define FORMAT_FLAG_UNKNOWN2            0x00000040
#define FORMAT_FLAG_LARGE_RECORDS       0x00000100
#define FORMAT_FLAG_INTEGRITY_DISABLE   0x00000100

typedef struct {
    uint16_t unk1;
    uint16_t unk2;
    uint32_t flags;
    DSTRING* label;
} options;

typedef BOOL (__stdcall* pFormatEx)(DSTRING* root, STREAM_MESSAGE* message, options* opts, uint32_t unk1);
typedef void (__stdcall* pSetSizes)(ULONG sector, ULONG node);
typedef void (__stdcall* pSetIncompatFlags)(uint64_t incompat_flags);
typedef void (__stdcall* pSetCompatROFlags)(uint64_t compat_ro_flags);
typedef void (__stdcall* pSetCsumType)(uint16_t csum_type);
typedef void (__stdcall* pSetDevice)(HANDLE h);

typedef struct {
    const WCHAR* device;
    const WCHAR* label;
    ULONG sector_size;
    ULONG node_size;
    uint64_t incompat_flags;
    uint64_t compat_ro_flags;
    uint16_t csum_type;
    bool ask;
} mkbtrfs_options;

static void print_string(FILE* f, int resid, ...) {
    WCHAR s[1024], t[1024 + 1];
    va_list ap;
    HANDLE out = GetStdHandle(f == stderr ? STD_ERROR_HANDLE : STD_OUTPUT_HANDLE);
    DWORD mode;

    if (!LoadStringW(GetModuleHandle(NULL), resid, s, sizeof(s) / sizeof(WCHAR))) {
        fprintf(stderr, "LoadString failed (error %lu)\n", GetLastError());
        return;
    }

    va_start(ap, resid);
    t[0] = 0;
    vswprintf(t, (sizeof(t) / sizeof(WCHAR)) - 1, s, ap);

    va_end(ap);

    if (resid != IDS_CONFIRM) // the answer is on the same line
        wcscat(t, L"\n");

    // fwprintf stops at characters that aren't in the code page, which labels can have
    if (GetConsoleMode(out, &mode)) {
        fflush(f);
        WriteConsoleW(out, t, (DWORD)wcslen(t), &mode, NULL);
    } else
        fwprintf(f, L"%s", t);
}

// Shows what is on the device and asks whether to go on
static bool confirm_format(const WCHAR* device, const device_info* info) {
    WCHAR name[MAX_PATH + 5], answer[16];
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    double size = (double)info->size / (1 << 20);
    const WCHAR* unit = L"MiB";
    DWORD mode, ret;

    if (!GetConsoleMode(in, &mode)) {
        print_string(stderr, IDS_NOBODY_TO_ASK, device);
        return false;
    }

    if (size >= 1024) {
        size /= 1024;
        unit = L"GiB";
    }

    if (info->letter && device[1] != 0 && device[1] != ':')
        swprintf(name, sizeof(name) / sizeof(WCHAR), L"%ls (%c:)", device, info->letter);
    else
        wcscpy(name, device);

    print_string(stdout, info->contents, name, size, unit, info->fs, info->label);
    print_string(stdout, IDS_CONFIRM);
    fflush(stdout);

    if (!ReadConsoleW(in, answer, sizeof(answer) / sizeof(WCHAR), &ret, NULL))
        ret = 0;

    if (ret < 4 || wcsncmp(answer, L"YES", 3) || (answer[3] != '\r' && answer[3] != '\n')) {
        print_string(stdout, IDS_NOT_CONFIRMED);
        return false;
    }

    return true;
}

// Sectors and nodes can have up to 64 KB, and the size has to be a power of two
static bool parse_size(const WCHAR* s, ULONG min_size, ULONG* num) {
    WCHAR* end;

    if (*s < '0' || *s > '9')
        return false;

    *num = wcstoul(s, &end, 10);

    return *end == 0 && *num >= min_size && *num <= 0x10000 && !(*num & (*num - 1));
}

static bool parse_csum(const WCHAR* s, uint16_t* csum_type) {
    static const struct {
        const WCHAR* name;
        uint16_t type;
    } types[] = {
        { L"crc32c", BTRFS_CSUM_TYPE_CRC32 },
        { L"xxhash", BTRFS_CSUM_TYPE_XXHASH },
        { L"sha256", BTRFS_CSUM_TYPE_SHA256 },
        { L"blake2", BTRFS_CSUM_TYPE_BLAKE2 },
    };

    for (unsigned int i = 0; i < sizeof(types) / sizeof(types[0]); i++) {
        if (!_wcsicmp(s, types[i].name)) {
            *csum_type = types[i].type;
            return true;
        }
    }

    return false;
}

// Features are turned on by their name, and off by the name with "not" before it
static bool parse_feature(const WCHAR* s, mkbtrfs_options* mo) {
    static const struct {
        const WCHAR* name;
        uint64_t incompat;
        uint64_t compat_ro;
    } features[] = {
        { L"mixed", BTRFS_FEATURE_INCOMPAT_MIXED_GROUPS, 0 },
        { L"extiref", BTRFS_FEATURE_INCOMPAT_EXTENDED_IREF, 0 },
        { L"skinnymetadata", BTRFS_FEATURE_INCOMPAT_SKINNY_METADATA, 0 },
        { L"noholes", BTRFS_FEATURE_INCOMPAT_NO_HOLES, 0 },
        { L"freespacetree", 0, BTRFS_FEATURE_COMPAT_RO_FREE_SPACE_TREE },
        { L"blockgrouptree", 0, BTRFS_FEATURE_COMPAT_RO_BLOCK_GROUP_TREE },
    };

    for (unsigned int i = 0; i < sizeof(features) / sizeof(features[0]); i++) {
        if (!_wcsicmp(s, features[i].name)) {
            mo->incompat_flags |= features[i].incompat;
            mo->compat_ro_flags |= features[i].compat_ro;
            return true;
        } else if (!_wcsnicmp(s, L"not", 3) && !_wcsicmp(s + 3, features[i].name)) {
            mo->incompat_flags &= ~features[i].incompat;
            mo->compat_ro_flags &= ~features[i].compat_ro;
            return true;
        }
    }

    return false;
}

static bool is_label_valid(const WCHAR* label) {
    return !wcschr(label, '/') && !wcschr(label, '\\') &&
           WideCharToMultiByte(CP_UTF8, 0, label, -1, NULL, 0, NULL, NULL) <= BTRFS_LABEL_SIZE;
}

// Returns 0, or the string that says what is wrong. Options are given like --csum sha256. The older forms
// /csum:sha256 and "mkbtrfs E: label" work as well.
static int parse_args(int argc, WCHAR** argv, mkbtrfs_options* mo) {
    for (int i = 1; i < argc; i++) {
        WCHAR cmd[32];
        const WCHAR *name, *value = NULL;
        size_t len;
        bool slash = argv[i][0] == '/' && argv[i][1] != 0;

        if (!slash && wcsncmp(argv[i], L"--", 2)) {
            if (!mo->device)
                mo->device = argv[i];
            else if (!mo->label)
                mo->label = argv[i];
            else
                return IDS_TOO_MANY_ARGS;

            continue;
        }

        name = argv[i] + (slash ? 1 : 2);
        len = slash ? wcscspn(name, L":") : wcslen(name);

        if (len >= sizeof(cmd) / sizeof(WCHAR))
            return IDS_UNKNOWN_ARG;

        memcpy(cmd, name, len * sizeof(WCHAR));
        cmd[len] = 0;

        if (!_wcsicmp(cmd, L"yes")) {
            mo->ask = false;
            continue;
        } else if (parse_feature(cmd, mo))
            continue;

        if (slash)
            value = name[len] == ':' && name[len + 1] != 0 ? &name[len + 1] : NULL;
        else if (i + 1 < argc)
            value = argv[i + 1];

        if (!_wcsicmp(cmd, L"label")) {
            if (!value || mo->label)
                return value ? IDS_TOO_MANY_ARGS : IDS_NO_LABEL;

            mo->label = value;
        } else if (!_wcsicmp(cmd, L"sectorsize")) {
            if (!value || !parse_size(value, 0x200, &mo->sector_size))
                return IDS_NO_SECTOR_SIZE;
        } else if (!_wcsicmp(cmd, L"nodesize")) {
            if (!value || !parse_size(value, 0x1000, &mo->node_size))
                return IDS_NO_NODE_SIZE;
        } else if (!_wcsicmp(cmd, L"csum")) {
            if (!value)
                return IDS_NO_CSUM;

            if (!parse_csum(value, &mo->csum_type))
                return IDS_INVALID_CSUM_TYPE;
        } else
            return IDS_UNKNOWN_ARG;

        if (!slash)
            i++;
    }

    if (mo->node_size != 0 && mo->node_size < mo->sector_size)
        return IDS_NO_NODE_SIZE;

    if (mo->label && !is_label_valid(mo->label))
        return IDS_INVALID_LABEL;

    return 0;
}

static void print_usage(void) {
    WCHAR* s;
    int len = LoadStringW(GetModuleHandle(NULL), IDS_USAGE, (WCHAR*)&s, 0);

    if (!len) {
        fprintf(stderr, "LoadString failed (error %lu)\n", GetLastError());
        return;
    }

    fwprintf(stdout, L"%.*s\n", len, s);
}

int main(void) {
    HMODULE ubtrfs;
    WCHAR** argv;
    WCHAR nt_path[MAX_PATH];
    int argc, reason;
    DWORD err = 0;
    pFormatEx FormatEx;
    options opts;
    DSTRING labelds, rootds;
    device_info info;
    mkbtrfs_options mo;
    pSetIncompatFlags SetIncompatFlags;
    pSetCsumType SetCsumType;
    pSetDevice SetDevice;
    HANDLE h;

    memset(&mo, 0, sizeof(mo));
    mo.incompat_flags = BTRFS_FEATURE_INCOMPAT_EXTENDED_IREF | BTRFS_FEATURE_INCOMPAT_SKINNY_METADATA |
                        BTRFS_FEATURE_INCOMPAT_NO_HOLES;
    mo.compat_ro_flags = BTRFS_FEATURE_COMPAT_RO_FREE_SPACE_TREE;
    mo.csum_type = BTRFS_CSUM_TYPE_CRC32;
    mo.ask = true;

    // the arguments of main lose the characters that aren't in the code page
    argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv)
        return EXIT_ERROR;

    reason = parse_args(argc, argv, &mo);

    if (reason != 0) {
        print_string(stderr, reason);
        return EXIT_USAGE;
    }

    if (!mo.device) {
        print_usage();
        return EXIT_USAGE;
    }

    if (!find_device(mo.device, nt_path)) {
        print_string(stderr, IDS_CANT_RECOGNIZE_DRIVE, mo.device);
        return EXIT_USAGE;
    }

    ubtrfs = LoadLibraryW(UBTRFS_DLL);

    if (!ubtrfs) {
#if defined(__i386) || defined(_M_IX86)
        ubtrfs = LoadLibraryW(L"Debug\\x86\\ubtrfs.dll");
#elif defined(__x86_64__) || defined(_M_X64)
        ubtrfs = LoadLibraryW(L"Debug\\x64\\ubtrfs.dll");
#endif
    }

    if (!ubtrfs) {
        print_string(stderr, IDS_CANT_LOAD_DLL, UBTRFS_DLL);
        return EXIT_ERROR;
    }

    if (mo.node_size != 0 || mo.sector_size != 0) {
        pSetSizes SetSizes;

        SetSizes = (pSetSizes)GetProcAddress(ubtrfs, "SetSizes");

        if (!SetSizes) {
            print_string(stderr, IDS_CANT_FIND_FUNCTION, L"SetSizes", UBTRFS_DLL);
            return EXIT_ERROR;
        }

        SetSizes(mo.sector_size, mo.node_size);
    }

    // From Linux btrfs/disk-io.c: "Artificial requirement for block-group-tree to force
    // newer features (free-space-tree, no-holes) so the test matrix is smaller."
    if (mo.compat_ro_flags & BTRFS_FEATURE_COMPAT_RO_BLOCK_GROUP_TREE) {
        mo.compat_ro_flags |= BTRFS_FEATURE_COMPAT_RO_FREE_SPACE_TREE;
        mo.incompat_flags |= BTRFS_FEATURE_INCOMPAT_NO_HOLES;
    }

    if (mo.compat_ro_flags & BTRFS_FEATURE_COMPAT_RO_FREE_SPACE_TREE)
        mo.compat_ro_flags |= BTRFS_FEATURE_COMPAT_RO_FREE_SPACE_TREE_VALID;

    SetIncompatFlags = (pSetIncompatFlags)GetProcAddress(ubtrfs, "SetIncompatFlags");

    if (!SetIncompatFlags) {
        print_string(stderr, IDS_CANT_FIND_FUNCTION, L"SetIncompatFlags", UBTRFS_DLL);
        return EXIT_ERROR;
    }

    SetIncompatFlags(mo.incompat_flags);

    if (mo.compat_ro_flags != 0) {
        pSetCompatROFlags SetCompatROFlags = (pSetCompatROFlags)GetProcAddress(ubtrfs, "SetCompatROFlags");

        if (!SetCompatROFlags) {
            print_string(stderr, IDS_CANT_FIND_FUNCTION, L"SetCompatROFlags", UBTRFS_DLL);
            return EXIT_ERROR;
        }

        SetCompatROFlags(mo.compat_ro_flags);
    }

    SetCsumType = (pSetCsumType)GetProcAddress(ubtrfs, "SetCsumType");

    if (!SetCsumType) {
        print_string(stderr, IDS_CANT_FIND_FUNCTION, L"SetCsumType", UBTRFS_DLL);
        return EXIT_ERROR;
    }

    SetCsumType(mo.csum_type);

    SetDevice = (pSetDevice)GetProcAddress(ubtrfs, "SetDevice");

    if (!SetDevice) {
        print_string(stderr, IDS_CANT_FIND_FUNCTION, L"SetDevice", UBTRFS_DLL);
        return EXIT_ERROR;
    }

    FormatEx = (pFormatEx)GetProcAddress(ubtrfs, "FormatEx");

    if (!FormatEx) {
        print_string(stderr, IDS_CANT_FIND_FUNCTION, L"FormatEx", UBTRFS_DLL);
        return EXIT_ERROR;
    }

    reason = check_device(nt_path, &h, &info, &err);

    if (reason != 0) {
        print_string(stderr, reason, mo.device, err);
        return EXIT_UNCHANGED;
    }

    if (mo.ask && !confirm_format(mo.device, &info))
        return EXIT_UNCHANGED;

    reason = check_device_again(h, &info, &err);

    if (reason != 0) {
        print_string(stderr, reason, mo.device, err);
        return EXIT_UNCHANGED;
    }

    memset(&opts, 0, sizeof(options));

    if (mo.label && mo.label[0] != 0) {
        labelds.string = (WCHAR*)mo.label;
        opts.label = &labelds;
    }

    rootds.string = nt_path;

    // By now the name could belong to another disk. FormatEx also mustn't dismount a volume with open files, which
    // it only does if it opens it itself.
    SetDevice(h);

    if (!FormatEx(&rootds, NULL, &opts, 0)) {
        err = GetLastError();

        // this comes from locking the volume, before anything is written
        if (err == ERROR_ACCESS_DENIED) {
            print_string(stderr, IDS_IN_USE, mo.device);
            return EXIT_UNCHANGED;
        }

        print_string(stderr, IDS_FORMATEX_ERROR, err);
        return EXIT_ERROR;
    }

    print_string(stdout, IDS_SUCCESS);

    return 0;
}
