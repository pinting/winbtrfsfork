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

// Forced writes need the data to be on disk before the program continues. Doing this through a commit is
// slow, as it writes a path of blocks in about six different trees. Instead, we write what has changed in
// this one file to the log. This is a small tree of trees which only the superblock refers to, using the same
// on-disk format as Linux. The superblock written with the log is otherwise that of the last commit, so the
// disk has the last commit plus a log of what has been written since. The next commit makes the log obsolete,
// and after a power cut the next mount replays it (see replay_log).
//
// We log normal writes to files known to the last commit, and new files as a whole including their names.
// Anything else that changes a file calls mark_fcb_dirty outside of a write, which sets log_full. We then
// have to do a full commit, or for a new file log all of it again. This means that a change we haven't
// thought of here is slow, but doesn't get lost.
//
// Windows programs assume that a forced write also makes every earlier name change safe, regardless of the
// file. So the log also has the names of files that were created, renamed or deleted since the last commit.
// If there's a name we can't log, such as that of a directory or a file with several names, we need a commit.
//
// A name that no longer exists is logged as a DIR_LOG_INDEX item. This is a range of a directory's indexes for
// which the log is complete, so replaying it removes any name in there that the log doesn't have.
//
// When Linux replays a log, it makes the xattrs of every file and directory with an INODE_ITEM in there the
// same as in the log. So we always have to log all of them, even if they haven't changed. They contain the
// permissions, the DOS attributes and the streams.
//
// The log's blocks aren't in the extent tree. They come out of the chunks' free space, and the next commit
// returns them the same way as anything else that it frees, meaning they become usable once its superblock
// (without a log) has been written. For the same reason nothing that the log refers to can get overwritten
// before then.
//
// The leaves are kept in memory in their on-disk format. Changing anything here needs tree_lock held
// exclusively. While the log is being written it's only held shared, so that other programs can carry on, and
// log_lock makes sure that nobody else changes the log.

#include "btrfs_drv.h"
#include "crc32c.h"
#include <ntstrsafe.h>

#define MAX_LOG_BLOCKS 128 // if there are more than this, do a commit
#define MIN_LOG_BLOCKS 48 // the maximum if nodes are large
#define MAX_LOG_MEMORY 0x200000 // 2 MB
#define MAX_LOG_RANGES 4096 // for one file, between two forced writes
#define LOG_METADATA_LEFT 0x800000 // 8 MB of free metadata space reserved for the commit
#define MAX_LOG_CSUM_ITEM 2048
#define MAX_NAME_LEN 255
#define MAX_LOG_NAMES 1024 // maximum number of names to check on a forced write

typedef struct _log_block {
    LIST_ENTRY list_entry;
    uint64_t address; // 0 if not allocated yet
    bool dirty;
    uint8_t* data; // nodesize bytes
} log_block;

typedef struct {
    LIST_ENTRY list_entry;
    uint64_t root;
    LIST_ENTRY leaves;
    log_block* leaf[MAX_LOG_BLOCKS]; // the same leaves, for searching
    uint32_t num_leaves;
    log_block* node; // node above the leaves, if there's more than one
} log_tree;

typedef struct {
    LIST_ENTRY list_entry;
    uint64_t address;
    bool replaced; // no longer needed once the next superblock has been written
} log_space;

typedef struct {
    log_tree* lt;
    log_block* leaf;
    uint32_t item;
    uint32_t leaf_num; // only set by find_log_item
} log_pos;

static __inline struct btrfs_header* leaf_header(log_block* b) {
    return (struct btrfs_header*)b->data;
}

static __inline struct btrfs_item* leaf_items(log_block* b) {
    return (struct btrfs_item*)(b->data + sizeof(struct btrfs_header));
}

static __inline uint8_t* item_data(log_block* b, uint32_t i) {
    return b->data + sizeof(struct btrfs_header) + leaf_items(b)[i].offset;
}

static __inline uint32_t body_size(device_extension* Vcb) {
    return Vcb->superblock.nodesize - (uint32_t)sizeof(struct btrfs_header);
}

// Returns the offset, from the end of the header, where the data of the items preceding item i ends.
static __inline uint32_t data_end(device_extension* Vcb, log_block* b, uint32_t i) {
    return i == 0 ? body_size(Vcb) : leaf_items(b)[i - 1].offset;
}

static uint32_t leaf_space(device_extension* Vcb, log_block* b) {
    uint32_t n = leaf_header(b)->nritems;

    return data_end(Vcb, b, n) - (n * (uint32_t)sizeof(struct btrfs_item));
}

static uint32_t max_log_blocks(device_extension* Vcb) {
    return min(MAX_LOG_BLOCKS, max(MIN_LOG_BLOCKS, MAX_LOG_MEMORY / Vcb->superblock.nodesize));
}

static log_block* new_log_block(device_extension* Vcb) {
    log_block* b;

    if (Vcb->log.num_blocks >= max_log_blocks(Vcb))
        return NULL;

    b = ExAllocatePoolWithTag(PagedPool, sizeof(log_block), ALLOC_TAG);
    if (!b)
        return NULL;

    b->data = ExAllocatePoolWithTag(NonPagedPool, Vcb->superblock.nodesize, ALLOC_TAG);
    if (!b->data) {
        ExFreePool(b);
        return NULL;
    }

    RtlZeroMemory(b->data, Vcb->superblock.nodesize);
    b->address = 0;
    b->dirty = true;
    Vcb->log.num_blocks++;

    return b;
}

static void free_log_block(device_extension* Vcb, log_block* b) {
    ExFreePool(b->data);
    ExFreePool(b);
    Vcb->log.num_blocks--;
}

// Marks the space of a block as unused, as of the next superblock that doesn't refer to it.
static void replace_log_space(device_extension* Vcb, uint64_t address) {
    LIST_ENTRY* le;

    if (address == 0)
        return;

    le = Vcb->log.space.Flink;
    while (le != &Vcb->log.space) {
        log_space* ls = CONTAINING_RECORD(le, log_space, list_entry);

        if (ls->address == address) {
            ls->replaced = true;
            return;
        }

        le = le->Flink;
    }
}

static void delete_log_item(device_extension* Vcb, log_block* b, uint32_t i) {
    struct btrfs_header* h = leaf_header(b);
    struct btrfs_item* items = leaf_items(b);
    uint8_t* body = b->data + sizeof(struct btrfs_header);
    uint32_t size = items[i].size, low = items[h->nritems - 1].offset;
    uint32_t j;

    // the data of later items is stored below this one's
    RtlMoveMemory(body + low + size, body + low, items[i].offset - low);

    for (j = i + 1; j < h->nritems; j++) {
        items[j].offset += size;
    }

    RtlMoveMemory(&items[i], &items[i + 1], (h->nritems - i - 1) * sizeof(struct btrfs_item));
    h->nritems--;
    b->dirty = true;

    // don't write leftover data to disk
    low = data_end(Vcb, b, h->nritems);
    RtlZeroMemory(&items[h->nritems], low - (h->nritems * sizeof(struct btrfs_item)));
}

// The caller has to make sure that there's enough room.
static void insert_log_item(device_extension* Vcb, log_block* b, uint32_t i, const struct btrfs_key* key, const void* data, uint32_t size) {
    struct btrfs_header* h = leaf_header(b);
    struct btrfs_item* items = leaf_items(b);
    uint8_t* body = b->data + sizeof(struct btrfs_header);
    uint32_t end = data_end(Vcb, b, i), low = data_end(Vcb, b, h->nritems);
    uint32_t j;

    RtlMoveMemory(body + low - size, body + low, end - low);
    RtlMoveMemory(&items[i + 1], &items[i], (h->nritems - i) * sizeof(struct btrfs_item));
    h->nritems++;

    for (j = i + 1; j < h->nritems; j++) {
        items[j].offset -= size;
    }

    items[i].key = *key;
    items[i].offset = end - size;
    items[i].size = size;

    if (size > 0)
        RtlCopyMemory(body + end - size, data, size);

    b->dirty = true;
}

// There can't be more leaves than MAX_LOG_BLOCKS, as new_log_block fails before that.
static void insert_log_leaf(log_tree* lt, uint32_t i, log_block* leaf) {
    InsertHeadList(i == 0 ? &lt->leaves : &lt->leaf[i - 1]->list_entry, &leaf->list_entry);

    RtlMoveMemory(&lt->leaf[i + 1], &lt->leaf[i], (lt->num_leaves - i) * sizeof(log_block*));
    lt->leaf[i] = leaf;
    lt->num_leaves++;
}

static void remove_log_leaf(log_tree* lt, log_block* leaf) {
    uint32_t i = 0;

    while (lt->leaf[i] != leaf) {
        i++;
    }

    RemoveEntryList(&leaf->list_entry);

    lt->num_leaves--;
    RtlMoveMemory(&lt->leaf[i], &lt->leaf[i + 1], (lt->num_leaves - i) * sizeof(log_block*));
}

static log_tree* get_log_tree(device_extension* Vcb, uint64_t root) {
    log_tree* lt;
    log_block* leaf;
    LIST_ENTRY* le;

    for (le = Vcb->log.trees.Flink; le != &Vcb->log.trees; le = le->Flink) {
        lt = CONTAINING_RECORD(le, log_tree, list_entry);

        if (lt->root == root)
            return lt;

        if (lt->root > root)
            break;
    }

    lt = ExAllocatePoolWithTag(PagedPool, sizeof(log_tree), ALLOC_TAG);
    if (!lt)
        return NULL;

    leaf = new_log_block(Vcb);
    if (!leaf) {
        ExFreePool(lt);
        return NULL;
    }

    lt->root = root;
    lt->node = NULL;
    lt->num_leaves = 0;
    InitializeListHead(&lt->leaves);
    insert_log_leaf(lt, 0, leaf);
    InsertTailList(le, &lt->list_entry); // inserts before le, as the trees are in order

    return lt;
}

// Finds the first item not before key, or the end of the leaf that key belongs in.
static void find_log_item(log_tree* lt, const struct btrfs_key* key, log_pos* pos) {
    log_block* leaf;
    uint32_t from = 1, to = lt->num_leaves;

    // find the first leaf after the one we want
    while (from < to) {
        uint32_t mid = (from + to) / 2;

        if (keycmp(leaf_items(lt->leaf[mid])[0].key, (*key)) == 1)
            to = mid;
        else
            from = mid + 1;
    }

    leaf = lt->leaf[from - 1];
    pos->leaf_num = from - 1;

    from = 0;
    to = leaf_header(leaf)->nritems;

    while (from < to) {
        uint32_t mid = (from + to) / 2;

        if (keycmp(leaf_items(leaf)[mid].key, (*key)) == -1)
            from = mid + 1;
        else
            to = mid;
    }

    pos->lt = lt;
    pos->leaf = leaf;
    pos->item = from;
}

// If pos is at the end of a leaf, moves it to the next one. Returns false at the end of the tree.
static bool at_log_item(log_pos* pos) {
    while (pos->item >= leaf_header(pos->leaf)->nritems) {
        if (pos->leaf->list_entry.Flink == &pos->lt->leaves)
            return false;

        pos->leaf = CONTAINING_RECORD(pos->leaf->list_entry.Flink, log_block, list_entry);
        pos->item = 0;
    }

    return true;
}

// Moves pos to the previous item, if there is one.
static bool previous_log_item(log_pos* pos) {
    while (pos->item == 0) {
        if (pos->leaf->list_entry.Blink == &pos->lt->leaves)
            return false;

        pos->leaf = CONTAINING_RECORD(pos->leaf->list_entry.Blink, log_block, list_entry);
        pos->item = leaf_header(pos->leaf)->nritems;
    }

    pos->item--;

    return true;
}

static NTSTATUS add_log_item(device_extension* Vcb, log_tree* lt, const struct btrfs_key* key, const void* data, uint32_t size) {
    log_pos pos;
    log_block* right;
    uint32_t n, half, bytes;
    uint32_t i;

    find_log_item(lt, key, &pos);

    if (pos.item < leaf_header(pos.leaf)->nritems && keycmp(leaf_items(pos.leaf)[pos.item].key, (*key)) == 0) {
        if (leaf_items(pos.leaf)[pos.item].size == size) {
            if (size > 0 && RtlCompareMemory(item_data(pos.leaf, pos.item), data, size) != size) {
                RtlCopyMemory(item_data(pos.leaf, pos.item), data, size);
                pos.leaf->dirty = true;
            }

            return STATUS_SUCCESS;
        }

        delete_log_item(Vcb, pos.leaf, pos.item);
    }

    if (leaf_space(Vcb, pos.leaf) >= size + sizeof(struct btrfs_item)) {
        insert_log_item(Vcb, pos.leaf, pos.item, key, data, size);
        return STATUS_SUCCESS;
    }

    // Everything after this position goes into a new leaf. If we're at the end of a leaf there isn't
    // anything, so the new item goes there instead. Otherwise split the leaf in half by size.
    n = leaf_header(pos.leaf)->nritems;
    half = n;

    if (pos.item < n) {
        bytes = 0;

        for (half = 0; half < n - 1; half++) {
            bytes += leaf_items(pos.leaf)[half].size + (uint32_t)sizeof(struct btrfs_item);

            if (bytes >= body_size(Vcb) / 2)
                break;
        }

        half = max(half, 1);
    }

    if (half == 0) // item is too large for a leaf
        return STATUS_INTERNAL_ERROR;

    right = new_log_block(Vcb);
    if (!right)
        return STATUS_INSUFFICIENT_RESOURCES;

    insert_log_leaf(lt, pos.leaf_num + 1, right);

    for (i = half; i < n; i++) {
        struct btrfs_item* item = &leaf_items(pos.leaf)[i];

        insert_log_item(Vcb, right, i - half, &item->key, item_data(pos.leaf, i), item->size);
    }

    for (i = n; i > half; i--) {
        delete_log_item(Vcb, pos.leaf, i - 1);
    }

    if (pos.item > half || half == n) {
        pos.leaf = right;
        pos.item -= half;
    }

    if (leaf_space(Vcb, pos.leaf) < size + sizeof(struct btrfs_item))
        return STATUS_INSUFFICIENT_RESOURCES; // the caller does a commit instead

    insert_log_item(Vcb, pos.leaf, pos.item, key, data, size);

    return STATUS_SUCCESS;
}

static uint64_t extent_item_length(const struct btrfs_file_extent_item* ed) {
    return ed->type == BTRFS_FILE_EXTENT_INLINE ? ed->ram_bytes : ed->num_bytes;
}

// Removes the item at pos, and its leaf if that's now empty. Returns false if there's nothing after it.
static bool drop_log_item(device_extension* Vcb, log_pos* pos) {
    log_block* leaf = pos->leaf;
    bool last = leaf->list_entry.Flink == &pos->lt->leaves;

    delete_log_item(Vcb, leaf, pos->item);

    if (leaf_header(leaf)->nritems > 0 || pos->lt->leaves.Flink->Flink == &pos->lt->leaves)
        return at_log_item(pos);

    if (!last) {
        pos->leaf = CONTAINING_RECORD(leaf->list_entry.Flink, log_block, list_entry);
        pos->item = 0;
    }

    remove_log_leaf(pos->lt, leaf);
    replace_log_space(Vcb, leaf->address);
    free_log_block(Vcb, leaf);

    return !last;
}

