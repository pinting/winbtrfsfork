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

#include "checkitem.h"

#define MAX_LEVEL 7 // maximum level of a root in Btrfs

#define MAX_COMPRESSED 0x20000 // applies to both the data and its size on disk

#define ALL_PROFILES (BTRFS_BLOCK_GROUP_RAID0 | BTRFS_BLOCK_GROUP_RAID1 | BTRFS_BLOCK_GROUP_DUP | BTRFS_BLOCK_GROUP_RAID10 | \
                      BTRFS_BLOCK_GROUP_RAID5 | BTRFS_BLOCK_GROUP_RAID6 | BTRFS_BLOCK_GROUP_RAID1C3 | BTRFS_BLOCK_GROUP_RAID1C4)

static int power_of_2(uint64_t n) {
    return n != 0 && (n & (n - 1)) == 0;
}

// Whether a range of addresses is non-empty, aligned to sectors, and doesn't overflow.
static int good_range(uint64_t start, uint64_t length, uint32_t sectorsize) {
    return length != 0 && start % sectorsize == 0 && length % sectorsize == 0 && start + length > start;
}

const char* check_superblock_values(const struct btrfs_super_block* sb) {
    if (!power_of_2(sb->sectorsize) || sb->sectorsize < 0x200 || sb->sectorsize > 0x10000)
        return "sector size";

    if (!power_of_2(sb->nodesize) || sb->nodesize < 0x1000 || sb->nodesize > 0x10000 || sb->nodesize < sb->sectorsize)
        return "node size";

    if (sb->sys_chunk_array_size > BTRFS_SYSTEM_CHUNK_ARRAY_SIZE)
        return "size of the system chunks";

    if (sb->root_level > MAX_LEVEL || sb->chunk_root_level > MAX_LEVEL || sb->log_root_level > MAX_LEVEL)
        return "level of a tree";

    if (sb->root % sb->sectorsize || sb->chunk_root % sb->sectorsize || sb->log_root % sb->sectorsize)
        return "address of a tree";

    if (sb->csum_type > BTRFS_CSUM_TYPE_BLAKE2)
        return "type of checksums";

    if (sb->num_devices == 0)
        return "number of devices";

    return NULL;
}

const char* check_chunk(const struct btrfs_chunk* c, uint32_t size, uint64_t address, uint32_t sectorsize) {
    uint64_t profile;
    uint32_t n;
    uint32_t i;

    if (size < offsetof(struct btrfs_chunk, stripe))
        return "size";

    n = c->num_stripes;

    if (n == 0 || (size - offsetof(struct btrfs_chunk, stripe)) / sizeof(struct btrfs_stripe) < n)
        return "number of stripes";

    if (!good_range(address, c->length, sectorsize))
        return "address or length";

    if (!power_of_2(c->stripe_len) || c->stripe_len < sectorsize || c->stripe_len > 0x40000000)
        return "stripe length";

    if (!(c->type & (BTRFS_BLOCK_GROUP_DATA | BTRFS_BLOCK_GROUP_SYSTEM | BTRFS_BLOCK_GROUP_METADATA)))
        return "type";

    profile = c->type & ALL_PROFILES;

    if (profile != 0 && !power_of_2(profile))
        return "several profiles";

    if ((profile == 0 && n != 1) ||
        (profile == BTRFS_BLOCK_GROUP_DUP && n != 2) ||
        (profile == BTRFS_BLOCK_GROUP_RAID1 && n != 2) ||
        (profile == BTRFS_BLOCK_GROUP_RAID1C3 && n != 3) ||
        (profile == BTRFS_BLOCK_GROUP_RAID1C4 && n != 4) ||
        (profile == BTRFS_BLOCK_GROUP_RAID5 && n < 2) ||
        (profile == BTRFS_BLOCK_GROUP_RAID6 && n < 3))
        return "number of stripes for its profile";

    if (profile == BTRFS_BLOCK_GROUP_RAID10 && (c->sub_stripes != 2 || n % 2 != 0))
        return "sub-stripes";

    for (i = 0; i < n; i++) {
        if (c->stripe[i].offset % sectorsize != 0)
            return "address of a stripe";
    }

    return NULL;
}

