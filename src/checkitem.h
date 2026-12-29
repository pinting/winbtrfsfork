/* Copyright (c) Dénes Tornyi 2026
 *
 * This file is part of WinBtrfsFork.
 *
 * WinBtrfsFork is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public Licence as published by
 * the Free Software Foundation, either version 3 of the Licence, or
 * (at your option) any later version.
 *
 * WinBtrfsFork is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public Licence for more details.
 *
 * You should have received a copy of the GNU Lesser General Public Licence
 * along with WinBtrfsFork.  If not, see <http://www.gnu.org/licenses/>. */

#pragma once

#include <stdint.h>
#include <stddef.h>
#include <assert.h>
#include "btrfs.h"

// Validates metadata read from disk before the driver uses it. Checksums only tell us that a block is as
// somebody wrote it. We check what the rest of the driver relies on, i.e. that lengths don't go past the end
// of the item, that we never divide by zero, and that addresses don't overflow. This isn't a filesystem
// check.
//
// This doesn't depend on Windows, so that the code can be tested and fuzzed anywhere.

typedef struct {
    uint32_t nodesize;
    uint32_t sectorsize;
    uint32_t csum_size;
} check_params;

// These functions return NULL if everything is okay, or otherwise a description of what's wrong.
const char* check_superblock_values(const struct btrfs_super_block* sb);
const char* check_chunk(const struct btrfs_chunk* c, uint32_t size, uint64_t address, uint32_t sectorsize);
const char* check_item(const check_params* p, const struct btrfs_key* key, const uint8_t* data, uint32_t size);

// Checks an extent of a file before its data is read, i.e. that ranges are within the extent, and that its
// sizes are reasonable for allocating buffers. data has to have passed check_item. A file's extents have to
// be checked in order: *end is where the previous one ended, or 0 for the first. This is separate from
// check_item so that only the damaged file gives an error. If check_item fails, the other files in the same
// leaf can't be read either.
const char* check_file_extent(const check_params* p, uint64_t offset, const uint8_t* data, uint32_t size, uint64_t* end);

// buf is a whole node or leaf of nodesize bytes. *item gets set to the index of the bad item.
const char* check_tree_block(const check_params* p, const uint8_t* buf, uint32_t* item);