// Removes everything the log has for a file, except for its checksums, which are harmless.
static void remove_logged_file(device_extension* Vcb, log_tree* lt, uint64_t inode) {
    struct btrfs_key key;
    log_pos pos;
    bool more;

    key.objectid = inode;
    key.type = 0;
    key.offset = 0;

    find_log_item(lt, &key, &pos);
    more = at_log_item(&pos);

    while (more && leaf_items(pos.leaf)[pos.item].key.objectid == inode) {
        more = drop_log_item(Vcb, &pos);
    }
}

// Removes the file's extents within the range from the log. If an extent is only partly within the range, the
// range gets extended. The log has to match what the file has now, so any extents that have since been split
// or truncated have to be logged again.
static void remove_logged_extents(device_extension* Vcb, log_tree* lt, uint64_t inode, uint64_t* start, uint64_t* end) {
    struct btrfs_key key;
    bool again;

    key.objectid = inode;
    key.type = BTRFS_EXTENT_DATA_KEY;

    do {
        log_pos pos, before;

        again = false;
        key.offset = *start;
        find_log_item(lt, &key, &pos);

        // Extents in the log don't overlap, so only the one before start can reach into the range.
        before = pos;

        if (previous_log_item(&before) && leaf_items(before.leaf)[before.item].key.objectid == inode &&
            leaf_items(before.leaf)[before.item].key.type == BTRFS_EXTENT_DATA_KEY)
            pos = before;

        while (at_log_item(&pos)) {
            struct btrfs_item* item = &leaf_items(pos.leaf)[pos.item];
            uint64_t item_start = item->key.offset, item_end;

            if (item->key.objectid != inode || item->key.type != BTRFS_EXTENT_DATA_KEY || item_start >= *end)
                break;

            item_end = item_start + extent_item_length((struct btrfs_file_extent_item*)item_data(pos.leaf, pos.item));

            if (item_end <= *start) {
                pos.item++;
                continue;
            }

            if (item_start < *start) {
                *start = item_start;
                again = true;
            }

            if (item_end > *end) {
                *end = item_end;
                again = true;
            }

            if (!drop_log_item(Vcb, &pos))
                break;
        }
    } while (again);
}

// Checksums belong to an address on disk, which won't be written again before the next commit. So any already
// in the log are still correct, and we only have to add the others.
static NTSTATUS log_checksums(device_extension* Vcb, log_tree* lt, uint64_t address, uint64_t sectors, const uint8_t* csum) {
    uint64_t most = min(MAX_LOG_CSUM_ITEM, body_size(Vcb) / 4) / Vcb->csum_size;

    while (sectors > 0) {
        struct btrfs_key key = { BTRFS_EXTENT_CSUM_OBJECTID, BTRFS_EXTENT_CSUM_KEY, address };
        uint64_t n = min(sectors, most), known = 0;
        log_pos pos, before;
        NTSTATUS Status;

        find_log_item(lt, &key, &pos);
        before = pos;

        if (at_log_item(&pos)) {
            struct btrfs_item* item = &leaf_items(pos.leaf)[pos.item];

            if (item->key.objectid == key.objectid && item->key.type == key.type) {
                if (item->key.offset == address)
                    known = item->size / Vcb->csum_size;
                else
                    n = min(n, (item->key.offset - address) >> Vcb->sector_shift);
            }
        }

        if (known == 0 && previous_log_item(&before)) {
            struct btrfs_item* item = &leaf_items(before.leaf)[before.item];

            if (item->key.objectid == key.objectid && item->key.type == key.type) {
                uint64_t end = item->key.offset + ((uint64_t)(item->size / Vcb->csum_size) << Vcb->sector_shift);

                if (end > address)
                    known = (end - address) >> Vcb->sector_shift;
            }
        }

        if (known > 0)
            n = min(known, sectors);
        else {
            Status = add_log_item(Vcb, lt, &key, csum, (uint32_t)(n * Vcb->csum_size));
            if (!NT_SUCCESS(Status))
                return Status;
        }

        address += n << Vcb->sector_shift;
        csum += n * Vcb->csum_size;
        sectors -= n;
    }

    return STATUS_SUCCESS;
}

// Logs an explicit hole, so that replaying the log removes whatever the last commit has there.
static NTSTATUS log_hole(device_extension* Vcb, log_tree* lt, uint64_t inode, uint64_t start, uint64_t end) {
    struct btrfs_key key;
    struct btrfs_file_extent_item ed;

    key.objectid = inode;
    key.type = BTRFS_EXTENT_DATA_KEY;
    key.offset = start;

    RtlZeroMemory(&ed, sizeof(ed));
    ed.generation = Vcb->superblock.generation;
    ed.ram_bytes = ed.num_bytes = end - start;
    ed.type = BTRFS_FILE_EXTENT_REG;

    return add_log_item(Vcb, lt, &key, &ed, sizeof(ed));
}

// Logs the file's contents within the range.
static NTSTATUS log_range(log_tree* lt, fcb* fcb, uint64_t start, uint64_t end) {
    device_extension* Vcb = fcb->Vcb;
    uint64_t file_end = sector_align(fcb->inode_item.size, Vcb->superblock.sectorsize), done;
    NTSTATUS Status;
    LIST_ENTRY* le;

    end = min(end, file_end);

    if (start >= end)
        return STATUS_SUCCESS;

    // Extents are always logged as a whole. If the range starts or ends partway through one, the larger range
    // might overlap others already in the log.
    while (true) {
        uint64_t old_start, old_end;

        remove_logged_extents(Vcb, lt, fcb->inode, &start, &end);
        old_start = start;
        old_end = end;

        le = first_extent_for(fcb, start);
        while (le != &fcb->extents) {
            extent* ext = CONTAINING_RECORD(le, extent, list_entry);
            uint64_t ext_end;

            if (ext->ignore) {
                le = le->Flink;
                continue;
            }

            if (ext->offset >= end)
                break;

            ext_end = ext->offset + extent_item_length(&ext->extent_data);

            if (ext_end <= start) {
                le = le->Flink;
                continue;
            }

            start = min(start, ext->offset);
            end = max(end, ext_end);

            le = le->Flink;
        }

        if (start == old_start && end == old_end)
            break;
    }

    done = start;

    le = first_extent_for(fcb, start);
    while (le != &fcb->extents) {
        extent* ext = CONTAINING_RECORD(le, extent, list_entry);
        struct btrfs_file_extent_item* ed = &ext->extent_data;
        struct btrfs_key key;

        if (ext->ignore || ext->offset + extent_item_length(ed) <= start) {
            le = le->Flink;
            continue;
        }

        if (ext->offset >= end)
            break;

        if (ed->type == BTRFS_FILE_EXTENT_INLINE && fcb->created && ext->offset == 0) { // nothing else in the file in this case
            struct btrfs_key inline_key;

            inline_key.objectid = fcb->inode;
            inline_key.type = BTRFS_EXTENT_DATA_KEY;
            inline_key.offset = 0;

            return add_log_item(Vcb, lt, &inline_key, ed, ext->datalen);
        }

        if (ed->type == BTRFS_FILE_EXTENT_INLINE || ext->datalen != sizeof(struct btrfs_file_extent_item))
            return STATUS_NOT_SUPPORTED;

        if (ext->offset > done) {
            Status = log_hole(Vcb, lt, fcb->inode, done, ext->offset);
            if (!NT_SUCCESS(Status))
                return Status;
        }

        if (ed->disk_num_bytes != 0) {
            chunk* c = get_chunk_from_address(Vcb, ed->disk_bytenr);

            // if the last commit doesn't know this chunk, the log can't refer to it
            if (!c || c->created || c->reloc || c->chunk_item->type & (BTRFS_BLOCK_GROUP_RAID5 | BTRFS_BLOCK_GROUP_RAID6))
                return STATUS_NOT_SUPPORTED;

            if (has_new_checksums(ext)) {
                Status = log_checksums(Vcb, lt, csum_address(ext), csum_sectors(fcb, ext), ext->csum);
                if (!NT_SUCCESS(Status))
                    return Status;
            } else if (ext->inserted && ed->type == BTRFS_FILE_EXTENT_REG && !(fcb->inode_item.flags & BTRFS_INODE_NODATASUM))
                return STATUS_NOT_SUPPORTED;
        }

        key.objectid = fcb->inode;
        key.type = BTRFS_EXTENT_DATA_KEY;
        key.offset = ext->offset;

        Status = add_log_item(Vcb, lt, &key, ed, sizeof(struct btrfs_file_extent_item));
        if (!NT_SUCCESS(Status))
            return Status;

        done = ext->offset + ed->num_bytes;

        le = le->Flink;
    }

    if (done < end)
        return log_hole(Vcb, lt, fcb->inode, done, end);

    return STATUS_SUCCESS;
}

// Records that a write has changed this part of the file. Called with the file's Resource held exclusively.
void add_log_range(fcb* fcb, uint64_t start, uint64_t end) {
    log_ranges* lr = &fcb->log_ranges;
    uint32_t i, j;

    if (fcb->log_full || start >= end)
        return;

    // find the first range ending at start or after it
    i = 0;
    j = lr->num;

    while (i < j) {
        uint32_t mid = (i + j) / 2;

        if (lr->range[mid].end < start)
            i = mid + 1;
        else
            j = mid;
    }

    for (j = i; j < lr->num && lr->range[j].start <= end; j++) {
        start = min(start, lr->range[j].start);
        end = max(end, lr->range[j].end);
    }

    if (i == j) { // doesn't touch any existing range
        if (lr->num == lr->max) {
            uint32_t most = lr->max == 0 ? 8 : lr->max * 2;
            log_range_t* range = most <= MAX_LOG_RANGES ? ExAllocatePoolWithTag(PagedPool, most * sizeof(log_range_t), ALLOC_TAG) : NULL;

            if (!range) {
                fcb->log_full = true;
                return;
            }

            if (lr->range) {
                RtlCopyMemory(range, lr->range, lr->num * sizeof(log_range_t));
                ExFreePool(lr->range);
            }

            lr->range = range;
            lr->max = most;
        }

        RtlMoveMemory(&lr->range[i + 1], &lr->range[i], (lr->num - i) * sizeof(log_range_t));
        lr->num++;
    } else {
        RtlMoveMemory(&lr->range[i + 1], &lr->range[j], (lr->num - j) * sizeof(log_range_t));
        lr->num -= j - i - 1;
    }

    lr->range[i].start = start;
    lr->range[i].end = end;
}

// Called when the file has been written by a commit, so that there's nothing left to log.
void forget_log_ranges(fcb* fcb) {
    fcb->log_full = false;
    fcb->log_changed = false;
    fcb->logged = false;
    fcb->log_ranges.num = 0;

    if (fcb->log_ranges.range) {
        ExFreePool(fcb->log_ranges.range);
        fcb->log_ranges.range = NULL;
        fcb->log_ranges.max = 0;
    }
}

static void free_log_trees(device_extension* Vcb) {
    while (!IsListEmpty(&Vcb->log.trees)) {
        log_tree* lt = CONTAINING_RECORD(RemoveHeadList(&Vcb->log.trees), log_tree, list_entry);

        while (!IsListEmpty(&lt->leaves)) {
            free_log_block(Vcb, CONTAINING_RECORD(RemoveHeadList(&lt->leaves), log_block, list_entry));
        }

        if (lt->node)
            free_log_block(Vcb, lt->node);

        ExFreePool(lt);
    }

    if (Vcb->log.top) {
        free_log_block(Vcb, Vcb->log.top);
        Vcb->log.top = NULL;
    }
}

void init_log(device_extension* Vcb) {
    RtlZeroMemory(&Vcb->log, sizeof(Vcb->log));
    InitializeListHead(&Vcb->log.trees);
    InitializeListHead(&Vcb->log.space);
}

void free_log(device_extension* Vcb) {
    free_log_trees(Vcb);

    while (!IsListEmpty(&Vcb->log.space)) {
        ExFreePool(CONTAINING_RECORD(RemoveHeadList(&Vcb->log.space), log_space, list_entry));
    }
}

// Called at the beginning of a commit, whose superblock won't have a log. The blocks go into the chunks'
// deleting lists, and mustn't be overwritten until that superblock is on disk.
NTSTATUS end_log(device_extension* Vcb) {
    free_log_trees(Vcb);
    Vcb->log.broken = false;
    Vcb->log.extra = 0;
    Vcb->log.commit_size = 0; // counted from here on
    Vcb->superblock.log_root = 0;
    Vcb->superblock.log_root_level = 0;

    while (!IsListEmpty(&Vcb->log.space)) {
        log_space* ls = CONTAINING_RECORD(Vcb->log.space.Flink, log_space, list_entry);
        chunk* c = get_chunk_from_address(Vcb, ls->address);
        NTSTATUS Status;

        if (!c) {
            ERR("get_chunk_from_address(%I64x) failed\n", ls->address);
            return STATUS_INTERNAL_ERROR;
        }

        acquire_chunk_lock(c, Vcb);
        Status = space_list_add(c, ls->address, Vcb->superblock.nodesize, NULL);
        release_chunk_lock(c, Vcb);

        if (!NT_SUCCESS(Status)) {
            ERR("space_list_add returned %08lx\n", Status);
            return Status;
        }

        RemoveEntryList(&ls->list_entry);
        ExFreePool(ls);
    }

    return STATUS_SUCCESS;
}

static NTSTATUS note_log_space(device_extension* Vcb, uint64_t address) {
    log_space* ls = ExAllocatePoolWithTag(PagedPool, sizeof(log_space), ALLOC_TAG);

    if (!ls)
        return STATUS_INSUFFICIENT_RESOURCES;

    ls->address = address;
    ls->replaced = false;
    InsertTailList(&Vcb->log.space, &ls->list_entry);

    return STATUS_SUCCESS;
}

// Whether there's enough free metadata space that the log can't take away what the next commit needs.
static bool room_for_log(device_extension* Vcb) {
    uint64_t left = 0;
    LIST_ENTRY* le;

    le = Vcb->chunks.Flink;
    while (le != &Vcb->chunks) {
        chunk* c = CONTAINING_RECORD(le, chunk, list_entry);

        if (c->chunk_item->type == Vcb->metadata_flags && !c->readonly && !c->reloc && !c->created)
            left += c->chunk_item->length - c->used;

        le = le->Flink;
    }

    return left >= LOG_METADATA_LEFT + ((uint64_t)max_log_blocks(Vcb) * 2 * Vcb->superblock.nodesize);
}

