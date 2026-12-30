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

#pragma once

#include <windef.h>
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint64_t size;
    WCHAR letter; // or 0
    int contents; // string for what is on it now
    WCHAR fs[MAX_PATH + 1];
    WCHAR label[MAX_PATH + 1];
    WCHAR name[MAX_PATH]; // of the volume, or empty
} device_info;

// Turns E:, disk1p1, disk1 or \Device\... into the path that ubtrfs.dll takes, of up to MAX_PATH characters.
bool find_device(const WCHAR* name, WCHAR* nt_path);

// Returns 0 if the device can be formatted. Otherwise this is the string with the reason, and err the error
// that goes with it. The device stays open as h, which is the one to be formatted.
int check_device(const WCHAR* nt_path, HANDLE* h, device_info* info, DWORD* err);

// Checks the open device again, as somebody could have partitioned the disk while we were asking, for instance.
int check_device_again(HANDLE h, const device_info* info, DWORD* err);