// There can be several entries in a row, if their names have the same hash.
static const char* check_dir_items(const uint8_t* data, uint32_t size) {
    do {
        const struct btrfs_dir_item* di = (const struct btrfs_dir_item*)data;
        uint32_t len;

        if (size < sizeof(struct btrfs_dir_item))
            return "size of a directory entry";

        len = (uint32_t)sizeof(struct btrfs_dir_item) + di->name_len + di->data_len;

        if (len > size)
            return "name or data of a directory entry";

        data += len;
        size -= len;
    } while (size > 0);

    return NULL;
}

static const char* check_inode_refs(const uint8_t* data, uint32_t size) {
    do {
        uint32_t len;

        if (size < sizeof(struct btrfs_inode_ref))
            return "size of a link";

        len = (uint32_t)sizeof(struct btrfs_inode_ref) + ((const struct btrfs_inode_ref*)data)->name_len;

        if (len > size)
            return "name of a link";

        data += len;
        size -= len;
    } while (size > 0);

    return NULL;
}

static const char* check_inode_extrefs(const uint8_t* data, uint32_t size) {
    do {
        uint32_t len;

        if (size < sizeof(struct btrfs_inode_extref))
            return "size of a link";

        len = (uint32_t)sizeof(struct btrfs_inode_extref) + ((const struct btrfs_inode_extref*)data)->name_len;

        if (len > size)
            return "name of a link";

        data += len;
        size -= len;
    } while (size > 0);

    return NULL;
}

static const char* check_extent_data(const check_params* p, const struct btrfs_key* key, const uint8_t* data, uint32_t size) {
    const struct btrfs_file_extent_item* ed = (const struct btrfs_file_extent_item*)data;

    if (size < offsetof(struct btrfs_file_extent_item, disk_bytenr))
        return "size";

    if (ed->type == BTRFS_FILE_EXTENT_INLINE)
        return NULL;

    if (ed->type != BTRFS_FILE_EXTENT_REG && ed->type != BTRFS_FILE_EXTENT_PREALLOC)
        return "type of an extent";

    if (size < sizeof(struct btrfs_file_extent_item))
        return "size";

    if (!good_range(key->offset, ed->num_bytes, p->sectorsize))
        return "place in the file";

    if (ed->disk_bytenr == 0) // hole
        return NULL;

    if (!good_range(ed->disk_bytenr, ed->disk_num_bytes, p->sectorsize))
        return "place on the disk";

    if (ed->offset % p->sectorsize != 0 || ed->offset + ed->num_bytes < ed->offset)
        return "place in the extent";

    return NULL;
}

const char* check_file_extent(const check_params* p, uint64_t offset, const uint8_t* data, uint32_t size, uint64_t* end) {
    const struct btrfs_file_extent_item* ed = (const struct btrfs_file_extent_item*)data;
    uint64_t length;

    if (offset < *end)
        return "place, as another extent is there";

    if (ed->type == BTRFS_FILE_EXTENT_INLINE) {
        if (ed->compression == BTRFS_COMPRESS_NONE) {
            if (ed->ram_bytes > size - offsetof(struct btrfs_file_extent_item, disk_bytenr))
                return "length of inline data";
        } else if (ed->ram_bytes > MAX_COMPRESSED)
            return "length of compressed data";

        length = (ed->ram_bytes + p->sectorsize - 1) / p->sectorsize * p->sectorsize;
    } else {
        length = ed->num_bytes;

        if (ed->disk_bytenr != 0) {
            uint64_t whole;

            if (ed->compression == BTRFS_COMPRESS_NONE)
                whole = ed->disk_num_bytes; // some versions of Linux wrote an incorrect ram_bytes here
            else {
                if (ed->disk_num_bytes > MAX_COMPRESSED || ed->ram_bytes > MAX_COMPRESSED)
                    return "length of compressed data";

                whole = ed->ram_bytes;
            }

            if (whole > 0xffffffff - p->sectorsize) // the driver uses 32-bit lengths
                return "length of an extent";

            if (ed->offset > whole || length > whole - ed->offset)
                return "place in the extent";
        }
    }

    if (offset + length < offset)
        return "place in the file";

    *end = offset + length;

    return NULL;
}