static NTSTATUS place_log_block(device_extension* Vcb, log_block* b) {
    NTSTATUS Status = STATUS_DISK_FULL;
    LIST_ENTRY* le;

    ExAcquireResourceSharedLite(&Vcb->chunk_lock, true);

    le = Vcb->chunks.Flink;
    while (le != &Vcb->chunks) {
        chunk* c = CONTAINING_RECORD(le, chunk, list_entry);
        uint64_t address;

        if (c->chunk_item->type != Vcb->metadata_flags || c->readonly || c->reloc || c->created) {
            le = le->Flink;
            continue;
        }

        acquire_chunk_lock(c, Vcb);

        if (find_metadata_address_in_chunk(Vcb, c, &address)) {
            Status = note_log_space(Vcb, address);

            if (NT_SUCCESS(Status)) {
                Status = space_list_subtract(c, address, Vcb->superblock.nodesize, NULL);

                if (!NT_SUCCESS(Status)) // end_log would give back what we never had
                    ExFreePool(CONTAINING_RECORD(RemoveTailList(&Vcb->log.space), log_space, list_entry));
            }

            release_chunk_lock(c, Vcb);

            if (NT_SUCCESS(Status)) {
                replace_log_space(Vcb, b->address);
                b->address = address;
            }

            break;
        }

        release_chunk_lock(c, Vcb);

        le = le->Flink;
    }

    ExReleaseResourceLite(&Vcb->chunk_lock);

    return Status;
}

static void sign_log_block(device_extension* Vcb, log_block* b, uint8_t level) {
    struct btrfs_header* h = leaf_header(b);

    RtlCopyMemory(h->fsid, Vcb->superblock.metadata_uuid, BTRFS_UUID_SIZE);
    RtlCopyMemory(h->chunk_tree_uuid, Vcb->log.chunk_tree_uuid, BTRFS_UUID_SIZE);
    h->bytenr = b->address;
    h->flags = BTRFS_HEADER_FLAG_WRITTEN | ((uint64_t)BTRFS_MIXED_BACKREF_REV << BTRFS_BACKREF_REV_SHIFT);
    h->generation = Vcb->superblock.generation;
    h->owner = BTRFS_TREE_LOG_OBJECTID;
    h->level = level;

    RtlZeroMemory(h->csum, sizeof(h->csum));
    calc_tree_checksum(Vcb, h);
}

static NTSTATUS queue_log_block(device_extension* Vcb, LIST_ENTRY* writes, log_block* b, uint8_t level) {
    tree_write* tw;
    LIST_ENTRY* le;
    NTSTATUS Status;

    Status = place_log_block(Vcb, b);
    if (!NT_SUCCESS(Status))
        return Status;

    sign_log_block(Vcb, b, level);

    tw = ExAllocatePoolWithTag(PagedPool, sizeof(tree_write), ALLOC_TAG);
    if (!tw)
        return STATUS_INSUFFICIENT_RESOURCES;

    Vcb->log.extra += Vcb->superblock.nodesize;

    tw->address = b->address;
    tw->length = Vcb->superblock.nodesize;
    tw->data = b->data;
    tw->allocated = false;

    for (le = writes->Flink; le != writes; le = le->Flink) {
        if (CONTAINING_RECORD(le, tree_write, list_entry)->address > tw->address)
            break;
    }

    InsertTailList(le, &tw->list_entry);

    return STATUS_SUCCESS;
}

// Creates the node above a tree's leaves if it needs one, and returns the address of the root.
static NTSTATUS queue_log_tree(device_extension* Vcb, LIST_ENTRY* writes, log_tree* lt, log_block** root, bool* changed) {
    bool several = lt->leaves.Flink->Flink != &lt->leaves;
    struct btrfs_key_ptr* ptr;
    uint32_t n = 0;
    NTSTATUS Status;
    LIST_ENTRY* le;

    *changed = false;

    le = lt->leaves.Flink;
    while (le != &lt->leaves) {
        log_block* b = CONTAINING_RECORD(le, log_block, list_entry);

        if (!b->dirty) {
            le = le->Flink;
            continue;
        }

        Status = queue_log_block(Vcb, writes, b, 0);
        if (!NT_SUCCESS(Status))
            return Status;

        *changed = true;

        le = le->Flink;
    }

    if (!several) {
        if (lt->node) {
            replace_log_space(Vcb, lt->node->address);
            free_log_block(Vcb, lt->node);
            lt->node = NULL;
            *changed = true;
        }

        *root = CONTAINING_RECORD(lt->leaves.Flink, log_block, list_entry);

        return STATUS_SUCCESS;
    }

    if (!lt->node) {
        lt->node = new_log_block(Vcb);
        if (!lt->node)
            return STATUS_INSUFFICIENT_RESOURCES;

        *changed = true;
    }

    *root = lt->node;

    // if an empty leaf has been removed, the others don't change but the count does
    ptr = (struct btrfs_key_ptr*)(lt->node->data + sizeof(struct btrfs_header));

    le = lt->leaves.Flink;
    while (le != &lt->leaves) {
        n++;

        le = le->Flink;
    }

    if (n != leaf_header(lt->node)->nritems)
        *changed = true;

    if (!*changed)
        return STATUS_SUCCESS;

    if (n > body_size(Vcb) / sizeof(struct btrfs_key_ptr))
        return STATUS_INSUFFICIENT_RESOURCES;

    RtlZeroMemory(ptr, body_size(Vcb));
    leaf_header(lt->node)->nritems = n;

    le = lt->leaves.Flink;
    while (le != &lt->leaves) {
        log_block* b = CONTAINING_RECORD(le, log_block, list_entry);

        ptr->key = leaf_items(b)[0].key;
        ptr->blockptr = b->address;
        ptr->generation = Vcb->superblock.generation;
        ptr++;

        le = le->Flink;
    }

    return queue_log_block(Vcb, writes, lt->node, 1);
}

// Queues all changed blocks for writing, including those of the tree containing the other trees' roots.
static NTSTATUS queue_log(device_extension* Vcb, LIST_ENTRY* writes) {
    log_block* top = Vcb->log.top;
    NTSTATUS Status;
    LIST_ENTRY* le;

    if (!top) {
        top = Vcb->log.top = new_log_block(Vcb);

        if (!top)
            return STATUS_INSUFFICIENT_RESOURCES;
    }

    le = Vcb->log.trees.Flink;
    while (le != &Vcb->log.trees) {
        log_tree* lt = CONTAINING_RECORD(le, log_tree, list_entry);
        struct btrfs_key key;
        struct btrfs_header* h = leaf_header(top);
        struct btrfs_root_item ri;
        log_block* root;
        bool changed;
        uint32_t i;

        key.objectid = BTRFS_TREE_LOG_OBJECTID;
        key.type = BTRFS_ROOT_ITEM_KEY;
        key.offset = lt->root;

        Status = queue_log_tree(Vcb, writes, lt, &root, &changed);
        if (!NT_SUCCESS(Status))
            return Status;

        if (!changed) {
            le = le->Flink;
            continue;
        }

        RtlZeroMemory(&ri, sizeof(ri));
        ri.inode.generation = 1;
        ri.inode.size = 3;
        ri.inode.nbytes = Vcb->superblock.nodesize;
        ri.inode.nlink = 1;
        ri.inode.mode = __S_IFDIR | 0755;
        ri.generation = ri.generation_v2 = Vcb->superblock.generation;
        ri.bytenr = root->address;
        ri.bytes_used = Vcb->superblock.nodesize;
        ri.refs = 1;
        ri.level = leaf_header(root)->level;

        for (i = 0; i < h->nritems && leaf_items(top)[i].key.offset < lt->root; i++) { }

        if (i < h->nritems && leaf_items(top)[i].key.offset == lt->root)
            delete_log_item(Vcb, top, i);
        else if (leaf_space(Vcb, top) < sizeof(ri) + sizeof(struct btrfs_item))
            return STATUS_INSUFFICIENT_RESOURCES;

        insert_log_item(Vcb, top, i, &key, &ri, sizeof(ri));

        le = le->Flink;
    }

    return top->dirty ? queue_log_block(Vcb, writes, top, 0) : STATUS_SUCCESS;
}

static void log_is_written(device_extension* Vcb) {
    LIST_ENTRY* le;

    Vcb->log.top->dirty = false;

    for (le = Vcb->log.trees.Flink; le != &Vcb->log.trees; le = le->Flink) {
        log_tree* lt = CONTAINING_RECORD(le, log_tree, list_entry);
        LIST_ENTRY* le2;

        if (lt->node)
            lt->node->dirty = false;

        le2 = lt->leaves.Flink;
        while (le2 != &lt->leaves) {
            CONTAINING_RECORD(le2, log_block, list_entry)->dirty = false;

            le2 = le2->Flink;
        }
    }

    // The space used by the superblock before this one can be used again. If this fails, the next commit
    // frees it.
    le = Vcb->log.space.Flink;
    while (le != &Vcb->log.space) {
        log_space* ls = CONTAINING_RECORD(le, log_space, list_entry);
        chunk* c;

        le = le->Flink;

        if (!ls->replaced)
            continue;

        c = get_chunk_from_address(Vcb, ls->address);
        if (!c)
            continue;

        acquire_chunk_lock(c, Vcb);

        if (NT_SUCCESS(space_list_add2(&c->space, ls->address, Vcb->superblock.nodesize, c, NULL))) {
            RemoveEntryList(&ls->list_entry);
            ExFreePool(ls);
        }

        release_chunk_lock(c, Vcb);
    }
}

// Called with tree_lock held exclusively, and makes it shared before writing anything.
static NTSTATUS write_log(device_extension* Vcb) {
    LIST_ENTRY writes;
    NTSTATUS Status;

    InitializeListHead(&writes);

    Status = queue_log(Vcb, &writes);

    // a short log only has one leaf and the block that refers to it
    Vcb->log.extra -= min(Vcb->log.extra, 2 * (uint64_t)Vcb->superblock.nodesize);

    if (NT_SUCCESS(Status))
        ExConvertExclusiveToSharedLite(&Vcb->tree_lock);

    if (NT_SUCCESS(Status) && !IsListEmpty(&writes))
        Status = do_tree_writes(Vcb, &writes, true);

    while (!IsListEmpty(&writes)) {
        tree_write* tw = CONTAINING_RECORD(RemoveHeadList(&writes), tree_write, list_entry);

        if (tw->allocated)
            ExFreePool(tw->data);

        ExFreePool(tw);
    }

    if (!NT_SUCCESS(Status))
        return Status;

    Status = write_log_superblocks(Vcb, Vcb->log.top->address, 0);
    if (!NT_SUCCESS(Status))
        return Status;

    log_is_written(Vcb);

    return STATUS_SUCCESS;
}

// Whether this is an ordinary file which the last commit doesn't know about, and this is its only name.
static bool is_new_file(const file_ref* fileref) {
    const fcb* fcb = fileref->fcb;

    return fileref->created && !fileref->deleted && fileref->dc && fileref->parent && fcb->created && !fcb->deleted && !fcb->replaced &&
           !fcb->ads && fcb->type == BTRFS_FT_REG_FILE && fcb->inode_item.nlink == 1 && !fcb->reparse_xattr_changed &&
           fileref->parent->fcb->subvol == fcb->subvol && !fileref->parent->fcb->created && fcb->subvol->committed_address != 0 &&
           !fcb->subvol->dropped;
}

// Whether this is the old or the new name of an ordinary file that the last commit knows, and which hasn't
// changed directories that the last commit doesn't know. log_removed_name checks whether it's the only name.
static bool is_changed_name(const file_ref* fileref) {
    const fcb* fcb = fileref->fcb;

    if (!fileref->parent || fcb->ads || fcb->created || fcb->replaced || fcb->type != BTRFS_FT_REG_FILE || fcb->reparse_xattr_changed ||
        fileref->parent->fcb->subvol != fcb->subvol || fileref->parent->fcb->created || fcb->subvol->committed_address == 0 || fcb->subvol->dropped)
        return false;

    if (fileref->deleted)
        return fileref->oldutf8.Buffer != NULL;

    // without an old name something else has changed, such as the type
    return fileref->dc && fcb->inode_item.nlink == 1 && !fcb->deleted && (fileref->created || fileref->oldutf8.Buffer);
}

// Whether the log can contain every name that has changed since the last commit.
static bool can_log_names(device_extension* Vcb) {
    unsigned int num = 0;
    LIST_ENTRY* le;

    le = Vcb->dirty_filerefs.Flink;
    while (le != &Vcb->dirty_filerefs) {
        const file_ref* fileref = CONTAINING_RECORD(le, file_ref, list_entry_dirty);

        if (++num > MAX_LOG_NAMES)
            return false;

        // a file that was created and deleted again has never been on disk
        if (!(fileref->created && fileref->deleted) && !is_new_file(fileref) && !is_changed_name(fileref))
            return false;

        le = le->Flink;
    }

    return true;
}

// Whether what we'd log contains everything that a program could rely on after a commit, leaving out what is
// specific to a file.
static bool can_log(device_extension* Vcb) {
    LIST_ENTRY* le;

    if (!Vcb->log.possible || Vcb->log.broken || Vcb->options.no_log || Vcb->balance.thread)
        return false;

    if (Vcb->metadata_flags & (BTRFS_BLOCK_GROUP_RAID5 | BTRFS_BLOCK_GROUP_RAID6) || Vcb->metadata_flags & BTRFS_BLOCK_GROUP_DATA)
        return false;

    if (!IsListEmpty(&Vcb->drop_roots) || !can_log_names(Vcb))
        return false;

    le = Vcb->devices.Flink;
    while (le != &Vcb->devices) {
        device* dev = CONTAINING_RECORD(le, device, list_entry);

        // The superblock of a missing device would have the same generation as the others', but not know of the
        // log. When it's back, there would be no telling which of them is right.
        if (!dev->devobj || (!dev->readonly && !dev->committed))
            return false;

        le = le->Flink;
    }

    return true;
}

// The same for one file. A new one has to be in the log already, see log_names.
static bool can_log_file(device_extension* Vcb, const fcb* fcb) {
    return !fcb->ads && fcb->type == BTRFS_FT_REG_FILE && !fcb->deleted && !fcb->replaced && !fcb->log_full && (!fcb->created || fcb->logged) &&
           fcb->inode_item.nlink != 0 && !fcb->subvol->dropped && fcb->subvol->committed_address != 0 && fcb->subvol != Vcb->root_root;
}

