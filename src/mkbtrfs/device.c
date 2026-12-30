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

// Finds the device that mkbtrfs is told to format, and checks that nobody needs it

#include <windows.h>
#include <winioctl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include "device.h"
#include "resource.h"

#define PROBE_SIZE      0x10000

#define BTRFS_VOLUMES   L"\\Device\\Btrfs{"

// from mountmgr.h, which not every SDK has for user mode
#define QUERY_DEVICE_NAME   CTL_CODE('M', 2, METHOD_BUFFERED, FILE_ANY_ACCESS)

typedef struct {
    USHORT len;
    WCHAR name[MAX_PATH];
} device_name;

// reads digits up to the character end, and moves s behind it
static bool parse_number(const WCHAR** s, WCHAR end, unsigned int* num) {
    const WCHAR* c = *s;

    *num = 0;

    if (*c < '0' || *c > '9')
        return false;

    while (*c >= '0' && *c <= '9') {
        if (*num > 99999)
            return false;

        *num = (*num * 10) + *c - '0';
        c++;
    }

    if (*c != end)
        return false;

    *s = end ? c + 1 : c;

    return true;
}

bool find_device(const WCHAR* name, WCHAR* nt_path) {
    WCHAR drive = name[0] & ~0x20;
    const WCHAR* s;
    unsigned int disk, part = 0;

    if (drive >= 'A' && drive <= 'Z' && (!name[1] || !wcscmp(name + 1, L":") || !wcscmp(name + 1, L":\\"))) {
        swprintf(nt_path, MAX_PATH, L"\\??\\%c:", drive);
        return true;
    }

    if (name[0] == '\\' && wcslen(name) < MAX_PATH) {
        wcscpy(nt_path, name);
        return true;
    }

    if (_wcsnicmp(name, L"disk", 4))
        return false;

    s = name + 4;

    if (!parse_number(&s, 0, &disk) && (!parse_number(&s, 'p', &disk) || !parse_number(&s, 0, &part) || part == 0))
        return false;

    swprintf(nt_path, MAX_PATH, L"\\Device\\Harddisk%u\\Partition%u", disk, part);

    return true;
}