static const char* check_extent_item(const check_params* p, const struct btrfs_key* key, const uint8_t* data, uint32_t size) {
    const struct btrfs_extent_item* ei = (const struct btrfs_extent_item*)data;
    uint32_t pos = sizeof(struct btrfs_extent_item);

    if (key->type == BTRFS_EXTENT_ITEM_KEY) {
        if (!good_range(key->objectid, key->offset, p->sectorsize))
            return "address or length";

        if (size == sizeof(struct btrfs_extent_item_v0)) // 2009 and earlier
            return NULL;
    } else if (key->objectid % p->sectorsize != 0 || key->offset > MAX_LEVEL)
        return "address or level";

    if (size < pos)
        return "size";

    if (key->type == BTRFS_EXTENT_ITEM_KEY && ei->flags & BTRFS_EXTENT_FLAG_TREE_BLOCK)
        pos += sizeof(struct btrfs_tree_block_info);

    if (size < pos)
        return "size";

    while (pos < size) {
        uint32_t len;

        switch (data[pos]) {
            case BTRFS_TREE_BLOCK_REF_KEY:
            case BTRFS_SHARED_BLOCK_REF_KEY:
                len = sizeof(uint64_t);
                break;

            case BTRFS_EXTENT_DATA_REF_KEY:
                len = sizeof(struct btrfs_extent_data_ref);
                break;

            case BTRFS_SHARED_DATA_REF_KEY:
                len = sizeof(uint64_t) + sizeof(struct btrfs_shared_data_ref);
                break;

            default:
                return "type of a reference";
        }

        if (size - pos < sizeof(uint8_t) + len)
            return "size of a reference";

        pos += sizeof(uint8_t) + len;
    }

    return NULL;
}

static const char* at_least(uint32_t size, size_t wanted) {
    return size < wanted ? "size" : NULL;
}