static NTSTATUS log_xattr(log_tree* lt, const fcb* fcb, const char* name, uint16_t name_len, const void* value, uint32_t value_len) {
    struct btrfs_key key;
    uint32_t size = (uint32_t)sizeof(struct btrfs_dir_item) + name_len + value_len;
    struct btrfs_dir_item* di;
    NTSTATUS Status;
    log_pos pos;

    key.objectid = fcb->inode;
    key.type = BTRFS_XATTR_ITEM_KEY;
    key.offset = calc_crc32c(0xfffffffe, (uint8_t*)name, name_len);

    find_log_item(lt, &key, &pos);

    // names with the same hash share an item, which is too rare to be worth handling
    if (size > body_size(fcb->Vcb) / 2 || (at_log_item(&pos) && keycmp(leaf_items(pos.leaf)[pos.item].key, key) == 0))
        return STATUS_NOT_SUPPORTED;

    di = ExAllocatePoolWithTag(PagedPool, size, ALLOC_TAG);
    if (!di)
        return STATUS_INSUFFICIENT_RESOURCES;

    RtlZeroMemory(di, sizeof(struct btrfs_dir_item));
    di->transid = fcb->Vcb->superblock.generation;
    di->data_len = (uint16_t)value_len;
    di->name_len = name_len;
    di->type = BTRFS_FT_XATTR;
    RtlCopyMemory(&di[1], name, name_len);
    RtlCopyMemory((uint8_t*)&di[1] + name_len, value, value_len);

    Status = add_log_item(fcb->Vcb, lt, &key, di, size);
    ExFreePool(di);

    return Status;
}

// Logs what a commit would store in addition to the file's data, i.e. permissions, attributes and so on.
static NTSTATUS log_xattrs(log_tree* lt, const fcb* fcb) {
    NTSTATUS Status = STATUS_SUCCESS;
    LIST_ENTRY* le;

    if (fcb->sd_dirty && !fcb->sd_deleted)
        Status = log_xattr(lt, fcb, EA_NTACL, sizeof(EA_NTACL) - 1, fcb->sd, RtlLengthSecurityDescriptor(fcb->sd));

    if (NT_SUCCESS(Status) && fcb->atts_changed && !fcb->atts_deleted) {
        char text[11];

        Status = RtlStringCbPrintfA(text, sizeof(text), "0x%lx", fcb->atts);

        if (NT_SUCCESS(Status))
            Status = log_xattr(lt, fcb, EA_DOSATTRIB, sizeof(EA_DOSATTRIB) - 1, text, (uint32_t)strlen(text));
    }

    if (NT_SUCCESS(Status) && fcb->ea_changed && fcb->ea_xattr.Buffer && fcb->ea_xattr.Length > 0)
        Status = log_xattr(lt, fcb, EA_EA, sizeof(EA_EA) - 1, fcb->ea_xattr.Buffer, fcb->ea_xattr.Length);

    if (NT_SUCCESS(Status) && fcb->prop_compression_changed && fcb->prop_compression != PropCompression_None) {
        const char* method = fcb->prop_compression == PropCompression_Zlib ? "zlib" : fcb->prop_compression == PropCompression_LZO ? "lzo" : "zstd";

        Status = log_xattr(lt, fcb, EA_PROP_COMPRESSION, sizeof(EA_PROP_COMPRESSION) - 1, method, (uint32_t)strlen(method));
    }

    le = fcb->xattrs.Flink;
    while (le != &fcb->xattrs && NT_SUCCESS(Status)) {
        const xattr* xa = CONTAINING_RECORD(le, xattr, list_entry);

        if (xa->dirty && xa->valuelen > 0)
            Status = log_xattr(lt, fcb, xa->data, xa->namelen, &xa->data[xa->namelen], xa->valuelen);

        le = le->Flink;
    }

    return Status;
}

// Logs a new file in its current state, replacing anything already in the log for it.
static NTSTATUS log_new_file(log_tree* lt, const file_ref* fileref) {
    const ANSI_STRING* name = &fileref->dc->utf8;
    uint32_t ref_size = (uint32_t)sizeof(struct btrfs_inode_ref) + name->Length;
    fcb* fcb = fileref->fcb;
    struct btrfs_key inode_key;
    struct btrfs_key ref_key;
    struct btrfs_inode_ref* ref;
    NTSTATUS Status;

    ref_key.objectid = fcb->inode;
    ref_key.type = BTRFS_INODE_REF_KEY;
    ref_key.offset = fileref->parent->fcb->inode;

    inode_key.objectid = fcb->inode;
    inode_key.type = BTRFS_INODE_ITEM_KEY;
    inode_key.offset = 0;

    if (fcb->logged)
        remove_logged_file(fcb->Vcb, lt, fcb->inode);

    ref = ExAllocatePoolWithTag(PagedPool, ref_size, ALLOC_TAG);
    if (!ref)
        return STATUS_INSUFFICIENT_RESOURCES;

    ref->index = fileref->dc->index;
    ref->name_len = name->Length;
    RtlCopyMemory(&ref[1], name->Buffer, name->Length);

    Status = add_log_item(fcb->Vcb, lt, &inode_key, &fcb->inode_item, sizeof(struct btrfs_inode_item));

    if (NT_SUCCESS(Status))
        Status = add_log_item(fcb->Vcb, lt, &ref_key, ref, ref_size);

    ExFreePool(ref);

    if (NT_SUCCESS(Status))
        Status = log_xattrs(lt, fcb);

    if (NT_SUCCESS(Status))
        Status = log_range(lt, fcb, 0, UINT64_MAX);

    if (NT_SUCCESS(Status)) {
        fcb->log_full = false;
        fcb->log_changed = false;
        fcb->log_ranges.num = 0;
        fcb->logged = true;
    }

    return Status;
}

// Copies the INODE_ITEM and all xattrs that a file or directory has in the last commit.
static NTSTATUS log_committed_inode(device_extension* Vcb, log_tree* lt, root* subvol, uint64_t inode) {
    struct btrfs_key key;
    traverse_ptr tp;
    NTSTATUS Status;
    bool found = false, end = false;

    key.objectid = inode;
    key.type = BTRFS_INODE_ITEM_KEY;
    key.offset = 0;

    Status = find_item(Vcb, subvol, &tp, &key, false, NULL);

    while (NT_SUCCESS(Status) && !end) {
        const struct btrfs_key* at = &tp.item->key;

        if (at->objectid > inode || (at->objectid == inode && at->type > BTRFS_XATTR_ITEM_KEY))
            break;

        if (at->objectid == inode && (at->type == BTRFS_INODE_ITEM_KEY || at->type == BTRFS_XATTR_ITEM_KEY)) {
            found |= at->type == BTRFS_INODE_ITEM_KEY;
            Status = add_log_item(Vcb, lt, at, tp.item->data, tp.item->size);
        }

        if (NT_SUCCESS(Status))
            Status = advance_item(Vcb, &tp, &end, NULL);
    }

    if (!NT_SUCCESS(Status))
        return Status;

    return found ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED;
}

static bool is_logged(log_tree* lt, const struct btrfs_key* key) {
    log_pos pos;

    find_log_item(lt, key, &pos);

    return at_log_item(&pos) && keycmp(leaf_items(pos.leaf)[pos.item].key, (*key)) == 0;
}

static NTSTATUS find_exact(device_extension* Vcb, root* r, const struct btrfs_key* key, tree_data** td, PIRP Irp);

// Logs that a name which the last commit has is gone.
static NTSTATUS log_removed_name(device_extension* Vcb, log_tree* lt, const file_ref* fileref, uint64_t index, bool* changed) {
    root* subvol = fileref->fcb->subvol;
    struct btrfs_key file = { fileref->fcb->inode, BTRFS_INODE_ITEM_KEY, 0 };
    struct btrfs_key folder = { fileref->parent->fcb->inode, BTRFS_INODE_ITEM_KEY, 0 };
    struct btrfs_key range = { fileref->parent->fcb->inode, BTRFS_DIR_LOG_INDEX_KEY, index };
    tree_data* td;
    NTSTATUS Status;

    if (is_logged(lt, &range))
        return STATUS_SUCCESS;

    Status = find_exact(Vcb, subvol, &file, &td, NULL);
    if (!NT_SUCCESS(Status))
        return Status;

    if (!td || td->size < sizeof(struct btrfs_inode_item) || ((struct btrfs_inode_item*)td->data)->nlink != 1)
        return STATUS_NOT_SUPPORTED;

    if (!is_logged(lt, &folder)) {
        Status = log_committed_inode(Vcb, lt, subvol, folder.objectid);
        if (!NT_SUCCESS(Status))
            return Status;
    }

    *changed = true;

    return add_log_item(Vcb, lt, &range, &index, sizeof(index)); // the item's data is the last index of the range
}

// Logs the new name of a file which the last commit has under another one.
static NTSTATUS log_changed_name(device_extension* Vcb, log_tree* lt, const file_ref* fileref, bool* changed) {
    const ANSI_STRING* name = &fileref->dc->utf8;
    uint32_t size = (uint32_t)sizeof(struct btrfs_inode_ref) + name->Length;
    struct btrfs_key key = { fileref->fcb->inode, BTRFS_INODE_REF_KEY, 0 };
    fcb* fcb = fileref->fcb;
    struct btrfs_inode_ref* ref;
    NTSTATUS Status = STATUS_SUCCESS;
    log_pos pos;
    bool more, there = false;

    if (!fcb->logged) {
        Status = log_committed_inode(Vcb, lt, fcb->subvol, fcb->inode);
        if (!NT_SUCCESS(Status))
            return Status;

        fcb->logged = true;
        *changed = true;
    }

    ref = ExAllocatePoolWithTag(PagedPool, size, ALLOC_TAG);
    if (!ref)
        return STATUS_INSUFFICIENT_RESOURCES;

    ref->index = fileref->dc->index;
    ref->name_len = name->Length;
    RtlCopyMemory(&ref[1], name->Buffer, name->Length);

    // it might have been logged with another name before
    find_log_item(lt, &key, &pos);
    more = at_log_item(&pos);

    while (more) {
        const struct btrfs_item* item = &leaf_items(pos.leaf)[pos.item];

        if (item->key.objectid != fcb->inode || item->key.type != BTRFS_INODE_REF_KEY)
            break;

        if (item->key.offset == fileref->parent->fcb->inode && item->size == size && RtlCompareMemory(item_data(pos.leaf, pos.item), ref, size) == size) {
            there = true;
            pos.item++;
            more = at_log_item(&pos);
        } else {
            *changed = true;
            more = drop_log_item(Vcb, &pos);
        }
    }

    if (!there) {
        key.offset = fileref->parent->fcb->inode;
        Status = add_log_item(Vcb, lt, &key, ref, size);
        *changed = true;
    }

    ExFreePool(ref);

    return Status;
}

// Takes files that have lost their last name out of the log, and logs which names the last commit has that no
// longer exist. This has to come first, as another file might have the name now.
static NTSTATUS log_removed_names(device_extension* Vcb, bool* changed) {
    LIST_ENTRY* le;

    le = Vcb->dirty_filerefs.Flink;
    while (le != &Vcb->dirty_filerefs) {
        file_ref* fileref = CONTAINING_RECORD(le, file_ref, list_entry_dirty);
        fcb* fcb = fileref->fcb;
        bool gone = fileref->deleted && fcb->logged && (fcb->deleted || fcb->inode_item.nlink == 0);
        NTSTATUS Status;
        log_tree* lt;

        le = le->Flink;

        if (!gone && fileref->created)
            continue;

        lt = get_log_tree(Vcb, fcb->subvol->id);
        if (!lt)
            return STATUS_INSUFFICIENT_RESOURCES;

        if (gone) {
            remove_logged_file(Vcb, lt, fcb->inode);
            fcb->logged = false;
            *changed = true;
        }

        if (fileref->created)
            continue;

        Status = log_removed_name(Vcb, lt, fileref, fileref->deleted ? fileref->oldindex : fileref->dc->index, changed);
        if (!NT_SUCCESS(Status))
            return Status;
    }

    return STATUS_SUCCESS;
}

// Makes sure that the log has every name that has changed since the last commit, and all new files.
static NTSTATUS log_names(device_extension* Vcb, bool* changed) {
    NTSTATUS Status;
    LIST_ENTRY* le;

    Status = log_removed_names(Vcb, changed);
    if (!NT_SUCCESS(Status))
        return Status;

    le = Vcb->dirty_filerefs.Flink;
    while (le != &Vcb->dirty_filerefs) {
        file_ref* fileref = CONTAINING_RECORD(le, file_ref, list_entry_dirty);
        fcb* fcb = fileref->fcb;
        log_tree* lt;

        le = le->Flink;

        if (fileref->deleted || (fcb->created && fcb->logged && !fcb->log_full))
            continue;

        lt = get_log_tree(Vcb, fcb->subvol->id);
        if (!lt)
            return STATUS_INSUFFICIENT_RESOURCES;

        if (fcb->created) {
            ExAcquireResourceExclusiveLite(fcb->Header.Resource, true);
            Status = log_new_file(lt, fileref);
            ExReleaseResourceLite(fcb->Header.Resource);

            *changed = true;
        } else
            Status = log_changed_name(Vcb, lt, fileref, changed);

        if (!NT_SUCCESS(Status))
            return Status;
    }

    return STATUS_SUCCESS;
}

static NTSTATUS log_file(device_extension* Vcb, fcb* fcb) {
    struct btrfs_key key;
    log_tree* lt = get_log_tree(Vcb, fcb->subvol->id);
    NTSTATUS Status;
    uint32_t i;

    key.objectid = fcb->inode;
    key.type = BTRFS_INODE_ITEM_KEY;
    key.offset = 0;

    if (!lt)
        return STATUS_INSUFFICIENT_RESOURCES;

    if (!fcb->logged) {
        Status = log_committed_inode(Vcb, lt, fcb->subvol, fcb->inode);
        if (!NT_SUCCESS(Status))
            return Status;

        fcb->logged = true;
    }

    Status = add_log_item(Vcb, lt, &key, &fcb->inode_item, sizeof(struct btrfs_inode_item));

    for (i = 0; i < fcb->log_ranges.num && NT_SUCCESS(Status); i++) {
        Status = log_range(lt, fcb, fcb->log_ranges.range[i].start, fcb->log_ranges.range[i].end);
    }

    return Status;
}

// Linux never has an empty tree in its log.
static bool has_empty_tree(device_extension* Vcb) {
    LIST_ENTRY* le;

    le = Vcb->log.trees.Flink;
    while (le != &Vcb->log.trees) {
        const log_tree* lt = CONTAINING_RECORD(le, log_tree, list_entry);

        if (leaf_header(CONTAINING_RECORD(lt->leaves.Flink, log_block, list_entry))->nritems == 0)
            return true;

        le = le->Flink;
    }

    return false;
}

// Adds one file's changes to the log in memory.
static NTSTATUS log_changed_file(device_extension* Vcb, fcb* fcb, bool* changed) {
    NTSTATUS Status = STATUS_SUCCESS;

    ExAcquireResourceExclusiveLite(fcb->Header.Resource, true);

    if (!can_log_file(Vcb, fcb))
        Status = STATUS_NOT_SUPPORTED;
    else if (fcb->log_changed) {
        Status = log_file(Vcb, fcb);

        if (NT_SUCCESS(Status)) {
            fcb->log_ranges.num = 0;
            fcb->log_changed = false;
        }

        *changed = true;
    }

    ExReleaseResourceLite(fcb->Header.Resource);

    return Status;
}