static HANDLE open_device(const WCHAR* nt_path, DWORD access) {
    WCHAR path[MAX_PATH + 20];

    if (!wcsncmp(nt_path, L"\\??\\", 4)) {
        wcscpy(path, L"\\\\.\\");
        wcscat(path, nt_path + 4);
    } else {
        wcscpy(path, L"\\\\?\\GLOBALROOT");
        wcscat(path, nt_path);
    }

    return CreateFileW(path, access, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
}

static bool query(HANDLE h, DWORD code, void* data, DWORD len) {
    DWORD ret;

    return DeviceIoControl(h, code, NULL, 0, data, len, &ret, NULL);
}

static bool get_name(HANDLE h, WCHAR* name) {
    device_name dn;

    if (!query(h, QUERY_DEVICE_NAME, &dn, sizeof(dn)) || dn.len >= sizeof(dn.name))
        return false;

    memcpy(name, dn.name, dn.len);
    name[dn.len / sizeof(WCHAR)] = 0;

    return true;
}

static bool get_number(HANDLE h, STORAGE_DEVICE_NUMBER* sdn) {
    return query(h, IOCTL_STORAGE_GET_DEVICE_NUMBER, sdn, sizeof(*sdn)) && sdn->DeviceType == FILE_DEVICE_DISK;
}

static bool is_on(HANDLE h, const STORAGE_DEVICE_NUMBER* sdn) {
    STORAGE_DEVICE_NUMBER sdn2;

    return get_number(h, &sdn2) && sdn2.DeviceNumber == sdn->DeviceNumber && sdn2.PartitionNumber == sdn->PartitionNumber;
}

// whether Windows runs or starts from this partition
static bool is_windows_volume(const STORAGE_DEVICE_NUMBER* sdn) {
    WCHAR dir[MAX_PATH], path[MAX_PATH];
    DWORD len = sizeof(dir);
    HANDLE h;
    bool ret;

    if (!GetSystemWindowsDirectoryW(dir, MAX_PATH) || !find_device((WCHAR[]){ dir[0], 0 }, path))
        return true;

    h = open_device(path, 0);
    if (h == INVALID_HANDLE_VALUE)
        return true;

    ret = is_on(h, sdn);
    CloseHandle(h);

    if (ret || RegGetValueW(HKEY_LOCAL_MACHINE, L"SYSTEM\\Setup", L"SystemPartition", RRF_RT_REG_SZ, NULL, dir, &len))
        return ret;

    h = open_device(dir, 0);
    if (h == INVALID_HANDLE_VALUE)
        return false;

    ret = is_on(h, sdn);
    CloseHandle(h);

    return ret;
}

// whether the type of the partition says that it isn't for files of users
static bool is_reserved(HANDLE h) {
    PARTITION_INFORMATION_EX piex;

    static const GUID types[] = {
        { 0xe3c9e316, 0x0b5c, 0x4db8, { 0x81, 0x7d, 0xf9, 0x2d, 0xf0, 0x02, 0x15, 0xae } }, // Microsoft reserved
        { 0xde94bba4, 0x06d1, 0x4d40, { 0xa1, 0x6a, 0xbf, 0xd5, 0x01, 0x79, 0xd6, 0xac } }, // Windows recovery
        { 0xc12a7328, 0xf81f, 0x11d2, { 0xba, 0x4b, 0x00, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b } }, // EFI system
        { 0xe75caf8f, 0xf680, 0x4cee, { 0xaf, 0xa3, 0xb0, 0x01, 0xe5, 0x6e, 0xfc, 0x2d } }, // Storage Spaces
        { 0x5808c8aa, 0x7e8f, 0x42e0, { 0x85, 0xd2, 0xe1, 0xe9, 0x04, 0x34, 0xcf, 0xb3 } }, // LDM metadata
        { 0xaf9b60a0, 0x1431, 0x4f62, { 0xbc, 0x68, 0x33, 0x11, 0x71, 0x4a, 0x69, 0xad } }, // LDM data
    };

    // from extended, Windows recovery, LDM, GPT protective and EFI system
    static const uint8_t mbr_types[] = { 0x05, 0x0f, 0x27, 0x42, 0xee, 0xef };

    if (!query(h, IOCTL_DISK_GET_PARTITION_INFO_EX, &piex, sizeof(piex)))
        return false; // not a partition

    if (piex.PartitionStyle == PARTITION_STYLE_GPT) {
        for (unsigned int i = 0; i < sizeof(types) / sizeof(types[0]); i++) {
            if (IsEqualGUID(&piex.Gpt.PartitionType, &types[i]))
                return true;
        }
    } else if (piex.PartitionStyle == PARTITION_STYLE_MBR && piex.PartitionNumber != 0)
        return memchr(mbr_types, piex.Mbr.PartitionType, sizeof(mbr_types)) != NULL;

    return false;
}

static bool has_partitions(HANDLE h) {
    DRIVE_LAYOUT_INFORMATION_EX* dli;
    DWORD len = 0x10000;
    bool ret = false;

    dli = malloc(len);
    if (!dli)
        return true;

    if (!query(h, IOCTL_DISK_GET_DRIVE_LAYOUT_EX, dli, len))
        ret = GetLastError() == ERROR_INSUFFICIENT_BUFFER;
    else if (dli->PartitionStyle == PARTITION_STYLE_GPT)
        ret = dli->PartitionCount != 0;
    else if (dli->PartitionStyle == PARTITION_STYLE_MBR) {
        for (DWORD i = 0; i < dli->PartitionCount; i++) {
            if (dli->PartitionEntry[i].Mbr.PartitionType != PARTITION_ENTRY_UNUSED)
                ret = true;
        }
    }

    free(dli);

    return ret;
}

// Some drivers put a volume of their own on top of the partition, which goes on writing to it if we only lock
// the partition. Both have the same device number but not the same name.
static bool has_other_volume(const WCHAR* name, const STORAGE_DEVICE_NUMBER* sdn) {
    WCHAR path[MAX_PATH], name2[MAX_PATH];
    HANDLE h, find;
    bool ret = false;

    swprintf(path, MAX_PATH, L"\\Device\\Harddisk%lu\\Partition%lu", sdn->DeviceNumber, sdn->PartitionNumber);

    h = open_device(path, 0);
    if (h != INVALID_HANDLE_VALUE) {
        ret = get_name(h, name2) && _wcsicmp(name, name2);
        CloseHandle(h);
    }

    if (ret)
        return true;

    find = FindFirstVolumeW(path, MAX_PATH);
    if (find == INVALID_HANDLE_VALUE)
        return false;

    do {
        path[wcslen(path) - 1] = 0; // with the backslash this would be the root directory

        h = CreateFileW(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        if (h == INVALID_HANDLE_VALUE)
            continue;

        ret = is_on(h, sdn) && get_name(h, name2) && _wcsicmp(name, name2);
        CloseHandle(h);
    } while (!ret && FindNextVolumeW(find, path, MAX_PATH));

    FindVolumeClose(find);

    return ret;
}

static void find_letter(const WCHAR* name, device_info* info) {
    WCHAR target[MAX_PATH], drive[3] = L"A:";

    while (drive[0] <= 'Z') {
        if (QueryDosDeviceW(drive, target, MAX_PATH) && !_wcsicmp(target, name)) {
            info->letter = drive[0];
            return;
        }

        drive[0]++;
    }
}

static void look_at_contents(HANDLE h, const WCHAR* nt_path, device_info* info) {
    WCHAR root[MAX_PATH + 20];
    uint8_t* buf;
    DWORD len = 0;

    if (!wcsncmp(nt_path, L"\\??\\", 4))
        swprintf(root, sizeof(root) / sizeof(WCHAR), L"%ls\\", nt_path + 4);
    else
        swprintf(root, sizeof(root) / sizeof(WCHAR), L"\\\\?\\GLOBALROOT%ls\\", nt_path);

    if (GetVolumeInformationW(root, info->label, MAX_PATH + 1, NULL, NULL, NULL, info->fs, MAX_PATH + 1)) {
        WCHAR* c = info->label;

        while (*c) { // a carriage return could hide the start of the line
            if (iswcntrl(*c))
                *c = '?';

            c++;
        }

        info->contents = info->label[0] ? IDS_HOLDS_LABEL : IDS_HOLDS;
        return;
    }

    info->contents = IDS_HOLDS_UNREADABLE;

    buf = malloc(PROBE_SIZE);
    if (!buf)
        return;

    if (ReadFile(h, buf, PROBE_SIZE, &len, NULL) && len >= 0x200) {
        if (!memcmp(buf, "LUKS\xba\xbe", 6))
            info->contents = IDS_HOLDS_LUKS;
        else if (buf[0] == 0 && !memcmp(buf, buf + 1, len - 1))
            info->contents = IDS_HOLDS_ZEROS;
        else
            info->contents = IDS_HOLDS_DATA;
    }

    free(buf);
}

static bool get_size(HANDLE h, uint64_t* size) {
    GET_LENGTH_INFORMATION gli;

    if (!query(h, IOCTL_DISK_GET_LENGTH_INFO, &gli, sizeof(gli)))
        return false;

    *size = gli.Length.QuadPart;

    return true;
}

static int check_use(HANDLE h, const WCHAR* name) {
    STORAGE_DEVICE_NUMBER sdn;
    VOLUME_DISK_EXTENTS vde;
    bool ours;

    if (!query(h, IOCTL_DISK_IS_WRITABLE, NULL, 0) && GetLastError() == ERROR_WRITE_PROTECT)
        return IDS_READ_ONLY;

    ours = !_wcsnicmp(name, BTRFS_VOLUMES, (sizeof(BTRFS_VOLUMES) / sizeof(WCHAR)) - 1);

    if (get_number(h, &sdn)) {
        if (is_windows_volume(&sdn))
            return IDS_WINDOWS_VOLUME;

        if (is_reserved(h))
            return IDS_RESERVED;

        if (sdn.PartitionNumber == 0 && has_partitions(h))
            return IDS_HAS_PARTITIONS;

        if (!ours && has_other_volume(name, &sdn))
            return IDS_IN_USE;
    } else if (ours)
        return IDS_SEVERAL_DEVICES;
    else if (query(h, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, &vde, sizeof(vde)) || GetLastError() == ERROR_MORE_DATA)
        return IDS_IN_USE; // A volume of another driver. Open LUKS containers don't say where they are.

    // FormatEx finds out if there are open files, by locking the volume. Trying this here would dismount NTFS, and
    // then the handle couldn't be used any more.
    return 0;
}

int check_device(const WCHAR* nt_path, HANDLE* h, device_info* info, DWORD* err) {
    HANDLE volume;
    int ret;

    memset(info, 0, sizeof(*info));

    *h = open_device(nt_path, GENERIC_READ | GENERIC_WRITE);
    if (*h == INVALID_HANDLE_VALUE) {
        *err = GetLastError();
        return *err == ERROR_SHARING_VIOLATION ? IDS_IN_USE : IDS_CANT_OPEN;
    }

    // A mounted filesystem can answer with the name of the partition below. Without access rights this opens the
    // volume itself.
    volume = open_device(nt_path, 0);

    if (volume != INVALID_HANDLE_VALUE) {
        if (!get_name(volume, info->name))
            info->name[0] = 0;

        CloseHandle(volume);
    }

    find_letter(info->name, info);

    if (!get_size(*h, &info->size)) {
        *err = GetLastError();
        ret = IDS_CANT_OPEN;
    } else
        ret = check_use(*h, info->name);

    if (ret == 0)
        look_at_contents(*h, nt_path, info);
    else
        CloseHandle(*h);

    return ret;
}

int check_device_again(HANDLE h, const device_info* info, DWORD* err) {
    uint64_t size;

    if (!get_size(h, &size)) {
        *err = GetLastError();
        return IDS_CANT_OPEN;
    }

    return size == info->size ? check_use(h, info->name) : IDS_IN_USE;
}