const char* check_item(const check_params* p, const struct btrfs_key* key, const uint8_t* data, uint32_t size) {
    switch (key->type) {
        case BTRFS_INODE_ITEM_KEY:
            return at_least(size, sizeof(struct btrfs_inode_item));

        case BTRFS_INODE_REF_KEY:
            return check_inode_refs(data, size);

        case BTRFS_INODE_EXTREF_KEY:
            return check_inode_extrefs(data, size);

        case BTRFS_XATTR_ITEM_KEY:
        case BTRFS_DIR_ITEM_KEY:
        case BTRFS_DIR_INDEX_KEY:
            return check_dir_items(data, size);

        case BTRFS_DIR_LOG_INDEX_KEY: // only in the log
            return size == sizeof(uint64_t) ? NULL : "size";

        case BTRFS_EXTENT_DATA_KEY:
            return check_extent_data(p, key, data, size);

        case BTRFS_EXTENT_CSUM_KEY:
            if (size == 0 || size % p->csum_size != 0)
                return "size";

            return good_range(key->offset, (uint64_t)(size / p->csum_size) * p->sectorsize, p->sectorsize) ? NULL : "address";

        case BTRFS_ROOT_ITEM_KEY:
            if (size < offsetof(struct btrfs_root_item, generation_v2)) // the fields after this were added in Linux 3.6
                return "size";

            if (((const struct btrfs_root_item*)data)->level > MAX_LEVEL)
                return "level of a tree";

            return ((const struct btrfs_root_item*)data)->bytenr % p->sectorsize == 0 ? NULL : "address of a tree";

        case BTRFS_ROOT_REF_KEY:
        case BTRFS_ROOT_BACKREF_KEY:
            if (size < sizeof(struct btrfs_root_ref))
                return "size";

            return at_least(size, sizeof(struct btrfs_root_ref) + ((const struct btrfs_root_ref*)data)->name_len);

        case BTRFS_EXTENT_ITEM_KEY:
        case BTRFS_METADATA_ITEM_KEY:
            return check_extent_item(p, key, data, size);

        case BTRFS_EXTENT_DATA_REF_KEY:
            return at_least(size, sizeof(struct btrfs_extent_data_ref));

        case BTRFS_SHARED_DATA_REF_KEY:
            return at_least(size, sizeof(struct btrfs_shared_data_ref));

        case BTRFS_BLOCK_GROUP_ITEM_KEY:
            return at_least(size, sizeof(struct btrfs_block_group_item));

        case BTRFS_FREE_SPACE_INFO_KEY:
            return at_least(size, sizeof(struct btrfs_free_space_info));

        case BTRFS_FREE_SPACE_EXTENT_KEY:
            return good_range(key->objectid, key->offset, p->sectorsize) ? NULL : "address or length";

        case BTRFS_FREE_SPACE_BITMAP_KEY:
            if (!good_range(key->objectid, key->offset, p->sectorsize))
                return "address or length";

            return (key->offset / p->sectorsize + 7) / 8 == size ? NULL : "size";

        case BTRFS_DEV_EXTENT_KEY:
            if (size < sizeof(struct btrfs_dev_extent))
                return "size";

            return good_range(key->offset, ((const struct btrfs_dev_extent*)data)->length, p->sectorsize) ? NULL : "address or length";

        case BTRFS_DEV_ITEM_KEY:
            return at_least(size, sizeof(struct btrfs_dev_item));

        case BTRFS_CHUNK_ITEM_KEY:
            return check_chunk((const struct btrfs_chunk*)data, size, key->offset, p->sectorsize);

        case BTRFS_UUID_KEY_SUBVOL:
        case BTRFS_UUID_KEY_RECEIVED_SUBVOL:
            return size != 0 && size % sizeof(uint64_t) == 0 ? NULL : "size";

        default:
            return NULL;
    }
}

static int key_before(const struct btrfs_key* a, const struct btrfs_key* b) {
    if (a->objectid != b->objectid)
        return a->objectid < b->objectid;

    if (a->type != b->type)
        return a->type < b->type;

    return a->offset < b->offset;
}

const char* check_tree_block(const check_params* p, const uint8_t* buf, uint32_t* item) {
    const struct btrfs_header* th = (const struct btrfs_header*)buf;
    const uint8_t* body = buf + sizeof(struct btrfs_header);
    uint32_t space = p->nodesize - sizeof(struct btrfs_header);
    uint32_t n = th->nritems;
    const char* wrong;

    *item = 0;

    if (th->level > MAX_LEVEL)
        return "level";

    if (th->level > 0) {
        const struct btrfs_key_ptr* kp = (const struct btrfs_key_ptr*)body;
        uint32_t i;

        if (n == 0 || n > space / sizeof(struct btrfs_key_ptr))
            return "number of items";

        for (i = 0; i < n; i++) {
            *item = i;

            if (i > 0 && !key_before(&kp[i - 1].key, &kp[i].key))
                return "order of the keys";

            if (kp[i].blockptr == 0 || kp[i].blockptr % p->sectorsize != 0)
                return "address of a tree block";
        }
    } else {
        const struct btrfs_item* it = (const struct btrfs_item*)body;
        uint32_t i;

        if (n > space / sizeof(struct btrfs_item))
            return "number of items";

        for (i = 0; i < n; i++) {
            *item = i;

            if (i > 0 && !key_before(&it[i - 1].key, &it[i].key))
                return "order of the keys";

            // the data can't overlap the items
            if (it[i].size > space || it[i].offset > space - it[i].size ||
                (it[i].size > 0 && it[i].offset < n * sizeof(struct btrfs_item)))
                return "place of the data";

            wrong = check_item(p, &it[i].key, body + it[i].offset, it[i].size);
            if (wrong)
                return wrong;
        }
    }

    return NULL;
}