// Makes sure that everything written to the requests' files is on disk, and all names, without doing a commit.
// Called with log_lock and tree_lock held exclusively. When this returns tree_lock might only be held shared.
//
// Any error means that this needs a commit, as the log in memory could then be in any state. Vcb->log.broken
// is set until there's been one.
NTSTATUS log_writes(device_extension* Vcb, LIST_ENTRY* requests) {
    NTSTATUS Status;
    bool changed = false;
    LIST_ENTRY* le;

    // The longer the log gets, the more blocks each forced write has to change. Once that has cost more than a
    // commit would, do one, as this makes the log short again.
    if (!can_log(Vcb) || !room_for_log(Vcb) || Vcb->log.extra > Vcb->log.commit_size)
        return STATUS_NOT_SUPPORTED;

    Status = log_names(Vcb, &changed);

    le = requests->Flink;
    while (le != requests && NT_SUCCESS(Status)) {
        log_request* lr = CONTAINING_RECORD(le, log_request, list_entry);

        if (lr->fcb)
            Status = log_changed_file(Vcb, lr->fcb, &changed);

        le = le->Flink;
    }

    if (NT_SUCCESS(Status) && changed)
        Status = has_empty_tree(Vcb) ? STATUS_NOT_SUPPORTED : write_log(Vcb);

    if (!NT_SUCCESS(Status)) {
        TRACE("not logged (%08lx)\n", Status);
        Vcb->log.broken = true;
    }

    return Status;
}

// Replaying the log when mounting
//
// We read and check the whole log first. Linux logs more than we do, such as new directories and changed
// attributes. If there's anything that we don't know for certain how to handle, we leave the log for Linux to
// replay, and mount the volume readonly.

typedef struct {
    LIST_ENTRY list_entry;
    root* subvol;
    struct btrfs_key key;
    bool new_file; // for an INODE_ITEM, the last commit doesn't have this file
    bool new_name; // for an INODE_REF of a file that the last commit has, it has another name there
    uint32_t size;
    uint8_t data[1];
} replay_item;

typedef struct {
    LIST_ENTRY list_entry;
    uint64_t address;
    uint64_t length;
    uint64_t inode;
    root* subvol;
    chunk* c;
    bool known; // exists in the last commit
    bool several; // more than one inode refers to it
} replay_extent;

// A name in the last commit that no longer exists. It's always the file's only one.
typedef struct {
    LIST_ENTRY list_entry;
    root* subvol;
    uint64_t folder;
    uint64_t index;
    uint64_t inode;
    uint16_t name_len;
    char name[1];
} replay_removal;

typedef struct {
    LIST_ENTRY items; // all files' items, in log order
    LIST_ENTRY removals;
    LIST_ENTRY csums;
    LIST_ENTRY blocks; // replay_extents, the log's own blocks
    LIST_ENTRY extents;
} replay;

static void free_replay_list(LIST_ENTRY* list) {
    while (!IsListEmpty(list)) {
        ExFreePool(RemoveHeadList(list)); // list_entry is the first member in both
    }
}

static root* new_log_root(uint64_t id, uint64_t address, uint64_t generation) {
    root* r = ExAllocatePoolWithTag(PagedPool, sizeof(root), ALLOC_TAG);

    if (!r)
        return NULL;

    RtlZeroMemory(r, sizeof(root));
    r->id = id;
    r->treeholder.address = r->committed_address = address;
    r->treeholder.generation = r->committed_generation = generation;
    InitializeListHead(&r->fcbs);

    r->nonpaged = ExAllocatePoolWithTag(NonPagedPool, sizeof(root_nonpaged), ALLOC_TAG);
    if (!r->nonpaged) {
        ExFreePool(r);
        return NULL;
    }

    ExInitializeResourceLite(&r->nonpaged->load_tree_lock);

    return r;
}

static NTSTATUS add_replay_extent(LIST_ENTRY* list, uint64_t address, uint64_t length, root* subvol, uint64_t inode, replay_extent** pre) {
    replay_extent* re = ExAllocatePoolWithTag(PagedPool, sizeof(replay_extent), ALLOC_TAG);

    if (!re)
        return STATUS_INSUFFICIENT_RESOURCES;

    re->address = address;
    re->length = length;
    re->subvol = subvol;
    re->inode = inode;
    re->c = NULL;
    re->known = re->several = false;
    InsertTailList(list, &re->list_entry);

    if (pre)
        *pre = re;

    return STATUS_SUCCESS;
}

static NTSTATUS add_replay_item(LIST_ENTRY* list, root* subvol, const tree_data* td) {
    replay_item* ri = ExAllocatePoolWithTag(PagedPool, offsetof(replay_item, data) + max(td->size, 1), ALLOC_TAG);

    if (!ri)
        return STATUS_INSUFFICIENT_RESOURCES;

    ri->subvol = subvol;
    ri->new_file = false;
    ri->new_name = false;
    ri->key = td->key;
    ri->size = td->size;

    if (td->size > 0)
        RtlCopyMemory(ri->data, td->data, td->size);

    InsertTailList(list, &ri->list_entry);

    return STATUS_SUCCESS;
}

// Copies the items of one of the log's trees, and records the addresses of its blocks. subvol is NULL for the
// tree containing the roots.
static NTSTATUS read_log_tree(device_extension* Vcb, uint64_t address, root* subvol, LIST_ENTRY* items, replay* rp, PIRP Irp) {
    struct btrfs_key searchkey = { 0, 0, 0 };
    root* r = new_log_root(BTRFS_TREE_LOG_OBJECTID, address, Vcb->superblock.generation);
    traverse_ptr tp;
    NTSTATUS Status;
    bool end = false;
    LIST_ENTRY* le;

    if (!r)
        return STATUS_INSUFFICIENT_RESOURCES;

    Status = find_item(Vcb, r, &tp, &searchkey, false, Irp);

    while (NT_SUCCESS(Status) && !end) {
        if (!subvol)
            Status = add_replay_item(items, NULL, tp.item);
        else
            Status = add_replay_item(tp.item->key.objectid == BTRFS_EXTENT_CSUM_OBJECTID ? &rp->csums : items, subvol, tp.item);

        if (NT_SUCCESS(Status))
            Status = advance_item(Vcb, &tp, &end, Irp);
    }

    if (Status == STATUS_NOT_FOUND) // empty
        Status = STATUS_SUCCESS;

    le = Vcb->trees.Flink;
    while (le != &Vcb->trees && NT_SUCCESS(Status)) {
        tree* t = CONTAINING_RECORD(le, tree, list_entry);

        if (t->root != r) {
            le = le->Flink;
            continue;
        }

        if (t->header.owner != BTRFS_TREE_LOG_OBJECTID) {
            WARN("block at %I64x doesn't belong to the log\n", t->header.bytenr);
            Status = STATUS_NOT_SUPPORTED;
        } else
            Status = add_replay_extent(&rp->blocks, t->header.bytenr, Vcb->superblock.nodesize, NULL, 0, NULL);

        le = le->Flink;
    }

    free_trees_root(Vcb, r);
    ExDeleteResourceLite(&r->nonpaged->load_tree_lock);
    ExFreePool(r->nonpaged);
    ExFreePool(r);

    return Status;
}

static root* find_root(device_extension* Vcb, uint64_t id) {
    LIST_ENTRY* le;

    le = Vcb->roots.Flink;
    while (le != &Vcb->roots) {
        root* r = CONTAINING_RECORD(le, root, list_entry);

        if (r->id == id)
            return r;

        le = le->Flink;
    }

    return NULL;
}

static NTSTATUS read_log(device_extension* Vcb, replay* rp, PIRP Irp) {
    LIST_ENTRY trees;
    NTSTATUS Status;
    LIST_ENTRY* le;

    InitializeListHead(&trees);

    Status = read_log_tree(Vcb, Vcb->superblock.log_root, NULL, &trees, rp, Irp);

    le = trees.Flink;
    while (le != &trees && NT_SUCCESS(Status)) {
        replay_item* ri = CONTAINING_RECORD(le, replay_item, list_entry);
        root* subvol;

        if (ri->key.objectid != BTRFS_TREE_LOG_OBJECTID || ri->key.type != BTRFS_ROOT_ITEM_KEY ||
            ri->size < offsetof(struct btrfs_root_item, generation_v2) ||
            (ri->key.offset != BTRFS_FS_TREE_OBJECTID && (ri->key.offset < 0x100 || ri->key.offset & 0xf000000000000000))) {
            Status = STATUS_NOT_SUPPORTED;
            break;
        }

        subvol = find_root(Vcb, ri->key.offset);

        if (!subvol) {
            WARN("log has changes to subvolume %I64x, which doesn't exist\n", ri->key.offset);
            Status = STATUS_NOT_SUPPORTED;
            break;
        }

        Status = read_log_tree(Vcb, ((struct btrfs_root_item*)ri->data)->bytenr, subvol, &rp->items, rp, Irp);

        le = le->Flink;
    }

    free_replay_list(&trees);

    return Status;
}

// Looks up key in the last commit. If it doesn't exist, td is set to NULL and we return STATUS_SUCCESS.
static NTSTATUS find_exact(device_extension* Vcb, root* r, const struct btrfs_key* key, tree_data** td, PIRP Irp) {
    traverse_ptr tp;
    NTSTATUS Status = find_item(Vcb, r, &tp, key, false, Irp);

    *td = NULL;

    if (Status == STATUS_NOT_FOUND)
        return STATUS_SUCCESS;

    if (NT_SUCCESS(Status) && keycmp(tp.item->key, (*key)) == 0)
        *td = tp.item;

    return Status;
}

static bool is_free_space(chunk* c, uint64_t address, uint64_t length) {
    space* s = find_space(&c->space, address);

    return s && s->address <= address && s->address + s->size >= address + length;
}

// Works out whether an extent in the log is one that the last commit already has, or free space, in which
// case we allocate it here so that nothing else can. If it's neither, the log doesn't belong to this volume.
static NTSTATUS claim_replay_extent(device_extension* Vcb, replay_extent* re, bool data, PIRP Irp) {
    struct btrfs_key key;
    tree_data* td = NULL;
    NTSTATUS Status = STATUS_SUCCESS;

    key.objectid = re->address;
    key.type = BTRFS_EXTENT_ITEM_KEY;
    key.offset = re->length;

    re->c = get_chunk_from_address(Vcb, re->address);

    if (!re->c || re->length == 0 || re->address + re->length < re->address ||
        re->address + re->length > re->c->offset + re->c->chunk_item->length ||
        !(re->c->chunk_item->type & (data ? BTRFS_BLOCK_GROUP_DATA : BTRFS_BLOCK_GROUP_METADATA)))
        return STATUS_NOT_SUPPORTED;

    if (data) {
        Status = find_exact(Vcb, Vcb->extent_root, &key, &td, Irp);
        if (!NT_SUCCESS(Status))
            return Status;

        re->known = td != NULL;

        if (re->known)
            return STATUS_SUCCESS;
    }

    acquire_chunk_lock(re->c, Vcb);

    if (!re->c->cache_loaded)
        Status = load_cache_chunk(Vcb, re->c, NULL);

    if (NT_SUCCESS(Status)) {
        if (!is_free_space(re->c, re->address, re->length)) {
            WARN("log uses %I64x bytes at %I64x, which aren't free\n", re->length, re->address);
            Status = STATUS_NOT_SUPPORTED;
        } else
            Status = space_list_subtract(re->c, re->address, re->length, NULL);
    }

    if (NT_SUCCESS(Status) && data)
        re->c->used += re->length;

    release_chunk_lock(re->c, Vcb);

    return Status;
}

static replay_extent* find_replay_extent(replay* rp, uint64_t address, uint64_t length) {
    LIST_ENTRY* le;

    le = rp->extents.Flink;
    while (le != &rp->extents) {
        replay_extent* re = CONTAINING_RECORD(le, replay_extent, list_entry);

        if (re->address == address && re->length == length)
            return re;

        le = le->Flink;
    }

    return NULL;
}

// Gets the checksums for this many sectors. found is set to false if the log doesn't have all of them.
static NTSTATUS get_replay_csums(device_extension* Vcb, replay* rp, uint64_t address, uint64_t sectors, void** pcsum, bool* found) {
    uint64_t have = 0;
    uint8_t* csum = ExAllocatePoolWithTag(PagedPool, (SIZE_T)(sectors * Vcb->csum_size), ALLOC_TAG);

    *pcsum = NULL;
    *found = false;

    if (!csum)
        return STATUS_INSUFFICIENT_RESOURCES;

    while (have < sectors) {
        uint64_t at = address + (have << Vcb->sector_shift), n = 0;
        LIST_ENTRY* le;

        le = rp->csums.Flink;
        while (le != &rp->csums) {
            replay_item* ri = CONTAINING_RECORD(le, replay_item, list_entry);
            uint64_t num = ri->size / Vcb->csum_size, first;

            if (ri->key.type != BTRFS_EXTENT_CSUM_KEY || ri->key.offset > at || ri->key.offset + (num << Vcb->sector_shift) <= at) {
                le = le->Flink;
                continue;
            }

            first = (at - ri->key.offset) >> Vcb->sector_shift;
            n = min(num - first, sectors - have);
            RtlCopyMemory(csum + (have * Vcb->csum_size), ri->data + (first * Vcb->csum_size), (SIZE_T)(n * Vcb->csum_size));
            break;

            le = le->Flink;
        }

        if (n == 0) {
            ExFreePool(csum);
            return STATUS_SUCCESS;
        }

        have += n;
    }

    *pcsum = csum;
    *found = true;

    return STATUS_SUCCESS;
}

static bool data_has_csums(const struct btrfs_inode_item* ii, const struct btrfs_file_extent_item* ed) {
    return !(ii->flags & BTRFS_INODE_NODATASUM) && ed->type == BTRFS_FILE_EXTENT_REG && ed->disk_num_bytes != 0;
}

// Whether a directory's DIR_ITEM contains the name. Names with the same hash are stored one after the other.
static bool has_name(const tree_data* td, const char* name, uint16_t name_len) {
    const uint8_t* p = td->data;
    uint32_t left = td->size;

    while (left >= sizeof(struct btrfs_dir_item)) {
        const struct btrfs_dir_item* di = (const struct btrfs_dir_item*)p;
        uint32_t size = (uint32_t)sizeof(struct btrfs_dir_item) + di->name_len + di->data_len;

        if (size > left)
            return true; // the item is damaged, so don't add anything to it

        if (di->name_len == name_len && RtlCompareMemory(&di[1], name, name_len) == name_len)
            return true;

        p += size;
        left -= size;
    }

    return left > 0;
}

static replay_removal* find_removal(const replay* rp, const root* subvol, uint64_t inode) {
    LIST_ENTRY* le;

    le = rp->removals.Flink;
    while (le != &rp->removals) {
        replay_removal* rr = CONTAINING_RECORD(le, replay_removal, list_entry);

        if (rr->subvol == subvol && rr->inode == inode)
            return rr;

        le = le->Flink;
    }

    return NULL;
}

static bool is_index_removed(const replay* rp, const root* subvol, uint64_t folder, uint64_t index) {
    LIST_ENTRY* le;

    le = rp->removals.Flink;
    while (le != &rp->removals) {
        const replay_removal* rr = CONTAINING_RECORD(le, replay_removal, list_entry);

        if (rr->subvol == subvol && rr->folder == folder && rr->index == index)
            return true;

        le = le->Flink;
    }

    return false;
}

static bool is_name_removed(const replay* rp, const root* subvol, uint64_t folder, const char* name, uint16_t name_len) {
    LIST_ENTRY* le;

    le = rp->removals.Flink;
    while (le != &rp->removals) {
        const replay_removal* rr = CONTAINING_RECORD(le, replay_removal, list_entry);

        if (rr->subvol == subvol && rr->folder == folder && rr->name_len == name_len && RtlCompareMemory(rr->name, name, name_len) == name_len)
            return true;

        le = le->Flink;
    }

    return false;
}

// Notes that a name is to be removed. td is its DIR_INDEX item. We only know how to do this for ordinary files
// that don't have any other names.
static NTSTATUS add_removal(device_extension* Vcb, replay* rp, root* subvol, const tree_data* td, PIRP Irp) {
    const struct btrfs_dir_item* di = (const struct btrfs_dir_item*)td->data;
    struct btrfs_key key;
    const struct btrfs_inode_item* ii;
    const struct btrfs_inode_ref* ref;
    replay_removal* rr;
    tree_data* td2;
    NTSTATUS Status;

    if (td->size < sizeof(struct btrfs_dir_item) || di->name_len == 0 || di->name_len > MAX_NAME_LEN ||
        td->size != sizeof(struct btrfs_dir_item) + di->name_len || di->location.type != BTRFS_INODE_ITEM_KEY || di->type != BTRFS_FT_REG_FILE)
        return STATUS_NOT_SUPPORTED;

    rr = ExAllocatePoolWithTag(PagedPool, offsetof(replay_removal, name) + di->name_len, ALLOC_TAG);
    if (!rr)
        return STATUS_INSUFFICIENT_RESOURCES;

    rr->subvol = subvol;
    rr->folder = td->key.objectid;
    rr->index = td->key.offset;
    rr->inode = di->location.objectid;
    rr->name_len = di->name_len;
    RtlCopyMemory(rr->name, &di[1], di->name_len);

    // td might be gone after the next lookup
    key.objectid = rr->inode;
    key.type = BTRFS_INODE_ITEM_KEY;
    key.offset = 0;

    Status = find_exact(Vcb, subvol, &key, &td2, Irp);

    if (NT_SUCCESS(Status)) {
        ii = td2 ? (const struct btrfs_inode_item*)td2->data : NULL;

        if (!ii || td2->size < sizeof(struct btrfs_inode_item) || (ii->mode & __S_IFMT) != __S_IFREG || ii->nlink != 1 ||
            find_removal(rp, subvol, rr->inode))
            Status = STATUS_NOT_SUPPORTED;
    }

    if (NT_SUCCESS(Status)) {
        key.type = BTRFS_INODE_REF_KEY;
        key.offset = rr->folder;

        Status = find_exact(Vcb, subvol, &key, &td2, Irp);
    }

    if (NT_SUCCESS(Status)) {
        ref = td2 ? (const struct btrfs_inode_ref*)td2->data : NULL;

        if (!ref || td2->size != sizeof(struct btrfs_inode_ref) + rr->name_len || ref->index != rr->index || ref->name_len != rr->name_len ||
            RtlCompareMemory(&ref[1], rr->name, rr->name_len) != rr->name_len)
            Status = STATUS_NOT_SUPPORTED;
    }

    if (!NT_SUCCESS(Status)) {
        ExFreePool(rr);
        return Status;
    }

    InsertTailList(&rp->removals, &rr->list_entry);

    return STATUS_SUCCESS;
}

// Finds the names in the last commit within the ranges that the log has for directories. We don't replay logs
// containing DIR_INDEX items, so none of these exist any more, or they are the old names of renamed files.
static NTSTATUS find_removals(device_extension* Vcb, replay* rp, PIRP Irp) {
    LIST_ENTRY* le;

    le = rp->items.Flink;
    while (le != &rp->items) {
        const replay_item* ri = CONTAINING_RECORD(le, replay_item, list_entry);
        struct btrfs_key key;
        uint64_t last;

        le = le->Flink;

        if (ri->key.type != BTRFS_DIR_LOG_INDEX_KEY)
            continue;

        if (ri->size != sizeof(uint64_t))
            return STATUS_NOT_SUPPORTED;

        last = *(const uint64_t*)ri->data;
        key.objectid = ri->key.objectid;
        key.type = BTRFS_DIR_INDEX_KEY;
        key.offset = ri->key.offset;

        while (key.offset <= last) {
            traverse_ptr tp;
            NTSTATUS Status = find_item(Vcb, ri->subvol, &tp, &key, false, Irp);
            bool end = false;

            // this can also find the item before the one we're looking for
            while (NT_SUCCESS(Status) && !end && keycmp(tp.item->key, key) == -1) {
                Status = advance_item(Vcb, &tp, &end, Irp);
            }

            if (!NT_SUCCESS(Status))
                return Status;

            if (end || tp.item->key.objectid != key.objectid || tp.item->key.type != key.type || tp.item->key.offset > last)
                break;

            key.offset = tp.item->key.offset;

            Status = add_removal(Vcb, rp, ri->subvol, tp.item, Irp);
            if (!NT_SUCCESS(Status))
                return Status;

            if (key.offset == UINT64_MAX)
                break;

            key.offset++;
        }
    }

    return STATUS_SUCCESS;
}

// Counts the xattrs of a file or directory in the last commit.
static NTSTATUS count_xattr_items(device_extension* Vcb, root* subvol, uint64_t inode, unsigned int* num, PIRP Irp) {
    struct btrfs_key key = { inode, BTRFS_XATTR_ITEM_KEY, 0 };
    traverse_ptr tp;
    bool end = false;
    NTSTATUS Status;

    *num = 0;

    Status = find_item(Vcb, subvol, &tp, &key, false, Irp);

    while (NT_SUCCESS(Status) && !end) {
        if (tp.item->key.objectid == inode && tp.item->key.type == BTRFS_XATTR_ITEM_KEY)
            (*num)++;
        else if (keycmp(tp.item->key, key) == 1)
            break;

        Status = advance_item(Vcb, &tp, &end, Irp);
    }

    return Status;
}

// Whether a file's name can be created, i.e. whether its directory exists and doesn't already have that name.
static NTSTATUS check_new_name(device_extension* Vcb, replay* rp, const replay_item* ri, PIRP Irp) {
    const struct btrfs_inode_ref* ref = (const struct btrfs_inode_ref*)ri->data;
    struct btrfs_key folder;
    struct btrfs_key key = { ri->key.offset, BTRFS_DIR_INDEX_KEY, 0 };
    ULONG length;
    tree_data* td;
    NTSTATUS Status;
    LIST_ENTRY* le;

    folder.objectid = ri->key.offset;
    folder.type = BTRFS_INODE_ITEM_KEY;
    folder.offset = 0;

    if (ri->size <= sizeof(struct btrfs_inode_ref) || ref->name_len == 0 || ri->size != sizeof(struct btrfs_inode_ref) + ref->name_len ||
        ref->name_len > MAX_NAME_LEN || ref->index < 2 || !NT_SUCCESS(utf8_to_utf16(NULL, 0, &length, (char*)&ref[1], ref->name_len)) ||
        length == 0)
        return STATUS_NOT_SUPPORTED;

    Status = find_exact(Vcb, ri->subvol, &folder, &td, Irp);
    if (!NT_SUCCESS(Status))
        return Status;

    if (!td || td->size < sizeof(struct btrfs_inode_item) || (((struct btrfs_inode_item*)td->data)->mode & __S_IFMT) != __S_IFDIR)
        return STATUS_NOT_SUPPORTED;

    key.offset = ref->index;

    Status = find_exact(Vcb, ri->subvol, &key, &td, Irp);
    if (!NT_SUCCESS(Status))
        return Status;

    if (td && !is_index_removed(rp, ri->subvol, ri->key.offset, ref->index))
        return STATUS_NOT_SUPPORTED;

    key.type = BTRFS_DIR_ITEM_KEY;
    key.offset = calc_crc32c(0xfffffffe, (uint8_t*)&ref[1], ref->name_len);

    Status = find_exact(Vcb, ri->subvol, &key, &td, Irp);
    if (!NT_SUCCESS(Status))
        return Status;

    if (td && has_name(td, (const char*)&ref[1], ref->name_len) && !is_name_removed(rp, ri->subvol, ri->key.offset, (const char*)&ref[1], ref->name_len))
        return STATUS_NOT_SUPPORTED;

    le = rp->items.Flink;
    while (le != &ri->list_entry) {
        const replay_item* ri2 = CONTAINING_RECORD(le, replay_item, list_entry);
        const struct btrfs_inode_ref* ref2 = (const struct btrfs_inode_ref*)ri2->data;

        if (ri2->key.type == BTRFS_INODE_REF_KEY && ri2->subvol == ri->subvol && ri2->key.offset == ri->key.offset &&
            (ref2->index == ref->index || (ref2->name_len == ref->name_len && RtlCompareMemory(&ref2[1], &ref[1], ref->name_len) == ref->name_len)))
            return STATUS_NOT_SUPPORTED;

        le = le->Flink;
    }

    return STATUS_SUCCESS;
}

static NTSTATUS check_logged_inode(device_extension* Vcb, replay_item* ri, PIRP Irp) {
    const struct btrfs_inode_item* ii = (const struct btrfs_inode_item*)ri->data;
    const struct btrfs_inode_item* old;
    tree_data* td;
    NTSTATUS Status;

    if (ri->size < sizeof(struct btrfs_inode_item))
        return STATUS_NOT_SUPPORTED;

    Status = find_exact(Vcb, ri->subvol, &ri->key, &td, Irp);
    if (!NT_SUCCESS(Status))
        return Status;

    if (!td) { // its name has to be in the log as well, see check_log
        ri->new_file = true;

        return (ii->mode & __S_IFMT) == __S_IFREG && ii->nlink == 1 && ri->key.offset == 0 && ri->key.objectid > BTRFS_FIRST_FREE_OBJECTID &&
               ri->key.objectid <= BTRFS_LAST_FREE_OBJECTID ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED;
    }

    if (td->size < sizeof(struct btrfs_inode_item))
        return STATUS_NOT_SUPPORTED;

    old = (const struct btrfs_inode_item*)td->data;

    if (ii->mode != old->mode || ii->uid != old->uid || ii->gid != old->gid || ii->nlink != old->nlink || ii->nlink == 0 ||
        ii->generation != old->generation)
        return STATUS_NOT_SUPPORTED;

    if ((ii->mode & __S_IFMT) == __S_IFDIR)
        return STATUS_SUCCESS;

    // if a file has got shorter, there might be extents past its end that the log doesn't mention
    if ((ii->mode & __S_IFMT) != __S_IFREG || ii->size < old->size)
        return STATUS_NOT_SUPPORTED;

    return STATUS_SUCCESS;
}

static NTSTATUS check_logged_extent(device_extension* Vcb, replay* rp, replay_item* ri, const struct btrfs_inode_item* ii, uint64_t from) {
    const struct btrfs_file_extent_item* ed = (const struct btrfs_file_extent_item*)ri->data;
    uint32_t mask = Vcb->superblock.sectorsize - 1;
    uint64_t in_extent;
    replay_extent* re;
    NTSTATUS Status;

    if (ri->size != sizeof(struct btrfs_file_extent_item) || (ed->type != BTRFS_FILE_EXTENT_REG && ed->type != BTRFS_FILE_EXTENT_PREALLOC) ||
        ed->encryption != 0 || ed->other_encoding != 0 || ed->compression > BTRFS_COMPRESS_ZSTD)
        return STATUS_NOT_SUPPORTED;

    if (ed->num_bytes == 0 || ri->key.offset < from || ri->key.offset & mask || ed->num_bytes & mask ||
        ri->key.offset + ed->num_bytes < ri->key.offset)
        return STATUS_NOT_SUPPORTED;

    if (ed->disk_num_bytes == 0)
        return STATUS_SUCCESS;

    in_extent = ed->compression == BTRFS_COMPRESS_NONE ? ed->disk_num_bytes : ed->ram_bytes;

    if (ed->disk_bytenr & mask || ed->disk_num_bytes & mask || ed->offset & mask || ed->offset + ed->num_bytes < ed->offset ||
        ed->offset + ed->num_bytes > in_extent)
        return STATUS_NOT_SUPPORTED;

    re = find_replay_extent(rp, ed->disk_bytenr, ed->disk_num_bytes);

    if (!re) {
        Status = add_replay_extent(&rp->extents, ed->disk_bytenr, ed->disk_num_bytes, ri->subvol, ri->key.objectid, &re);
        if (!NT_SUCCESS(Status))
            return Status;
    } else if (re->inode != ri->key.objectid || re->subvol != ri->subvol)
        re->several = true;

    UNUSED(ii);

    return STATUS_SUCCESS;
}

static bool is_whole_inline_file(const replay_item* ri, const struct btrfs_inode_item* ii) {
    const struct btrfs_file_extent_item* ed = (const struct btrfs_file_extent_item*)ri->data;

    return ri->size > offsetof(struct btrfs_file_extent_item, disk_bytenr) && ed->type == BTRFS_FILE_EXTENT_INLINE && ri->key.offset == 0 &&
           ed->encryption == 0 && ed->other_encoding == 0 && ed->compression <= BTRFS_COMPRESS_ZSTD && ed->ram_bytes >= ii->size &&
           (ed->compression != BTRFS_COMPRESS_NONE || ri->size - offsetof(struct btrfs_file_extent_item, disk_bytenr) == ed->ram_bytes);
}

static bool is_folder(const replay_item* inode) {
    return (((const struct btrfs_inode_item*)inode->data)->mode & __S_IFMT) == __S_IFDIR;
}

// Called after the last item of an inode. The number of names is without those that the last commit has too.
static NTSTATUS check_whole_inode(device_extension* Vcb, const replay* rp, const replay_item* inode, unsigned int names, unsigned int xattrs, PIRP Irp) {
    unsigned int num;
    NTSTATUS Status;

    if (inode->new_file)
        return names == 1 ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED;

    if (names != (find_removal(rp, inode->subvol, inode->key.objectid) ? 1u : 0u))
        return STATUS_NOT_SUPPORTED;

    // the log always has all xattrs, so if there are fewer now some have been removed
    Status = count_xattr_items(Vcb, inode->subvol, inode->key.objectid, &num, Irp);
    if (!NT_SUCCESS(Status))
        return Status;

    return num == xattrs ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED;
}

static NTSTATUS check_log(device_extension* Vcb, replay* rp, PIRP Irp) {
    replay_item* inode = NULL;
    uint64_t from = 0;
    unsigned int names = 0, xattrs = 0;
    NTSTATUS Status;
    LIST_ENTRY* le;

    Status = find_removals(Vcb, rp, Irp);
    if (!NT_SUCCESS(Status)) {
        WARN("find_removals returned %08lx\n", Status);
        return Status;
    }

    le = rp->items.Flink;
    while (le != &rp->items) {
        replay_item* ri = CONTAINING_RECORD(le, replay_item, list_entry);

        if (ri->key.type == BTRFS_INODE_ITEM_KEY) {
            Status = inode ? check_whole_inode(Vcb, rp, inode, names, xattrs, Irp) : STATUS_SUCCESS;

            if (NT_SUCCESS(Status))
                Status = check_logged_inode(Vcb, ri, Irp);

            inode = ri;
            from = 0;
            names = xattrs = 0;
        } else if (!inode || inode->subvol != ri->subvol || inode->key.objectid != ri->key.objectid)
            Status = STATUS_NOT_SUPPORTED;
        else if (ri->key.type == BTRFS_INODE_REF_KEY && (inode->new_file || find_removal(rp, ri->subvol, ri->key.objectid))) {
            Status = check_new_name(Vcb, rp, ri, Irp);
            ri->new_name = !inode->new_file;
            names++;
        } else if (inode->new_file && ri->key.type == BTRFS_XATTR_ITEM_KEY)
            Status = STATUS_SUCCESS; // already validated by check_tree_item
        else if (inode->new_file && ri->key.type == BTRFS_EXTENT_DATA_KEY && from == 0 &&
                 is_whole_inline_file(ri, (struct btrfs_inode_item*)inode->data)) {
            Status = STATUS_SUCCESS;
            from = UINT64_MAX;
        } else if (!inode->new_file && (ri->key.type == BTRFS_INODE_REF_KEY || ri->key.type == BTRFS_INODE_EXTREF_KEY || ri->key.type == BTRFS_XATTR_ITEM_KEY)) {
            tree_data* td;

            // These are always logged along with the inode. They are fine if the last commit has the same ones.
            Status = find_exact(Vcb, ri->subvol, &ri->key, &td, Irp);

            if (NT_SUCCESS(Status) && (!td || td->size != ri->size || RtlCompareMemory(td->data, ri->data, ri->size) != ri->size))
                Status = STATUS_NOT_SUPPORTED;

            if (ri->key.type == BTRFS_XATTR_ITEM_KEY)
                xattrs++;
        } else if (is_folder(inode))
            Status = ri->key.type == BTRFS_DIR_LOG_INDEX_KEY ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED; // see find_removals
        else if (ri->key.type == BTRFS_EXTENT_DATA_KEY) {
            Status = check_logged_extent(Vcb, rp, ri, (struct btrfs_inode_item*)inode->data, from);

            if (NT_SUCCESS(Status))
                from = ri->key.offset + ((struct btrfs_file_extent_item*)ri->data)->num_bytes;
        } else
            Status = STATUS_NOT_SUPPORTED;

        if (!NT_SUCCESS(Status)) {
            WARN("(%I64x,%x,%I64x) of subvolume %I64x in the log: %08lx\n", ri->key.objectid, ri->key.type, ri->key.offset,
                 ri->subvol->id, Status);
            return Status;
        }

        le = le->Flink;
    }

    return inode ? check_whole_inode(Vcb, rp, inode, names, xattrs, Irp) : STATUS_SUCCESS;
}

// Allocates the space used by the log, and checks that there are checksums for all new data.
static NTSTATUS claim_log(device_extension* Vcb, replay* rp, PIRP Irp) {
    replay_item* inode = NULL;
    NTSTATUS Status;
    LIST_ENTRY* le;

    le = rp->blocks.Flink;
    while (le != &rp->blocks) {
        replay_extent* re = CONTAINING_RECORD(le, replay_extent, list_entry);

        Status = claim_replay_extent(Vcb, re, false, Irp);
        if (!NT_SUCCESS(Status))
            return Status;

        Status = note_log_space(Vcb, re->address);
        if (!NT_SUCCESS(Status))
            return Status;

        le = le->Flink;
    }

    le = rp->extents.Flink;
    while (le != &rp->extents) {
        Status = claim_replay_extent(Vcb, CONTAINING_RECORD(le, replay_extent, list_entry), true, Irp);
        if (!NT_SUCCESS(Status))
            return Status;

        le = le->Flink;
    }

    le = rp->items.Flink;
    while (le != &rp->items) {
        replay_item* ri = CONTAINING_RECORD(le, replay_item, list_entry);
        struct btrfs_file_extent_item* ed = (struct btrfs_file_extent_item*)ri->data;
        bool plain, found;
        void* csum;

        if (ri->key.type == BTRFS_INODE_ITEM_KEY)
            inode = ri;

        if (ri->key.type != BTRFS_EXTENT_DATA_KEY || !data_has_csums((struct btrfs_inode_item*)inode->data, ed) ||
            find_replay_extent(rp, ed->disk_bytenr, ed->disk_num_bytes)->known) {
            le = le->Flink;
            continue;
        }

        plain = ed->compression == BTRFS_COMPRESS_NONE;

        Status = get_replay_csums(Vcb, rp, ed->disk_bytenr + (plain ? ed->offset : 0),
                                  (plain ? ed->num_bytes : ed->disk_num_bytes) >> Vcb->sector_shift, &csum, &found);
        if (!NT_SUCCESS(Status))
            return Status;

        if (!found) {
            WARN("log has no checksums for %I64x\n", ed->disk_bytenr);
            return STATUS_NOT_SUPPORTED;
        }

        ExFreePool(csum);

        le = le->Flink;
    }

    return STATUS_SUCCESS;
}

static NTSTATUS replay_extent_item(device_extension* Vcb, replay* rp, fcb* fcb, replay_item* ri, const struct btrfs_inode_item* ii, PIRP Irp) {
    struct btrfs_file_extent_item* ed = (struct btrfs_file_extent_item*)ri->data;
    bool plain = ed->compression == BTRFS_COMPRESS_NONE, no_csum = ii->flags & BTRFS_INODE_NODATASUM, found;
    replay_extent* re;
    void* csum = NULL;
    NTSTATUS Status;

    if (ed->disk_num_bytes == 0) {
        Status = excise_extents(Vcb, fcb, ri->key.offset, ri->key.offset + ed->num_bytes, Irp, NULL);
        return Status; // anything missing is a hole
    }

    re = find_replay_extent(rp, ed->disk_bytenr, ed->disk_num_bytes);

    if (data_has_csums(ii, ed)) {
        // if the last commit has the extent, its checksums might already be in the checksum tree
        Status = get_replay_csums(Vcb, rp, ed->disk_bytenr + (plain ? ed->offset : 0),
                                  (plain ? ed->num_bytes : ed->disk_num_bytes) >> Vcb->sector_shift, &csum, &found);
        if (!NT_SUCCESS(Status))
            return Status;
    }

    // Add this reference first, as the old extent might be the same one, partially overwritten since.
    if (re->known)
        Status = update_changed_extent_ref(Vcb, re->c, ed->disk_bytenr, ed->disk_num_bytes, fcb->subvol->id, fcb->inode,
                                           ri->key.offset - ed->offset, 1, no_csum, false, Irp, NULL);
    else {
        ExAcquireResourceExclusiveLite(&re->c->changed_extents_lock, true);
        Status = add_changed_extent_ref(re->c, ed->disk_bytenr, ed->disk_num_bytes, fcb->subvol->id, fcb->inode,
                                        ri->key.offset - ed->offset, 1, no_csum, NULL);
        ExReleaseResourceLite(&re->c->changed_extents_lock);
    }

    if (NT_SUCCESS(Status))
        Status = excise_extents(Vcb, fcb, ri->key.offset, ri->key.offset + ed->num_bytes, Irp, NULL);

    if (NT_SUCCESS(Status))
        Status = add_extent_to_fcb(fcb, ri->key.offset, ed, sizeof(struct btrfs_file_extent_item), !re->known && !re->several, csum, NULL);

    if (!NT_SUCCESS(Status) && csum)
        ExFreePool(csum);

    return Status;
}

static NTSTATUS insert_copy(device_extension* Vcb, root* r, uint64_t inode, uint8_t type, uint64_t offset, const void* data, uint32_t size, PIRP Irp) {
    void* copy = ExAllocatePoolWithTag(PagedPool, size, ALLOC_TAG);
    NTSTATUS Status;

    if (!copy)
        return STATUS_INSUFFICIENT_RESOURCES;

    RtlCopyMemory(copy, data, size);

    Status = insert_tree_item(Vcb, r, inode, type, offset, copy, (uint16_t)size, NULL, Irp);
    if (!NT_SUCCESS(Status))
        ExFreePool(copy);

    return Status;
}

static NTSTATUS delete_item(device_extension* Vcb, root* r, uint64_t inode, uint8_t type, uint64_t offset, PIRP Irp) {
    struct btrfs_key key = { inode, type, offset };
    traverse_ptr tp;
    NTSTATUS Status;

    Status = find_item(Vcb, r, &tp, &key, false, Irp);
    if (!NT_SUCCESS(Status))
        return Status;

    if (keycmp(tp.item->key, key) != 0)
        return STATUS_INTERNAL_ERROR;

    return delete_tree_item(Vcb, &tp);
}

// Removes a name from its directory's DIR_ITEM, which can also have other names with the same hash.
static NTSTATUS remove_dir_item_name(device_extension* Vcb, const replay_removal* rr, PIRP Irp) {
    struct btrfs_key key = { rr->folder, BTRFS_DIR_ITEM_KEY, calc_crc32c(0xfffffffe, (uint8_t*)rr->name, rr->name_len) };
    uint32_t at = 0, left, size;
    tree_data* td;
    uint8_t* data;
    NTSTATUS Status;

    Status = find_exact(Vcb, rr->subvol, &key, &td, Irp);
    if (!NT_SUCCESS(Status))
        return Status;

    if (!td)
        return STATUS_INTERNAL_ERROR;

    size = td->size;

    while (true) {
        const struct btrfs_dir_item* di = (const struct btrfs_dir_item*)(td->data + at);
        uint32_t length;

        if (size - at < sizeof(struct btrfs_dir_item))
            return STATUS_INTERNAL_ERROR;

        length = (uint32_t)sizeof(struct btrfs_dir_item) + di->name_len + di->data_len;

        if (length > size - at)
            return STATUS_INTERNAL_ERROR;

        if (di->name_len == rr->name_len && RtlCompareMemory(&di[1], rr->name, rr->name_len) == rr->name_len) {
            left = size - length;

            if (left == 0)
                return delete_item(Vcb, rr->subvol, key.objectid, key.type, key.offset, Irp);

            data = ExAllocatePoolWithTag(PagedPool, left, ALLOC_TAG);
            if (!data)
                return STATUS_INSUFFICIENT_RESOURCES;

            RtlCopyMemory(data, td->data, at);
            RtlCopyMemory(data + at, td->data + at + length, left - at);
            break;
        }

        at += length;
    }

    Status = delete_item(Vcb, rr->subvol, key.objectid, key.type, key.offset, Irp);

    if (NT_SUCCESS(Status))
        Status = insert_copy(Vcb, rr->subvol, key.objectid, key.type, key.offset, data, left, Irp);

    ExFreePool(data);

    return Status;
}

// Updates a directory's INODE_ITEM after a name was added or removed.
static void change_folder_size(fcb* folder, int32_t change) {
    ExAcquireResourceExclusiveLite(folder->Header.Resource, true);
    folder->inode_item.size += (int64_t)change * 2;
    folder->inode_item.transid = folder->Vcb->superblock.generation;
    folder->inode_item.sequence++;
    folder->inode_item_changed = true;
    mark_fcb_dirty(folder);
    ExReleaseResourceLite(folder->Header.Resource);
}

// Removes a name from the tree, and from the directory in memory.
static NTSTATUS replay_removed_name(device_extension* Vcb, const replay_removal* rr, PIRP Irp) {
    NTSTATUS Status;
    LIST_ENTRY* le;
    fcb* folder;

    // this loads the directory's names, so it has to come first
    ExAcquireResourceExclusiveLite(&Vcb->fcb_lock, true);
    Status = open_fcb(Vcb, rr->subvol, rr->folder, BTRFS_FT_DIR, NULL, false, NULL, &folder, PagedPool, Irp);
    ExReleaseResourceLite(&Vcb->fcb_lock);

    if (!NT_SUCCESS(Status))
        return Status;

    Status = remove_dir_item_name(Vcb, rr, Irp);

    if (NT_SUCCESS(Status))
        Status = delete_item(Vcb, rr->subvol, rr->folder, BTRFS_DIR_INDEX_KEY, rr->index, Irp);

    if (NT_SUCCESS(Status))
        Status = delete_item(Vcb, rr->subvol, rr->inode, BTRFS_INODE_REF_KEY, rr->folder, Irp);

    if (!NT_SUCCESS(Status)) {
        free_fcb(folder);
        return Status;
    }

    ExAcquireResourceExclusiveLite(&folder->nonpaged->dir_children_lock, true);

    le = folder->dir_children_index.Flink;
    while (le != &folder->dir_children_index) {
        dir_child* dc = CONTAINING_RECORD(le, dir_child, list_entry_index);

        if (dc->index == rr->index) {
            RemoveEntryList(&dc->list_entry_index);
            remove_dir_child_from_hash_lists(folder, dc);
            ExFreePool(dc->utf8.Buffer);
            ExFreePool(dc->name.Buffer);
            ExFreePool(dc->name_uc.Buffer);
            ExFreePool(dc);
            break;
        }

        le = le->Flink;
    }

    ExReleaseResourceLite(&folder->nonpaged->dir_children_lock);

    change_folder_size(folder, -(int32_t)rr->name_len);
    free_fcb(folder);

    return STATUS_SUCCESS;
}

// Deletes a file that has lost its only name.
static NTSTATUS replay_deletion(device_extension* Vcb, const replay_removal* rr, PIRP Irp) {
    NTSTATUS Status;
    uint64_t end;
    fcb* fcb;

    ExAcquireResourceExclusiveLite(&Vcb->fcb_lock, true);
    Status = open_fcb(Vcb, rr->subvol, rr->inode, BTRFS_FT_REG_FILE, NULL, false, NULL, &fcb, PagedPool, Irp);
    ExReleaseResourceLite(&Vcb->fcb_lock);

    if (!NT_SUCCESS(Status))
        return Status;

    ExAcquireResourceExclusiveLite(fcb->Header.Resource, true);

    end = fcb_extents_end(fcb);
    if (end > 0)
        Status = excise_extents(Vcb, fcb, 0, end, Irp, NULL);

    if (NT_SUCCESS(Status)) {
        fcb->inode_item.nlink = 0;
        fcb->deleted = true;
        mark_fcb_dirty(fcb);
    }

    ExReleaseResourceLite(fcb->Header.Resource);
    free_fcb(fcb);

    return Status;
}

// Deletes the files that have lost their name and don't have a new one. This has to come last, as new files
// can share extents with them.
static NTSTATUS replay_deletions(device_extension* Vcb, const replay* rp, PIRP Irp) {
    LIST_ENTRY* le;

    le = rp->removals.Flink;
    while (le != &rp->removals) {
        const replay_removal* rr = CONTAINING_RECORD(le, replay_removal, list_entry);
        bool renamed = false;
        LIST_ENTRY* le2;

        le2 = rp->items.Flink;
        while (le2 != &rp->items && !renamed) {
            const replay_item* ri = CONTAINING_RECORD(le2, replay_item, list_entry);

            renamed = ri->key.type == BTRFS_INODE_ITEM_KEY && ri->key.objectid == rr->inode && ri->subvol == rr->subvol;

            le2 = le2->Flink;
        }

        if (!renamed) {
            NTSTATUS Status = replay_deletion(Vcb, rr, Irp);

            if (!NT_SUCCESS(Status)) {
                ERR("could not delete inode %I64x (%08lx)\n", rr->inode, Status);
                return Status;
            }
        }

        le = le->Flink;
    }

    return STATUS_SUCCESS;
}

// Adds a file's name to its directory in the tree.
static NTSTATUS replay_name_items(device_extension* Vcb, const replay_item* ri, PIRP Irp) {
    const struct btrfs_inode_ref* ref = (const struct btrfs_inode_ref*)ri->data;
    struct btrfs_key key;
    uint32_t size = (uint32_t)sizeof(struct btrfs_dir_item) + ref->name_len;
    uint32_t before = 0;
    struct btrfs_dir_item* di;
    uint8_t* data;
    traverse_ptr tp;
    NTSTATUS Status;
    bool same_hash;

    key.objectid = ri->key.offset;
    key.type = BTRFS_DIR_ITEM_KEY;
    key.offset = calc_crc32c(0xfffffffe, (uint8_t*)&ref[1], ref->name_len);

    Status = find_item(Vcb, ri->subvol, &tp, &key, false, Irp);
    if (!NT_SUCCESS(Status))
        return Status;

    same_hash = keycmp(tp.item->key, key) == 0;

    if (same_hash)
        before = tp.item->size;

    if (before + size > body_size(Vcb) - sizeof(struct btrfs_item))
        return STATUS_NOT_SUPPORTED;

    data = ExAllocatePoolWithTag(PagedPool, before + size, ALLOC_TAG);
    if (!data)
        return STATUS_INSUFFICIENT_RESOURCES;

    if (same_hash)
        RtlCopyMemory(data, tp.item->data, before);

    di = (struct btrfs_dir_item*)(data + before);
    RtlZeroMemory(di, sizeof(struct btrfs_dir_item));
    di->location.objectid = ri->key.objectid;
    di->location.type = BTRFS_INODE_ITEM_KEY;
    di->transid = Vcb->superblock.generation;
    di->name_len = ref->name_len;
    di->type = BTRFS_FT_REG_FILE;
    RtlCopyMemory(&di[1], &ref[1], ref->name_len);

    Status = insert_copy(Vcb, ri->subvol, ri->key.offset, BTRFS_DIR_INDEX_KEY, ref->index, di, size, Irp);

    if (NT_SUCCESS(Status) && same_hash) {
        Status = find_item(Vcb, ri->subvol, &tp, &key, false, Irp); // the leaf might have changed

        if (NT_SUCCESS(Status))
            Status = delete_tree_item(Vcb, &tp);
    }

    if (NT_SUCCESS(Status))
        Status = insert_copy(Vcb, ri->subvol, ri->key.offset, BTRFS_DIR_ITEM_KEY, key.offset, data, before + size, Irp);

    ExFreePool(data);

    return Status;
}

// Adds the name to the directory in memory. The root is always loaded.
static NTSTATUS replay_name(device_extension* Vcb, const replay_item* ri, PIRP Irp) {
    const struct btrfs_inode_ref* ref = (const struct btrfs_inode_ref*)ri->data;
    ANSI_STRING utf8 = { ref->name_len, ref->name_len, (char*)&ref[1] };
    UNICODE_STRING name;
    LIST_ENTRY* place;
    NTSTATUS Status;
    ULONG length;
    dir_child* dc;
    fcb* folder;

    ExAcquireResourceExclusiveLite(&Vcb->fcb_lock, true);
    Status = open_fcb(Vcb, ri->subvol, ri->key.offset, BTRFS_FT_DIR, NULL, false, NULL, &folder, PagedPool, Irp);
    ExReleaseResourceLite(&Vcb->fcb_lock);

    if (!NT_SUCCESS(Status))
        return Status;

    Status = replay_name_items(Vcb, ri, Irp);
    if (!NT_SUCCESS(Status))
        goto end;

    Status = utf8_to_utf16(NULL, 0, &length, utf8.Buffer, utf8.Length);
    if (!NT_SUCCESS(Status))
        goto end;

    name.Length = name.MaximumLength = (USHORT)length;
    name.Buffer = ExAllocatePoolWithTag(PagedPool, length, ALLOC_TAG);
    if (!name.Buffer) {
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto end;
    }

    Status = utf8_to_utf16(name.Buffer, length, &length, utf8.Buffer, utf8.Length);

    if (NT_SUCCESS(Status))
        Status = add_dir_child(folder, ri->key.objectid, false, &utf8, &name, BTRFS_FT_REG_FILE, &dc, NULL);

    ExFreePool(name.Buffer);

    if (!NT_SUCCESS(Status))
        goto end;

    // it keeps its original index, rather than getting the next one
    ExAcquireResourceExclusiveLite(&folder->nonpaged->dir_children_lock, true);
    RemoveEntryList(&dc->list_entry_index);
    dc->index = ref->index;

    for (place = folder->dir_children_index.Blink; place != &folder->dir_children_index; place = place->Blink) {
        if (CONTAINING_RECORD(place, dir_child, list_entry_index)->index < dc->index)
            break;
    }

    InsertHeadList(place, &dc->list_entry_index);
    ExReleaseResourceLite(&folder->nonpaged->dir_children_lock);

    change_folder_size(folder, utf8.Length);

end:
    free_fcb(folder);

    return Status;
}

// Creates a new file, except for its regular extents, which replay_file adds.
static NTSTATUS replay_new_file(device_extension* Vcb, replay* rp, replay_item* inode, PIRP Irp) {
    root* r = inode->subvol;
    NTSTATUS Status;
    LIST_ENTRY* le;

    if ((uint64_t)r->lastinode < inode->key.objectid)
        r->lastinode = inode->key.objectid;

    Status = insert_copy(Vcb, r, inode->key.objectid, BTRFS_INODE_ITEM_KEY, 0, inode->data, inode->size, Irp);

    le = inode->list_entry.Flink;
    while (le != &rp->items && NT_SUCCESS(Status)) {
        replay_item* ri = CONTAINING_RECORD(le, replay_item, list_entry);

        if (ri->key.type == BTRFS_INODE_ITEM_KEY)
            break;

        if (ri->key.type == BTRFS_EXTENT_DATA_KEY && ((struct btrfs_file_extent_item*)ri->data)->type != BTRFS_FILE_EXTENT_INLINE) {
            le = le->Flink;
            continue;
        }

        Status = insert_copy(Vcb, r, ri->key.objectid, ri->key.type, ri->key.offset, ri->data, ri->size, Irp);

        if (NT_SUCCESS(Status) && ri->key.type == BTRFS_INODE_REF_KEY)
            Status = replay_name(Vcb, ri, Irp);

        le = le->Flink;
    }

    if (!NT_SUCCESS(Status))
        ERR("could not create new file %I64x (%08lx)\n", inode->key.objectid, Status);

    return Status;
}

// Gives a file that the last commit has its new name. The old one has already been removed.
static NTSTATUS replay_changed_name(device_extension* Vcb, const replay* rp, const replay_item* inode, PIRP Irp) {
    LIST_ENTRY* le;

    le = inode->list_entry.Flink;
    while (le != &rp->items) {
        const replay_item* ri = CONTAINING_RECORD(le, replay_item, list_entry);

        if (ri->key.type == BTRFS_INODE_ITEM_KEY)
            break;

        if (ri->new_name) {
            NTSTATUS Status = insert_copy(Vcb, ri->subvol, ri->key.objectid, ri->key.type, ri->key.offset, ri->data, ri->size, Irp);

            if (NT_SUCCESS(Status))
                Status = replay_name(Vcb, ri, Irp);

            return Status;
        }

        le = le->Flink;
    }

    return STATUS_SUCCESS;
}

static NTSTATUS replay_file(device_extension* Vcb, replay* rp, replay_item* inode, PIRP Irp) {
    const struct btrfs_inode_item* ii = (const struct btrfs_inode_item*)inode->data;
    NTSTATUS Status;
    fcb* fcb;
    LIST_ENTRY* le;

    ExAcquireResourceExclusiveLite(&Vcb->fcb_lock, true);
    Status = open_fcb(Vcb, inode->subvol, inode->key.objectid, BTRFS_FT_REG_FILE, NULL, false, NULL, &fcb, PagedPool, Irp);
    ExReleaseResourceLite(&Vcb->fcb_lock);

    if (!NT_SUCCESS(Status)) {
        ERR("open_fcb returned %08lx\n", Status);
        return Status;
    }

    ExAcquireResourceExclusiveLite(fcb->Header.Resource, true);

    le = inode->list_entry.Flink;
    while (le != &rp->items) {
        replay_item* ri = CONTAINING_RECORD(le, replay_item, list_entry);

        if (ri->key.type == BTRFS_INODE_ITEM_KEY)
            break;

        if (ri->key.type != BTRFS_EXTENT_DATA_KEY || ((struct btrfs_file_extent_item*)ri->data)->type == BTRFS_FILE_EXTENT_INLINE) {
            le = le->Flink;
            continue;
        }

        Status = replay_extent_item(Vcb, rp, fcb, ri, ii, Irp);
        if (!NT_SUCCESS(Status))
            break;

        le = le->Flink;
    }

    // Extents known to the last commit aren't marked as unique when we add them from the log. Clear this for
    // the file's other parts of these extents as well. Otherwise rationalize_extents would only look at those,
    // and trim the space used by the part from the log.
    le = fcb->extents.Flink;
    while (le != &fcb->extents) {
        extent* ext = CONTAINING_RECORD(le, extent, list_entry);

        if (ext->unique) {
            replay_extent* re = find_replay_extent(rp, ext->extent_data.disk_bytenr, ext->extent_data.disk_num_bytes);

            if (re && (re->known || re->several))
                ext->unique = false;
        }

        le = le->Flink;
    }

    if (NT_SUCCESS(Status)) {
        uint64_t nbytes = 0;

        fcb->inode_item = *ii;

        // calculate this again, as Linux doesn't update it when logging
        le = fcb->extents.Flink;
        while (le != &fcb->extents) {
            extent* ext = CONTAINING_RECORD(le, extent, list_entry);

            if (!ext->ignore && (ext->extent_data.type == BTRFS_FILE_EXTENT_INLINE || ext->extent_data.disk_num_bytes != 0))
                nbytes += extent_item_length(&ext->extent_data);

            le = le->Flink;
        }

        fcb->inode_item.nbytes = nbytes;
        fcb->Header.FileSize.QuadPart = fcb->Header.ValidDataLength.QuadPart = ii->size;
        fcb->Header.AllocationSize.QuadPart = sector_align(ii->size, Vcb->superblock.sectorsize);
    }

    fcb->extents_changed = true;
    fcb->inode_item_changed = true;
    mark_fcb_dirty(fcb);

    ExReleaseResourceLite(fcb->Header.Resource);
    free_fcb(fcb);

    return Status;
}

// Called when mounting a volume whose superblock has a log, with tree_lock held. Afterwards the volume is
// either as if the log's changes had been committed, or readonly and unchanged.
void replay_log(device_extension* Vcb, PIRP Irp) {
    replay rp;
    NTSTATUS Status;

    InitializeListHead(&rp.items);
    InitializeListHead(&rp.removals);
    InitializeListHead(&rp.csums);
    InitializeListHead(&rp.blocks);
    InitializeListHead(&rp.extents);

    Status = read_log(Vcb, &rp, Irp);

    if (NT_SUCCESS(Status))
        Status = check_log(Vcb, &rp, Irp);

    if (NT_SUCCESS(Status))
        Status = claim_log(Vcb, &rp, Irp);

    if (NT_SUCCESS(Status)) {
        LIST_ENTRY* le;

        // remove the old names first, as other files might have them now
        le = rp.removals.Flink;
        while (le != &rp.removals && NT_SUCCESS(Status)) {
            const replay_removal* rr = CONTAINING_RECORD(le, replay_removal, list_entry);

            Status = replay_removed_name(Vcb, rr, Irp);
            if (!NT_SUCCESS(Status))
                ERR("could not remove the name of inode %I64x (%08lx)\n", rr->inode, Status);

            le = le->Flink;
        }

        le = rp.items.Flink;
        while (le != &rp.items && NT_SUCCESS(Status)) {
            replay_item* ri = CONTAINING_RECORD(le, replay_item, list_entry);

            if (ri->key.type != BTRFS_INODE_ITEM_KEY) {
                le = le->Flink;
                continue;
            }

            if (is_folder(ri)) { // only its names have changed
                le = le->Flink;
                continue;
            }

            if (ri->new_file)
                Status = replay_new_file(Vcb, &rp, ri, Irp);
            else
                Status = replay_changed_name(Vcb, &rp, ri, Irp);

            if (NT_SUCCESS(Status))
                Status = replay_file(Vcb, &rp, ri, Irp);

            le = le->Flink;
        }

        if (NT_SUCCESS(Status))
            Status = replay_deletions(Vcb, &rp, Irp);

        if (NT_SUCCESS(Status))
            Status = do_write(Vcb, Irp); // this makes the volume readonly if it fails

        if (NT_SUCCESS(Status))
            WARN("replayed log\n");
        else
            ERR("could not replay log (%08lx)\n", Status);
    } else
        WARN("mounting read-only as only Linux can replay the log (%08lx)\n", Status);

    if (!NT_SUCCESS(Status))
        Vcb->readonly = true;

    free_trees(Vcb);

    free_replay_list(&rp.items);
    free_replay_list(&rp.removals);
    free_replay_list(&rp.csums);
    free_replay_list(&rp.blocks);
    free_replay_list(&rp.extents);
}
