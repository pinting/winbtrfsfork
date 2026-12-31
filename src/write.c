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

#include "btrfs_drv.h"

extern PDEVICE_OBJECT master_devobj;

typedef struct {
    uint64_t start;
    uint64_t end;
    uint8_t* data;
    PMDL mdl;
    uint64_t irp_offset;
} write_stripe;

_Function_class_(IO_COMPLETION_ROUTINE)
static NTSTATUS __stdcall write_data_completion(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID conptr);

static NTSTATUS remove_fcb_extent(fcb* fcb, extent* ext, LIST_ENTRY* rollback) __attribute__((nonnull(1, 2)));
static NTSTATUS add_insert_extent_rollback(LIST_ENTRY* rollback, fcb* fcb, extent* ext) __attribute__((nonnull(1,2,3)));

extern tPsUpdateDiskCounters fPsUpdateDiskCounters;
extern tCcCopyWriteEx fCcCopyWriteEx;
extern tFsRtlUpdateDiskCounters fFsRtlUpdateDiskCounters;
extern bool diskacc;

// Space reservation for cached writes.
//
// A cached write only copies data into the cache. The extents get allocated when the pages are written out,
// possibly many seconds later. If the disk is full by then the paging write fails, and the pages can neither
// be written nor dropped, although the program was told that the write succeeded. The cache manager then
// blocks every writer on the volume in CcCanIWrite, permanently.
//
// So we reserve the space when the data enters the cache, and fail the write with STATUS_DISK_FULL if it
// doesn't fit.
//
// Each FCB has a sorted list of the ranges which have space reserved, and Vcb->data_reserved is the total. A
// range is released when it is written out, or when the file is truncated or freed. Because of copy-on-write,
// overwriting needs as much space as extending, except for data written in place (see
// reserve_except_in_place).

#define DATA_AVAIL_MAX_AGE 10000000 // 1 second, in units of 100 ns
#define META_MARGIN 0x800000 // 8 MB
#define LITTLE_SPACE 0x4000000 // 64 MB

static void profile_factor(device_extension* Vcb, uint64_t flags, uint64_t* nfactor, uint64_t* dfactor) {
    uint64_t num_devices = Vcb->superblock.num_devices;

    if (flags & (BTRFS_BLOCK_GROUP_DUP | BTRFS_BLOCK_GROUP_RAID1 | BTRFS_BLOCK_GROUP_RAID10)) {
        *nfactor = 1;
        *dfactor = 2;
    } else if (flags & BTRFS_BLOCK_GROUP_RAID5 && num_devices > 1) {
        *nfactor = num_devices - 1;
        *dfactor = num_devices;
    } else if (flags & BTRFS_BLOCK_GROUP_RAID6 && num_devices > 2) {
        *nfactor = num_devices - 2;
        *dfactor = num_devices;
    } else if (flags & BTRFS_BLOCK_GROUP_RAID1C3) {
        *nfactor = 1;
        *dfactor = 3;
    } else if (flags & BTRFS_BLOCK_GROUP_RAID1C4) {
        *nfactor = 1;
        *dfactor = 4;
    } else {
        *nfactor = 1;
        *dfactor = 1;
    }
}

static uint64_t unallocated_space(const device* dev, bool degraded) {
    return dev->devobj || degraded ? dev->unallocated : 0;
}

// The copies of a chunk have to be on different devices. So with devices of different
// sizes, part of the largest one can be left over.
static uint64_t mirrored_space(device_extension* Vcb, uint16_t copies, bool degraded) {
    uint64_t largest[3] = { 0, 0, 0 }, sum = 0, space;
    LIST_ENTRY* le;

    le = Vcb->devices.Flink;
    while (le != &Vcb->devices) {
        uint64_t size = unallocated_space(CONTAINING_RECORD(le, device, list_entry), degraded);

        sum += size;

        for (unsigned int i = 0; i < 3; i++) {
            if (size > largest[i]) {
                uint64_t smaller = largest[i];

                largest[i] = size;
                size = smaller;
            }
        }

        le = le->Flink;
    }

    space = sum / copies;

    for (uint16_t i = 0; i < copies - 1; i++) { // if this many devices have a stripe of every chunk
        sum -= largest[i];
        space = min(space, sum / (copies - 1 - i));
    }

    return space;
}

// These chunks have a stripe on each device with enough space left, until there are too few of them.
static uint64_t striped_space(device_extension* Vcb, uint64_t flags, bool degraded) {
    uint64_t done = 0, space = 0;
    uint64_t min_devices = flags & BTRFS_BLOCK_GROUP_RAID0 ? 1 : (flags & BTRFS_BLOCK_GROUP_RAID6 ? 3 : 2); // as in alloc_chunk2

    while (true) {
        uint64_t num = 0, smallest = UINT64_MAX;
        LIST_ENTRY* le;

        le = Vcb->devices.Flink;
        while (le != &Vcb->devices) {
            uint64_t size = unallocated_space(CONTAINING_RECORD(le, device, list_entry), degraded);

            if (size > done) {
                num++;
                smallest = min(smallest, size);
            }

            le = le->Flink;
        }

        if (num < min_devices)
            return space;

        if (flags & BTRFS_BLOCK_GROUP_RAID0)
            space += num * (smallest - done);
        else if (flags & BTRFS_BLOCK_GROUP_RAID10)
            space += num * (smallest - done) / 2;
        else
            space += (num - (flags & BTRFS_BLOCK_GROUP_RAID5 ? 1 : 2)) * (smallest - done);

        done = smallest;
    }
}

static uint64_t space_for_chunks2(device_extension* Vcb, uint64_t flags, bool degraded) {
    if (flags & (BTRFS_BLOCK_GROUP_RAID0 | BTRFS_BLOCK_GROUP_RAID10 | BTRFS_BLOCK_GROUP_RAID5 | BTRFS_BLOCK_GROUP_RAID6))
        return striped_space(Vcb, flags, degraded);
    else if (flags & BTRFS_BLOCK_GROUP_RAID1)
        return mirrored_space(Vcb, 2, degraded);
    else if (flags & BTRFS_BLOCK_GROUP_RAID1C3)
        return mirrored_space(Vcb, 3, degraded);
    else if (flags & BTRFS_BLOCK_GROUP_RAID1C4)
        return mirrored_space(Vcb, 4, degraded);
    else if (flags & BTRFS_BLOCK_GROUP_DUP)
        return mirrored_space(Vcb, 1, degraded) / 2;
    else
        return mirrored_space(Vcb, 1, degraded);
}

// Returns how much new chunks of this type could hold. If too few devices have space left, alloc_chunk2 can use
// missing ones as well, as long as the chunk's data doesn't need them.
static uint64_t space_for_chunks(device_extension* Vcb, uint64_t flags) {
    const uint64_t redundant = BTRFS_BLOCK_GROUP_RAID1 | BTRFS_BLOCK_GROUP_RAID1C3 | BTRFS_BLOCK_GROUP_RAID1C4 |
                               BTRFS_BLOCK_GROUP_RAID10 | BTRFS_BLOCK_GROUP_RAID5 | BTRFS_BLOCK_GROUP_RAID6;
    uint64_t space = space_for_chunks2(Vcb, flags, false);

    if (space == 0 && Vcb->options.allow_degraded && flags & redundant)
        space = space_for_chunks2(Vcb, flags, true);

    return space;
}

// Returns how much data could be written now: the free space in the data chunks plus the unallocated space,
// minus what metadata needs. If metadata drops below the reserve calculated in test_not_full, the commit
// fails and the volume goes readonly. So data has to leave that much, plus a margin for metadata written in
// the meantime.
static uint64_t data_space_available(device_extension* Vcb) {
    uint64_t data_free = 0, meta_free = 0, for_data, for_metadata, meta_need, keep, nfactor, dfactor;
    bool mixed = Vcb->data_flags & BTRFS_BLOCK_GROUP_METADATA;
    LIST_ENTRY* le;

    ExAcquireResourceSharedLite(&Vcb->chunk_lock, true);

    le = Vcb->chunks.Flink;
    while (le != &Vcb->chunks) {
        chunk* c = CONTAINING_RECORD(le, chunk, list_entry);

        if (!c->readonly && !c->reloc && c->used < c->chunk_item->length) {
            if (c->chunk_item->type & BTRFS_BLOCK_GROUP_DATA)
                data_free += c->chunk_item->length - c->used;
            else if (c->chunk_item->type & BTRFS_BLOCK_GROUP_METADATA)
                meta_free += c->chunk_item->length - c->used;
        }

        le = le->Flink;
    }

    le = Vcb->devices.Flink;
    while (le != &Vcb->devices) {
        device* dev = CONTAINING_RECORD(le, device, list_entry);
        uint64_t size = 0;

        if (!dev->readonly && !dev->reloc) {
            LIST_ENTRY* le2 = dev->space.list.Flink;

            while (le2 != &dev->space.list) {
                space* s = CONTAINING_RECORD(le2, space, list_entry);

                size += s->size;

                le2 = le2->Flink;
            }
        }

        dev->unallocated = size; // the same for everybody who holds chunk_lock

        le = le->Flink;
    }

    for_data = space_for_chunks(Vcb, Vcb->data_flags);
    for_metadata = space_for_chunks(Vcb, Vcb->metadata_flags);

    ExReleaseResourceLite(&Vcb->chunk_lock);

    // same reserve as in test_not_full
    meta_need = Vcb->extent_root->root_item.bytes_used + Vcb->root_root->root_item.bytes_used;
    if (Vcb->checksum_root)
        meta_need += Vcb->checksum_root->root_item.bytes_used;

    meta_need = max(meta_need, 0x1000000); // 16 MB
    meta_need = min(meta_need, 0x20000000); // 512 MB
    meta_need += max(META_MARGIN, meta_need / 4);

    if (mixed) {
        data_free += for_data;

        return data_free > meta_need ? data_free - meta_need : 0;
    }

    if (meta_free >= meta_need)
        keep = 0;
    else {
        if (meta_free + for_metadata < meta_need)
            return 0;

        // unallocated space needed for metadata chunks
        profile_factor(Vcb, Vcb->metadata_flags, &nfactor, &dfactor);
        keep = (meta_need - meta_free) * dfactor / nfactor;
    }

    profile_factor(Vcb, Vcb->data_flags, &nfactor, &dfactor);
    keep = keep * nfactor / dfactor;

    return data_free + (for_data > keep ? for_data - keep : 0);
}

static uint64_t reserved_overlap(fcb* fcb, uint64_t start, uint64_t end) {
    uint64_t overlap = 0;

    for (space* s = find_space(&fcb->reserved, start); s && s->address < end; s = next_space(&fcb->reserved, s)) {
        if (s->address + s->size > start)
            overlap += min(s->address + s->size, end) - max(s->address, start);
    }

    return overlap;
}

// Reserves space for data about to be cached in [start, end). If may_recalc is false (fast I/O), use the
// figure calculated last time, and don't wait for any lock other than that of the reservations.
NTSTATUS reserve_data_space(fcb* fcb, uint64_t start, uint64_t end, bool may_recalc) {
    device_extension* Vcb = fcb->Vcb;
    uint64_t sector = Vcb->superblock.sectorsize, uncovered, avail = 0;
    NTSTATUS Status;
    unsigned int pass;

    start &= ~(sector - 1);
    end = sector_align(end, sector);

    if (end <= start)
        return STATUS_SUCCESS;

    for (pass = 0; pass < 2; pass++) {
        bool fresh = false, stale;

        stale = KeQueryInterruptTime() - Vcb->data_avail_time > DATA_AVAIL_MAX_AGE;

        if (may_recalc && (stale || pass > 0)) {
            avail = data_space_available(Vcb);
            fresh = true;
        }

        ExAcquireFastMutex(&Vcb->reserve_mutex);

        if (fresh) {
            Vcb->data_avail = avail;
            Vcb->data_avail_time = KeQueryInterruptTime();
        }

        uncovered = (end - start) - reserved_overlap(fcb, start, end);

        if (uncovered == 0) {
            ExReleaseFastMutex(&Vcb->reserve_mutex);
            return STATUS_SUCCESS;
        }

        if ((fresh || !stale) && Vcb->data_reserved + uncovered <= Vcb->data_avail) {
            Status = space_list_add2(&fcb->reserved, start, end - start, NULL, NULL);

            if (NT_SUCCESS(Status))
                Vcb->data_reserved += uncovered;

            ExReleaseFastMutex(&Vcb->reserve_mutex);

            return Status;
        }

        ExReleaseFastMutex(&Vcb->reserve_mutex);

        if (!may_recalc)
            break;
    }

    return STATUS_DISK_FULL;
}

// Releases the reservations in [start, end), and returns how much of the range was reserved. If written is
// true the data has gone to disk, and so has used up about as much space as was reserved for it.
static uint64_t release_data_space2(fcb* fcb, uint64_t start, uint64_t end, bool written) {
    device_extension* Vcb = fcb->Vcb;
    uint64_t sector, freed;

    if (!fcb->reserved.list.Flink || IsListEmpty(&fcb->reserved.list))
        return 0;

    sector = Vcb->superblock.sectorsize;
    start &= ~(sector - 1);
    if (end != UINT64_MAX)
        end = sector_align(end, sector);

    ExAcquireFastMutex(&Vcb->reserve_mutex);

    freed = reserved_overlap(fcb, start, end);

    if (freed > 0) {
        // if we can't allocate the second piece, all of it stays reserved, which is harmless
        (void)space_list_subtract2(&fcb->reserved, start, end - start, NULL, NULL);
        freed -= reserved_overlap(fcb, start, end);
    }

    Vcb->data_reserved = Vcb->data_reserved > freed ? Vcb->data_reserved - freed : 0;

    if (written)
        Vcb->data_avail = Vcb->data_avail > freed ? Vcb->data_avail - freed : 0;

    ExReleaseFastMutex(&Vcb->reserve_mutex);

    return freed;
}

void release_data_space(fcb* fcb, uint64_t start, uint64_t end) {
    release_data_space2(fcb, start, end, false);
}

// Takes space for preallocated extents. This can only use space not reserved for cached data, as otherwise
// that data couldn't be written out. It counts as reserved until end_taking_space is called.
static NTSTATUS start_taking_space(device_extension* Vcb, uint64_t length) {
    uint64_t avail = data_space_available(Vcb);
    NTSTATUS Status = STATUS_DISK_FULL;

    ExAcquireFastMutex(&Vcb->reserve_mutex);

    Vcb->data_avail = avail;
    Vcb->data_avail_time = KeQueryInterruptTime();

    if (Vcb->data_reserved + length <= avail) {
        Vcb->data_reserved += length;
        Status = STATUS_SUCCESS;
    }

    ExReleaseFastMutex(&Vcb->reserve_mutex);

    return Status;
}

static void end_taking_space(device_extension* Vcb, uint64_t length, bool taken) {
    ExAcquireFastMutex(&Vcb->reserve_mutex);

    Vcb->data_reserved = Vcb->data_reserved > length ? Vcb->data_reserved - length : 0;

    if (taken)
        Vcb->data_avail = Vcb->data_avail > length ? Vcb->data_avail - length : 0;

    ExReleaseFastMutex(&Vcb->reserve_mutex);
}

// Data written into a preallocated extent or a nodatacow file goes where the extent already is (see
// do_write_file), and needs no new space. If there isn't enough space, try again without counting such
// extents. Takes the FCB lock, so the caller can't be holding any of the FCB's locks.
static NTSTATUS reserve_except_in_place(fcb* fcb, uint64_t start, uint64_t end) {
    NTSTATUS Status = STATUS_SUCCESS;
    uint64_t pos = start;
    bool nodatacow = fcb->inode_item.flags & BTRFS_INODE_NODATACOW;
    LIST_ENTRY* le;

    ExAcquireResourceSharedLite(fcb->Header.Resource, true);

    le = first_extent_for(fcb, start);
    while (le != &fcb->extents && pos < end) {
        extent* ext = CONTAINING_RECORD(le, extent, list_entry);
        struct btrfs_file_extent_item* ed = &ext->extent_data;

        if (!ext->ignore && ext->unique && ed->compression == BTRFS_COMPRESS_NONE &&
            (ed->type == BTRFS_FILE_EXTENT_PREALLOC || (ed->type == BTRFS_FILE_EXTENT_REG && nodatacow && ed->disk_bytenr != 0))) {
            uint64_t ext_end = ext->offset + ed->num_bytes;

            if (ext->offset >= end)
                break;

            if (ext_end > pos) {
                if (ext->offset > pos) {
                    Status = reserve_data_space(fcb, pos, ext->offset, true);
                    if (!NT_SUCCESS(Status))
                        break;
                }

                pos = ext_end;
            }
        }

        le = le->Flink;
    }

    if (NT_SUCCESS(Status) && pos < end)
        Status = reserve_data_space(fcb, pos, end, true);

    ExReleaseResourceLite(fcb->Header.Resource);

    return Status;
}

// With copy-on-write, new data always takes new space, and the old extents are only freed by the next commit.
// Cached and non-cached writes reserve space first, and commit if that fails (see commit_for_space). Writes
// through a mapped view don't reserve anything. They arrive as paging writes, which can't commit because they
// hold locks that a commit needs, and would fail with STATUS_DISK_FULL even if a commit would free plenty of
// space.
//
// So once we've seen such a write, the flush thread is woken early when the data allocated since the last
// commit reaches a quarter of what was available for data at that point. This isn't a quarter of the volume's
// free space, as metadata chunks and the metadata reserve don't count.
//
// Don't do this without mapped writes. HLK DiskIO writes through the cache, and committing every second or so
// made it run out of space on a 1.5 GB volume where it otherwise didn't.
static void wake_flush_thread(device_extension* Vcb) {
    if (!InterlockedExchange(&Vcb->commit_wanted, 1)) {
        LARGE_INTEGER due;

        due.QuadPart = 0;
        KeSetTimer(&Vcb->flush_thread_timer, due, NULL);
    }
}

void note_data_allocation(device_extension* Vcb, uint64_t length) {
    uint64_t since = (uint64_t)InterlockedExchangeAdd64(&Vcb->data_since_commit, (LONG64)length) + length;

    if (Vcb->unreserved_since_commit && since > Vcb->data_free_at_commit / 4)
        wake_flush_thread(Vcb);
}

// A paging write has written data without a reservation, or has failed because the disk is full.
void note_unreserved_write(device_extension* Vcb, bool failed) {
    InterlockedExchange(&Vcb->unreserved_since_commit, 1);

    if (failed || (uint64_t)Vcb->data_since_commit > Vcb->data_free_at_commit / 4)
        wake_flush_thread(Vcb);
}

// Called after a commit, as the space it freed is now usable. See note_data_allocation.
void note_commit(device_extension* Vcb) {
    Vcb->data_free_at_commit = data_space_available(Vcb);
    InterlockedExchange64(&Vcb->data_since_commit, 0);
    InterlockedExchange64(&Vcb->data_to_free, 0);
    InterlockedExchange(&Vcb->unreserved_since_commit, 0);
    InterlockedExchange(&Vcb->commit_wanted, 0);
    InterlockedIncrement(&Vcb->num_commits);
}

// Freed space only becomes usable once the transaction that freed it has been written.
//
// Usually many writers find the disk full at the same time, but one commit frees the space for all of them. So if
// commits isn't NULL and there has been another one since num_commits had that value, this only returns true.
static bool commit_for_space(device_extension* Vcb, PIRP Irp, const LONG* commits) {
    ExAcquireResourceExclusiveLite(&Vcb->tree_lock, true);

    if (commits && Vcb->num_commits != *commits) {
        ExReleaseResourceLite(&Vcb->tree_lock);
        return true;
    }

    if (!Vcb->removing && !Vcb->readonly && Vcb->need_write) {
        NTSTATUS Status = do_write(Vcb, Irp);

        if (!NT_SUCCESS(Status))
            ERR("do_write returned %08lx\n", Status);

        trim_memory(Vcb);
    }

    ExReleaseResourceLite(&Vcb->tree_lock);

    return false;
}

// Free space as reported to programs: what is free now or will be after the next commit, minus what is
// reserved for cached data. A writer that finds the disk full waits for that commit.
uint64_t data_space_to_use(device_extension* Vcb) {
    uint64_t avail;
    LONG64 to_free = Vcb->data_to_free;

    // don't wait for a commit, which holds this lock
    if (ExAcquireResourceSharedLite(&Vcb->chunk_lock, false)) {
        avail = data_space_available(Vcb);
        ExReleaseResourceLite(&Vcb->chunk_lock);
    } else
        avail = Vcb->data_avail;

    if (to_free > 0)
        avail += to_free;

    return avail > Vcb->data_reserved ? avail - Vcb->data_reserved : 0;
}

// Called when a request finds the disk full. Commits if this thread is allowed to, as space deleted since the
// last commit only becomes usable then. Returns whether it's worth trying again.
bool commit_to_make_room(device_extension* Vcb, fcb* fcb, PIRP Irp) {
    if (Vcb->readonly || !Vcb->need_write || (IoGetTopLevelIrp() && IoGetTopLevelIrp() != Irp) ||
        ExIsResourceAcquiredSharedLite(&Vcb->tree_lock) || ExIsResourceAcquiredSharedLite(fcb->Header.Resource) ||
        ExIsResourceAcquiredSharedLite(fcb->Header.PagingIoResource))
        return false;

    commit_for_space(Vcb, Irp, NULL);

    return true;
}

// Mapping a file for writing might extend it, while holding locks that a commit needs. If space is low,
// commit beforehand so that deleted space can be used.
void make_room_for_mapping(fcb* fcb) {
    device_extension* Vcb = fcb->Vcb;

    if (Vcb->need_write && !Vcb->readonly && data_space_available(Vcb) < Vcb->data_reserved + LITTLE_SPACE)
        commit_to_make_room(Vcb, fcb, NULL);
}

__attribute__((nonnull(1, 2, 4)))
bool find_data_address_in_chunk(device_extension* Vcb, chunk* c, uint64_t length, uint64_t* address) {
    space* s;

    TRACE("(%p, %I64x, %I64x, %p)\n", Vcb, c->offset, length, address);

    if (length > c->chunk_item->length - c->used)
        return false;

    if (!c->cache_loaded) {
        NTSTATUS Status = load_cache_chunk(Vcb, c, NULL);

        if (!NT_SUCCESS(Status)) {
            ERR("load_cache_chunk returned %08lx\n", Status);
            return false;
        }
    }

    s = find_space_of_size(&c->space, length);
    if (!s)
        return false;

    *address = s->address;

    return true;
}

// Builds the array that get_chunk_from_address searches. There's one chunk per gigabyte, and every address
// lookup needs one. Call this with chunk_lock held exclusively whenever Vcb->chunks has changed.
void index_chunks(device_extension* Vcb) {
    ULONG num = 0;
    LIST_ENTRY* le;

    le = Vcb->chunks.Flink;
    while (le != &Vcb->chunks) {
        num++;

        le = le->Flink;
    }

    Vcb->chunk_index_ok = false;

    if (num > Vcb->chunk_index_size) {
        ULONG size = num + 64;
        chunk_place* index = alloc_patiently(NonPagedPool, size * sizeof(chunk_place));

        if (!index) // fall back to the list
            return;

        if (Vcb->chunk_index)
            ExFreePool(Vcb->chunk_index);

        Vcb->chunk_index = index;
        Vcb->chunk_index_size = size;
    }

    num = 0;

    le = Vcb->chunks.Flink;
    while (le != &Vcb->chunks) {
        chunk* c = CONTAINING_RECORD(le, chunk, list_entry);
        chunk_place* p = &Vcb->chunk_index[num];

        p->start = c->offset;
        p->end = c->offset + c->chunk_item->length;
        p->c = c;

        if (num > 0 && p->start < Vcb->chunk_index[num - 1].end) // only happens if volume is damaged
            return;

        num++;

        le = le->Flink;
    }

    Vcb->chunk_index_num = num;
    Vcb->chunk_index_ok = true;
}

// Whether it's worth locking the chunk to look for this much space. On a nearly full disk, most chunks
// aren't. We don't hold the lock, so if this returns true the caller has to check again.
bool chunk_may_have_room(const chunk* c, uint64_t type, uint64_t length) {
    return !c->readonly && !c->reloc && c->chunk_item->type == type && c->chunk_item->length - c->used >= length;
}

__attribute__((nonnull(1)))
chunk* get_chunk_from_address(device_extension* Vcb, uint64_t address) {
    LIST_ENTRY* le2;

    // Get in ahead of threads waiting for chunk_lock exclusively (balance, alloc_chunk), as we get called
    // with other locks held. update_changed_extent_ref reads the extent tree while holding a chunk's
    // changed_extents_lock, and insert_extent waits for that lock while holding chunk_lock shared. With an
    // exclusive waiter queued between the two, a normal shared acquire deadlocked the writers, the balance
    // and the flush thread. We only hold chunk_lock for the search, so the waiter isn't delayed for long.
    ExAcquireSharedStarveExclusive(&Vcb->chunk_lock, true);

    if (Vcb->chunk_index_ok) {
        ULONG first = 0, behind = Vcb->chunk_index_num; // it's in the range [first, behind)
        chunk* c = NULL;

        while (first < behind) {
            ULONG mid = first + ((behind - first) / 2);
            const chunk_place* p = &Vcb->chunk_index[mid];

            if (address < p->start)
                behind = mid;
            else if (address >= p->end)
                first = mid + 1;
            else {
                c = p->c;
                break;
            }
        }

        ExReleaseResourceLite(&Vcb->chunk_lock);

        return c;
    }

    le2 = Vcb->chunks.Flink;
    while (le2 != &Vcb->chunks) {
        chunk* c = CONTAINING_RECORD(le2, chunk, list_entry);

        if (address >= c->offset && address < c->offset + c->chunk_item->length) {
            ExReleaseResourceLite(&Vcb->chunk_lock);
            return c;
        }

        le2 = le2->Flink;
    }

    ExReleaseResourceLite(&Vcb->chunk_lock);

    return NULL;
}

typedef struct {
    space* dh;
    device* device;
} stripe;

__attribute__((nonnull(1)))
static uint64_t find_new_chunk_address(device_extension* Vcb, uint64_t size) {
    uint64_t lastaddr = 0xc00000;
    LIST_ENTRY* le = Vcb->chunks.Flink;

    while (true) {
        chunk* c = le != &Vcb->chunks ? CONTAINING_RECORD(le, chunk, list_entry) : NULL;

        if (!c || c->offset >= lastaddr + size) {
            uint64_t start = lastaddr;
            LIST_ENTRY* le2;

            // if this commit fails, the chunks it dropped get used again at the same addresses
            le2 = Vcb->dropped_chunks.Flink;
            while (le2 != &Vcb->dropped_chunks) {
                chunk* c2 = CONTAINING_RECORD(le2, chunk, list_entry);

                if (c2->offset < lastaddr + size && c2->offset + c2->chunk_item->length > lastaddr)
                    lastaddr = c2->offset + c2->chunk_item->length;

                le2 = le2->Flink;
            }

            if (lastaddr == start)
                return lastaddr;
        } else {
            lastaddr = max(lastaddr, c->offset + c->chunk_item->length);
            le = le->Flink;
        }
    }
}

// Returns how full a device is, in 1/4096ths. A damaged device item can have a size of 0.
static uint64_t device_usage(const device* dev) {
    return dev->devitem.total_bytes ? dev->devitem.bytes_used * 4096 / dev->devitem.total_bytes : UINT64_MAX;
}

__attribute__((nonnull(1,2)))
static bool find_new_dup_stripes(device_extension* Vcb, stripe* stripes, uint64_t max_stripe_size, bool full_size) {
    uint64_t devusage = 0xffffffffffffffff;
    space *devdh1 = NULL, *devdh2 = NULL;
    LIST_ENTRY* le;
    device* dev2 = NULL;

    le = Vcb->devices.Flink;

    while (le != &Vcb->devices) {
        device* dev = CONTAINING_RECORD(le, device, list_entry);

        if (!dev->readonly && !dev->reloc && dev->devobj) {
            uint64_t usage = device_usage(dev);

            // favour devices which have been used the least
            if (usage < devusage) {
                if (!IsListEmpty(&dev->space.list)) {
                    LIST_ENTRY* le2;
                    space *dh1 = NULL, *dh2 = NULL;

                    le2 = dev->space.list.Flink;
                    while (le2 != &dev->space.list) {
                        space* dh = CONTAINING_RECORD(le2, space, list_entry);

                        if (dh->size >= max_stripe_size && (!dh1 || !dh2 || dh->size < dh1->size)) {
                            dh2 = dh1;
                            dh1 = dh;
                        }

                        le2 = le2->Flink;
                    }

                    if (dh1 && (dh2 || dh1->size >= 2 * max_stripe_size)) {
                        dev2 = dev;
                        devusage = usage;
                        devdh1 = dh1;
                        devdh2 = dh2 ? dh2 : dh1;
                    }
                }
            }
        }

        le = le->Flink;
    }

    if (!devdh1) {
        uint64_t size = 0;

        // Can't find hole of at least max_stripe_size; look for the largest one we can find

        if (full_size)
            return false;

        le = Vcb->devices.Flink;
        while (le != &Vcb->devices) {
            device* dev = CONTAINING_RECORD(le, device, list_entry);

            if (!dev->readonly && !dev->reloc && dev->devobj) {
                if (!IsListEmpty(&dev->space.list)) {
                    LIST_ENTRY* le2;
                    space *dh1 = NULL, *dh2 = NULL;

                    le2 = dev->space.list.Flink;
                    while (le2 != &dev->space.list) {
                        space* dh = CONTAINING_RECORD(le2, space, list_entry);

                        if (!dh1 || dh->size > dh1->size) {
                            dh2 = dh1;
                            dh1 = dh;
                        } else if (!dh2 || dh->size > dh2->size)
                            dh2 = dh;

                        le2 = le2->Flink;
                    }

                    if (dh1) {
                        uint64_t devsize;

                        if (dh2)
                            devsize = max(dh1->size / 2, min(dh1->size, dh2->size));
                        else
                            devsize = dh1->size / 2;

                        if (devsize > size) {
                            dev2 = dev;
                            devdh1 = dh1;

                            if (dh2 && min(dh1->size, dh2->size) > dh1->size / 2)
                                devdh2 = dh2;
                            else
                                devdh2 = dh1;

                            size = devsize;
                        }
                    }
                }
            }

            le = le->Flink;
        }

        if (!devdh1)
            return false;
    }

    stripes[0].device = stripes[1].device = dev2;
    stripes[0].dh = devdh1;
    stripes[1].dh = devdh2;

    return true;
}

__attribute__((nonnull(1,2)))
static bool find_new_stripe(device_extension* Vcb, stripe* stripes, uint16_t i, uint64_t max_stripe_size, bool allow_missing, bool full_size) {
    uint64_t k, devusage = 0xffffffffffffffff;
    space* devdh = NULL;
    LIST_ENTRY* le;
    device* dev2 = NULL;

    le = Vcb->devices.Flink;
    while (le != &Vcb->devices) {
        device* dev = CONTAINING_RECORD(le, device, list_entry);
        uint64_t usage;
        bool skip = false;

        if (dev->readonly || dev->reloc || (!dev->devobj && !allow_missing)) {
            le = le->Flink;
            continue;
        }

        // skip this device if it already has a stripe
        if (i > 0) {
            for (k = 0; k < i; k++) {
                if (stripes[k].device == dev) {
                    skip = true;
                    break;
                }
            }
        }

        if (!skip) {
            usage = device_usage(dev);

            // favour devices which have been used the least
            if (usage < devusage) {
                if (!IsListEmpty(&dev->space.list)) {
                    LIST_ENTRY* le2;

                    le2 = dev->space.list.Flink;
                    while (le2 != &dev->space.list) {
                        space* dh = CONTAINING_RECORD(le2, space, list_entry);

                        if ((dev2 != dev && dh->size >= max_stripe_size) ||
                            (dev2 == dev && dh->size >= max_stripe_size && dh->size < devdh->size)
                        ) {
                            devdh = dh;
                            dev2 = dev;
                            devusage = usage;
                        }

                        le2 = le2->Flink;
                    }
                }
            }
        }

        le = le->Flink;
    }

    if (!devdh) {
        // Can't find hole of at least max_stripe_size; look for the largest one we can find

        if (full_size)
            return false;

        le = Vcb->devices.Flink;
        while (le != &Vcb->devices) {
            device* dev = CONTAINING_RECORD(le, device, list_entry);
            bool skip = false;

            if (dev->readonly || dev->reloc || (!dev->devobj && !allow_missing)) {
                le = le->Flink;
                continue;
            }

            // skip this device if it already has a stripe
            if (i > 0) {
                for (k = 0; k < i; k++) {
                    if (stripes[k].device == dev) {
                        skip = true;
                        break;
                    }
                }
            }

            if (!skip) {
                if (!IsListEmpty(&dev->space.list)) {
                    LIST_ENTRY* le2;

                    le2 = dev->space.list.Flink;
                    while (le2 != &dev->space.list) {
                        space* dh = CONTAINING_RECORD(le2, space, list_entry);

                        if (!devdh || devdh->size < dh->size) {
                            devdh = dh;
                            dev2 = dev;
                        }

                        le2 = le2->Flink;
                    }
                }
            }

            le = le->Flink;
        }

        if (!devdh)
            return false;
    }

    stripes[i].dh = devdh;
    stripes[i].device = dev2;

    return true;
}

// How many of a chunk's stripes hold different data, i.e. its length divided by the size of a stripe.
static uint16_t num_data_stripes(uint16_t type, uint16_t num_stripes) {
    if (type == BTRFS_BLOCK_GROUP_RAID0)
        return num_stripes;
    else if (type == BTRFS_BLOCK_GROUP_RAID10)
        return num_stripes / 2;
    else if (type == BTRFS_BLOCK_GROUP_RAID5)
        return num_stripes - 1;
    else if (type == BTRFS_BLOCK_GROUP_RAID6)
        return num_stripes - 2;
    else
        return 1; // SINGLE, DUPLICATE, RAID1, RAID1C3, RAID1C4
}

__attribute__((nonnull(1,3)))
static NTSTATUS alloc_chunk2(device_extension* Vcb, uint64_t flags, chunk** pc, bool full_size) {
    NTSTATUS Status;
    uint64_t max_stripe_size, max_chunk_size, stripe_size, stripe_length, factor;
    uint64_t total_size = 0, logaddr;
    uint16_t i, type, num_stripes, sub_stripes, max_stripes, min_stripes, allowed_missing;
    stripe* stripes = NULL;
    uint16_t cisize;
    chunk* c = NULL;
    space* s = NULL;
    bool resources_init = false;
    uint16_t stripes_used = 0;
    LIST_ENTRY* le;

    le = Vcb->devices.Flink;
    while (le != &Vcb->devices) {
        device* dev = CONTAINING_RECORD(le, device, list_entry);
        total_size += dev->devitem.total_bytes;

        le = le->Flink;
    }

    TRACE("total_size = %I64x\n", total_size);

    // We purposely check for DATA first - mixed blocks have the same size
    // as DATA ones.
    if (flags & BTRFS_BLOCK_GROUP_DATA) {
        max_stripe_size = 0x40000000; // 1 GB
        max_chunk_size = 10 * max_stripe_size;
    } else if (flags & BTRFS_BLOCK_GROUP_METADATA) {
        if (total_size > 0xC80000000) // 50 GB
            max_stripe_size = 0x40000000; // 1 GB
        else
            max_stripe_size = 0x10000000; // 256 MB

        max_chunk_size = max_stripe_size;
    } else if (flags & BTRFS_BLOCK_GROUP_SYSTEM) {
        max_stripe_size = 0x2000000; // 32 MB
        max_chunk_size = 2 * max_stripe_size;
    } else {
        ERR("unknown chunk type\n");
        return STATUS_INTERNAL_ERROR;
    }

    // the minimums are the same as those of Linux 5.15 and later
    if (flags & BTRFS_BLOCK_GROUP_DUP) {
        min_stripes = 2;
        max_stripes = 2;
        sub_stripes = 0;
        type = BTRFS_BLOCK_GROUP_DUP;
        allowed_missing = 0;
    } else if (flags & BTRFS_BLOCK_GROUP_RAID0) {
        min_stripes = 1;
        max_stripes = (uint16_t)min(0xffff, Vcb->superblock.num_devices);
        sub_stripes = 0;
        type = BTRFS_BLOCK_GROUP_RAID0;
        allowed_missing = 0;
    } else if (flags & BTRFS_BLOCK_GROUP_RAID1) {
        min_stripes = 2;
        max_stripes = 2;
        sub_stripes = 1;
        type = BTRFS_BLOCK_GROUP_RAID1;
        allowed_missing = 1;
    } else if (flags & BTRFS_BLOCK_GROUP_RAID10) {
        min_stripes = 2;
        max_stripes = (uint16_t)min(0xffff, Vcb->superblock.num_devices);
        sub_stripes = 2;
        type = BTRFS_BLOCK_GROUP_RAID10;
        allowed_missing = 1;
    } else if (flags & BTRFS_BLOCK_GROUP_RAID5) {
        min_stripes = 2;
        max_stripes = (uint16_t)min(0xffff, Vcb->superblock.num_devices);
        sub_stripes = 1;
        type = BTRFS_BLOCK_GROUP_RAID5;
        allowed_missing = 1;
    } else if (flags & BTRFS_BLOCK_GROUP_RAID6) {
        min_stripes = 3;
        max_stripes = 257;
        sub_stripes = 1;
        type = BTRFS_BLOCK_GROUP_RAID6;
        allowed_missing = 2;
    } else if (flags & BTRFS_BLOCK_GROUP_RAID1C3) {
        min_stripes = 3;
        max_stripes = 3;
        sub_stripes = 1;
        type = BTRFS_BLOCK_GROUP_RAID1C3;
        allowed_missing = 2;
    } else if (flags & BTRFS_BLOCK_GROUP_RAID1C4) {
        min_stripes = 4;
        max_stripes = 4;
        sub_stripes = 1;
        type = BTRFS_BLOCK_GROUP_RAID1C4;
        allowed_missing = 3;
    } else { // SINGLE
        min_stripes = 1;
        max_stripes = 1;
        sub_stripes = 1;
        type = 0;
        allowed_missing = 0;
    }

    if (max_chunk_size > total_size / 10) {  // cap at 10%
        max_chunk_size = total_size / 10;
        max_stripe_size = max_chunk_size / min_stripes;
    }

    if (max_stripe_size > total_size / (10 * min_stripes))
        max_stripe_size = total_size / (10 * min_stripes);

    // Stripes get rounded down to this below. If we didn't do the same here, the hole left by a chunk would
    // always be slightly too small for another one of its size.
    if (max_stripe_size > 0x10000)
        max_stripe_size &= ~(uint64_t)0xffff;

    TRACE("would allocate a new chunk of %I64x bytes and stripe %I64x\n", max_chunk_size, max_stripe_size);

    stripes = alloc_patiently(PagedPool, sizeof(stripe) * max_stripes);
    if (!stripes) {
        ERR("out of memory\n");
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto end;
    }

    num_stripes = 0;

    if (type == BTRFS_BLOCK_GROUP_DUP) {
        if (!find_new_dup_stripes(Vcb, stripes, max_stripe_size, full_size)) {
            Status = STATUS_DISK_FULL;
            goto end;
        } else
            num_stripes = max_stripes;
    } else {
        uint64_t hole = max_stripe_size;
        uint16_t most = (uint16_t)min(max_stripes, Vcb->superblock.num_devices);

        // On several devices each of them only needs room for its part of the chunk. Asking for more would make a
        // balance move data around for no reason.
        if (full_size && most >= min_stripes)
            hole = min(hole, (max_chunk_size / num_data_stripes(type, most)) & ~(uint64_t)0xffff);

        for (i = 0; i < max_stripes; i++) {
            if (!find_new_stripe(Vcb, stripes, i, hole, false, full_size))
                break;
            else
                num_stripes++;
        }
    }

    if (num_stripes < min_stripes && Vcb->options.allow_degraded && allowed_missing > 0) {
        uint16_t added_missing = 0;

        for (i = num_stripes; i < max_stripes; i++) {
            if (!find_new_stripe(Vcb, stripes, i, max_stripe_size, true, full_size))
                break;
            else {
                added_missing++;
                if (added_missing >= allowed_missing)
                    break;
            }
        }

        num_stripes += added_missing;
    }

    // for RAID10, round down to an even number of stripes
    if (type == BTRFS_BLOCK_GROUP_RAID10 && (num_stripes % sub_stripes) != 0) {
        num_stripes -= num_stripes % sub_stripes;
    }

    if (num_stripes < min_stripes) {
        WARN("found %u stripes, needed at least %u\n", num_stripes, min_stripes);
        Status = STATUS_DISK_FULL;
        goto end;
    }

    c = alloc_patiently(NonPagedPool, sizeof(chunk));
    if (!c) {
        ERR("out of memory\n");
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto end;
    }

    c->devices = NULL;

    cisize = offsetof(struct btrfs_chunk, stripe) + (num_stripes * sizeof(struct btrfs_stripe));
    c->chunk_item = alloc_patiently(NonPagedPool, cisize);
    if (!c->chunk_item) {
        ERR("out of memory\n");
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto end;
    }

    stripe_length = 0x10000; // FIXME? BTRFS_STRIPE_LEN in kernel

    if (type == BTRFS_BLOCK_GROUP_DUP && stripes[1].dh == stripes[0].dh)
        stripe_size = min(stripes[0].dh->size / 2, max_stripe_size);
    else {
        stripe_size = max_stripe_size;
        for (i = 0; i < num_stripes; i++) {
            if (stripes[i].dh->size < stripe_size)
                stripe_size = stripes[i].dh->size;
        }
    }

    factor = num_data_stripes(type, num_stripes);

    if (stripe_size * factor > max_chunk_size)
        stripe_size = max_chunk_size / factor;

    if (stripe_size % stripe_length > 0)
        stripe_size -= stripe_size % stripe_length;

    if (stripe_size == 0) {
        ERR("not enough free space found (stripe_size == 0)\n");
        Status = STATUS_DISK_FULL;
        goto end;
    }

    c->chunk_item->length = stripe_size * factor;
    c->chunk_item->owner = Vcb->extent_root->id;
    c->chunk_item->stripe_len = stripe_length;
    c->chunk_item->type = flags;
    c->chunk_item->io_align = (uint32_t)c->chunk_item->stripe_len;
    c->chunk_item->io_width = (uint32_t)c->chunk_item->stripe_len;
    c->chunk_item->sector_size = stripes[0].device->devitem.sector_size;
    c->chunk_item->num_stripes = num_stripes;
    c->chunk_item->sub_stripes = sub_stripes;

    c->devices = alloc_patiently(NonPagedPool, sizeof(device*) * num_stripes);
    if (!c->devices) {
        ERR("out of memory\n");
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto end;
    }

    for (i = 0; i < num_stripes; i++) {
        c->chunk_item->stripe[i].devid = stripes[i].device->devitem.devid;

        if (type == BTRFS_BLOCK_GROUP_DUP && i == 1 && stripes[i].dh == stripes[0].dh)
            c->chunk_item->stripe[i].offset = stripes[0].dh->address + stripe_size;
        else
            c->chunk_item->stripe[i].offset = stripes[i].dh->address;

        memcpy(c->chunk_item->stripe[i].dev_uuid, stripes[i].device->devitem.uuid,
               BTRFS_UUID_SIZE);

        c->devices[i] = stripes[i].device;
    }

    logaddr = find_new_chunk_address(Vcb, c->chunk_item->length);

    Vcb->superblock.chunk_root_generation = Vcb->superblock.generation;

    c->size = cisize;
    c->offset = logaddr;
    c->used = c->oldused = 0;
    c->cache = NULL;
    c->readonly = false;
    c->reloc = false;
    c->last_alloc_set = false;
    c->last_stripe = 0;
    c->cache_loaded = true;
    c->changed = false;
    c->space_changed = false;
    c->cache_outdated = false;
    c->using_fst_bitmaps = false;
    c->balance_num = 0;

    init_space_list(&c->space);
    init_space_list(&c->deleting);
    init_space_list(&c->untrimmed);
    InitializeListHead(&c->changed_extents);
    c->num_changed_extents = 0;
    c->changed_index = NULL;

    InitializeListHead(&c->range_locks);
    ExInitializeResourceLite(&c->range_locks_lock);
    KeInitializeEvent(&c->range_locks_event, NotificationEvent, false);

    InitializeListHead(&c->partial_stripes);
    ExInitializeResourceLite(&c->partial_stripes_lock);

    ExInitializeResourceLite(&c->lock);
    ExInitializeResourceLite(&c->changed_extents_lock);

    resources_init = true;

    Status = space_list_add2(&c->space, c->offset, c->chunk_item->length, NULL, NULL);
    if (!NT_SUCCESS(Status))
        goto end;

    Status = protect_superblocks(c);
    if (!NT_SUCCESS(Status))
        goto end;

    for (i = 0; i < num_stripes; i++) {
        Status = space_list_subtract2(&stripes[i].device->space,
                                      c->chunk_item->stripe[i].offset,
                                      stripe_size, NULL, NULL);
        if (!NT_SUCCESS(Status))
            goto end;

        stripes[i].device->devitem.bytes_used += stripe_size;
        stripes_used++;
    }

    Status = STATUS_SUCCESS;

    if (flags & BTRFS_BLOCK_GROUP_RAID5 || flags & BTRFS_BLOCK_GROUP_RAID6)
        set_incompat_flag(Vcb, BTRFS_FEATURE_INCOMPAT_RAID56);

    if (flags & BTRFS_BLOCK_GROUP_RAID1C3 || flags & BTRFS_BLOCK_GROUP_RAID1C4)
        set_incompat_flag(Vcb, BTRFS_FEATURE_INCOMPAT_RAID1C34);

end:
    if (!NT_SUCCESS(Status)) {
        // Undo everything for a chunk that couldn't be created: the devices' bytes_used, which a later commit
        // would write to the device items; the devices' free space, which stays missing until the next mount
        // if we're out of memory; the locks, as Windows keeps them in a list until they're deleted (Driver
        // Verifier: bugcheck C4/0xD2 under low resources simulation); and the free space entries.
        // protect_superblocks may have split or freed those, so s can't be freed on its own.
        for (i = 0; i < stripes_used; i++) {
            stripes[i].device->devitem.bytes_used -= stripe_size;

            if (!NT_SUCCESS(space_list_add2(&stripes[i].device->space, c->chunk_item->stripe[i].offset,
                                            stripe_size, NULL, NULL)))
                ERR("couldn't give back free space of device %I64x\n", stripes[i].device->devitem.devid);
        }

        if (c) {
            if (resources_init) {
                clear_space_list(&c->space);

                ExDeleteResourceLite(&c->range_locks_lock);
                ExDeleteResourceLite(&c->partial_stripes_lock);
                ExDeleteResourceLite(&c->lock);
                ExDeleteResourceLite(&c->changed_extents_lock);

                if (c->changed_index)
                    ExFreePool(c->changed_index);
            } else if (s)
                ExFreePool(s);

            if (c->devices)
                ExFreePool(c->devices);

            if (c->chunk_item)
                ExFreePool(c->chunk_item);

            ExFreePool(c);
        }
    } else {
        bool done = false;

        le = Vcb->chunks.Flink;
        while (le != &Vcb->chunks) {
            chunk* c2 = CONTAINING_RECORD(le, chunk, list_entry);

            if (c2->offset > c->offset) {
                InsertHeadList(le->Blink, &c->list_entry);
                done = true;
                break;
            }

            le = le->Flink;
        }

        if (!done)
            InsertTailList(&Vcb->chunks, &c->list_entry);

        index_chunks(Vcb);

        c->created = true;
        c->changed = true;
        c->space_changed = true;
        c->list_entry_balance.Flink = NULL;

        *pc = c;
    }

    if (stripes)
        ExFreePool(stripes);

    return Status;
}

__attribute__((nonnull(1,3)))
NTSTATUS alloc_chunk(device_extension* Vcb, uint64_t flags, chunk** pc, bool full_size) {
    NTSTATUS Status = alloc_chunk2(Vcb, flags, pc, full_size);

    if (Status == STATUS_DISK_FULL && reuse_dropped_chunks(Vcb, false))
        Status = alloc_chunk2(Vcb, flags, pc, full_size);

    if (Status == STATUS_DISK_FULL && !full_size && reuse_dropped_chunks(Vcb, true))
        Status = alloc_chunk2(Vcb, flags, pc, full_size);

    return Status;
}

__attribute__((nonnull(1,3,5,8)))
static NTSTATUS prepare_raid0_write(_Pre_satisfies_(_Curr_->chunk_item->num_stripes>0) _In_ chunk* c, _In_ uint64_t address, _In_reads_bytes_(length) void* data,
                                    _In_ uint32_t length, _In_ write_stripe* stripes, _In_ PIRP Irp, _In_ uint64_t irp_offset, _In_ write_data_context* wtc) {
    uint64_t startoff, endoff;
    uint16_t startoffstripe, endoffstripe, stripenum;
    uint64_t pos, *stripeoff;
    uint32_t i;
    bool file_write = Irp && Irp->MdlAddress && (Irp->MdlAddress->ByteOffset == 0);
    PMDL master_mdl;
    PFN_NUMBER* pfns;

    get_raid0_offset(address - c->offset, c->chunk_item->stripe_len, c->chunk_item->num_stripes, &startoff, &startoffstripe);
    get_raid0_offset(address + length - c->offset - 1, c->chunk_item->stripe_len, c->chunk_item->num_stripes, &endoff, &endoffstripe);

    if (file_write) {
        master_mdl = Irp->MdlAddress;

        pfns = (PFN_NUMBER*)(Irp->MdlAddress + 1);
        pfns = &pfns[irp_offset >> PAGE_SHIFT];
    } else if (((ULONG_PTR)data % PAGE_SIZE) != 0) {
        wtc->scratch = alloc_patiently(NonPagedPool, length);
        if (!wtc->scratch) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        RtlCopyMemory(wtc->scratch, data, length);

        master_mdl = alloc_mdl_patiently(wtc->scratch, length);
        if (!master_mdl) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        MmBuildMdlForNonPagedPool(master_mdl);

        wtc->mdl = master_mdl;

        pfns = (PFN_NUMBER*)(master_mdl + 1);
    } else {
        NTSTATUS Status;

        master_mdl = alloc_mdl_patiently(data, length);
        if (!master_mdl) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        Status = lock_pages_patiently(master_mdl, IoReadAccess);
        if (!NT_SUCCESS(Status)) {
            ERR("lock_pages_patiently returned %08lx\n", Status);
            IoFreeMdl(master_mdl);
            return Status;
        }

        wtc->mdl = master_mdl;

        pfns = (PFN_NUMBER*)(master_mdl + 1);
    }

    for (i = 0; i < c->chunk_item->num_stripes; i++) {
        if (startoffstripe > i)
            stripes[i].start = startoff - (startoff % c->chunk_item->stripe_len) + c->chunk_item->stripe_len;
        else if (startoffstripe == i)
            stripes[i].start = startoff;
        else
            stripes[i].start = startoff - (startoff % c->chunk_item->stripe_len);

        if (endoffstripe > i)
            stripes[i].end = endoff - (endoff % c->chunk_item->stripe_len) + c->chunk_item->stripe_len;
        else if (endoffstripe == i)
            stripes[i].end = endoff + 1;
        else
            stripes[i].end = endoff - (endoff % c->chunk_item->stripe_len);

        if (stripes[i].start != stripes[i].end) {
            stripes[i].mdl = alloc_mdl_patiently(NULL, (ULONG)(stripes[i].end - stripes[i].start));
            if (!stripes[i].mdl) {
                ERR("IoAllocateMdl failed\n");
                return STATUS_INSUFFICIENT_RESOURCES;
            }
        }
    }

    stripeoff = alloc_patiently(PagedPool, sizeof(uint64_t) * c->chunk_item->num_stripes);
    if (!stripeoff) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    pos = 0;
    RtlZeroMemory(stripeoff, sizeof(uint64_t) * c->chunk_item->num_stripes);

    stripenum = startoffstripe;

    while (pos < length) {
        PFN_NUMBER* stripe_pfns = (PFN_NUMBER*)(stripes[stripenum].mdl + 1);

        if (pos == 0) {
            uint32_t writelen = (uint32_t)min(stripes[stripenum].end - stripes[stripenum].start,
                                          c->chunk_item->stripe_len - (stripes[stripenum].start % c->chunk_item->stripe_len));

            RtlCopyMemory(stripe_pfns, pfns, writelen * sizeof(PFN_NUMBER) >> PAGE_SHIFT);

            stripeoff[stripenum] += writelen;
            pos += writelen;
        } else if (length - pos < c->chunk_item->stripe_len) {
            RtlCopyMemory(&stripe_pfns[stripeoff[stripenum] >> PAGE_SHIFT], &pfns[pos >> PAGE_SHIFT], (ULONG)((length - pos) * sizeof(PFN_NUMBER) >> PAGE_SHIFT));
            break;
        } else {
            RtlCopyMemory(&stripe_pfns[stripeoff[stripenum] >> PAGE_SHIFT], &pfns[pos >> PAGE_SHIFT], (ULONG)(c->chunk_item->stripe_len * sizeof(PFN_NUMBER) >> PAGE_SHIFT));

            stripeoff[stripenum] += c->chunk_item->stripe_len;
            pos += c->chunk_item->stripe_len;
        }

        stripenum = (stripenum + 1) % c->chunk_item->num_stripes;
    }

    ExFreePool(stripeoff);

    return STATUS_SUCCESS;
}

__attribute__((nonnull(1,3,5,8)))
static NTSTATUS prepare_raid10_write(_Pre_satisfies_(_Curr_->chunk_item->sub_stripes>0&&_Curr_->chunk_item->num_stripes>=_Curr_->chunk_item->sub_stripes) _In_ chunk* c,
                                     _In_ uint64_t address, _In_reads_bytes_(length) void* data, _In_ uint32_t length, _In_ write_stripe* stripes,
                                     _In_ PIRP Irp, _In_ uint64_t irp_offset, _In_ write_data_context* wtc) {
    uint64_t startoff, endoff;
    uint16_t startoffstripe, endoffstripe, stripenum;
    uint64_t pos, *stripeoff;
    uint32_t i;
    bool file_write = Irp && Irp->MdlAddress && (Irp->MdlAddress->ByteOffset == 0);
    PMDL master_mdl;
    PFN_NUMBER* pfns;

    get_raid0_offset(address - c->offset, c->chunk_item->stripe_len, c->chunk_item->num_stripes / c->chunk_item->sub_stripes, &startoff, &startoffstripe);
    get_raid0_offset(address + length - c->offset - 1, c->chunk_item->stripe_len, c->chunk_item->num_stripes / c->chunk_item->sub_stripes, &endoff, &endoffstripe);

    stripenum = startoffstripe;
    startoffstripe *= c->chunk_item->sub_stripes;
    endoffstripe *= c->chunk_item->sub_stripes;

    if (file_write) {
        master_mdl = Irp->MdlAddress;

        pfns = (PFN_NUMBER*)(Irp->MdlAddress + 1);
        pfns = &pfns[irp_offset >> PAGE_SHIFT];
    } else if (((ULONG_PTR)data % PAGE_SIZE) != 0) {
        wtc->scratch = alloc_patiently(NonPagedPool, length);
        if (!wtc->scratch) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        RtlCopyMemory(wtc->scratch, data, length);

        master_mdl = alloc_mdl_patiently(wtc->scratch, length);
        if (!master_mdl) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        MmBuildMdlForNonPagedPool(master_mdl);

        wtc->mdl = master_mdl;

        pfns = (PFN_NUMBER*)(master_mdl + 1);
    } else {
        NTSTATUS Status;

        master_mdl = alloc_mdl_patiently(data, length);
        if (!master_mdl) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        Status = lock_pages_patiently(master_mdl, IoReadAccess);
        if (!NT_SUCCESS(Status)) {
            ERR("lock_pages_patiently returned %08lx\n", Status);
            IoFreeMdl(master_mdl);
            return Status;
        }

        wtc->mdl = master_mdl;

        pfns = (PFN_NUMBER*)(master_mdl + 1);
    }

    for (i = 0; i < c->chunk_item->num_stripes; i += c->chunk_item->sub_stripes) {
        uint16_t j;

        if (startoffstripe > i)
            stripes[i].start = startoff - (startoff % c->chunk_item->stripe_len) + c->chunk_item->stripe_len;
        else if (startoffstripe == i)
            stripes[i].start = startoff;
        else
            stripes[i].start = startoff - (startoff % c->chunk_item->stripe_len);

        if (endoffstripe > i)
            stripes[i].end = endoff - (endoff % c->chunk_item->stripe_len) + c->chunk_item->stripe_len;
        else if (endoffstripe == i)
            stripes[i].end = endoff + 1;
        else
            stripes[i].end = endoff - (endoff % c->chunk_item->stripe_len);

        stripes[i].mdl = alloc_mdl_patiently(NULL, (ULONG)(stripes[i].end - stripes[i].start));
        if (!stripes[i].mdl) {
            ERR("IoAllocateMdl failed\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        for (j = 1; j < c->chunk_item->sub_stripes; j++) {
            stripes[i+j].start = stripes[i].start;
            stripes[i+j].end = stripes[i].end;
            stripes[i+j].data = stripes[i].data;
            stripes[i+j].mdl = stripes[i].mdl;
        }
    }

    pos = 0;

    stripeoff = alloc_patiently(PagedPool, sizeof(uint64_t) * c->chunk_item->num_stripes / c->chunk_item->sub_stripes);
    if (!stripeoff) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(stripeoff, sizeof(uint64_t) * c->chunk_item->num_stripes / c->chunk_item->sub_stripes);

    while (pos < length) {
        PFN_NUMBER* stripe_pfns = (PFN_NUMBER*)(stripes[stripenum * c->chunk_item->sub_stripes].mdl + 1);

        if (pos == 0) {
            uint32_t writelen = (uint32_t)min(stripes[stripenum * c->chunk_item->sub_stripes].end - stripes[stripenum * c->chunk_item->sub_stripes].start,
                                          c->chunk_item->stripe_len - (stripes[stripenum * c->chunk_item->sub_stripes].start % c->chunk_item->stripe_len));

            RtlCopyMemory(stripe_pfns, pfns, writelen * sizeof(PFN_NUMBER) >> PAGE_SHIFT);

            stripeoff[stripenum] += writelen;
            pos += writelen;
        } else if (length - pos < c->chunk_item->stripe_len) {
            RtlCopyMemory(&stripe_pfns[stripeoff[stripenum] >> PAGE_SHIFT], &pfns[pos >> PAGE_SHIFT], (ULONG)((length - pos) * sizeof(PFN_NUMBER) >> PAGE_SHIFT));
            break;
        } else {
            RtlCopyMemory(&stripe_pfns[stripeoff[stripenum] >> PAGE_SHIFT], &pfns[pos >> PAGE_SHIFT], (ULONG)(c->chunk_item->stripe_len * sizeof(PFN_NUMBER) >> PAGE_SHIFT));

            stripeoff[stripenum] += c->chunk_item->stripe_len;
            pos += c->chunk_item->stripe_len;
        }

        stripenum = (stripenum + 1) % (c->chunk_item->num_stripes / c->chunk_item->sub_stripes);
    }

    ExFreePool(stripeoff);

    return STATUS_SUCCESS;
}

__attribute__((nonnull(1,2,5)))
static NTSTATUS add_partial_stripe(device_extension* Vcb, chunk* c, uint64_t address, uint32_t length, void* data) {
    NTSTATUS Status;
    LIST_ENTRY* le;
    partial_stripe* ps;
    uint64_t stripe_addr;
    uint16_t num_data_stripes;

    num_data_stripes = c->chunk_item->num_stripes - (c->chunk_item->type & BTRFS_BLOCK_GROUP_RAID5 ? 1 : 2);
    stripe_addr = address - ((address - c->offset) % (num_data_stripes * c->chunk_item->stripe_len));

    ExAcquireResourceExclusiveLite(&c->partial_stripes_lock, true);

    le = c->partial_stripes.Flink;
    while (le != &c->partial_stripes) {
        ps = CONTAINING_RECORD(le, partial_stripe, list_entry);

        if (ps->address == stripe_addr) {
            // update existing entry

            RtlCopyMemory(ps->data + address - stripe_addr, data, length);
            RtlClearBits(&ps->bmp, (ULONG)((address - stripe_addr) >> Vcb->sector_shift), length >> Vcb->sector_shift);

            // if now filled, flush
            if (RtlAreBitsClear(&ps->bmp, 0, (ULONG)((num_data_stripes * c->chunk_item->stripe_len) >> Vcb->sector_shift))) {
                Status = flush_partial_stripe(Vcb, c, ps);
                if (!NT_SUCCESS(Status)) {
                    ERR("flush_partial_stripe returned %08lx\n", Status);
                    goto end;
                }

                RemoveEntryList(&ps->list_entry);

                if (ps->bmparr)
                    ExFreePool(ps->bmparr);

                ExFreePool(ps);
            }

            Status = STATUS_SUCCESS;
            goto end;
        } else if (ps->address > stripe_addr)
            break;

        le = le->Flink;
    }

    // add new entry

    ps = alloc_patiently(NonPagedPool, offsetof(partial_stripe, data[0]) + (ULONG)(num_data_stripes * c->chunk_item->stripe_len));
    if (!ps) {
        ERR("out of memory\n");
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto end;
    }

    ps->bmplen = (ULONG)(num_data_stripes * c->chunk_item->stripe_len) >> Vcb->sector_shift;

    ps->address = stripe_addr;
    ps->bmparr = alloc_patiently(NonPagedPool, (size_t)sector_align(((ps->bmplen / 8) + 1), sizeof(ULONG)));
    if (!ps->bmparr) {
        ERR("out of memory\n");
        ExFreePool(ps);
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto end;
    }

    RtlInitializeBitMap(&ps->bmp, ps->bmparr, ps->bmplen);
    RtlSetAllBits(&ps->bmp);

    RtlCopyMemory(ps->data + address - stripe_addr, data, length);
    RtlClearBits(&ps->bmp, (ULONG)((address - stripe_addr) >> Vcb->sector_shift), length >> Vcb->sector_shift);

    InsertHeadList(le->Blink, &ps->list_entry);

    Status = STATUS_SUCCESS;

end:
    ExReleaseResourceLite(&c->partial_stripes_lock);

    return Status;
}

typedef struct {
    PMDL mdl;
    PFN_NUMBER* pfns;
} log_stripe;

__attribute__((nonnull(1,2,4,6,10)))
static NTSTATUS prepare_raid5_write(device_extension* Vcb, chunk* c, uint64_t address, void* data, uint32_t length, write_stripe* stripes, PIRP Irp,
                                    uint64_t irp_offset, ULONG priority, write_data_context* wtc) {
    uint64_t startoff, endoff, parity_start, parity_end;
    uint16_t startoffstripe, endoffstripe, parity, num_data_stripes = c->chunk_item->num_stripes - 1;
    uint64_t pos, parity_pos, *stripeoff = NULL;
    uint32_t i;
    bool file_write = Irp && Irp->MdlAddress && (Irp->MdlAddress->ByteOffset == 0);
    PMDL master_mdl;
    NTSTATUS Status;
    PFN_NUMBER *pfns, *parity_pfns;
    log_stripe* log_stripes = NULL;

    if ((address + length - c->offset) % (num_data_stripes * c->chunk_item->stripe_len) > 0) {
        uint64_t delta = (address + length - c->offset) % (num_data_stripes * c->chunk_item->stripe_len);

        delta = min(length, delta);
        Status = add_partial_stripe(Vcb, c, address + length - delta, (uint32_t)delta, (uint8_t*)data + length - delta);
        if (!NT_SUCCESS(Status)) {
            ERR("add_partial_stripe returned %08lx\n", Status);
            goto exit;
        }

        length -= (uint32_t)delta;
    }

    if (length > 0 && (address - c->offset) % (num_data_stripes * c->chunk_item->stripe_len) > 0) {
        uint64_t delta = (num_data_stripes * c->chunk_item->stripe_len) - ((address - c->offset) % (num_data_stripes * c->chunk_item->stripe_len));

        Status = add_partial_stripe(Vcb, c, address, (uint32_t)delta, data);
        if (!NT_SUCCESS(Status)) {
            ERR("add_partial_stripe returned %08lx\n", Status);
            goto exit;
        }

        address += delta;
        length -= (uint32_t)delta;
        irp_offset += delta;
        data = (uint8_t*)data + delta;
    }

    if (length == 0) {
        Status = STATUS_SUCCESS;
        goto exit;
    }

    get_raid0_offset(address - c->offset, c->chunk_item->stripe_len, num_data_stripes, &startoff, &startoffstripe);
    get_raid0_offset(address + length - c->offset - 1, c->chunk_item->stripe_len, num_data_stripes, &endoff, &endoffstripe);

    pos = 0;
    while (pos < length) {
        parity = (((address - c->offset + pos) / (num_data_stripes * c->chunk_item->stripe_len)) + num_data_stripes) % c->chunk_item->num_stripes;

        if (pos == 0) {
            uint16_t stripe = (parity + startoffstripe + 1) % c->chunk_item->num_stripes;
            ULONG skip, writelen;

            i = startoffstripe;
            while (stripe != parity) {
                if (i == startoffstripe) {
                    writelen = (ULONG)min(length, c->chunk_item->stripe_len - (startoff % c->chunk_item->stripe_len));

                    stripes[stripe].start = startoff;
                    stripes[stripe].end = startoff + writelen;

                    pos += writelen;

                    if (pos == length)
                        break;
                } else {
                    writelen = (ULONG)min(length - pos, c->chunk_item->stripe_len);

                    stripes[stripe].start = startoff - (startoff % c->chunk_item->stripe_len);
                    stripes[stripe].end = stripes[stripe].start + writelen;

                    pos += writelen;

                    if (pos == length)
                        break;
                }

                i++;
                stripe = (stripe + 1) % c->chunk_item->num_stripes;
            }

            if (pos == length)
                break;

            for (i = 0; i < startoffstripe; i++) {
                stripe = (parity + i + 1) % c->chunk_item->num_stripes;

                stripes[stripe].start = stripes[stripe].end = startoff - (startoff % c->chunk_item->stripe_len) + c->chunk_item->stripe_len;
            }

            stripes[parity].start = stripes[parity].end = startoff - (startoff % c->chunk_item->stripe_len) + c->chunk_item->stripe_len;

            if (length - pos > c->chunk_item->num_stripes * num_data_stripes * c->chunk_item->stripe_len) {
                skip = (ULONG)(((length - pos) / (c->chunk_item->num_stripes * num_data_stripes * c->chunk_item->stripe_len)) - 1);

                for (i = 0; i < c->chunk_item->num_stripes; i++) {
                    stripes[i].end += skip * c->chunk_item->num_stripes * c->chunk_item->stripe_len;
                }

                pos += skip * num_data_stripes * c->chunk_item->num_stripes * c->chunk_item->stripe_len;
            }
        } else if (length - pos >= c->chunk_item->stripe_len * num_data_stripes) {
            for (i = 0; i < c->chunk_item->num_stripes; i++) {
                stripes[i].end += c->chunk_item->stripe_len;
            }

            pos += c->chunk_item->stripe_len * num_data_stripes;
        } else {
            uint16_t stripe = (parity + 1) % c->chunk_item->num_stripes;

            i = 0;
            while (stripe != parity) {
                if (endoffstripe == i) {
                    stripes[stripe].end = endoff + 1;
                    break;
                } else if (endoffstripe > i)
                    stripes[stripe].end = endoff - (endoff % c->chunk_item->stripe_len) + c->chunk_item->stripe_len;

                i++;
                stripe = (stripe + 1) % c->chunk_item->num_stripes;
            }

            break;
        }
    }

    parity_start = 0xffffffffffffffff;
    parity_end = 0;

    for (i = 0; i < c->chunk_item->num_stripes; i++) {
        if (stripes[i].start != 0 || stripes[i].end != 0) {
            parity_start = min(stripes[i].start, parity_start);
            parity_end = max(stripes[i].end, parity_end);
        }
    }

    if (parity_end == parity_start) {
        Status = STATUS_SUCCESS;
        goto exit;
    }

    parity = (((address - c->offset) / (num_data_stripes * c->chunk_item->stripe_len)) + num_data_stripes) % c->chunk_item->num_stripes;
    stripes[parity].start = parity_start;

    parity = (((address - c->offset + length - 1) / (num_data_stripes * c->chunk_item->stripe_len)) + num_data_stripes) % c->chunk_item->num_stripes;
    stripes[parity].end = parity_end;

    log_stripes = alloc_patiently(NonPagedPool, sizeof(log_stripe) * num_data_stripes);
    if (!log_stripes) {
        ERR("out of memory\n");
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto exit;
    }

    RtlZeroMemory(log_stripes, sizeof(log_stripe) * num_data_stripes);

    for (i = 0; i < num_data_stripes; i++) {
        log_stripes[i].mdl = alloc_mdl_patiently(NULL, (ULONG)(parity_end - parity_start));
        if (!log_stripes[i].mdl) {
            ERR("out of memory\n");
            Status = STATUS_INSUFFICIENT_RESOURCES;
            goto exit;
        }

        log_stripes[i].mdl->MdlFlags |= MDL_PARTIAL;
        log_stripes[i].pfns = (PFN_NUMBER*)(log_stripes[i].mdl + 1);
    }

    wtc->parity1 = alloc_patiently(NonPagedPool, (ULONG)(parity_end - parity_start));
    if (!wtc->parity1) {
        ERR("out of memory\n");
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto exit;
    }

    wtc->parity1_mdl = alloc_mdl_patiently(wtc->parity1, (ULONG)(parity_end - parity_start));
    if (!wtc->parity1_mdl) {
        ERR("out of memory\n");
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto exit;
    }

    MmBuildMdlForNonPagedPool(wtc->parity1_mdl);

    if (file_write)
        master_mdl = Irp->MdlAddress;
    else if (((ULONG_PTR)data % PAGE_SIZE) != 0) {
        wtc->scratch = alloc_patiently(NonPagedPool, length);
        if (!wtc->scratch) {
            ERR("out of memory\n");
            Status = STATUS_INSUFFICIENT_RESOURCES;
            goto exit;
        }

        RtlCopyMemory(wtc->scratch, data, length);

        master_mdl = alloc_mdl_patiently(wtc->scratch, length);
        if (!master_mdl) {
            ERR("out of memory\n");
            Status = STATUS_INSUFFICIENT_RESOURCES;
            goto exit;
        }

        MmBuildMdlForNonPagedPool(master_mdl);

        wtc->mdl = master_mdl;
    } else {
        master_mdl = alloc_mdl_patiently(data, length);
        if (!master_mdl) {
            ERR("out of memory\n");
            Status = STATUS_INSUFFICIENT_RESOURCES;
            goto exit;
        }

        Status = lock_pages_patiently(master_mdl, IoReadAccess);
        if (!NT_SUCCESS(Status)) {
            ERR("lock_pages_patiently returned %08lx\n", Status);
            IoFreeMdl(master_mdl);
            goto exit;
        }

        wtc->mdl = master_mdl;
    }

    pfns = (PFN_NUMBER*)(master_mdl + 1);
    parity_pfns = (PFN_NUMBER*)(wtc->parity1_mdl + 1);

    if (file_write)
        pfns = &pfns[irp_offset >> PAGE_SHIFT];

    for (i = 0; i < c->chunk_item->num_stripes; i++) {
        if (stripes[i].start != stripes[i].end) {
            stripes[i].mdl = alloc_mdl_patiently((uint8_t*)MmGetMdlVirtualAddress(master_mdl) + irp_offset, (ULONG)(stripes[i].end - stripes[i].start));
            if (!stripes[i].mdl) {
                ERR("IoAllocateMdl failed\n");
                Status = STATUS_INSUFFICIENT_RESOURCES;
                goto exit;
            }
        }
    }

    stripeoff = alloc_patiently(PagedPool, sizeof(uint64_t) * c->chunk_item->num_stripes);
    if (!stripeoff) {
        ERR("out of memory\n");
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto exit;
    }

    RtlZeroMemory(stripeoff, sizeof(uint64_t) * c->chunk_item->num_stripes);

    pos = 0;
    parity_pos = 0;

    while (pos < length) {
        PFN_NUMBER* stripe_pfns;

        parity = (((address - c->offset + pos) / (num_data_stripes * c->chunk_item->stripe_len)) + num_data_stripes) % c->chunk_item->num_stripes;

        if (pos == 0) {
            uint16_t stripe = (parity + startoffstripe + 1) % c->chunk_item->num_stripes;
            uint32_t writelen = (uint32_t)min(length - pos, min(stripes[stripe].end - stripes[stripe].start,
                                                            c->chunk_item->stripe_len - (stripes[stripe].start % c->chunk_item->stripe_len)));
            uint32_t maxwritelen = writelen;

            stripe_pfns = (PFN_NUMBER*)(stripes[stripe].mdl + 1);

            RtlCopyMemory(stripe_pfns, pfns, writelen * sizeof(PFN_NUMBER) >> PAGE_SHIFT);

            RtlCopyMemory(log_stripes[startoffstripe].pfns, pfns, writelen * sizeof(PFN_NUMBER) >> PAGE_SHIFT);
            log_stripes[startoffstripe].pfns += writelen >> PAGE_SHIFT;

            stripeoff[stripe] = writelen;
            pos += writelen;

            stripe = (stripe + 1) % c->chunk_item->num_stripes;
            i = startoffstripe + 1;

            while (stripe != parity) {
                stripe_pfns = (PFN_NUMBER*)(stripes[stripe].mdl + 1);
                writelen = (uint32_t)min(length - pos, min(stripes[stripe].end - stripes[stripe].start, c->chunk_item->stripe_len));

                if (writelen == 0)
                    break;

                if (writelen > maxwritelen)
                    maxwritelen = writelen;

                RtlCopyMemory(stripe_pfns, &pfns[pos >> PAGE_SHIFT], writelen * sizeof(PFN_NUMBER) >> PAGE_SHIFT);

                RtlCopyMemory(log_stripes[i].pfns, &pfns[pos >> PAGE_SHIFT], writelen * sizeof(PFN_NUMBER) >> PAGE_SHIFT);
                log_stripes[i].pfns += writelen >> PAGE_SHIFT;

                stripeoff[stripe] = writelen;
                pos += writelen;

                stripe = (stripe + 1) % c->chunk_item->num_stripes;
                i++;
            }

            stripe_pfns = (PFN_NUMBER*)(stripes[parity].mdl + 1);

            RtlCopyMemory(stripe_pfns, parity_pfns, maxwritelen * sizeof(PFN_NUMBER) >> PAGE_SHIFT);
            stripeoff[parity] = maxwritelen;
            parity_pos = maxwritelen;
        } else if (length - pos >= c->chunk_item->stripe_len * num_data_stripes) {
            uint16_t stripe = (parity + 1) % c->chunk_item->num_stripes;

            i = 0;
            while (stripe != parity) {
                stripe_pfns = (PFN_NUMBER*)(stripes[stripe].mdl + 1);

                RtlCopyMemory(&stripe_pfns[stripeoff[stripe] >> PAGE_SHIFT], &pfns[pos >> PAGE_SHIFT], (ULONG)(c->chunk_item->stripe_len * sizeof(PFN_NUMBER) >> PAGE_SHIFT));

                RtlCopyMemory(log_stripes[i].pfns, &pfns[pos >> PAGE_SHIFT], (ULONG)(c->chunk_item->stripe_len * sizeof(PFN_NUMBER) >> PAGE_SHIFT));
                log_stripes[i].pfns += c->chunk_item->stripe_len >> PAGE_SHIFT;

                stripeoff[stripe] += c->chunk_item->stripe_len;
                pos += c->chunk_item->stripe_len;

                stripe = (stripe + 1) % c->chunk_item->num_stripes;
                i++;
            }

            stripe_pfns = (PFN_NUMBER*)(stripes[parity].mdl + 1);

            RtlCopyMemory(&stripe_pfns[stripeoff[parity] >> PAGE_SHIFT], &parity_pfns[parity_pos >> PAGE_SHIFT], (ULONG)(c->chunk_item->stripe_len * sizeof(PFN_NUMBER) >> PAGE_SHIFT));
            stripeoff[parity] += c->chunk_item->stripe_len;
            parity_pos += c->chunk_item->stripe_len;
        } else {
            uint16_t stripe = (parity + 1) % c->chunk_item->num_stripes;
            uint32_t writelen, maxwritelen = 0;

            i = 0;
            while (pos < length) {
                stripe_pfns = (PFN_NUMBER*)(stripes[stripe].mdl + 1);
                writelen = (uint32_t)min(length - pos, min(stripes[stripe].end - stripes[stripe].start, c->chunk_item->stripe_len));

                if (writelen == 0)
                    break;

                if (writelen > maxwritelen)
                    maxwritelen = writelen;

                RtlCopyMemory(&stripe_pfns[stripeoff[stripe] >> PAGE_SHIFT], &pfns[pos >> PAGE_SHIFT], writelen * sizeof(PFN_NUMBER) >> PAGE_SHIFT);

                RtlCopyMemory(log_stripes[i].pfns, &pfns[pos >> PAGE_SHIFT], writelen * sizeof(PFN_NUMBER) >> PAGE_SHIFT);
                log_stripes[i].pfns += writelen >> PAGE_SHIFT;

                stripeoff[stripe] += writelen;
                pos += writelen;

                stripe = (stripe + 1) % c->chunk_item->num_stripes;
                i++;
            }

            stripe_pfns = (PFN_NUMBER*)(stripes[parity].mdl + 1);

            RtlCopyMemory(&stripe_pfns[stripeoff[parity] >> PAGE_SHIFT], &parity_pfns[parity_pos >> PAGE_SHIFT], maxwritelen * sizeof(PFN_NUMBER) >> PAGE_SHIFT);
        }
    }

    for (i = 0; i < num_data_stripes; i++) {
        uint8_t* ss = MmGetSystemAddressForMdlSafe(log_stripes[i].mdl, priority);

        if (!ss) {
            ERR("MmGetSystemAddressForMdlSafe failed\n");
            Status = STATUS_INSUFFICIENT_RESOURCES;
            goto exit;
        }

        if (i == 0)
            RtlCopyMemory(wtc->parity1, ss, (uint32_t)(parity_end - parity_start));
        else
            do_xor(wtc->parity1, ss, (uint32_t)(parity_end - parity_start));
    }

    Status = STATUS_SUCCESS;

exit:
    if (log_stripes) {
        for (i = 0; i < num_data_stripes; i++) {
            if (log_stripes[i].mdl)
                IoFreeMdl(log_stripes[i].mdl);
        }

        ExFreePool(log_stripes);
    }

    if (stripeoff)
        ExFreePool(stripeoff);

    return Status;
}

__attribute__((nonnull(1,2,4,6,10)))
static NTSTATUS prepare_raid6_write(device_extension* Vcb, chunk* c, uint64_t address, void* data, uint32_t length, write_stripe* stripes, PIRP Irp,
                                    uint64_t irp_offset, ULONG priority, write_data_context* wtc) {
    uint64_t startoff, endoff, parity_start, parity_end;
    uint16_t startoffstripe, endoffstripe, parity1, num_data_stripes = c->chunk_item->num_stripes - 2;
    uint64_t pos, parity_pos, *stripeoff = NULL;
    uint32_t i;
    bool file_write = Irp && Irp->MdlAddress && (Irp->MdlAddress->ByteOffset == 0);
    PMDL master_mdl;
    NTSTATUS Status;
    PFN_NUMBER *pfns, *parity1_pfns, *parity2_pfns;
    log_stripe* log_stripes = NULL;

    if ((address + length - c->offset) % (num_data_stripes * c->chunk_item->stripe_len) > 0) {
        uint64_t delta = (address + length - c->offset) % (num_data_stripes * c->chunk_item->stripe_len);

        delta = min(length, delta);
        Status = add_partial_stripe(Vcb, c, address + length - delta, (uint32_t)delta, (uint8_t*)data + length - delta);
        if (!NT_SUCCESS(Status)) {
            ERR("add_partial_stripe returned %08lx\n", Status);
            goto exit;
        }

        length -= (uint32_t)delta;
    }

    if (length > 0 && (address - c->offset) % (num_data_stripes * c->chunk_item->stripe_len) > 0) {
        uint64_t delta = (num_data_stripes * c->chunk_item->stripe_len) - ((address - c->offset) % (num_data_stripes * c->chunk_item->stripe_len));

        Status = add_partial_stripe(Vcb, c, address, (uint32_t)delta, data);
        if (!NT_SUCCESS(Status)) {
            ERR("add_partial_stripe returned %08lx\n", Status);
            goto exit;
        }

        address += delta;
        length -= (uint32_t)delta;
        irp_offset += delta;
        data = (uint8_t*)data + delta;
    }

    if (length == 0) {
        Status = STATUS_SUCCESS;
        goto exit;
    }

    get_raid0_offset(address - c->offset, c->chunk_item->stripe_len, num_data_stripes, &startoff, &startoffstripe);
    get_raid0_offset(address + length - c->offset - 1, c->chunk_item->stripe_len, num_data_stripes, &endoff, &endoffstripe);

    pos = 0;
    while (pos < length) {
        parity1 = (((address - c->offset + pos) / (num_data_stripes * c->chunk_item->stripe_len)) + num_data_stripes) % c->chunk_item->num_stripes;

        if (pos == 0) {
            uint16_t stripe = (parity1 + startoffstripe + 2) % c->chunk_item->num_stripes;
            uint16_t parity2 = (parity1 + 1) % c->chunk_item->num_stripes;
            ULONG skip, writelen;

            i = startoffstripe;
            while (stripe != parity1) {
                if (i == startoffstripe) {
                    writelen = (ULONG)min(length, c->chunk_item->stripe_len - (startoff % c->chunk_item->stripe_len));

                    stripes[stripe].start = startoff;
                    stripes[stripe].end = startoff + writelen;

                    pos += writelen;

                    if (pos == length)
                        break;
                } else {
                    writelen = (ULONG)min(length - pos, c->chunk_item->stripe_len);

                    stripes[stripe].start = startoff - (startoff % c->chunk_item->stripe_len);
                    stripes[stripe].end = stripes[stripe].start + writelen;

                    pos += writelen;

                    if (pos == length)
                        break;
                }

                i++;
                stripe = (stripe + 1) % c->chunk_item->num_stripes;
            }

            if (pos == length)
                break;

            for (i = 0; i < startoffstripe; i++) {
                stripe = (parity1 + i + 2) % c->chunk_item->num_stripes;

                stripes[stripe].start = stripes[stripe].end = startoff - (startoff % c->chunk_item->stripe_len) + c->chunk_item->stripe_len;
            }

            stripes[parity1].start = stripes[parity1].end = stripes[parity2].start = stripes[parity2].end =
                startoff - (startoff % c->chunk_item->stripe_len) + c->chunk_item->stripe_len;

            if (length - pos > c->chunk_item->num_stripes * num_data_stripes * c->chunk_item->stripe_len) {
                skip = (ULONG)(((length - pos) / (c->chunk_item->num_stripes * num_data_stripes * c->chunk_item->stripe_len)) - 1);

                for (i = 0; i < c->chunk_item->num_stripes; i++) {
                    stripes[i].end += skip * c->chunk_item->num_stripes * c->chunk_item->stripe_len;
                }

                pos += skip * num_data_stripes * c->chunk_item->num_stripes * c->chunk_item->stripe_len;
            }
        } else if (length - pos >= c->chunk_item->stripe_len * num_data_stripes) {
            for (i = 0; i < c->chunk_item->num_stripes; i++) {
                stripes[i].end += c->chunk_item->stripe_len;
            }

            pos += c->chunk_item->stripe_len * num_data_stripes;
        } else {
            uint16_t stripe = (parity1 + 2) % c->chunk_item->num_stripes;

            i = 0;
            while (stripe != parity1) {
                if (endoffstripe == i) {
                    stripes[stripe].end = endoff + 1;
                    break;
                } else if (endoffstripe > i)
                    stripes[stripe].end = endoff - (endoff % c->chunk_item->stripe_len) + c->chunk_item->stripe_len;

                i++;
                stripe = (stripe + 1) % c->chunk_item->num_stripes;
            }

            break;
        }
    }

    parity_start = 0xffffffffffffffff;
    parity_end = 0;

    for (i = 0; i < c->chunk_item->num_stripes; i++) {
        if (stripes[i].start != 0 || stripes[i].end != 0) {
            parity_start = min(stripes[i].start, parity_start);
            parity_end = max(stripes[i].end, parity_end);
        }
    }

    if (parity_end == parity_start) {
        Status = STATUS_SUCCESS;
        goto exit;
    }

    parity1 = (((address - c->offset) / (num_data_stripes * c->chunk_item->stripe_len)) + num_data_stripes) % c->chunk_item->num_stripes;
    stripes[parity1].start = stripes[(parity1 + 1) % c->chunk_item->num_stripes].start = parity_start;

    parity1 = (((address - c->offset + length - 1) / (num_data_stripes * c->chunk_item->stripe_len)) + num_data_stripes) % c->chunk_item->num_stripes;
    stripes[parity1].end = stripes[(parity1 + 1) % c->chunk_item->num_stripes].end = parity_end;

    log_stripes = alloc_patiently(NonPagedPool, sizeof(log_stripe) * num_data_stripes);
    if (!log_stripes) {
        ERR("out of memory\n");
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto exit;
    }

    RtlZeroMemory(log_stripes, sizeof(log_stripe) * num_data_stripes);

    for (i = 0; i < num_data_stripes; i++) {
        log_stripes[i].mdl = alloc_mdl_patiently(NULL, (ULONG)(parity_end - parity_start));
        if (!log_stripes[i].mdl) {
            ERR("out of memory\n");
            Status = STATUS_INSUFFICIENT_RESOURCES;
            goto exit;
        }

        log_stripes[i].mdl->MdlFlags |= MDL_PARTIAL;
        log_stripes[i].pfns = (PFN_NUMBER*)(log_stripes[i].mdl + 1);
    }

    wtc->parity1 = alloc_patiently(NonPagedPool, (ULONG)(parity_end - parity_start));
    if (!wtc->parity1) {
        ERR("out of memory\n");
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto exit;
    }

    wtc->parity2 = alloc_patiently(NonPagedPool, (ULONG)(parity_end - parity_start));
    if (!wtc->parity2) {
        ERR("out of memory\n");
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto exit;
    }

    wtc->parity1_mdl = alloc_mdl_patiently(wtc->parity1, (ULONG)(parity_end - parity_start));
    if (!wtc->parity1_mdl) {
        ERR("out of memory\n");
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto exit;
    }

    MmBuildMdlForNonPagedPool(wtc->parity1_mdl);

    wtc->parity2_mdl = alloc_mdl_patiently(wtc->parity2, (ULONG)(parity_end - parity_start));
    if (!wtc->parity2_mdl) {
        ERR("out of memory\n");
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto exit;
    }

    MmBuildMdlForNonPagedPool(wtc->parity2_mdl);

    if (file_write)
        master_mdl = Irp->MdlAddress;
    else if (((ULONG_PTR)data % PAGE_SIZE) != 0) {
        wtc->scratch = alloc_patiently(NonPagedPool, length);
        if (!wtc->scratch) {
            ERR("out of memory\n");
            Status = STATUS_INSUFFICIENT_RESOURCES;
            goto exit;
        }

        RtlCopyMemory(wtc->scratch, data, length);

        master_mdl = alloc_mdl_patiently(wtc->scratch, length);
        if (!master_mdl) {
            ERR("out of memory\n");
            Status = STATUS_INSUFFICIENT_RESOURCES;
            goto exit;
        }

        MmBuildMdlForNonPagedPool(master_mdl);

        wtc->mdl = master_mdl;
    } else {
        master_mdl = alloc_mdl_patiently(data, length);
        if (!master_mdl) {
            ERR("out of memory\n");
            Status = STATUS_INSUFFICIENT_RESOURCES;
            goto exit;
        }

        Status = lock_pages_patiently(master_mdl, IoReadAccess);
        if (!NT_SUCCESS(Status)) {
            ERR("lock_pages_patiently returned %08lx\n", Status);
            IoFreeMdl(master_mdl);
            goto exit;
        }

        wtc->mdl = master_mdl;
    }

    pfns = (PFN_NUMBER*)(master_mdl + 1);
    parity1_pfns = (PFN_NUMBER*)(wtc->parity1_mdl + 1);
    parity2_pfns = (PFN_NUMBER*)(wtc->parity2_mdl + 1);

    if (file_write)
        pfns = &pfns[irp_offset >> PAGE_SHIFT];

    for (i = 0; i < c->chunk_item->num_stripes; i++) {
        if (stripes[i].start != stripes[i].end) {
            stripes[i].mdl = alloc_mdl_patiently((uint8_t*)MmGetMdlVirtualAddress(master_mdl) + irp_offset, (ULONG)(stripes[i].end - stripes[i].start));
            if (!stripes[i].mdl) {
                ERR("IoAllocateMdl failed\n");
                Status = STATUS_INSUFFICIENT_RESOURCES;
                goto exit;
            }
        }
    }

    stripeoff = alloc_patiently(PagedPool, sizeof(uint64_t) * c->chunk_item->num_stripes);
    if (!stripeoff) {
        ERR("out of memory\n");
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto exit;
    }

    RtlZeroMemory(stripeoff, sizeof(uint64_t) * c->chunk_item->num_stripes);

    pos = 0;
    parity_pos = 0;

    while (pos < length) {
        PFN_NUMBER* stripe_pfns;

        parity1 = (((address - c->offset + pos) / (num_data_stripes * c->chunk_item->stripe_len)) + num_data_stripes) % c->chunk_item->num_stripes;

        if (pos == 0) {
            uint16_t stripe = (parity1 + startoffstripe + 2) % c->chunk_item->num_stripes, parity2;
            uint32_t writelen = (uint32_t)min(length - pos, min(stripes[stripe].end - stripes[stripe].start,
                                                            c->chunk_item->stripe_len - (stripes[stripe].start % c->chunk_item->stripe_len)));
            uint32_t maxwritelen = writelen;

            stripe_pfns = (PFN_NUMBER*)(stripes[stripe].mdl + 1);

            RtlCopyMemory(stripe_pfns, pfns, writelen * sizeof(PFN_NUMBER) >> PAGE_SHIFT);

            RtlCopyMemory(log_stripes[startoffstripe].pfns, pfns, writelen * sizeof(PFN_NUMBER) >> PAGE_SHIFT);
            log_stripes[startoffstripe].pfns += writelen >> PAGE_SHIFT;

            stripeoff[stripe] = writelen;
            pos += writelen;

            stripe = (stripe + 1) % c->chunk_item->num_stripes;
            i = startoffstripe + 1;

            while (stripe != parity1) {
                stripe_pfns = (PFN_NUMBER*)(stripes[stripe].mdl + 1);
                writelen = (uint32_t)min(length - pos, min(stripes[stripe].end - stripes[stripe].start, c->chunk_item->stripe_len));

                if (writelen == 0)
                    break;

                if (writelen > maxwritelen)
                    maxwritelen = writelen;

                RtlCopyMemory(stripe_pfns, &pfns[pos >> PAGE_SHIFT], writelen * sizeof(PFN_NUMBER) >> PAGE_SHIFT);

                RtlCopyMemory(log_stripes[i].pfns, &pfns[pos >> PAGE_SHIFT], writelen * sizeof(PFN_NUMBER) >> PAGE_SHIFT);
                log_stripes[i].pfns += writelen >> PAGE_SHIFT;

                stripeoff[stripe] = writelen;
                pos += writelen;

                stripe = (stripe + 1) % c->chunk_item->num_stripes;
                i++;
            }

            stripe_pfns = (PFN_NUMBER*)(stripes[parity1].mdl + 1);
            RtlCopyMemory(stripe_pfns, parity1_pfns, maxwritelen * sizeof(PFN_NUMBER) >> PAGE_SHIFT);
            stripeoff[parity1] = maxwritelen;

            parity2 = (parity1 + 1) % c->chunk_item->num_stripes;

            stripe_pfns = (PFN_NUMBER*)(stripes[parity2].mdl + 1);
            RtlCopyMemory(stripe_pfns, parity2_pfns, maxwritelen * sizeof(PFN_NUMBER) >> PAGE_SHIFT);
            stripeoff[parity2] = maxwritelen;

            parity_pos = maxwritelen;
        } else if (length - pos >= c->chunk_item->stripe_len * num_data_stripes) {
            uint16_t stripe = (parity1 + 2) % c->chunk_item->num_stripes, parity2;

            i = 0;
            while (stripe != parity1) {
                stripe_pfns = (PFN_NUMBER*)(stripes[stripe].mdl + 1);

                RtlCopyMemory(&stripe_pfns[stripeoff[stripe] >> PAGE_SHIFT], &pfns[pos >> PAGE_SHIFT], (ULONG)(c->chunk_item->stripe_len * sizeof(PFN_NUMBER) >> PAGE_SHIFT));

                RtlCopyMemory(log_stripes[i].pfns, &pfns[pos >> PAGE_SHIFT], (ULONG)(c->chunk_item->stripe_len * sizeof(PFN_NUMBER) >> PAGE_SHIFT));
                log_stripes[i].pfns += c->chunk_item->stripe_len >> PAGE_SHIFT;

                stripeoff[stripe] += c->chunk_item->stripe_len;
                pos += c->chunk_item->stripe_len;

                stripe = (stripe + 1) % c->chunk_item->num_stripes;
                i++;
            }

            stripe_pfns = (PFN_NUMBER*)(stripes[parity1].mdl + 1);
            RtlCopyMemory(&stripe_pfns[stripeoff[parity1] >> PAGE_SHIFT], &parity1_pfns[parity_pos >> PAGE_SHIFT], (ULONG)(c->chunk_item->stripe_len * sizeof(PFN_NUMBER) >> PAGE_SHIFT));
            stripeoff[parity1] += c->chunk_item->stripe_len;

            parity2 = (parity1 + 1) % c->chunk_item->num_stripes;

            stripe_pfns = (PFN_NUMBER*)(stripes[parity2].mdl + 1);
            RtlCopyMemory(&stripe_pfns[stripeoff[parity2] >> PAGE_SHIFT], &parity2_pfns[parity_pos >> PAGE_SHIFT], (ULONG)(c->chunk_item->stripe_len * sizeof(PFN_NUMBER) >> PAGE_SHIFT));
            stripeoff[parity2] += c->chunk_item->stripe_len;

            parity_pos += c->chunk_item->stripe_len;
        } else {
            uint16_t stripe = (parity1 + 2) % c->chunk_item->num_stripes, parity2;
            uint32_t writelen, maxwritelen = 0;

            i = 0;
            while (pos < length) {
                stripe_pfns = (PFN_NUMBER*)(stripes[stripe].mdl + 1);
                writelen = (uint32_t)min(length - pos, min(stripes[stripe].end - stripes[stripe].start, c->chunk_item->stripe_len));

                if (writelen == 0)
                    break;

                if (writelen > maxwritelen)
                    maxwritelen = writelen;

                RtlCopyMemory(&stripe_pfns[stripeoff[stripe] >> PAGE_SHIFT], &pfns[pos >> PAGE_SHIFT], writelen * sizeof(PFN_NUMBER) >> PAGE_SHIFT);

                RtlCopyMemory(log_stripes[i].pfns, &pfns[pos >> PAGE_SHIFT], writelen * sizeof(PFN_NUMBER) >> PAGE_SHIFT);
                log_stripes[i].pfns += writelen >> PAGE_SHIFT;

                stripeoff[stripe] += writelen;
                pos += writelen;

                stripe = (stripe + 1) % c->chunk_item->num_stripes;
                i++;
            }

            stripe_pfns = (PFN_NUMBER*)(stripes[parity1].mdl + 1);
            RtlCopyMemory(&stripe_pfns[stripeoff[parity1] >> PAGE_SHIFT], &parity1_pfns[parity_pos >> PAGE_SHIFT], maxwritelen * sizeof(PFN_NUMBER) >> PAGE_SHIFT);

            parity2 = (parity1 + 1) % c->chunk_item->num_stripes;

            stripe_pfns = (PFN_NUMBER*)(stripes[parity2].mdl + 1);
            RtlCopyMemory(&stripe_pfns[stripeoff[parity2] >> PAGE_SHIFT], &parity2_pfns[parity_pos >> PAGE_SHIFT], maxwritelen * sizeof(PFN_NUMBER) >> PAGE_SHIFT);
        }
    }

    for (i = 0; i < num_data_stripes; i++) {
        uint8_t* ss = MmGetSystemAddressForMdlSafe(log_stripes[c->chunk_item->num_stripes - 3 - i].mdl, priority);

        if (!ss) {
            ERR("MmGetSystemAddressForMdlSafe failed\n");
            Status = STATUS_INSUFFICIENT_RESOURCES;
            goto exit;
        }

        if (i == 0) {
            RtlCopyMemory(wtc->parity1, ss, (ULONG)(parity_end - parity_start));
            RtlCopyMemory(wtc->parity2, ss, (ULONG)(parity_end - parity_start));
        } else {
            do_xor(wtc->parity1, ss, (uint32_t)(parity_end - parity_start));

            galois_double(wtc->parity2, (uint32_t)(parity_end - parity_start));
            do_xor(wtc->parity2, ss, (uint32_t)(parity_end - parity_start));
        }
    }

    Status = STATUS_SUCCESS;

exit:
    if (log_stripes) {
        for (i = 0; i < num_data_stripes; i++) {
            if (log_stripes[i].mdl)
                IoFreeMdl(log_stripes[i].mdl);
        }

        ExFreePool(log_stripes);
    }

    if (stripeoff)
        ExFreePool(stripeoff);

    return Status;
}

// How many of a chunk's devices can be missing without anything getting lost that we write to it.
uint16_t max_missing_devices(const chunk* c) {
    if (c->chunk_item->type & BTRFS_BLOCK_GROUP_RAID0)
        return 0;
    else if (c->chunk_item->type & (BTRFS_BLOCK_GROUP_RAID10 | BTRFS_BLOCK_GROUP_RAID5))
        return 1;
    else if (c->chunk_item->type & BTRFS_BLOCK_GROUP_RAID6)
        return 2;
    else
        return c->chunk_item->num_stripes - 1;
}

__attribute__((nonnull(1,3,5)))
NTSTATUS write_data(_In_ device_extension* Vcb, _In_ uint64_t address, _In_reads_bytes_(length) void* data, _In_ uint32_t length, _In_ write_data_context* wtc,
                    _In_opt_ PIRP Irp, _In_opt_ chunk* c, _In_ bool file_write, _In_ uint64_t irp_offset, _In_ ULONG priority) {
    NTSTATUS Status;
    uint32_t i;
    write_stripe* stripes = NULL;
    uint64_t total_writing = 0;
    ULONG allowed_missing, missing;

    TRACE("(%p, %I64x, %p, %x)\n", Vcb, address, data, length);

    if (!c) {
        c = get_chunk_from_address(Vcb, address);
        if (!c) {
            ERR("could not get chunk for address %I64x\n", address);
            return STATUS_INTERNAL_ERROR;
        }
    }

    allowed_missing = max_missing_devices(c);

    stripes = alloc_patiently(PagedPool, sizeof(write_stripe) * c->chunk_item->num_stripes);
    if (!stripes) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(stripes, sizeof(write_stripe) * c->chunk_item->num_stripes);

    if (c->chunk_item->type & BTRFS_BLOCK_GROUP_RAID0) {
        Status = prepare_raid0_write(c, address, data, length, stripes, file_write ? Irp : NULL, irp_offset, wtc);
        if (!NT_SUCCESS(Status)) {
            ERR("prepare_raid0_write returned %08lx\n", Status);
            goto prepare_failed;
        }
    } else if (c->chunk_item->type & BTRFS_BLOCK_GROUP_RAID10) {
        Status = prepare_raid10_write(c, address, data, length, stripes, file_write ? Irp : NULL, irp_offset, wtc);
        if (!NT_SUCCESS(Status)) {
            ERR("prepare_raid10_write returned %08lx\n", Status);
            goto prepare_failed;
        }
    } else if (c->chunk_item->type & BTRFS_BLOCK_GROUP_RAID5) {
        Status = prepare_raid5_write(Vcb, c, address, data, length, stripes, file_write ? Irp : NULL, irp_offset, priority, wtc);
        if (!NT_SUCCESS(Status)) {
            ERR("prepare_raid5_write returned %08lx\n", Status);
            goto prepare_failed;
        }
    } else if (c->chunk_item->type & BTRFS_BLOCK_GROUP_RAID6) {
        Status = prepare_raid6_write(Vcb, c, address, data, length, stripes, file_write ? Irp : NULL, irp_offset, priority, wtc);
        if (!NT_SUCCESS(Status)) {
            ERR("prepare_raid6_write returned %08lx\n", Status);
            goto prepare_failed;
        }
    } else {  // write same data to every location - SINGLE, DUP, RAID1, RAID1C3, RAID1C4
        for (i = 0; i < c->chunk_item->num_stripes; i++) {
            stripes[i].start = address - c->offset;
            stripes[i].end = stripes[i].start + length;
            stripes[i].data = data;
            stripes[i].irp_offset = irp_offset;

            if (c->devices[i]->devobj) {
                if (file_write) {
                    uint8_t* va;
                    ULONG writelen = (ULONG)(stripes[i].end - stripes[i].start);

                    va = (uint8_t*)MmGetMdlVirtualAddress(Irp->MdlAddress) + stripes[i].irp_offset;

                    stripes[i].mdl = alloc_mdl_patiently(va, writelen);
                    if (!stripes[i].mdl) {
                        ERR("IoAllocateMdl failed\n");
                        Status = STATUS_INSUFFICIENT_RESOURCES;
                        goto prepare_failed;
                    }

                    IoBuildPartialMdl(Irp->MdlAddress, stripes[i].mdl, va, writelen);
                } else {
                    stripes[i].mdl = alloc_mdl_patiently(stripes[i].data, (ULONG)(stripes[i].end - stripes[i].start));
                    if (!stripes[i].mdl) {
                        ERR("IoAllocateMdl failed\n");
                        Status = STATUS_INSUFFICIENT_RESOURCES;
                        goto prepare_failed;
                    }

                    Status = lock_pages_patiently(stripes[i].mdl, IoReadAccess);
                    if (!NT_SUCCESS(Status)) {
                        ERR("lock_pages_patiently returned %08lx\n", Status);
                        IoFreeMdl(stripes[i].mdl);
                        stripes[i].mdl = NULL;
                        goto prepare_failed;
                    }
                }
            }
        }
    }

    if (c->chunk_item->type & (BTRFS_BLOCK_GROUP_RAID0 | BTRFS_BLOCK_GROUP_RAID10 | BTRFS_BLOCK_GROUP_RAID5 | BTRFS_BLOCK_GROUP_RAID6)) {
        for (i = 0; i < c->chunk_item->num_stripes; i++) {
            if (stripes[i].mdl)
                stripes[i].mdl->MdlFlags |= MDL_PARTIAL; // if the device mapped it, IoFreeMdl unmaps it
        }
    }

    missing = 0;
    for (i = 0; i < c->chunk_item->num_stripes; i++) {
        if (!c->devices[i]->devobj)
            missing++;
    }

    if (missing > allowed_missing) {
        ERR("cannot write as %lu missing devices (maximum %lu)\n", missing, allowed_missing);
        Status = STATUS_DEVICE_NOT_READY;
        goto prepare_failed;
    }

    for (i = 0; i < c->chunk_item->num_stripes; i++) {
        write_data_stripe* stripe;
        PIO_STACK_LOCATION IrpSp;

        stripe = alloc_patiently(NonPagedPool, sizeof(write_data_stripe));
        if (!stripe) {
            ERR("out of memory\n");
            Status = STATUS_INSUFFICIENT_RESOURCES;
            goto end;
        }

        if (stripes[i].start == stripes[i].end || !c->devices[i]->devobj) {
            stripe->status = WriteDataStatus_Ignore;
            stripe->Irp = NULL;
            stripe->buf = stripes[i].data;
            stripe->mdl = stripes[i].mdl; // gets freed later if not NULL
        } else {
            stripe->context = (struct _write_data_context*)wtc;
            stripe->buf = stripes[i].data;
            stripe->device = c->devices[i];
            RtlZeroMemory(&stripe->iosb, sizeof(IO_STATUS_BLOCK));
            stripe->status = WriteDataStatus_Pending;
            stripe->mdl = stripes[i].mdl;

            if (!Irp) {
                stripe->Irp = alloc_irp_patiently(stripe->device->devobj->StackSize);

                if (!stripe->Irp) {
                    ERR("IoAllocateIrp failed\n");
                    ExFreePool(stripe);
                    Status = STATUS_INSUFFICIENT_RESOURCES;
                    goto end;
                }
            } else {
                stripe->Irp = IoMakeAssociatedIrp(Irp, stripe->device->devobj->StackSize);

                if (!stripe->Irp) {
                    ERR("IoMakeAssociatedIrp failed\n");
                    ExFreePool(stripe);
                    Status = STATUS_INSUFFICIENT_RESOURCES;
                    goto end;
                }
            }

            IrpSp = IoGetNextIrpStackLocation(stripe->Irp);
            IrpSp->MajorFunction = IRP_MJ_WRITE;
            IrpSp->FileObject = stripe->device->fileobj;

            if (stripe->device->devobj->Flags & DO_DIRECT_IO && !(stripe->device->devobj->Flags & DO_BUFFERED_IO))
                stripe->Irp->MdlAddress = stripe->mdl;
            else {
                void* mapped = MmGetSystemAddressForMdlSafe(stripes[i].mdl, priority);

                if (!mapped) {
                    ERR("MmGetSystemAddressForMdlSafe failed\n");
                    IoFreeIrp(stripe->Irp);
                    ExFreePool(stripe);
                    Status = STATUS_INSUFFICIENT_RESOURCES;
                    goto end;
                }

                if (stripe->device->devobj->Flags & DO_BUFFERED_IO) {
                    stripe->Irp->AssociatedIrp.SystemBuffer = mapped;
                    stripe->Irp->Flags = IRP_BUFFERED_IO;
                } else
                    stripe->Irp->UserBuffer = mapped;
            }

#ifdef DEBUG_PARANOID
            if (stripes[i].end < stripes[i].start) {
                ERR("trying to write stripe with negative length (%I64x < %I64x)\n", stripes[i].end, stripes[i].start);
                int3;
            }
#endif

            IrpSp->Parameters.Write.Length = (ULONG)(stripes[i].end - stripes[i].start);
            IrpSp->Parameters.Write.ByteOffset.QuadPart = stripes[i].start + c->chunk_item->stripe[i].offset;

            total_writing += IrpSp->Parameters.Write.Length;

            stripe->address = IrpSp->Parameters.Write.ByteOffset.QuadPart;
            stripe->length = IrpSp->Parameters.Write.Length;

            stripe->Irp->UserIosb = &stripe->iosb;
            wtc->stripes_left++;

            IoSetCompletionRoutine(stripe->Irp, write_data_completion, stripe, true, true, true);
        }

        InsertTailList(&wtc->stripes, &stripe->list_entry);
    }

    if (diskacc)
        fFsRtlUpdateDiskCounters(0, total_writing);

    Status = STATUS_SUCCESS;

end:

    if (!NT_SUCCESS(Status)) {
        uint32_t j;

        // free_write_data_stripes only frees the MDLs of stripes in wtc->stripes, and those from i onwards
        // haven't been added yet. If they aren't unlocked here, the buffer gets freed with its pages still
        // locked (bugcheck 4E, PFN_LIST_CORRUPT, under Driver Verifier's low resources simulation).
        for (j = i; j < c->chunk_item->num_stripes; j++) {
            if (stripes[j].mdl && (j == 0 || stripes[j].mdl != stripes[j - 1].mdl)) {
                if (stripes[j].mdl->MdlFlags & MDL_PAGES_LOCKED)
                    MmUnlockPages(stripes[j].mdl);

                IoFreeMdl(stripes[j].mdl);
            }
        }
    }

    if (stripes) ExFreePool(stripes);

    if (!NT_SUCCESS(Status))
        free_write_data_stripes(wtc);

    return Status;

prepare_failed:
    for (i = 0; i < c->chunk_item->num_stripes; i++) {
        if (stripes[i].mdl && (i == 0 || stripes[i].mdl != stripes[i-1].mdl)) {
            if (stripes[i].mdl->MdlFlags & MDL_PAGES_LOCKED)
                MmUnlockPages(stripes[i].mdl);

            IoFreeMdl(stripes[i].mdl);
        }
    }

    if (wtc->parity1_mdl) {
        if (wtc->parity1_mdl->MdlFlags & MDL_PAGES_LOCKED)
            MmUnlockPages(wtc->parity1_mdl);

        IoFreeMdl(wtc->parity1_mdl);
        wtc->parity1_mdl = NULL;
    }

    if (wtc->parity2_mdl) {
        if (wtc->parity2_mdl->MdlFlags & MDL_PAGES_LOCKED)
            MmUnlockPages(wtc->parity2_mdl);

        IoFreeMdl(wtc->parity2_mdl);
        wtc->parity2_mdl = NULL;
    }

    if (wtc->mdl) {
        if (wtc->mdl->MdlFlags & MDL_PAGES_LOCKED)
            MmUnlockPages(wtc->mdl);

        IoFreeMdl(wtc->mdl);
        wtc->mdl = NULL;
    }

    if (wtc->parity1) {
        ExFreePool(wtc->parity1);
        wtc->parity1 = NULL;
    }

    if (wtc->parity2) {
        ExFreePool(wtc->parity2);
        wtc->parity2 = NULL;
    }

    if (wtc->scratch) {
        ExFreePool(wtc->scratch);
        wtc->scratch = NULL;
    }

    ExFreePool(stripes);
    return Status;
}

__attribute__((nonnull(1,4,5)))
void get_raid56_lock_range(chunk* c, uint64_t address, uint64_t length, uint64_t* lockaddr, uint64_t* locklen) {
    uint64_t startoff, endoff;
    uint16_t startoffstripe, endoffstripe, datastripes;

    datastripes = c->chunk_item->num_stripes - (c->chunk_item->type & BTRFS_BLOCK_GROUP_RAID5 ? 1 : 2);

    get_raid0_offset(address - c->offset, c->chunk_item->stripe_len, datastripes, &startoff, &startoffstripe);
    get_raid0_offset(address + length - c->offset - 1, c->chunk_item->stripe_len, datastripes, &endoff, &endoffstripe);

    startoff -= startoff % c->chunk_item->stripe_len;
    endoff = sector_align(endoff, c->chunk_item->stripe_len);

    *lockaddr = c->offset + (startoff * datastripes);
    *locklen = (endoff - startoff) * datastripes;
}

static void init_write_context(write_data_context* wtc) {
    KeInitializeEvent(&wtc->Event, NotificationEvent, false);
    InitializeListHead(&wtc->stripes);
    wtc->stripes_left = 0;
    wtc->parity1 = wtc->parity2 = wtc->scratch = NULL;
    wtc->mdl = wtc->parity1_mdl = wtc->parity2_mdl = NULL;
    wtc->when_done = NULL;
}

// Sends a write to the devices. If this succeeds, finish_write has to be called.
static NTSTATUS start_write(device_extension* Vcb, uint64_t address, void* data, uint32_t length, write_data_context* wtc, PIRP Irp,
                            chunk* c, bool file_write, uint64_t irp_offset, ULONG priority) {
    NTSTATUS Status;
    bool sent = false;
    LIST_ENTRY* le;

    try {
        Status = write_data(Vcb, address, data, length, wtc, Irp, c, file_write, irp_offset, priority);
    } except (EXCEPTION_EXECUTE_HANDLER) {
        Status = GetExceptionCode();
    }

    if (!NT_SUCCESS(Status)) {
        ERR("write_data returned %08lx\n", Status);
        free_write_data_stripes(wtc);
        return Status;
    }

    le = wtc->stripes.Flink;
    while (le != &wtc->stripes) {
        write_data_stripe* stripe = CONTAINING_RECORD(le, write_data_stripe, list_entry);

        if (stripe->status != WriteDataStatus_Ignore) {
            call_device(stripe->device, stripe->Irp);
            sent = true;
        }

        le = le->Flink;
    }

    if (!sent)
        KeSetEvent(&wtc->Event, 0, false);

    return STATUS_SUCCESS;
}

static NTSTATUS finish_write(device_extension* Vcb, chunk* c, write_data_context* wtc) {
    NTSTATUS Status;

    if (IsListEmpty(&wtc->stripes))
        return STATUS_SUCCESS;

    if (!wtc->when_done) // otherwise it's done already
        KeWaitForSingleObject(&wtc->Event, Executive, KernelMode, false, NULL);

    // If a paging write fails, the cached data is lost. So don't fail it if another copy was written
    // successfully.
    Status = check_write(Vcb, c, wtc);

    free_write_data_stripes(wtc);

    return Status;
}

__attribute__((nonnull(1,3)))
NTSTATUS write_data_complete(device_extension* Vcb, uint64_t address, void* data, uint32_t length, PIRP Irp, chunk* c, bool file_write, uint64_t irp_offset, ULONG priority) {
    write_data_context wtc;
    NTSTATUS Status;
    uint64_t lockaddr, locklen;
    bool parity;

    init_write_context(&wtc);

    if (!c) {
        c = get_chunk_from_address(Vcb, address);
        if (!c) {
            ERR("could not get chunk for address %I64x\n", address);
            return STATUS_INTERNAL_ERROR;
        }
    }

    parity = c->chunk_item->type & (BTRFS_BLOCK_GROUP_RAID5 | BTRFS_BLOCK_GROUP_RAID6);

    if (parity) {
        get_raid56_lock_range(c, address, length, &lockaddr, &locklen);

        Status = chunk_lock_range(Vcb, c, lockaddr, locklen);
        if (!NT_SUCCESS(Status))
            return Status;
    }

    Status = start_write(Vcb, address, data, length, &wtc, Irp, c, file_write, irp_offset, priority);

    if (NT_SUCCESS(Status))
        Status = finish_write(Vcb, c, &wtc);

    if (parity)
        chunk_unlock_range(Vcb, c, lockaddr, locklen);

    return Status;
}

// Parts of a write that go to different places on disk are written in parallel. Each one is started as soon
// as its address is known, and we wait for all of them before completing the write.

#define MAX_BATCHED_WRITES 64

typedef struct {
    write_data_context wtc;
    chunk* c;
    LIST_ENTRY list_entry;
} batched_write;

void init_write_batch(write_batch* batch) {
    InitializeListHead(&batch->writes);
    batch->num = 0;
    batch->Status = STATUS_SUCCESS;
}

static void finish_first_write(device_extension* Vcb, write_batch* batch) {
    batched_write* bw = CONTAINING_RECORD(RemoveHeadList(&batch->writes), batched_write, list_entry);
    NTSTATUS Status = finish_write(Vcb, bw->c, &bw->wtc);

    if (!NT_SUCCESS(Status)) {
        ERR("part of a write failed with %08lx\n", Status);
        batch->Status = Status;
    }

    ExFreePool(bw);
    batch->num--;
}

// Waits for all writes in the batch, and returns an error if any of them failed.
NTSTATUS finish_write_batch(device_extension* Vcb, write_batch* batch) {
    while (!IsListEmpty(&batch->writes)) {
        finish_first_write(Vcb, batch);
    }

    return batch->Status;
}

// Like write_data_complete, but for one part of a write. The data has to remain valid until
// finish_write_batch.
__attribute__((nonnull(1,3,9)))
NTSTATUS write_part(device_extension* Vcb, uint64_t address, void* data, uint32_t length, PIRP Irp, bool file_write, uint64_t irp_offset,
                    ULONG priority, write_batch* batch) {
    NTSTATUS Status;
    chunk* c = get_chunk_from_address(Vcb, address);
    batched_write* bw = NULL;

    if (!c) {
        ERR("could not get chunk for address %I64x\n", address);
        return STATUS_INTERNAL_ERROR;
    }

    // two parts might be in the same stripe, and both would change its parity
    if (!(c->chunk_item->type & (BTRFS_BLOCK_GROUP_RAID5 | BTRFS_BLOCK_GROUP_RAID6)))
        bw = ExAllocatePoolWithTag(NonPagedPool, sizeof(batched_write), ALLOC_TAG);

    if (!bw) // or if we're out of memory
        return write_data_complete(Vcb, address, data, length, Irp, c, file_write, irp_offset, priority);

    if (batch->num == MAX_BATCHED_WRITES)
        finish_first_write(Vcb, batch);

    init_write_context(&bw->wtc);
    bw->c = c;

    Status = start_write(Vcb, address, data, length, &bw->wtc, Irp, c, file_write, irp_offset, priority);

    if (!NT_SUCCESS(Status)) {
        ExFreePool(bw);

        // finishing the other writes may free the memory we need
        if (Status == STATUS_INSUFFICIENT_RESOURCES && batch->num > 0) {
            Status = finish_write_batch(Vcb, batch);

            if (NT_SUCCESS(Status))
                Status = write_data_complete(Vcb, address, data, length, Irp, c, file_write, irp_offset, priority);
        }

        return Status;
    }

    InsertTailList(&batch->writes, &bw->list_entry);
    batch->num++;

    return STATUS_SUCCESS;
}

__attribute__((nonnull(2,3)))
_Function_class_(IO_COMPLETION_ROUTINE)
static NTSTATUS __stdcall write_data_completion(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID conptr) {
    write_data_stripe* stripe = conptr;
    write_data_context* context = (write_data_context*)stripe->context;

    UNUSED(DeviceObject);

    // Don't stop the other stripes if this one failed, as the good copy of a mirror still has to be written.
    stripe->iosb = Irp->IoStatus;
    stripe->status = NT_SUCCESS(Irp->IoStatus.Status) ? WriteDataStatus_Success : WriteDataStatus_Error;

    if (InterlockedDecrement(&context->stripes_left) == 0) {
        if (context->when_done)
            context->when_done(context);
        else
            KeSetEvent(&context->Event, 0, false);
    }

    return STATUS_MORE_PROCESSING_REQUIRED;
}

__attribute__((nonnull(1)))
void free_write_data_stripes(write_data_context* wtc) {
    LIST_ENTRY* le;
    PMDL last_mdl = NULL;

    // free the MDLs of the stripes first, as they describe pages belonging to the others
    le = wtc->stripes.Flink;
    while (le != &wtc->stripes) {
        write_data_stripe* stripe = CONTAINING_RECORD(le, write_data_stripe, list_entry);

        if (stripe->mdl && stripe->mdl != last_mdl) {
            if (stripe->mdl->MdlFlags & MDL_PAGES_LOCKED)
                MmUnlockPages(stripe->mdl);

            IoFreeMdl(stripe->mdl);
        }

        last_mdl = stripe->mdl;

        if (stripe->Irp)
            IoFreeIrp(stripe->Irp);

        le = le->Flink;
    }

    if (wtc->parity1_mdl) {
        if (wtc->parity1_mdl->MdlFlags & MDL_PAGES_LOCKED)
            MmUnlockPages(wtc->parity1_mdl);

        IoFreeMdl(wtc->parity1_mdl);
        wtc->parity1_mdl = NULL;
    }

    if (wtc->parity2_mdl) {
        if (wtc->parity2_mdl->MdlFlags & MDL_PAGES_LOCKED)
            MmUnlockPages(wtc->parity2_mdl);

        IoFreeMdl(wtc->parity2_mdl);
        wtc->parity2_mdl = NULL;
    }

    if (wtc->mdl) {
        if (wtc->mdl->MdlFlags & MDL_PAGES_LOCKED)
            MmUnlockPages(wtc->mdl);

        IoFreeMdl(wtc->mdl);
        wtc->mdl = NULL;
    }

    // set to NULL, as write_data frees the context on failure and then its caller does the same
    if (wtc->parity1) {
        ExFreePool(wtc->parity1);
        wtc->parity1 = NULL;
    }

    if (wtc->parity2) {
        ExFreePool(wtc->parity2);
        wtc->parity2 = NULL;
    }

    if (wtc->scratch) {
        ExFreePool(wtc->scratch);
        wtc->scratch = NULL;
    }

    while (!IsListEmpty(&wtc->stripes)) {
        write_data_stripe* stripe = CONTAINING_RECORD(RemoveHeadList(&wtc->stripes), write_data_stripe, list_entry);

        ExFreePool(stripe);
    }
}

#define EXTENT_WALK_LONG 64
#define EXTENT_INDEX_MIN 1024
#define EXTENT_INDEX_MAX 0x100000
#define EXTENT_INDEX_STEPS 16

// Has to be called before extents are removed from the list and freed. Nobody else may be using the list.
void drop_extent_index(fcb* fcb) {
    if (fcb->extent_index) {
        ExFreePool(fcb->extent_index);
        fcb->extent_index = NULL;
    }
}

static uint32_t extent_index_slot(extent_index* idx, uint64_t offset) {
    uint64_t slot = offset >> idx->shift;

    return slot < idx->num ? (uint32_t)slot : idx->num - 1;
}

// If old isn't NULL it gets replaced, and nobody else may be using it, i.e. fcb has to be locked exclusively.
static void make_extent_index(fcb* fcb, extent_index* old) {
    extent_index* idx;
    LIST_ENTRY* le;
    uint64_t end = fcb->inode_item.size, n = 0;
    uint32_t num = EXTENT_INDEX_MIN;
    uint8_t shift = fcb->Vcb->sector_shift;
    size_t size;

    if (old) {
        old->steps = 0;
        old->max_steps = min(old->max_steps, UINT32_MAX / 2) * 2;
    }

    if (fcb->Header.Flags2 & FSRTL_FLAG2_IS_PAGING_FILE)
        return;

    for (le = fcb->extents.Flink; le != &fcb->extents; le = le->Flink) {
        n++;
    }

    if (!IsListEmpty(&fcb->extents))
        end = max(end, CONTAINING_RECORD(fcb->extents.Blink, extent, list_entry)->offset);

    while (num < n && num < EXTENT_INDEX_MAX) {
        num *= 2;
    }

    while ((end >> shift) >= num) {
        shift++;
    }

    // the searches fill in the one we have, so another one wouldn't be any better if its slots cover as much
    if (old && old->shift == shift && (end >> shift) < old->num)
        return;

    size = offsetof(extent_index, ext) + (num * sizeof(extent*));

    idx = alloc_patiently(PagedPool, size);
    if (!idx) // works without the index, only slower
        return;

    RtlZeroMemory(idx, size);
    idx->num = num;
    idx->shift = shift;
    idx->max_steps = num * EXTENT_INDEX_STEPS;

    for (le = fcb->extents.Blink; le != &fcb->extents; le = le->Blink) {
        extent* ext = CONTAINING_RECORD(le, extent, list_entry);

        if (!ext->ignore)
            idx->ext[extent_index_slot(idx, ext->offset)] = ext;
    }

    // readers only hold the lock shared, so two of them might get here at once
    if (InterlockedCompareExchangePointer((void**)&fcb->extent_index, idx, old) != old)
        ExFreePool(idx);
    else if (old)
        ExFreePool(old);
}

// Returns where to start looking for extents at or after offset, which is the last extent beginning at or
// before it. Extents without ignore set don't overlap, so no earlier one can reach that far.
//
// A fragmented file can have more than a hundred thousand extents, and searching all of them for every read
// and write is slow. The index is only a hint, and improves as the list is searched. Extents inserted since
// it was built aren't in it, but everything that is in it is still in the list, as drop_extent_index gets
// called before anything is freed.
//
// Random writes can turn a file of a few extents into one of hundreds of thousands, so the index has to grow with it.
// We look at this once the searches have gone through as many extents as making a new one takes.
LIST_ENTRY* first_extent_for(fcb* fcb, uint64_t offset) {
    extent_index* idx = fcb->extent_index;
    LIST_ENTRY *le = fcb->extents.Flink, *found = le;
    uint32_t steps = 0, last_slot = UINT32_MAX;

    if (idx) {
        uint32_t i = extent_index_slot(idx, offset) + 1;

        while (i > 0) {
            extent* ext = idx->ext[--i];

            if (ext && !ext->ignore && ext->offset <= offset) {
                found = le = &ext->list_entry;
                break;
            }
        }
    }

    while (le != &fcb->extents) {
        extent* ext = CONTAINING_RECORD(le, extent, list_entry);

        if (ext->offset > offset)
            break;

        if (!ext->ignore) {
            found = le;

            if (idx) {
                uint32_t slot = extent_index_slot(idx, ext->offset);

                // for offsets past what the index covers, the last extent is the most useful
                if (slot != last_slot || slot == idx->num - 1) {
                    idx->ext[slot] = ext;
                    last_slot = slot;
                }
            }
        }

        steps++;
        le = le->Flink;
    }

    if (!idx) {
        if (steps > EXTENT_WALK_LONG)
            make_extent_index(fcb, NULL);
    } else if (found != &fcb->extents) {
        extent* ext = CONTAINING_RECORD(found, extent, list_entry);
        uint32_t slot = extent_index_slot(idx, offset);

        // nothing begins in this slot, i.e. a hole or a long extent. Fill it in so the next search doesn't
        // have to go through empty slots.
        if (!idx->ext[slot] && !ext->ignore && ext->offset <= offset)
            idx->ext[slot] = ext;

        idx->steps += steps; // it doesn't matter if other threads do this at the same time

        if (idx->steps > idx->max_steps && ExIsResourceAcquiredExclusiveLite(fcb->Header.Resource))
            make_extent_index(fcb, idx);
    }

    return found;
}

__attribute__((nonnull(1,2,3)))
void add_extent(_In_ fcb* fcb, _In_ LIST_ENTRY* prevextle, _In_ __drv_aliasesMem extent* newext) {
    LIST_ENTRY* le = prevextle->Flink;

    while (le != &fcb->extents) {
        extent* ext = CONTAINING_RECORD(le, extent, list_entry);

        if (ext->offset >= newext->offset) {
            InsertHeadList(ext->list_entry.Blink, &newext->list_entry);
            return;
        }

        le = le->Flink;
    }

    InsertTailList(&fcb->extents, &newext->list_entry);
}

// frees the checksums only, not the extent
void free_csum(extent* ext) {
    if (ext->csum_owner) {
        if (InterlockedDecrement(&ext->csum_owner->refcount) == 0) {
            ExFreePool(ext->csum_owner->data);
            ExFreePool(ext->csum_owner);
        }
    } else if (ext->csum)
        ExFreePool(ext->csum);

    ext->csum = NULL;
    ext->csum_owner = NULL;
}

#define COPIED_CSUM 256

// Gives newext, which is a part of ext, its checksums: those for length bytes beginning at start. They are
// shared unless short. An extent can have up to 128 KB of checksums, and punching thousands of holes in one
// transaction ran out of memory when each remainder had its own copy. Called with the file's lock held
// exclusively.
static NTSTATUS share_csum(extent* ext, extent* newext, ULONG start, ULONG length) {
    newext->csum = NULL;
    newext->csum_owner = NULL;

    if (!ext->csum || length == 0)
        return STATUS_SUCCESS;

    if (length <= COPIED_CSUM) {
        newext->csum = alloc_patiently(PagedPool, length);
        if (!newext->csum) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        RtlCopyMemory(newext->csum, (uint8_t*)ext->csum + start, length);

        return STATUS_SUCCESS;
    }

    if (!ext->csum_owner) {
        shared_csum* owner = alloc_patiently(PagedPool, sizeof(shared_csum));

        if (!owner) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        owner->refcount = 1;
        owner->data = ext->csum;
        ext->csum_owner = owner;
    }

    InterlockedIncrement(&ext->csum_owner->refcount);
    newext->csum = (uint8_t*)ext->csum + start;
    newext->csum_owner = ext->csum_owner;

    return STATUS_SUCCESS;
}

static void free_extent(extent* ext) {
    free_csum(ext);

    ExFreePool(ext);
}

// excise_extents only changes nbytes in ways that the rollback can undo, i.e. by the size of an extent whose
// removal or insertion has been recorded. Changing it before that left nbytes wrong if an allocation failed,
// or left both the old extent and its pieces in the file after a rollback.
static void count_removed_extent(fcb* fcb, extent* ext) {
    if (ext->extent_data.disk_num_bytes != 0) {
        fcb->inode_item.nbytes -= ext->extent_data.num_bytes;
        fcb->inode_item_changed = true;
    }
}

// Records newext, a piece of a split extent which is already in fcb->extents. If that fails, removes and
// frees it.
static NTSTATUS record_split_extent(fcb* fcb, extent* newext, LIST_ENTRY* rollback) {
    if (rollback) {
        NTSTATUS Status = add_insert_extent_rollback(rollback, fcb, newext);

        if (!NT_SUCCESS(Status)) {
            drop_extent_index(fcb);
            RemoveEntryList(&newext->list_entry);
            free_extent(newext);
            return Status;
        }
    }

    if (newext->extent_data.disk_num_bytes != 0) {
        fcb->inode_item.nbytes += newext->extent_data.num_bytes;
        fcb->inode_item_changed = true;
    }

    return STATUS_SUCCESS;
}

__attribute__((nonnull(1,2)))
NTSTATUS excise_extents(device_extension* Vcb, fcb* fcb, uint64_t start_data,
                        uint64_t end_data, PIRP Irp, LIST_ENTRY* rollback) {
    NTSTATUS Status;
    LIST_ENTRY* le;

    if (fcb->subvol->dropped) // drop_root has already freed its extents
        return STATUS_SUCCESS;

    le = first_extent_for(fcb, start_data);

    while (le != &fcb->extents) {
        LIST_ENTRY* le2 = le->Flink;
        extent* ext = CONTAINING_RECORD(le, extent, list_entry);

        if (ext->offset >= end_data)
            break;

        if (!ext->ignore) {
            struct btrfs_file_extent_item* ed = &ext->extent_data;
            uint64_t len;

            if (ed->type == BTRFS_FILE_EXTENT_INLINE)
                len = ed->ram_bytes;
            else
                len = ed->num_bytes;

            if (ext->offset < end_data && ext->offset + len > start_data) {
                if (ed->type == BTRFS_FILE_EXTENT_INLINE) {
                    if (start_data <= ext->offset && end_data >= ext->offset + len) { // remove all
                        Status = remove_fcb_extent(fcb, ext, rollback);
                        if (!NT_SUCCESS(Status))
                            goto end;

                        fcb->inode_item.nbytes -= len;
                        fcb->inode_item_changed = true;
                    } else {
                        ERR("trying to split inline extent\n");
#ifdef DEBUG_PARANOID
                        int3;
#endif
                        return STATUS_INTERNAL_ERROR;
                    }
                } else {
                    if (start_data <= ext->offset && end_data >= ext->offset + len) { // remove all
                        if (ed->disk_num_bytes != 0) {
                            chunk* c;

                            c = get_chunk_from_address(Vcb, ed->disk_bytenr);

                            if (!c) {
                                ERR("get_chunk_from_address(%I64x) failed\n", ed->disk_bytenr);
                            } else {
                                Status = update_changed_extent_ref(Vcb, c, ed->disk_bytenr,
                                                                   ed->disk_num_bytes, fcb->subvol->id,
                                                                   fcb->inode, ext->offset - ed->offset, -1,
                                                                   fcb->inode_item.flags & BTRFS_INODE_NODATASUM,
                                                                   false, Irp, rollback);
                                if (!NT_SUCCESS(Status)) {
                                    ERR("update_changed_extent_ref returned %08lx\n", Status);
                                    goto end;
                                }
                            }
                        }

                        Status = remove_fcb_extent(fcb, ext, rollback);
                        if (!NT_SUCCESS(Status))
                            goto end;

                        count_removed_extent(fcb, ext);
                    } else if (start_data <= ext->offset && end_data < ext->offset + len) { // remove beginning
                        extent* newext;

                        newext = alloc_patiently(PagedPool, offsetof(extent, extent_data) + sizeof(struct btrfs_file_extent_item));
                        if (!newext) {
                            ERR("out of memory\n");
                            Status = STATUS_INSUFFICIENT_RESOURCES;
                            goto end;
                        }

                        newext->extent_data.generation = Vcb->superblock.generation;
                        newext->extent_data.ram_bytes = ed->ram_bytes;
                        newext->extent_data.compression = ed->compression;
                        newext->extent_data.encryption = ed->encryption;
                        newext->extent_data.other_encoding = ed->other_encoding;
                        newext->extent_data.type = ed->type;
                        newext->extent_data.disk_bytenr = ed->disk_bytenr;
                        newext->extent_data.disk_num_bytes = ed->disk_num_bytes;
                        newext->extent_data.offset = ed->offset + (end_data - ext->offset);
                        newext->extent_data.num_bytes = ed->num_bytes - (end_data - ext->offset);

                        newext->offset = end_data;
                        newext->datalen = sizeof(struct btrfs_file_extent_item);
                        newext->unique = ext->unique;
                        newext->ignore = false;
                        newext->inserted = true;

                        if (ed->compression == BTRFS_COMPRESS_NONE) {
                            Status = share_csum(ext, newext, (ULONG)(((end_data - ext->offset) * Vcb->csum_size) >> Vcb->sector_shift),
                                                (ULONG)((newext->extent_data.num_bytes * Vcb->csum_size) >> Vcb->sector_shift));
                        } else
                            Status = share_csum(ext, newext, 0, (ULONG)((ed->disk_num_bytes * Vcb->csum_size) >> Vcb->sector_shift));

                        if (!NT_SUCCESS(Status)) {
                            ExFreePool(newext);
                            goto end;
                        }

                        Status = remove_fcb_extent(fcb, ext, rollback);
                        if (!NT_SUCCESS(Status)) {
                            free_extent(newext);
                            goto end;
                        }

                        count_removed_extent(fcb, ext);

                        add_extent(fcb, &ext->list_entry, newext);

                        Status = record_split_extent(fcb, newext, rollback);
                        if (!NT_SUCCESS(Status))
                            goto end;
                    } else if (start_data > ext->offset && end_data >= ext->offset + len) { // remove end
                        extent* newext;

                        newext = alloc_patiently(PagedPool, offsetof(extent, extent_data) + sizeof(struct btrfs_file_extent_item));
                        if (!newext) {
                            ERR("out of memory\n");
                            Status = STATUS_INSUFFICIENT_RESOURCES;
                            goto end;
                        }

                        newext->extent_data.generation = Vcb->superblock.generation;
                        newext->extent_data.ram_bytes = ed->ram_bytes;
                        newext->extent_data.compression = ed->compression;
                        newext->extent_data.encryption = ed->encryption;
                        newext->extent_data.other_encoding = ed->other_encoding;
                        newext->extent_data.type = ed->type;
                        newext->extent_data.disk_bytenr = ed->disk_bytenr;
                        newext->extent_data.disk_num_bytes = ed->disk_num_bytes;
                        newext->extent_data.offset = ed->offset;
                        newext->extent_data.num_bytes = start_data - ext->offset;

                        newext->offset = ext->offset;
                        newext->datalen = sizeof(struct btrfs_file_extent_item);
                        newext->unique = ext->unique;
                        newext->ignore = false;
                        newext->inserted = true;

                        Status = share_csum(ext, newext, 0, (ULONG)(((ed->compression == BTRFS_COMPRESS_NONE ? newext->extent_data.num_bytes : ed->disk_num_bytes) *
                                                                     Vcb->csum_size) >> Vcb->sector_shift));
                        if (!NT_SUCCESS(Status)) {
                            ExFreePool(newext);
                            goto end;
                        }

                        Status = remove_fcb_extent(fcb, ext, rollback);
                        if (!NT_SUCCESS(Status)) {
                            free_extent(newext);
                            goto end;
                        }

                        count_removed_extent(fcb, ext);

                        InsertHeadList(&ext->list_entry, &newext->list_entry);

                        Status = record_split_extent(fcb, newext, rollback);
                        if (!NT_SUCCESS(Status))
                            goto end;
                    } else if (start_data > ext->offset && end_data < ext->offset + len) { // remove middle
                        extent *newext1, *newext2;

                        if (ed->disk_num_bytes != 0) {
                            chunk* c;

                            c = get_chunk_from_address(Vcb, ed->disk_bytenr);

                            if (!c) {
                                ERR("get_chunk_from_address(%I64x) failed\n", ed->disk_bytenr);
                            } else {
                                Status = update_changed_extent_ref(Vcb, c, ed->disk_bytenr,
                                                                   ed->disk_num_bytes, fcb->subvol->id,
                                                                   fcb->inode, ext->offset - ed->offset, 1,
                                                                   fcb->inode_item.flags & BTRFS_INODE_NODATASUM,
                                                                   false, Irp, rollback);
                                if (!NT_SUCCESS(Status)) {
                                    ERR("update_changed_extent_ref returned %08lx\n", Status);
                                    goto end;
                                }
                            }
                        }

                        newext1 = alloc_patiently(PagedPool, offsetof(extent, extent_data) + sizeof(struct btrfs_file_extent_item));
                        if (!newext1) {
                            ERR("out of memory\n");
                            Status = STATUS_INSUFFICIENT_RESOURCES;
                            goto end;
                        }

                        newext2 = alloc_patiently(PagedPool, offsetof(extent, extent_data) + sizeof(struct btrfs_file_extent_item));
                        if (!newext2) {
                            ERR("out of memory\n");
                            Status = STATUS_INSUFFICIENT_RESOURCES;
                            ExFreePool(newext1);
                            goto end;
                        }

                        newext1->extent_data.generation = Vcb->superblock.generation;
                        newext1->extent_data.ram_bytes = ed->ram_bytes;
                        newext1->extent_data.compression = ed->compression;
                        newext1->extent_data.encryption = ed->encryption;
                        newext1->extent_data.other_encoding = ed->other_encoding;
                        newext1->extent_data.type = ed->type;
                        newext1->extent_data.disk_bytenr = ed->disk_bytenr;
                        newext1->extent_data.disk_num_bytes = ed->disk_num_bytes;
                        newext1->extent_data.offset = ed->offset;
                        newext1->extent_data.num_bytes = start_data - ext->offset;

                        newext2->extent_data.generation = Vcb->superblock.generation;
                        newext2->extent_data.ram_bytes = ed->ram_bytes;
                        newext2->extent_data.compression = ed->compression;
                        newext2->extent_data.encryption = ed->encryption;
                        newext2->extent_data.other_encoding = ed->other_encoding;
                        newext2->extent_data.type = ed->type;
                        newext2->extent_data.disk_bytenr = ed->disk_bytenr;
                        newext2->extent_data.disk_num_bytes = ed->disk_num_bytes;
                        newext2->extent_data.offset = ed->offset + (end_data - ext->offset);
                        newext2->extent_data.num_bytes = ext->offset + len - end_data;

                        newext1->offset = ext->offset;
                        newext1->datalen = sizeof(struct btrfs_file_extent_item);
                        newext1->unique = ext->unique;
                        newext1->ignore = false;
                        newext1->inserted = true;

                        newext2->offset = end_data;
                        newext2->datalen = sizeof(struct btrfs_file_extent_item);
                        newext2->unique = ext->unique;
                        newext2->ignore = false;
                        newext2->inserted = true;

                        if (ed->compression == BTRFS_COMPRESS_NONE) {
                            Status = share_csum(ext, newext1, 0, (ULONG)((newext1->extent_data.num_bytes * Vcb->csum_size) >> Vcb->sector_shift));

                            if (NT_SUCCESS(Status)) {
                                Status = share_csum(ext, newext2, (ULONG)(((end_data - ext->offset) * Vcb->csum_size) >> Vcb->sector_shift),
                                                    (ULONG)((newext2->extent_data.num_bytes * Vcb->csum_size) >> Vcb->sector_shift));
                                if (!NT_SUCCESS(Status))
                                    free_csum(newext1);
                            }
                        } else {
                            ULONG length = (ULONG)((ed->disk_num_bytes * Vcb->csum_size) >> Vcb->sector_shift);

                            Status = share_csum(ext, newext1, 0, length);

                            if (NT_SUCCESS(Status)) {
                                Status = share_csum(ext, newext2, 0, length);
                                if (!NT_SUCCESS(Status))
                                    free_csum(newext1);
                            }
                        }

                        if (!NT_SUCCESS(Status)) {
                            ExFreePool(newext1);
                            ExFreePool(newext2);
                            goto end;
                        }

                        Status = remove_fcb_extent(fcb, ext, rollback);
                        if (!NT_SUCCESS(Status)) {
                            free_extent(newext1);
                            free_extent(newext2);
                            goto end;
                        }

                        count_removed_extent(fcb, ext);

                        InsertHeadList(&ext->list_entry, &newext1->list_entry);

                        Status = record_split_extent(fcb, newext1, rollback);
                        if (!NT_SUCCESS(Status)) {
                            free_extent(newext2);
                            goto end;
                        }

                        add_extent(fcb, &newext1->list_entry, newext2);

                        Status = record_split_extent(fcb, newext2, rollback);
                        if (!NT_SUCCESS(Status))
                            goto end;
                    }
                }
            }
        }

        le = le2;
    }

    Status = STATUS_SUCCESS;

end:
    fcb->extents_changed = true;
    mark_fcb_dirty(fcb);

    return Status;
}

__attribute__((nonnull(1,2,3)))
static NTSTATUS add_insert_extent_rollback(LIST_ENTRY* rollback, fcb* fcb, extent* ext) {
    rollback_item* ri;

    ri = alloc_patiently(NonPagedPool, sizeof(rollback_item));
    if (!ri) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    ri->type = ROLLBACK_INSERT_EXTENT;
    ri->extent.fcb = fcb;
    ri->extent.ext = ext;

    InsertTailList(rollback, &ri->list_entry);

    return STATUS_SUCCESS;
}

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(suppress: 28194)
#endif
__attribute__((nonnull(1,3)))
NTSTATUS add_extent_to_fcb(_In_ fcb* fcb, _In_ uint64_t offset, _In_reads_bytes_(edsize) struct btrfs_file_extent_item* ed, _In_ uint16_t edsize,
                           _In_ bool unique, _In_opt_ _When_(return >= 0, __drv_aliasesMem) void* csum, _In_ LIST_ENTRY* rollback) {
    NTSTATUS Status;
    extent* ext;
    LIST_ENTRY* le;

    ext = alloc_patiently(PagedPool, offsetof(extent, extent_data) + edsize);
    if (!ext) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    ext->offset = offset;
    ext->datalen = edsize;
    ext->unique = unique;
    ext->ignore = false;
    ext->inserted = true;
    ext->csum_owner = NULL;
    ext->csum = csum;

    RtlCopyMemory(&ext->extent_data, ed, edsize);

    le = first_extent_for(fcb, offset);
    while (le != &fcb->extents) {
        extent* oldext = CONTAINING_RECORD(le, extent, list_entry);

        if (oldext->offset >= offset) {
            InsertHeadList(le->Blink, &ext->list_entry);
            goto end;
        }

        le = le->Flink;
    }

    InsertTailList(&fcb->extents, &ext->list_entry);

end:
    if (rollback) {
        Status = add_insert_extent_rollback(rollback, fcb, ext);
        if (!NT_SUCCESS(Status)) {
            drop_extent_index(fcb);
            RemoveEntryList(&ext->list_entry);
            ExFreePool(ext);
            return Status;
        }
    }

    return STATUS_SUCCESS;
}
#ifdef _MSC_VER
#pragma warning(pop)
#endif

__attribute__((nonnull(1, 2)))
static NTSTATUS remove_fcb_extent(fcb* fcb, extent* ext, LIST_ENTRY* rollback) {
    if (!ext->ignore) {
        if (rollback) {
            rollback_item* ri;

            ri = alloc_patiently(NonPagedPool, sizeof(rollback_item));
            if (!ri) {
                ERR("out of memory\n");
                return STATUS_INSUFFICIENT_RESOURCES;
            }

            ri->type = ROLLBACK_DELETE_EXTENT;
            ri->extent.fcb = fcb;
            ri->extent.ext = ext;

            InsertTailList(rollback, &ri->list_entry);
        }

        ext->ignore = true;
    }

    return STATUS_SUCCESS;
}

_Requires_lock_held_(c->lock)
_When_(return == STATUS_SUCCESS, _Releases_lock_(c->lock))
__attribute__((nonnull(1,2,3)))
NTSTATUS insert_extent_chunk(_In_ device_extension* Vcb, _In_ fcb* fcb, _In_ chunk* c,
                             _In_ uint64_t start_data, _In_ uint64_t length, _In_ bool prealloc,
                             _In_opt_ void* data, _In_opt_ PIRP Irp, _In_ LIST_ENTRY* rollback,
                             _In_ uint8_t compression, _In_ uint64_t ram_bytes, _In_ bool file_write,
                             _In_ uint64_t irp_offset, _In_opt_ write_batch* batch) {
    uint64_t address;
    NTSTATUS Status;
    struct btrfs_file_extent_item* ed;
    uint16_t edsize = (uint16_t)sizeof(struct btrfs_file_extent_item);
    void* csum = NULL;

    TRACE("(%p, (%I64x, %I64x), %I64x, %I64x, %I64x, %u, %p, %p)\n", Vcb, fcb->subvol->id, fcb->inode, c->offset, start_data, length, prealloc, data, rollback);

    if (!find_data_address_in_chunk(Vcb, c, length, &address))
        return STATUS_DISK_FULL;

    // add extent data to inode
    ed = alloc_patiently(PagedPool, edsize);
    if (!ed) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    ed->generation = Vcb->superblock.generation;
    ed->ram_bytes = ram_bytes;
    ed->compression = compression;
    ed->encryption = 0;
    ed->other_encoding = 0;
    ed->type = prealloc ? BTRFS_FILE_EXTENT_PREALLOC : BTRFS_FILE_EXTENT_REG;
    ed->disk_bytenr = address;
    ed->disk_num_bytes = length;
    ed->offset = 0;
    ed->num_bytes = ram_bytes;

    if (!prealloc && data && !(fcb->inode_item.flags & BTRFS_INODE_NODATASUM)) {
        ULONG sl = (ULONG)(length >> Vcb->sector_shift);

        csum = alloc_patiently(PagedPool, sl * Vcb->csum_size);
        if (!csum) {
            ERR("out of memory\n");
            ExFreePool(ed);
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        do_calc_job(Vcb, data, sl, csum);
    }

    Status = add_extent_to_fcb(fcb, start_data, ed, edsize, true, csum, rollback);
    if (!NT_SUCCESS(Status)) {
        ERR("add_extent_to_fcb returned %08lx\n", Status);

        if (csum)
            ExFreePool(csum);

        ExFreePool(ed);

        return Status;
    }

    ExFreePool(ed);

    // matches the rollback item, which subtracts this again
    fcb->inode_item.nbytes += ram_bytes;

    Status = space_list_subtract(c, address, length, rollback);
    if (!NT_SUCCESS(Status))
        return Status;

    c->used += length;
    note_data_allocation(Vcb, length);

    fcb->extents_changed = true;
    fcb->inode_item_changed = true;
    mark_fcb_dirty(fcb);

    ExAcquireResourceExclusiveLite(&c->changed_extents_lock, true);

    Status = add_changed_extent_ref(c, address, length, fcb->subvol->id,
                                    fcb->inode, start_data, 1,
                                    fcb->inode_item.flags & BTRFS_INODE_NODATASUM,
                                    rollback);
    if (!NT_SUCCESS(Status)) {
        ExReleaseResourceLite(&c->changed_extents_lock);
        return Status;
    }

    ExReleaseResourceLite(&c->changed_extents_lock);

    release_chunk_lock(c, Vcb);

    if (data) {
        ULONG priority = fcb->Header.Flags2 & FSRTL_FLAG2_IS_PAGING_FILE ? HighPagePriority : NormalPagePriority;

        if (batch)
            Status = write_part(Vcb, address, data, (uint32_t)length, Irp, file_write, irp_offset, priority, batch);
        else
            Status = write_data_complete(Vcb, address, data, (uint32_t)length, Irp, c, file_write, irp_offset, priority);

        if (!NT_SUCCESS(Status)) {
            ERR("writing the data returned %08lx\n", Status);
            acquire_chunk_lock(c, Vcb); // so error path will release it (FIXME)
            return Status;
        }
    }

    return STATUS_SUCCESS;
}

__attribute__((nonnull(1,2,5,7,10)))
static NTSTATUS try_extend_data(device_extension* Vcb, fcb* fcb, uint64_t start_data,
                                uint64_t length, void* data, PIRP Irp, uint64_t* written,
                                bool file_write, uint64_t irp_offset, write_batch* batch, LIST_ENTRY* rollback) {
    NTSTATUS Status;
    struct btrfs_file_extent_item* ed;
    chunk* c;
    LIST_ENTRY* le;
    space* s;
    extent* ext = NULL;

    le = first_extent_for(fcb, start_data);

    while (le != &fcb->extents) {
        extent* nextext = CONTAINING_RECORD(le, extent, list_entry);

        if (!nextext->ignore) {
            if (nextext->offset == start_data) {
                ext = nextext;
                break;
            } else if (nextext->offset > start_data)
                break;

            ext = nextext;
        }

        le = le->Flink;
    }

    if (!ext)
        return STATUS_DISK_FULL;

    ed = &ext->extent_data;

    if (ed->type != BTRFS_FILE_EXTENT_REG && ed->type != BTRFS_FILE_EXTENT_PREALLOC) {
        TRACE("not extending extent which is not regular or prealloc\n");
        return STATUS_DISK_FULL;
    }

    if (ext->offset + ed->num_bytes != start_data) {
        TRACE("last EXTENT_DATA does not run up to start_data (%I64x + %I64x != %I64x)\n", ext->offset, ed->num_bytes, start_data);
        return STATUS_DISK_FULL;
    }

    c = get_chunk_from_address(Vcb, ed->disk_bytenr);

    if (!c) {
        ERR("get_chunk_from_address(%I64x) failed\n", ed->disk_bytenr);
        return STATUS_DISK_FULL;
    }

    if (c->reloc || c->readonly || c->chunk_item->type != Vcb->data_flags)
        return STATUS_DISK_FULL;

    acquire_chunk_lock(c, Vcb);

    if (length > c->chunk_item->length - c->used) {
        release_chunk_lock(c, Vcb);
        return STATUS_DISK_FULL;
    }

    if (!c->cache_loaded) {
        Status = load_cache_chunk(Vcb, c, NULL);

        if (!NT_SUCCESS(Status)) {
            ERR("load_cache_chunk returned %08lx\n", Status);
            release_chunk_lock(c, Vcb);
            return Status;
        }
    }

    s = find_space(&c->space, ed->disk_bytenr + ed->disk_num_bytes);

    if (s && s->address == ed->disk_bytenr + ed->disk_num_bytes) {
        uint64_t newlen = min(min(s->size, length), MAX_EXTENT_SIZE);

        Status = insert_extent_chunk(Vcb, fcb, c, start_data, newlen, false,
                                     data, Irp, rollback, BTRFS_COMPRESS_NONE,
                                     newlen, file_write, irp_offset, batch);

        if (NT_SUCCESS(Status)) {
            *written += newlen;
            return STATUS_SUCCESS;
        } else if (Status != STATUS_DISK_FULL) {
            release_chunk_lock(c, Vcb);
            return Status;
        }
    }

    release_chunk_lock(c, Vcb);

    return STATUS_DISK_FULL;
}

__attribute__((nonnull(1)))
static NTSTATUS insert_chunk_fragmented(fcb* fcb, uint64_t start, uint64_t length, uint8_t* data, bool prealloc, write_batch* batch,
                                        LIST_ENTRY* rollback) {
    LIST_ENTRY* le;
    uint64_t flags = fcb->Vcb->data_flags;
    bool page_file = fcb->Header.Flags2 & FSRTL_FLAG2_IS_PAGING_FILE;
    NTSTATUS Status;
    chunk* c;

    while (true) {
        ExAcquireResourceSharedLite(&fcb->Vcb->chunk_lock, true);

        le = fcb->Vcb->chunks.Flink;
        while (le != &fcb->Vcb->chunks) {
            c = CONTAINING_RECORD(le, chunk, list_entry);

            if (!c->readonly && !c->reloc) {
                acquire_chunk_lock(c, fcb->Vcb);

                // chunks that were too small for the whole write haven't been loaded yet
                if (c->chunk_item->type == flags && !c->cache_loaded) {
                    Status = load_cache_chunk(fcb->Vcb, c, NULL);

                    if (!NT_SUCCESS(Status))
                        ERR("load_cache_chunk returned %08lx\n", Status);
                }

                if (c->chunk_item->type == flags) {
                    while (!IsListEmpty(&c->space.list) && length > 0) {
                        space* s = find_largest_space(&c->space);
                        uint64_t extlen = min(length, s->size);

                        Status = insert_extent_chunk(fcb->Vcb, fcb, c, start, extlen,
                                                     prealloc && !page_file, data, NULL,
                                                     rollback, BTRFS_COMPRESS_NONE, extlen,
                                                     false, 0, batch);
                        if (NT_SUCCESS(Status)) {
                            start += extlen;
                            length -= extlen;
                            if (data)
                                data += extlen;

                            acquire_chunk_lock(c, fcb->Vcb);
                        } else if (Status != STATUS_DISK_FULL) {
                            release_chunk_lock(c, fcb->Vcb);
                            ExReleaseResourceLite(&fcb->Vcb->chunk_lock);
                            return Status;
                        } else
                            break; // otherwise we'd keep trying the same piece, so go to the next chunk
                    }
                }

                release_chunk_lock(c, fcb->Vcb);

                if (length == 0)
                    break;
            }

            le = le->Flink;
        }

        ExReleaseResourceLite(&fcb->Vcb->chunk_lock);

        if (length == 0)
            return STATUS_SUCCESS;

        // Allocate one more chunk if there's room, but only if we need it, as the rest of the disk might be
        // needed for metadata.
        ExAcquireResourceExclusiveLite(&fcb->Vcb->chunk_lock, true);

        Status = alloc_chunk(fcb->Vcb, flags, &c, false);

        ExReleaseResourceLite(&fcb->Vcb->chunk_lock);

        if (!NT_SUCCESS(Status)) {
            if (Status != STATUS_DISK_FULL)
                ERR("alloc_chunk returned %08lx\n", Status);

            return Status;
        }
    }
}

__attribute__((nonnull(1,4)))
static NTSTATUS insert_prealloc_extent2(fcb* fcb, uint64_t start, uint64_t length, LIST_ENTRY* rollback) {
    LIST_ENTRY* le;
    chunk* c;
    uint64_t flags;
    NTSTATUS Status;
    bool page_file = fcb->Header.Flags2 & FSRTL_FLAG2_IS_PAGING_FILE;

    flags = fcb->Vcb->data_flags;

    do {
        uint64_t extlen = min(MAX_EXTENT_SIZE, length);

        ExAcquireResourceSharedLite(&fcb->Vcb->chunk_lock, true);

        le = fcb->Vcb->chunks.Flink;
        while (le != &fcb->Vcb->chunks) {
            c = CONTAINING_RECORD(le, chunk, list_entry);

            if (!c->readonly && !c->reloc) {
                acquire_chunk_lock(c, fcb->Vcb);

                if (c->chunk_item->type == flags && (c->chunk_item->length - c->used) >= extlen) {
                    Status = insert_extent_chunk(fcb->Vcb, fcb, c, start, extlen,
                                                 !page_file, NULL, NULL, rollback,
                                                 BTRFS_COMPRESS_NONE, extlen,
                                                 false, 0, NULL);
                    if (NT_SUCCESS(Status)) {
                        ExReleaseResourceLite(&fcb->Vcb->chunk_lock);
                        goto cont;
                    } else if (Status != STATUS_DISK_FULL) {
                        release_chunk_lock(c, fcb->Vcb);
                        ExReleaseResourceLite(&fcb->Vcb->chunk_lock);
                        return Status;
                    }
                }

                release_chunk_lock(c, fcb->Vcb);
            }

            le = le->Flink;
        }

        ExReleaseResourceLite(&fcb->Vcb->chunk_lock);

        ExAcquireResourceExclusiveLite(&fcb->Vcb->chunk_lock, true);

        Status = alloc_chunk(fcb->Vcb, flags, &c, false);

        ExReleaseResourceLite(&fcb->Vcb->chunk_lock);

        // There's no room for another chunk, but there might be enough free space in pieces in the existing
        // ones.
        if (Status == STATUS_DISK_FULL)
            c = NULL;
        else if (!NT_SUCCESS(Status)) {
            ERR("alloc_chunk returned %08lx\n", Status);
            return Status;
        }

        if (c) {
            acquire_chunk_lock(c, fcb->Vcb);

            if (c->chunk_item->type == flags && (c->chunk_item->length - c->used) >= extlen) {
                Status = insert_extent_chunk(fcb->Vcb, fcb, c, start, extlen, !page_file,
                                             NULL, NULL, rollback, BTRFS_COMPRESS_NONE,
                                             extlen, false, 0, NULL);
                if (NT_SUCCESS(Status))
                    goto cont;
                else if (Status != STATUS_DISK_FULL) {
                    release_chunk_lock(c, fcb->Vcb);
                    return Status;
                }
            }

            release_chunk_lock(c, fcb->Vcb);
        }

        Status = insert_chunk_fragmented(fcb, start, length, NULL, true, NULL, rollback);
        if (!NT_SUCCESS(Status))
            ERR("insert_chunk_fragmented returned %08lx\n", Status);

        return Status;

cont:
        length -= extlen;
        start += extlen;
    } while (length > 0);

    return STATUS_SUCCESS;
}

__attribute__((nonnull(1,4)))
static NTSTATUS insert_prealloc_extent(fcb* fcb, uint64_t start, uint64_t length, LIST_ENTRY* rollback) {
    NTSTATUS Status = start_taking_space(fcb->Vcb, length);

    if (!NT_SUCCESS(Status))
        return Status;

    Status = insert_prealloc_extent2(fcb, start, length, rollback);

    end_taking_space(fcb->Vcb, length, NT_SUCCESS(Status));

    return Status;
}

// A program writing to a mapped view can't be told that the disk is full. By the time the pages are written
// out it's too late, and the data is lost. NTFS avoids this by allocating clusters when the file is extended.
// We reserve space for cached writes as they come in, and give any part by which the file was extended
// preallocated extents when it's mapped for writing. Existing holes are left as they are.
//
// Called with tree_lock held, and the FCB lock held exclusively.
NTSTATUS alloc_grown_part(fcb* fcb, PIRP Irp) {
    device_extension* Vcb = fcb->Vcb;
    uint64_t sector = Vcb->superblock.sectorsize, pos, end;
    NTSTATUS Status = STATUS_SUCCESS;
    LIST_ENTRY rollback;
    bool changed = false;

    if (fcb->ads || fcb->deleted || fcb->type != BTRFS_FT_REG_FILE || Vcb->readonly || is_subvol_readonly(fcb->subvol, Irp) ||
        fcb->atts & FILE_ATTRIBUTE_SPARSE_FILE || fcb->grown_from >= fcb->inode_item.size ||
        fcb->inode_item.size <= Vcb->options.max_inline || write_fcb_compressed(fcb))
        return STATUS_SUCCESS;

    InitializeListHead(&rollback);

    pos = fcb->grown_from & ~(sector - 1);
    end = sector_align(fcb->inode_item.size, sector);

    while (pos < end) {
        LIST_ENTRY* le = first_extent_for(fcb, pos);
        uint64_t hole_end = end;
        bool written_hole = false;

        while (le != &fcb->extents) {
            extent* ext = CONTAINING_RECORD(le, extent, list_entry);
            struct btrfs_file_extent_item* ed = &ext->extent_data;

            if (!ext->ignore) {
                uint64_t ext_end = ext->offset + (ed->type == BTRFS_FILE_EXTENT_INLINE ? sector_align(ed->ram_bytes, sector) : ed->num_bytes);

                if (ext->offset >= end)
                    break;

                if (ext_end > pos) {
                    if (ext->offset > pos)
                        hole_end = ext->offset;
                    else {
                        written_hole = ed->type == BTRFS_FILE_EXTENT_REG && ed->disk_bytenr == 0;

                        if (written_hole)
                            hole_end = min(ext_end, end);
                        else {
                            hole_end = 0;
                            pos = ext_end;
                        }
                    }

                    break;
                }
            }

            le = le->Flink;
        }

        if (hole_end == 0) // there's already an extent
            continue;

        if (written_hole) {
            Status = excise_extents(Vcb, fcb, pos, hole_end, Irp, &rollback);
            if (!NT_SUCCESS(Status)) {
                ERR("excise_extents returned %08lx\n", Status);
                break;
            }
        }

        Status = insert_prealloc_extent(fcb, pos, hole_end - pos, &rollback);
        if (!NT_SUCCESS(Status)) {
            if (Status != STATUS_DISK_FULL)
                ERR("insert_prealloc_extent returned %08lx\n", Status);

            break;
        }

        changed = true;
        pos = hole_end;
    }

    if (!NT_SUCCESS(Status)) {
        do_rollback(Vcb, &rollback);
        return Status;
    }

    clear_rollback(&rollback);

    fcb->grown_from = UINT64_MAX;

    if (changed) {
        fcb->extents_changed = true;
        fcb->inode_item_changed = true;
        mark_fcb_dirty(fcb);
    }

    return STATUS_SUCCESS;
}

__attribute__((nonnull(1,2,5)))
static NTSTATUS insert_extent(device_extension* Vcb, fcb* fcb, uint64_t start_data, uint64_t length, void* data,
                              PIRP Irp, bool file_write, uint64_t irp_offset, write_batch* batch, LIST_ENTRY* rollback) {
    NTSTATUS Status;
    LIST_ENTRY* le;
    chunk* c;
    uint64_t flags, orig_length = length, written = 0;

    TRACE("(%p, (%I64x, %I64x), %I64x, %I64x, %p)\n", Vcb, fcb->subvol->id, fcb->inode, start_data, length, data);

    if (start_data > 0) {
        Status = try_extend_data(Vcb, fcb, start_data, length, data, Irp, &written,
                                 file_write, irp_offset, batch, rollback);
        if (!NT_SUCCESS(Status) && Status != STATUS_DISK_FULL)
            return Status;

        if (written == length)
            return STATUS_SUCCESS;
        else if (written > 0) {
            start_data += written;
            irp_offset += written;
            length -= written;
            data = &((uint8_t*)data)[written];
        }
    }

    flags = Vcb->data_flags;

    while (written < orig_length) {
        uint64_t newlen = min(length, MAX_EXTENT_SIZE);
        bool done = false;

        // Rather than necessarily writing the whole extent at once, we deal with it in blocks of 128 MB.
        // First, see if we can write the extent part to an existing chunk.

        ExAcquireResourceSharedLite(&Vcb->chunk_lock, true);

        le = Vcb->chunks.Flink;
        while (le != &Vcb->chunks) {
            c = CONTAINING_RECORD(le, chunk, list_entry);

            if (chunk_may_have_room(c, flags, newlen)) {
                acquire_chunk_lock(c, Vcb);

                if (c->chunk_item->type == flags && (c->chunk_item->length - c->used) >= newlen) {
                    Status = insert_extent_chunk(Vcb, fcb, c, start_data, newlen, false,
                                                 data, Irp, rollback, BTRFS_COMPRESS_NONE,
                                                 newlen, file_write, irp_offset, batch);
                    if (NT_SUCCESS(Status)) {
                        written += newlen;

                        if (written == orig_length) {
                            ExReleaseResourceLite(&Vcb->chunk_lock);
                            return STATUS_SUCCESS;
                        } else {
                            done = true;
                            start_data += newlen;
                            irp_offset += newlen;
                            length -= newlen;
                            data = &((uint8_t*)data)[newlen];
                            break;
                        }
                    } else if (Status != STATUS_DISK_FULL) {
                        release_chunk_lock(c, Vcb);
                        ExReleaseResourceLite(&Vcb->chunk_lock);
                        return Status;
                    } else
                        release_chunk_lock(c, Vcb);
                } else
                    release_chunk_lock(c, Vcb);
            }

            le = le->Flink;
        }

        ExReleaseResourceLite(&Vcb->chunk_lock);

        if (done) continue;

        // Otherwise, see if we can put it in a new chunk.

        ExAcquireResourceExclusiveLite(&Vcb->chunk_lock, true);

        Status = alloc_chunk(Vcb, flags, &c, false);

        ExReleaseResourceLite(&Vcb->chunk_lock);

        // There's no room for another chunk, but there might be enough free space in pieces in the existing
        // ones: see insert_chunk_fragmented. If this were a paging write, failing here would lose cached
        // data.
        if (Status == STATUS_DISK_FULL)
            c = NULL;
        else if (!NT_SUCCESS(Status)) {
            ERR("alloc_chunk returned %08lx\n", Status);
            return Status;
        }

        if (c) {
            acquire_chunk_lock(c, Vcb);

            if (c->chunk_item->type == flags && (c->chunk_item->length - c->used) >= newlen) {
                Status = insert_extent_chunk(Vcb, fcb, c, start_data, newlen, false,
                                             data, Irp, rollback, BTRFS_COMPRESS_NONE,
                                             newlen, file_write, irp_offset, batch);
                if (NT_SUCCESS(Status)) {
                    written += newlen;

                    if (written == orig_length)
                        return STATUS_SUCCESS;
                    else {
                        done = true;
                        start_data += newlen;
                        irp_offset += newlen;
                        length -= newlen;
                        data = &((uint8_t*)data)[newlen];
                    }
                } else if (Status != STATUS_DISK_FULL) {
                    release_chunk_lock(c, Vcb);
                    return Status;
                } else
                    release_chunk_lock(c, Vcb);
            } else
                release_chunk_lock(c, Vcb);
        }

        if (!done) {
            Status = insert_chunk_fragmented(fcb, start_data, length, data, false, batch, rollback);
            if (!NT_SUCCESS(Status))
                ERR("insert_chunk_fragmented returned %08lx\n", Status);

            return Status;
        }
    }

    return STATUS_DISK_FULL;
}

// Zeroes the rest of the sector that the file will end in, as otherwise the old data would reappear if the
// file were extended again.
static NTSTATUS zero_end_of_sector(fcb* fcb, uint64_t end, PIRP Irp, LIST_ENTRY* rollback) {
    NTSTATUS Status;
    uint32_t sectorsize = fcb->Vcb->superblock.sectorsize;
    uint64_t start = end & ~(uint64_t)(sectorsize - 1);
    LIST_ENTRY* le;
    bool found = false;
    uint8_t* buf;

    for (le = first_extent_for(fcb, start); le != &fcb->extents; le = le->Flink) {
        extent* ext = CONTAINING_RECORD(le, extent, list_entry);
        struct btrfs_file_extent_item* ed = &ext->extent_data;

        if (ext->ignore)
            continue;

        if (ext->offset > start)
            break;

        // sparse and preallocated extents already read as zeroes
        if (ed->type == BTRFS_FILE_EXTENT_REG && ed->disk_bytenr != 0 && start < ext->offset + ed->num_bytes) {
            found = true;
            break;
        }
    }

    if (!found)
        return STATUS_SUCCESS;

    buf = alloc_patiently(PagedPool, sectorsize);
    if (!buf) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    Status = read_file(fcb, buf, start, end - start, NULL, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("read_file returned %08lx\n", Status);
        ExFreePool(buf);
        return Status;
    }

    RtlZeroMemory(buf + (end - start), (ULONG)(start + sectorsize - end));

    Status = do_write_file(fcb, start, start + sectorsize, buf, Irp, false, 0, rollback);
    if (!NT_SUCCESS(Status))
        ERR("do_write_file returned %08lx\n", Status);

    ExFreePool(buf);

    return Status;
}

// Returns the first extent, or NULL if there isn't one.
static extent* first_live_extent(fcb* fcb) {
    LIST_ENTRY* le;

    le = fcb->extents.Flink;
    while (le != &fcb->extents) {
        extent* ext = CONTAINING_RECORD(le, extent, list_entry);

        if (!ext->ignore)
            return ext;

        le = le->Flink;
    }

    return NULL;
}

// Whether a file of this size can be inline. An inline extent has to be the file's only extent. If there's
// space preallocated after it, the file could grow to any size, and would still be treated as a small inline
// file and read into a single buffer.
bool may_be_inline(fcb* fcb, uint64_t size) {
    LIST_ENTRY* le;

    if (size > fcb->Vcb->options.max_inline)
        return false;

    le = fcb->extents.Blink;
    while (le != &fcb->extents) {
        extent* ext = CONTAINING_RECORD(le, extent, list_entry);

        if (!ext->ignore) {
            return ext->extent_data.type == BTRFS_FILE_EXTENT_INLINE ||
                   ext->offset + ext->extent_data.num_bytes <= sector_align(size, fcb->Vcb->superblock.sectorsize);
        }

        le = le->Blink;
    }

    return true;
}

// Converts an inline extent to a regular one. Called before changing a file which is inline but shouldn't be
// (see may_be_inline), either because it's about to grow or because an earlier version of the driver wrote it
// that way.
NTSTATUS give_proper_extents(fcb* fcb, PIRP Irp, LIST_ENTRY* rollback) {
    extent* ext = first_live_extent(fcb);
    uint64_t origlength, length;
    uint8_t* data;
    NTSTATUS Status;

    if (!ext || ext->extent_data.type != BTRFS_FILE_EXTENT_INLINE)
        return STATUS_SUCCESS;

    TRACE("giving inline file proper extents\n");

    origlength = ext->extent_data.ram_bytes;
    length = sector_align(origlength, fcb->Vcb->superblock.sectorsize);

    data = alloc_patiently(PagedPool, (ULONG)length);
    if (!data) {
        ERR("could not allocate %I64x bytes for data\n", length);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    Status = read_file(fcb, data, 0, origlength, NULL, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("read_file returned %08lx\n", Status);
        goto end;
    }

    RtlZeroMemory(data + origlength, (ULONG)(length - origlength));

    Status = excise_extents(fcb->Vcb, fcb, 0, length, Irp, rollback);
    if (!NT_SUCCESS(Status)) {
        ERR("excise_extents returned %08lx\n", Status);
        goto end;
    }

    Status = do_write_file(fcb, 0, length, data, Irp, false, 0, rollback);
    if (!NT_SUCCESS(Status))
        ERR("do_write_file returned %08lx\n", Status);

end:
    ExFreePool(data);

    return Status;
}

// The file's only extent is inline. Resize it to end bytes, converting it to a regular extent if that's too
// much.
__attribute__((nonnull(1,3,4)))
static NTSTATUS cut_inline_extent(fcb* fcb, uint64_t end, PIRP Irp, LIST_ENTRY* rollback) {
    NTSTATUS Status;
    uint8_t* buf;
    uint64_t sector_end = sector_align(end, fcb->Vcb->superblock.sectorsize);
    bool make_inline = end <= fcb->Vcb->options.max_inline;

    buf = alloc_patiently(PagedPool, (ULONG)(make_inline ? (offsetof(struct btrfs_file_extent_item, disk_bytenr) + end) : sector_end));
    if (!buf) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    Status = read_file(fcb, make_inline ? (buf + offsetof(struct btrfs_file_extent_item, disk_bytenr)) : buf, 0, end, NULL, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("read_file returned %08lx\n", Status);
        goto end;
    }

    Status = excise_extents(fcb->Vcb, fcb, 0, fcb_extents_end(fcb), Irp, rollback);
    if (!NT_SUCCESS(Status)) {
        ERR("excise_extents returned %08lx\n", Status);
        goto end;
    }

    if (!make_inline) {
        RtlZeroMemory(buf + end, (ULONG)(sector_end - end));

        Status = do_write_file(fcb, 0, sector_end, buf, Irp, false, 0, rollback);
        if (!NT_SUCCESS(Status))
            ERR("do_write_file returned %08lx\n", Status);
    } else {
        uint8_t compress_type = BTRFS_COMPRESS_NONE;
        unsigned int inline_len = (unsigned int)end;
        struct btrfs_file_extent_item* ed = (struct btrfs_file_extent_item*)buf;

        if (write_fcb_compressed(fcb)) {
            Status = compress_inline(fcb, buf + offsetof(struct btrfs_file_extent_item, disk_bytenr), end, &compress_type, &inline_len);
            if (!NT_SUCCESS(Status)) {
                ERR("compress_inline returned %08lx\n", Status);
                goto end;
            }
        }

        ed->generation = fcb->Vcb->superblock.generation;
        ed->ram_bytes = end;
        ed->compression = compress_type;
        ed->encryption = 0;
        ed->other_encoding = 0;
        ed->type = BTRFS_FILE_EXTENT_INLINE;

        Status = add_extent_to_fcb(fcb, 0, ed, (uint16_t)(offsetof(struct btrfs_file_extent_item, disk_bytenr) + inline_len),
                                   false, NULL, rollback);
        if (!NT_SUCCESS(Status)) {
            ERR("add_extent_to_fcb returned %08lx\n", Status);
            goto end;
        }

        fcb->inode_item.nbytes += end;
    }

end:
    ExFreePool(buf);
    return Status;
}

__attribute__((nonnull(1,4)))
NTSTATUS truncate_file(fcb* fcb, uint64_t end, PIRP Irp, LIST_ENTRY* rollback) {
    NTSTATUS Status;

    // cached data past the end won't be written any more
    release_data_space(fcb, sector_align(end, fcb->Vcb->superblock.sectorsize), UINT64_MAX);

    // FIXME - convert into inline extent if short enough

    // it's either the only extent, or the others get cut off as well. See may_be_inline.
    if (end > 0 && fcb_is_inline(fcb) &&
        end <= sector_align(first_live_extent(fcb)->extent_data.ram_bytes, fcb->Vcb->superblock.sectorsize)) {
        Status = cut_inline_extent(fcb, end, Irp, rollback);
        if (!NT_SUCCESS(Status))
            return Status;
    } else {
        if (end & (fcb->Vcb->superblock.sectorsize - 1)) {
            Status = zero_end_of_sector(fcb, end, Irp, rollback);
            if (!NT_SUCCESS(Status)) {
                ERR("zero_end_of_sector returned %08lx\n", Status);
                return Status;
            }
        }

        // include anything allocated past the end of the file
        Status = excise_extents(fcb->Vcb, fcb, sector_align(end, fcb->Vcb->superblock.sectorsize),
                                fcb_extents_end(fcb), Irp, rollback);
        if (!NT_SUCCESS(Status)) {
            ERR("excise_extents returned %08lx\n", Status);
            return Status;
        }
    }

    // the file ends here regardless of how we did it
    fcb->inode_item.size = end;
    fcb->inode_item_changed = true;
    TRACE("setting size to %I64x\n", end);

    fcb->Header.AllocationSize.QuadPart = sector_align(fcb->inode_item.size, fcb->Vcb->superblock.sectorsize);
    fcb->Header.FileSize.QuadPart = fcb->inode_item.size;
    fcb->Header.ValidDataLength.QuadPart = fcb->inode_item.size;
    // FIXME - inform cache manager of this

    TRACE("fcb %p FileSize = %I64x\n", fcb, fcb->Header.FileSize.QuadPart);

    return STATUS_SUCCESS;
}

__attribute__((nonnull(1,6)))
NTSTATUS extend_file(fcb* fcb, file_ref* fileref, uint64_t end, bool prealloc, PIRP Irp, LIST_ENTRY* rollback) {
    uint64_t oldalloc, newalloc;
    bool cur_inline;
    NTSTATUS Status;

    TRACE("(%p, %p, %I64x, %u)\n", fcb, fileref, end, prealloc);

    if (fcb->ads) {
        if (end > 0xffff || end > fcb->adsmaxlen)
            return STATUS_DISK_FULL;

        if (prealloc) // we can't preallocate for an xattr, and it can't be extended if there's no space
            return STATUS_SUCCESS;

        return stream_set_end_of_file_information(fcb->Vcb, (uint16_t)end, fcb, fileref);
    } else {
        extent* ext = NULL;
        LIST_ENTRY* le;

        if (end > MAX_FILE_SIZE && end > fcb->inode_item.size)
            return STATUS_DISK_FULL; // same as NTFS

        le = fcb->extents.Blink;
        while (le != &fcb->extents) {
            extent* ext2 = CONTAINING_RECORD(le, extent, list_entry);

            if (!ext2->ignore) {
                ext = ext2;
                break;
            }

            le = le->Blink;
        }

        oldalloc = 0;
        if (ext) {
            struct btrfs_file_extent_item* ed = &ext->extent_data;

            oldalloc = ext->offset + (ed->type == BTRFS_FILE_EXTENT_INLINE ? ed->ram_bytes : ed->num_bytes);
            cur_inline = ed->type == BTRFS_FILE_EXTENT_INLINE;

            // no need to preallocate for something this small. The file size doesn't change.
            if (cur_inline && prealloc && end <= fcb->Vcb->options.max_inline)
                return STATUS_SUCCESS;

            if (cur_inline && end > fcb->Vcb->options.max_inline) {
                Status = give_proper_extents(fcb, Irp, rollback);
                if (!NT_SUCCESS(Status))
                    return Status;

                cur_inline = false;
                oldalloc = sector_align(oldalloc, fcb->Vcb->superblock.sectorsize);
            }

            if (cur_inline) {
                uint16_t edsize;

                if (end > oldalloc) {
                    uint8_t compress_type;
                    unsigned int inline_len;

                    edsize = (uint16_t)(offsetof(struct btrfs_file_extent_item, disk_bytenr) + end - ext->offset);
                    ed = alloc_patiently(PagedPool, edsize);

                    if (!ed) {
                        ERR("out of memory\n");
                        return STATUS_INSUFFICIENT_RESOURCES;
                    }

                    Status = read_file(fcb, (uint8_t*)&ed->disk_bytenr, ext->offset, oldalloc, NULL, Irp);
                    if (!NT_SUCCESS(Status)) {
                        ERR("read_file returned %08lx\n", Status);
                        ExFreePool(ed);
                        return Status;
                    }

                    RtlZeroMemory((uint8_t*)&ed->disk_bytenr + oldalloc - ext->offset, (ULONG)(end - oldalloc));

                    if (write_fcb_compressed(fcb)) {
                        Status = compress_inline(fcb, (uint8_t*)ed + offsetof(struct btrfs_file_extent_item, disk_bytenr),
                                                 end - ext->offset, &compress_type,
                                                 &inline_len);
                        if (!NT_SUCCESS(Status)) {
                            ERR("compress_inline returned %08lx\n", Status);
                            ExFreePool(ed);
                            return Status;
                        }
                    } else {
                        compress_type = BTRFS_COMPRESS_NONE;
                        inline_len = end - ext->offset;
                    }

                    ed->generation = fcb->Vcb->superblock.generation;
                    ed->ram_bytes = end - ext->offset;
                    ed->compression = compress_type;
                    ed->encryption = 0;
                    ed->other_encoding = 0;
                    ed->type = BTRFS_FILE_EXTENT_INLINE;

                    Status = remove_fcb_extent(fcb, ext, rollback);
                    if (!NT_SUCCESS(Status)) {
                        ExFreePool(ed);
                        return Status;
                    }

                    Status = add_extent_to_fcb(fcb, ext->offset, ed,
                                               offsetof(struct btrfs_file_extent_item, disk_bytenr) + inline_len,
                                               ext->unique, NULL, rollback);
                    if (!NT_SUCCESS(Status)) {
                        ERR("add_extent_to_fcb returned %08lx\n", Status);
                        ExFreePool(ed);
                        return Status;
                    }

                    ExFreePool(ed);

                    fcb->extents_changed = true;
                    mark_fcb_dirty(fcb);
                }

                TRACE("extending inline file (oldalloc = %I64x, end = %I64x)\n", oldalloc, end);

                fcb->inode_item.size = end;
                TRACE("setting size to %I64x\n", end);

                fcb->inode_item.nbytes = end;

                fcb->Header.AllocationSize.QuadPart = fcb->Header.FileSize.QuadPart = fcb->Header.ValidDataLength.QuadPart = end;
            } else {
                newalloc = sector_align(end, fcb->Vcb->superblock.sectorsize);

                if (newalloc > oldalloc) {
                    if (prealloc) {
                        // FIXME - try and extend previous extent first

                        Status = insert_prealloc_extent(fcb, oldalloc, newalloc - oldalloc, rollback);
                        if (!NT_SUCCESS(Status)) {
                            ERR("insert_prealloc_extent returned %08lx\n", Status);
                            return Status;
                        }
                    }

                    fcb->extents_changed = true;
                }

                TRACE("setting size to %I64x\n", end);

                TRACE("newalloc = %I64x\n", newalloc);

                if (!prealloc) {
                    fcb->inode_item.size = end;
                    fcb->inode_item_changed = true;
                    mark_fcb_dirty(fcb);

                    fcb->Header.FileSize.QuadPart = fcb->Header.ValidDataLength.QuadPart = end;
                }

                fcb->Header.AllocationSize.QuadPart = newalloc;
            }
        } else {
            if (end > fcb->Vcb->options.max_inline) {
                newalloc = sector_align(end, fcb->Vcb->superblock.sectorsize);

                if (prealloc) {
                    Status = insert_prealloc_extent(fcb, 0, newalloc, rollback);

                    if (!NT_SUCCESS(Status)) {
                        ERR("insert_prealloc_extent returned %08lx\n", Status);
                        return Status;
                    }
                }

                TRACE("setting size to %I64x\n", end);

                TRACE("newalloc = %I64x\n", newalloc);

                if (!prealloc) {
                    fcb->inode_item.size = end;
                    fcb->inode_item_changed = true;
                    fcb->extents_changed = true;
                    mark_fcb_dirty(fcb);

                    fcb->Header.FileSize.QuadPart = fcb->Header.ValidDataLength.QuadPart = end;
                }

                fcb->Header.AllocationSize.QuadPart = newalloc;
            } else if (!prealloc) { // as above
                uint8_t compress_type;
                unsigned int inline_len;
                struct btrfs_file_extent_item* ed;
                uint16_t edsize;

                edsize = (uint16_t)(offsetof(struct btrfs_file_extent_item, disk_bytenr) + end);
                ed = alloc_patiently(PagedPool, edsize);

                if (!ed) {
                    ERR("out of memory\n");
                    return STATUS_INSUFFICIENT_RESOURCES;
                }

                RtlZeroMemory(&ed->disk_bytenr, (ULONG)end);

                if (write_fcb_compressed(fcb)) {
                    Status = compress_inline(fcb, (uint8_t*)ed + offsetof(struct btrfs_file_extent_item, disk_bytenr),
                                             end, &compress_type, &inline_len);
                    if (!NT_SUCCESS(Status)) {
                        ERR("compress_inline returned %08lx\n", Status);
                        ExFreePool(ed);
                        return Status;
                    }
                } else {
                    compress_type = BTRFS_COMPRESS_NONE;
                    inline_len = end;
                }

                ed->generation = fcb->Vcb->superblock.generation;
                ed->ram_bytes = end;
                ed->compression = compress_type;
                ed->encryption = 0;
                ed->other_encoding = 0;
                ed->type = BTRFS_FILE_EXTENT_INLINE;

                Status = add_extent_to_fcb(fcb, 0, ed,
                                           offsetof(struct btrfs_file_extent_item, disk_bytenr) + inline_len,
                                           false, NULL, rollback);
                if (!NT_SUCCESS(Status)) {
                    ERR("add_extent_to_fcb returned %08lx\n", Status);
                    ExFreePool(ed);
                    return Status;
                }

                ExFreePool(ed);

                fcb->extents_changed = true;
                fcb->inode_item_changed = true;
                mark_fcb_dirty(fcb);

                fcb->inode_item.size = end;
                TRACE("setting size to %I64x\n", end);

                fcb->inode_item.nbytes = end;

                fcb->Header.AllocationSize.QuadPart = fcb->Header.FileSize.QuadPart = fcb->Header.ValidDataLength.QuadPart = end;
            }
        }
    }

    return STATUS_SUCCESS;
}

__attribute__((nonnull(1,2,5,6)))
static NTSTATUS do_write_file_prealloc(fcb* fcb, extent* ext, uint64_t start_data, uint64_t end_data, void* data, uint64_t* written,
                                       PIRP Irp, bool file_write, uint64_t irp_offset, ULONG priority, write_batch* batch, LIST_ENTRY* rollback) {
    struct btrfs_file_extent_item* ed = &ext->extent_data;
    NTSTATUS Status;
    chunk* c = NULL;

    if (start_data <= ext->offset && end_data >= ext->offset + ed->num_bytes) { // replace all
        extent* newext;

        newext = alloc_patiently(PagedPool, offsetof(extent, extent_data) + ext->datalen);
        if (!newext) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        RtlCopyMemory(&newext->extent_data, &ext->extent_data, ext->datalen);

        newext->extent_data.type = BTRFS_FILE_EXTENT_REG;

        Status = write_part(fcb->Vcb, ed->disk_bytenr + ed->offset, (uint8_t*)data + ext->offset - start_data, (uint32_t)ed->num_bytes, Irp, file_write, irp_offset + ext->offset - start_data, priority, batch);
        if (!NT_SUCCESS(Status)) {
            ERR("write_part returned %08lx\n", Status);
            ExFreePool(newext);
            return Status;
        }

        if (!(fcb->inode_item.flags & BTRFS_INODE_NODATASUM)) {
            ULONG sl = (ULONG)(ed->num_bytes >> fcb->Vcb->sector_shift);
            void* csum = alloc_patiently(PagedPool, sl * fcb->Vcb->csum_size);

            if (!csum) {
                ERR("out of memory\n");
                ExFreePool(newext);
                return STATUS_INSUFFICIENT_RESOURCES;
            }

            do_calc_job(fcb->Vcb, (uint8_t*)data + ext->offset - start_data, sl, csum);

            newext->csum_owner = NULL;
            newext->csum = csum;
        } else {
            newext->csum_owner = NULL;
            newext->csum = NULL;
        }

        *written = ed->num_bytes;

        newext->offset = ext->offset;
        newext->datalen = ext->datalen;
        newext->unique = ext->unique;
        newext->ignore = false;
        newext->inserted = true;

        if (rollback) {
            Status = add_insert_extent_rollback(rollback, fcb, newext);
            if (!NT_SUCCESS(Status)) {
                free_csum(newext);

                ExFreePool(newext);
                return Status;
            }
        }

        InsertHeadList(&ext->list_entry, &newext->list_entry);

        Status = remove_fcb_extent(fcb, ext, rollback);
        if (!NT_SUCCESS(Status))
            return Status;

        c = get_chunk_from_address(fcb->Vcb, ed->disk_bytenr);
    } else if (start_data <= ext->offset && end_data < ext->offset + ed->num_bytes) { // replace beginning
        extent *newext1, *newext2;

        newext1 = alloc_patiently(PagedPool, offsetof(extent, extent_data) + ext->datalen);
        if (!newext1) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        newext2 = alloc_patiently(PagedPool, offsetof(extent, extent_data) + ext->datalen);
        if (!newext2) {
            ERR("out of memory\n");
            ExFreePool(newext1);
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        RtlCopyMemory(&newext1->extent_data, &ext->extent_data, ext->datalen);
        newext1->extent_data.type = BTRFS_FILE_EXTENT_REG;
        newext1->extent_data.num_bytes = end_data - ext->offset;

        RtlCopyMemory(&newext2->extent_data, &ext->extent_data, ext->datalen);
        newext2->extent_data.offset += end_data - ext->offset;
        newext2->extent_data.num_bytes -= end_data - ext->offset;

        Status = write_part(fcb->Vcb, ed->disk_bytenr + ed->offset, (uint8_t*)data + ext->offset - start_data, (uint32_t)(end_data - ext->offset),
                                     Irp, file_write, irp_offset + ext->offset - start_data, priority, batch);
        if (!NT_SUCCESS(Status)) {
            ERR("write_part returned %08lx\n", Status);
            ExFreePool(newext1);
            ExFreePool(newext2);
            return Status;
        }

        if (!(fcb->inode_item.flags & BTRFS_INODE_NODATASUM)) {
            ULONG sl = (ULONG)((end_data - ext->offset) >> fcb->Vcb->sector_shift);
            void* csum = alloc_patiently(PagedPool, sl * fcb->Vcb->csum_size);

            if (!csum) {
                ERR("out of memory\n");
                ExFreePool(newext1);
                ExFreePool(newext2);
                return STATUS_INSUFFICIENT_RESOURCES;
            }

            do_calc_job(fcb->Vcb, (uint8_t*)data + ext->offset - start_data, sl, csum);

            newext1->csum_owner = NULL;
            newext1->csum = csum;
        } else {
            newext1->csum_owner = NULL;
            newext1->csum = NULL;
        }

        *written = end_data - ext->offset;

        newext1->offset = ext->offset;
        newext1->datalen = ext->datalen;
        newext1->unique = ext->unique;
        newext1->ignore = false;
        newext1->inserted = true;

        if (rollback) {
            Status = add_insert_extent_rollback(rollback, fcb, newext1);
            if (!NT_SUCCESS(Status)) {
                free_csum(newext1);

                ExFreePool(newext1);
                ExFreePool(newext2);
                return Status;
            }
        }

        InsertHeadList(&ext->list_entry, &newext1->list_entry);

        newext2->offset = end_data;
        newext2->datalen = ext->datalen;
        newext2->unique = ext->unique;
        newext2->ignore = false;
        newext2->inserted = true;
        newext2->csum_owner = NULL;
        newext2->csum = NULL;

        if (rollback) {
            Status = add_insert_extent_rollback(rollback, fcb, newext2);
            if (!NT_SUCCESS(Status)) {
                ExFreePool(newext2);
                return Status;
            }
        }

        add_extent(fcb, &newext1->list_entry, newext2);

        c = get_chunk_from_address(fcb->Vcb, ed->disk_bytenr);

        if (!c)
            ERR("get_chunk_from_address(%I64x) failed\n", ed->disk_bytenr);
        else {
            Status = update_changed_extent_ref(fcb->Vcb, c, ed->disk_bytenr, ed->disk_num_bytes,
                                               fcb->subvol->id, fcb->inode, ext->offset - ed->offset,
                                               1, fcb->inode_item.flags & BTRFS_INODE_NODATASUM,
                                               false, Irp, rollback);

            if (!NT_SUCCESS(Status)) {
                ERR("update_changed_extent_ref returned %08lx\n", Status);
                return Status;
            }
        }

        Status = remove_fcb_extent(fcb, ext, rollback);
        if (!NT_SUCCESS(Status))
            return Status;
    } else if (start_data > ext->offset && end_data >= ext->offset + ed->num_bytes) { // replace end
        extent *newext1, *newext2;

        newext1 = alloc_patiently(PagedPool, offsetof(extent, extent_data) + ext->datalen);
        if (!newext1) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        newext2 = alloc_patiently(PagedPool, offsetof(extent, extent_data) + ext->datalen);
        if (!newext2) {
            ERR("out of memory\n");
            ExFreePool(newext1);
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        RtlCopyMemory(&newext1->extent_data, &ext->extent_data, ext->datalen);

        newext1->extent_data.num_bytes = start_data - ext->offset;

        RtlCopyMemory(&newext2->extent_data, &ext->extent_data, ext->datalen);

        newext2->extent_data.type = BTRFS_FILE_EXTENT_REG;
        newext2->extent_data.offset += start_data - ext->offset;
        newext2->extent_data.num_bytes = ext->offset + ed->num_bytes - start_data;

        Status = write_part(fcb->Vcb, ed->disk_bytenr + newext2->extent_data.offset, data, (uint32_t)newext2->extent_data.num_bytes, Irp, file_write, irp_offset, priority, batch);
        if (!NT_SUCCESS(Status)) {
            ERR("write_part returned %08lx\n", Status);
            ExFreePool(newext1);
            ExFreePool(newext2);
            return Status;
        }

        if (!(fcb->inode_item.flags & BTRFS_INODE_NODATASUM)) {
            ULONG sl = (ULONG)(newext2->extent_data.num_bytes >> fcb->Vcb->sector_shift);
            void* csum = alloc_patiently(PagedPool, sl * fcb->Vcb->csum_size);

            if (!csum) {
                ERR("out of memory\n");
                ExFreePool(newext1);
                ExFreePool(newext2);
                return STATUS_INSUFFICIENT_RESOURCES;
            }

            do_calc_job(fcb->Vcb, data, sl, csum);

            newext2->csum_owner = NULL;
            newext2->csum = csum;
        } else {
            newext2->csum_owner = NULL;
            newext2->csum = NULL;
        }

        *written = newext2->extent_data.num_bytes;

        newext1->offset = ext->offset;
        newext1->datalen = ext->datalen;
        newext1->unique = ext->unique;
        newext1->ignore = false;
        newext1->inserted = true;
        newext1->csum_owner = NULL;
        newext1->csum = NULL;

        if (rollback) {
            Status = add_insert_extent_rollback(rollback, fcb, newext1);
            if (!NT_SUCCESS(Status)) {
                ExFreePool(newext1);

                free_csum(newext2);

                ExFreePool(newext2);
                return Status;
            }
        }

        InsertHeadList(&ext->list_entry, &newext1->list_entry);

        newext2->offset = start_data;
        newext2->datalen = ext->datalen;
        newext2->unique = ext->unique;
        newext2->ignore = false;
        newext2->inserted = true;

        if (rollback) {
            Status = add_insert_extent_rollback(rollback, fcb, newext2);
            if (!NT_SUCCESS(Status)) {
                free_csum(newext2);

                ExFreePool(newext2);
                return Status;
            }
        }

        add_extent(fcb, &newext1->list_entry, newext2);

        c = get_chunk_from_address(fcb->Vcb, ed->disk_bytenr);

        if (!c)
            ERR("get_chunk_from_address(%I64x) failed\n", ed->disk_bytenr);
        else {
            Status = update_changed_extent_ref(fcb->Vcb, c, ed->disk_bytenr, ed->disk_num_bytes,
                                               fcb->subvol->id, fcb->inode, ext->offset - ed->offset,
                                               1, fcb->inode_item.flags & BTRFS_INODE_NODATASUM,
                                               false, Irp, rollback);
            if (!NT_SUCCESS(Status)) {
                ERR("update_changed_extent_ref returned %08lx\n", Status);
                return Status;
            }
        }

        Status = remove_fcb_extent(fcb, ext, rollback);
        if (!NT_SUCCESS(Status))
            return Status;
    } else if (start_data > ext->offset && end_data < ext->offset + ed->num_bytes) { // replace middle
        extent *newext1, *newext2, *newext3;

        newext1 = alloc_patiently(PagedPool, offsetof(extent, extent_data) + ext->datalen);
        if (!newext1) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        newext2 = alloc_patiently(PagedPool, offsetof(extent, extent_data) + ext->datalen);
        if (!newext2) {
            ERR("out of memory\n");
            ExFreePool(newext1);
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        newext3 = alloc_patiently(PagedPool, offsetof(extent, extent_data) + ext->datalen);
        if (!newext3) {
            ERR("out of memory\n");
            ExFreePool(newext1);
            ExFreePool(newext2);
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        RtlCopyMemory(&newext1->extent_data, &ext->extent_data, ext->datalen);
        RtlCopyMemory(&newext2->extent_data, &ext->extent_data, ext->datalen);
        RtlCopyMemory(&newext3->extent_data, &ext->extent_data, ext->datalen);

        newext1->extent_data.num_bytes = start_data - ext->offset;

        newext2->extent_data.type = BTRFS_FILE_EXTENT_REG;
        newext2->extent_data.offset += start_data - ext->offset;
        newext2->extent_data.num_bytes = end_data - start_data;

        newext3->extent_data.offset += end_data - ext->offset;
        newext3->extent_data.num_bytes -= end_data - ext->offset;

        Status = write_part(fcb->Vcb, ed->disk_bytenr + newext2->extent_data.offset, data, (uint32_t)(end_data - start_data), Irp, file_write, irp_offset, priority, batch);
        if (!NT_SUCCESS(Status)) {
            ERR("write_part returned %08lx\n", Status);
            ExFreePool(newext1);
            ExFreePool(newext2);
            ExFreePool(newext3);
            return Status;
        }

        if (!(fcb->inode_item.flags & BTRFS_INODE_NODATASUM)) {
            ULONG sl = (ULONG)((end_data - start_data) >> fcb->Vcb->sector_shift);
            void* csum = alloc_patiently(PagedPool, sl * fcb->Vcb->csum_size);

            if (!csum) {
                ERR("out of memory\n");
                ExFreePool(newext1);
                ExFreePool(newext2);
                ExFreePool(newext3);
                return STATUS_INSUFFICIENT_RESOURCES;
            }

            do_calc_job(fcb->Vcb, data, sl, csum);

            newext2->csum_owner = NULL;
            newext2->csum = csum;
        } else {
            newext2->csum_owner = NULL;
            newext2->csum = NULL;
        }

        *written = end_data - start_data;

        newext1->offset = ext->offset;
        newext1->datalen = ext->datalen;
        newext1->unique = ext->unique;
        newext1->ignore = false;
        newext1->inserted = true;
        newext1->csum_owner = NULL;
        newext1->csum = NULL;

        if (rollback) {
            Status = add_insert_extent_rollback(rollback, fcb, newext1);
            if (!NT_SUCCESS(Status)) {
                ExFreePool(newext1);

                free_csum(newext2);

                ExFreePool(newext2);
                ExFreePool(newext3);
                return Status;
            }
        }

        InsertHeadList(&ext->list_entry, &newext1->list_entry);

        newext2->offset = start_data;
        newext2->datalen = ext->datalen;
        newext2->unique = ext->unique;
        newext2->ignore = false;
        newext2->inserted = true;

        if (rollback) {
            Status = add_insert_extent_rollback(rollback, fcb, newext2);
            if (!NT_SUCCESS(Status)) {
                free_csum(newext2);

                ExFreePool(newext2);
                ExFreePool(newext3);
                return Status;
            }
        }

        add_extent(fcb, &newext1->list_entry, newext2);

        newext3->offset = end_data;
        newext3->datalen = ext->datalen;
        newext3->unique = ext->unique;
        newext3->ignore = false;
        newext3->inserted = true;
        newext3->csum_owner = NULL;
        newext3->csum = NULL;

        if (rollback) {
            Status = add_insert_extent_rollback(rollback, fcb, newext3);
            if (!NT_SUCCESS(Status)) {
                ExFreePool(newext3);
                return Status;
            }
        }

        add_extent(fcb, &newext2->list_entry, newext3);

        c = get_chunk_from_address(fcb->Vcb, ed->disk_bytenr);

        if (!c)
            ERR("get_chunk_from_address(%I64x) failed\n", ed->disk_bytenr);
        else {
            Status = update_changed_extent_ref(fcb->Vcb, c, ed->disk_bytenr, ed->disk_num_bytes,
                                               fcb->subvol->id, fcb->inode, ext->offset - ed->offset,
                                               2, fcb->inode_item.flags & BTRFS_INODE_NODATASUM,
                                               false, Irp, rollback);
            if (!NT_SUCCESS(Status)) {
                ERR("update_changed_extent_ref returned %08lx\n", Status);
                return Status;
            }
        }

        Status = remove_fcb_extent(fcb, ext, rollback);
        if (!NT_SUCCESS(Status))
            return Status;
    }

    if (c)
        c->changed = true;

    return STATUS_SUCCESS;
}

__attribute__((nonnull(1, 4)))
static NTSTATUS write_file_parts(fcb* fcb, uint64_t start, uint64_t end_data, void* data, PIRP Irp, bool file_write, uint32_t irp_offset,
                                 write_batch* batch, LIST_ENTRY* rollback) {
    NTSTATUS Status;
    LIST_ENTRY *le, *le2;
    uint64_t written = 0, length = end_data - start;
    uint64_t last_cow_start;
    ULONG priority = fcb->Header.Flags2 & FSRTL_FLAG2_IS_PAGING_FILE ? HighPagePriority : NormalPagePriority;
#ifdef DEBUG_PARANOID
    uint64_t last_off;
#endif
    bool extents_changed = false;

    last_cow_start = 0;

    le = first_extent_for(fcb, start);
    while (le != &fcb->extents) {
        extent* ext = CONTAINING_RECORD(le, extent, list_entry);

        le2 = le->Flink;

        if (!ext->ignore) {
            struct btrfs_file_extent_item* ed = &ext->extent_data;
            uint64_t len;

            if (ed->type == BTRFS_FILE_EXTENT_INLINE)
                len = ed->ram_bytes;
            else
                len = ed->num_bytes;

            if (ext->offset + len <= start)
                goto nextitem;

            if (ext->offset > start + written + length)
                break;

            if ((fcb->inode_item.flags & BTRFS_INODE_NODATACOW || ed->type == BTRFS_FILE_EXTENT_PREALLOC) && ext->unique && ed->compression == BTRFS_COMPRESS_NONE) {
                if (max(last_cow_start, start + written) < ext->offset) {
                    uint64_t start_write = max(last_cow_start, start + written);

                    extents_changed = true;

                    Status = excise_extents(fcb->Vcb, fcb, start_write, ext->offset, Irp, rollback);
                    if (!NT_SUCCESS(Status)) {
                        ERR("excise_extents returned %08lx\n", Status);
                        return Status;
                    }

                    Status = insert_extent(fcb->Vcb, fcb, start_write, ext->offset - start_write, (uint8_t*)data + written, Irp, file_write, irp_offset + written, batch, rollback);
                    if (!NT_SUCCESS(Status)) {
                        ERR("insert_extent returned %08lx\n", Status);
                        return Status;
                    }

                    written += ext->offset - start_write;
                    length -= ext->offset - start_write;

                    if (length == 0)
                        break;
                }

                if (ed->type == BTRFS_FILE_EXTENT_REG) {
                    uint64_t writeaddr = ed->disk_bytenr + ed->offset + start + written - ext->offset;
                    // the write might begin partway through the extent
                    uint64_t write_len = min(ext->offset + len - start - written, length);
                    chunk* c;

                    TRACE("doing non-COW write to %I64x\n", writeaddr);

                    Status = write_part(fcb->Vcb, writeaddr, (uint8_t*)data + written, (uint32_t)write_len, Irp, file_write, irp_offset + written, priority, batch);
                    if (!NT_SUCCESS(Status)) {
                        ERR("write_part returned %08lx\n", Status);
                        return Status;
                    }

                    c = get_chunk_from_address(fcb->Vcb, writeaddr);
                    if (c)
                        c->changed = true;

                    // This shouldn't ever get called - nocow files should always also be nosum.
                    if (!(fcb->inode_item.flags & BTRFS_INODE_NODATASUM)) {
                        do_calc_job(fcb->Vcb, (uint8_t*)data + written, (uint32_t)(write_len >> fcb->Vcb->sector_shift),
                                    (uint8_t*)ext->csum + (((start + written - ext->offset) * fcb->Vcb->csum_size) >> fcb->Vcb->sector_shift));

                        ext->inserted = true;
                        extents_changed = true;
                    }

                    written += write_len;
                    length -= write_len;

                    if (length == 0)
                        break;
                } else if (ed->type == BTRFS_FILE_EXTENT_PREALLOC) {
                    uint64_t write_len;

                    Status = do_write_file_prealloc(fcb, ext, start + written, end_data, (uint8_t*)data + written, &write_len,
                                                    Irp, file_write, irp_offset + written, priority, batch, rollback);
                    if (!NT_SUCCESS(Status)) {
                        ERR("do_write_file_prealloc returned %08lx\n", Status);
                        return Status;
                    }

                    extents_changed = true;

                    written += write_len;
                    length -= write_len;

                    if (length == 0)
                        break;
                }

                last_cow_start = ext->offset + len;
            }
        }

nextitem:
        le = le2;
    }

    if (length > 0) {
        uint64_t start_write = max(last_cow_start, start + written);

        extents_changed = true;

        Status = excise_extents(fcb->Vcb, fcb, start_write, end_data, Irp, rollback);
        if (!NT_SUCCESS(Status)) {
            ERR("excise_extents returned %08lx\n", Status);
            return Status;
        }

        Status = insert_extent(fcb->Vcb, fcb, start_write, end_data - start_write, (uint8_t*)data + written, Irp, file_write, irp_offset + written, batch, rollback);
        if (!NT_SUCCESS(Status)) {
            ERR("insert_extent returned %08lx\n", Status);
            return Status;
        }
    }

#ifdef DEBUG_PARANOID
    last_off = 0xffffffffffffffff;

    le = fcb->extents.Flink;
    while (le != &fcb->extents) {
        extent* ext = CONTAINING_RECORD(le, extent, list_entry);

        if (!ext->ignore) {
            if (ext->offset == last_off) {
                ERR("offset %I64x duplicated\n", ext->offset);
                int3;
            } else if (ext->offset < last_off && last_off != 0xffffffffffffffff) {
                ERR("offsets out of order\n");
                int3;
            }

            last_off = ext->offset;
        }

        le = le->Flink;
    }
#endif

    if (extents_changed) {
        fcb->extents_changed = true;
        mark_fcb_dirty(fcb);
    }

    return STATUS_SUCCESS;
}

__attribute__((nonnull(1, 4)))
NTSTATUS do_write_file(fcb* fcb, uint64_t start, uint64_t end_data, void* data, PIRP Irp, bool file_write, uint32_t irp_offset, LIST_ENTRY* rollback) {
    write_batch batch;
    NTSTATUS Status, Status2;

    init_write_batch(&batch);

    Status = write_file_parts(fcb, start, end_data, data, Irp, file_write, irp_offset, &batch, rollback);

    // always wait, as the caller owns the data and the space again after this
    Status2 = finish_write_batch(fcb->Vcb, &batch);

    return NT_SUCCESS(Status) ? Status2 : Status;
}

NTSTATUS compress_inline(fcb* fcb, uint8_t* buf, unsigned int length,
                         uint8_t* compress_type, unsigned int* inline_len) {
    NTSTATUS Status;
    uint8_t type;
    unsigned int space_left;
    uint8_t* scratch;

    if (fcb->Vcb->options.compress_type != 0 && fcb->prop_compression == PropCompression_None)
        type = fcb->Vcb->options.compress_type;
    else {
        if (!(fcb->Vcb->superblock.incompat_flags & BTRFS_FEATURE_INCOMPAT_COMPRESS_ZSTD) && fcb->prop_compression == PropCompression_ZSTD)
            type = BTRFS_COMPRESS_ZSTD;
        else if (fcb->Vcb->superblock.incompat_flags & BTRFS_FEATURE_INCOMPAT_COMPRESS_ZSTD && fcb->prop_compression != PropCompression_Zlib && fcb->prop_compression != PropCompression_LZO)
            type = BTRFS_COMPRESS_ZSTD;
        else if (!(fcb->Vcb->superblock.incompat_flags & BTRFS_FEATURE_INCOMPAT_COMPRESS_LZO) && fcb->prop_compression == PropCompression_LZO)
            type = BTRFS_COMPRESS_LZO;
        else if (fcb->Vcb->superblock.incompat_flags & BTRFS_FEATURE_INCOMPAT_COMPRESS_LZO && fcb->prop_compression != PropCompression_Zlib)
            type = BTRFS_COMPRESS_LZO;
        else
            type = BTRFS_COMPRESS_ZLIB;
    }

    scratch = alloc_patiently(PagedPool, length);
    if (!scratch) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    switch (type) {
        case BTRFS_COMPRESS_ZLIB:
            Status = zlib_compress(buf, length, scratch, length,
                                   fcb->Vcb->options.zlib_level, &space_left);
            if (!NT_SUCCESS(Status)) {
                ERR("zlib_compress returned %08lx\n", Status);
                break;
            }

            if (space_left == 0) { // incompressible
                *inline_len = length;
                *compress_type = BTRFS_COMPRESS_NONE;
            } else {
                *inline_len = length - space_left;
                RtlCopyMemory(buf, scratch, *inline_len);
                *compress_type = BTRFS_COMPRESS_ZLIB;
            }

            break;

        case BTRFS_COMPRESS_LZO:
            Status = lzo_compress(buf, length, scratch, length, &space_left);
            if (!NT_SUCCESS(Status)) {
                ERR("lzo_compress returned %08lx\n", Status);
                break;
            }

            if (space_left == 0) { // incompressible
                *inline_len = length;
                *compress_type = BTRFS_COMPRESS_NONE;
            } else {
                *inline_len = length - space_left;
                RtlCopyMemory(buf, scratch, *inline_len);
                *compress_type = BTRFS_COMPRESS_LZO;
                set_incompat_flag(fcb->Vcb, BTRFS_FEATURE_INCOMPAT_COMPRESS_LZO);
            }

            break;

        case BTRFS_COMPRESS_ZSTD:
            Status = zstd_compress(buf, length, scratch, length,
                                   fcb->Vcb->options.zstd_level,
                                   &space_left);
            if (!NT_SUCCESS(Status)) {
                ERR("zstd_compress returned %08lx\n", Status);
                break;
            }

            if (space_left == 0) { // incompressible
                *inline_len = length;
                *compress_type = BTRFS_COMPRESS_NONE;
            } else {
                *inline_len = length - space_left;
                RtlCopyMemory(buf, scratch, *inline_len);
                *compress_type = BTRFS_COMPRESS_ZSTD;
                set_incompat_flag(fcb->Vcb, BTRFS_FEATURE_INCOMPAT_COMPRESS_ZSTD);
            }

            break;
    }

    ExFreePool(scratch);

    return Status;
}

// Sets the file times when it's written through a handle, unless the program manages them itself. We don't do
// this when cached data is written to disk, as that can be long afterwards, when somebody else has already
// set the times.
void note_write_time(fcb* fcb, ccb* ccb) {
    struct btrfs_timespec now;
    LARGE_INTEGER time;

    if (!ccb)
        return;

    if (fcb->ads) {
        if (!ccb->fileref || !ccb->fileref->parent)
            return;

        fcb = ccb->fileref->parent->fcb;
    }

    KeQuerySystemTime(&time);
    win_time_to_unix(time, &now);

    if (!ccb->user_set_change_time)
        fcb->inode_item.ctime = now;

    if (!ccb->user_set_write_time) {
        fcb->inode_item.mtime = now;

        // the notification is sent when the data is written to disk or a handle is closed, whichever comes
        // first
        if (ccb->fileref)
            InterlockedExchange(&ccb->fileref->write_to_tell, 1);
    }

    fcb->inode_item_changed = true;
    fcb->loss_told = false;
}

#define WRITE_AT_ONCE 0x100000 // 1 MB

// If a paging write fails because of a bad sector, Windows tries it again about 30 times and then page by page,
// so that only what's in this sector is lost. But if the device doesn't accept anything any more, this can go
// on for minutes. We hold tree_lock for all this time, so nobody else can write to the volume, and the commit
// that would make it readonly can't start either. So once this many writes have failed in a row, return an
// error for which Windows gives up immediately.
#define MAX_FAILED_WRITES 100

// Flushes a file's cached data from start onwards, or all of it if length is 0. Returns the first error.
//
// CcFlushCache would take the file's lock by itself (see fast_io_acquire_for_ccflush), but only after
// choosing the pages. If the file was truncated in between, the pages past the new end were treated as
// written rather than discarded, and the old data reappeared when the file was extended. So this has to be
// used by anybody not already holding the lock. We flush in pieces so that readers aren't blocked for too
// long.
#define FLUSH_PIECE 0x1000000 // 16 MB

NTSTATUS flush_cached_data(fcb* fcb, uint64_t start, uint64_t length) {
    NTSTATUS Status = STATUS_SUCCESS;
    uint64_t end = length == 0 || start + length < start ? UINT64_MAX : start + length;
    bool more = true, all = start == 0 && end == UINT64_MAX;
    LONG writes = fcb->cache_writes;

    while (more && start < end && fcb->nonpaged->segment_object.DataSectionObject) {
        bool lock_tree = !ExIsResourceAcquiredSharedLite(&fcb->Vcb->tree_lock);
        IO_STATUS_BLOCK iosb = { .Status = STATUS_SUCCESS };
        uint64_t size;

        if (lock_tree)
            ExAcquireResourceSharedLite(&fcb->Vcb->tree_lock, true);

        ExAcquireResourceExclusiveLite(fcb->Header.Resource, true);

        size = min(end, (uint64_t)fcb->Header.FileSize.QuadPart);
        more = start < size;

        if (more) {
            uint64_t piece = min(size - start, min(max(FLUSH_PIECE, size / 256), 0x40000000));
            LARGE_INTEGER offset = { .QuadPart = (LONGLONG)start };

            fcb->failed_flushes = 0;
            fcb->failed_at = UINT64_MAX;
            fcb->flushing_thread = KeGetCurrentThread();

            CcFlushCache(&fcb->nonpaged->segment_object, &offset, (ULONG)piece, &iosb);

            fcb->flushing_thread = NULL;
            start += piece;

            // see check_failing_device
            if (fcb->failed_flushes > MAX_FAILED_WRITES)
                more = false;
        }

        if (!NT_SUCCESS(iosb.Status) && NT_SUCCESS(Status))
            Status = iosb.Status;

        // that was the last piece, and nobody has written to the cache since the first
        if (all && start >= size && NT_SUCCESS(Status) && fcb->cache_writes == writes)
            fcb->clean_at = writes;

        ExReleaseResourceLite(fcb->Header.Resource);

        if (lock_tree)
            ExReleaseResourceLite(&fcb->Vcb->tree_lock);
    }

    return Status;
}

// Whether the cache might have data that isn't on the disk yet. Most files read or written without the cache do have
// some cached pages, as virus scanners and Explorer read them through the cache. If we flushed the file for each
// request, which needs its lock exclusively, parallel requests would be done one after the other.
//
// We can't see changes made through a mapped view, or by a file server to pages it has been given.
static bool cache_may_be_dirty(fcb* fcb) {
    return fcb->nonpaged->segment_object.DataSectionObject &&
           (fcb->mapped_for_writing || fcb->written_unlocked || fcb->cache_writes != fcb->clean_at);
}

// Makes sure that the disk has the cached data of this range, before a request that goes past the cache. Called
// without holding any locks. If there have been a few requests since the last cached write, there will probably be
// more, so we write out the whole file. After that they don't need to flush any more.
#define FLUSH_ALL_AFTER 16

NTSTATUS flush_for_direct_io(fcb* fcb, uint64_t start, uint64_t length) {
    LONG writes = fcb->cache_writes;

    if (length == 0 || !cache_may_be_dirty(fcb))
        return STATUS_SUCCESS;

    if (fcb->direct_writes_seen != writes) {
        fcb->direct_writes_seen = writes;
        InterlockedExchange(&fcb->direct_requests, 0);
    }

    if (!fcb->mapped_for_writing && !fcb->written_unlocked && InterlockedIncrement(&fcb->direct_requests) >= FLUSH_ALL_AFTER) {
        InterlockedExchange(&fcb->direct_requests, 0);
        start = length = 0;
    }

    return flush_cached_data(fcb, start, length);
}

// Discards the cached pages of a range that's about to change on the disk, as they'd still have the old data. Called
// with the file's lock held exclusively, so none can be read in until it's released. The pages mustn't be dirty.
static bool discard_cached_pages(fcb* fcb, uint64_t start, ULONG length, bool wait) {
    LARGE_INTEGER offset = { .QuadPart = (LONGLONG)start };
    bool ret;

    if (!fcb->nonpaged->segment_object.DataSectionObject)
        return true;

    if (!ExAcquireResourceExclusiveLite(fcb->Header.PagingIoResource, wait))
        return false;

    ret = CcPurgeCacheSection(&fcb->nonpaged->segment_object, &offset, length, false);
    ExReleaseResourceLite(fcb->Header.PagingIoResource);

    if (!ret)
        fcb->purge_failed = true;

    return ret;
}

// Something else, such as a filter driver, might flush the cache without holding the lock. If write_file2 is
// given pages past the end of the file, we purge them before the file is extended over them. Called with the
// file's lock held exclusively.
void drop_stale_pages(fcb* fcb, uint64_t new_size) {
    LARGE_INTEGER offset;

    if (new_size <= fcb->stale_from)
        return;

    offset.QuadPart = (LONGLONG)fcb->stale_from;

    if (CcPurgeCacheSection(&fcb->nonpaged->segment_object, &offset, 0, false))
        fcb->stale_from = UINT64_MAX;
    else
        WARN("inode %I64x: cache still has old data from after %I64x\n", fcb->inode, fcb->stale_from);
}

// Called without locks after a write to a disk with the "quick removal" policy. The disk might be pulled out
// at any time, so data shouldn't stay in the cache for long. Large writes are flushed a megabyte at a time,
// and any error is returned. Flushing in smaller pieces would create too many extents. The flush thread
// writes the rest within a second, and also commits: see commit_soon and write_unwritten.
//
// This is slow, but it's what the policy is for. Other disks, including those set to "better performance",
// are left to the cache manager.
NTSTATUS write_promptly(PFILE_OBJECT FileObject, uint64_t start, uint64_t end) {
    fcb* fcb = FileObject->FsContext;
    NTSTATUS Status = STATUS_SUCCESS;
    uint64_t length = 0;
    bool now;

    if (fcb->Vcb->readonly || fcb->Vcb->removing || fcb->deleted || start >= end)
        return STATUS_SUCCESS;

    if (!fcb->ads && !(FileObject->Flags & FO_WRITE_THROUGH)) {
        ExAcquireFastMutex(fcb->Header.FastMutex);

        if (fcb->unwritten.length == 0) {
            fcb->unwritten.start = start;
            fcb->unwritten.end = end;
        } else {
            fcb->unwritten.start = min(fcb->unwritten.start, start);
            fcb->unwritten.end = max(fcb->unwritten.end, end);
        }

        fcb->unwritten.length += end - start;
        now = fcb->unwritten.length >= WRITE_AT_ONCE;

        if (now) {
            start = fcb->unwritten.start;
            length = fcb->unwritten.end - start;
            fcb->unwritten.length = 0;
        }

        ExReleaseFastMutex(fcb->Header.FastMutex);

        if (now) {
            Status = flush_cached_data(fcb, start, length);

            if (!NT_SUCCESS(Status))
                WARN("flush_cached_data returned %08lx\n", Status);
        }
    }

    commit_soon(fcb->Vcb, false);

    return Status;
}

// Called after a cached write. The lazy writer only looks once a second whether there's anything to write. On a fast
// disk, somebody writing a large file gets to the limit for dirty pages in a tenth of that, and CcCanIWrite makes them
// wait for the lazy writer. So have it look every time that this many bytes have been written.
#define HURRY_INTERVAL 0x4000000 // 64 MiB

static LONG64 cached_since_hurry;
static LONG hurrying;

_Function_class_(IO_WORKITEM_ROUTINE)
static void __stdcall hurry_work_item(PDEVICE_OBJECT DeviceObject, PVOID con) {
    PIO_WORKITEM work_item = con;

    UNUSED(DeviceObject);

    CcWaitForCurrentLazyWriterActivity(); // starts a scan if there isn't one, and waits for it
    InterlockedExchange(&hurrying, 0);

    IoFreeWorkItem(work_item);
}

void hurry_lazy_writer(ULONG length) {
    PIO_WORKITEM work_item;

    if (InterlockedAdd64(&cached_since_hurry, length) < HURRY_INTERVAL || InterlockedExchange(&hurrying, 1))
        return;

    InterlockedExchange64(&cached_since_hurry, 0);

    work_item = IoAllocateWorkItem(master_devobj);
    if (!work_item) { // then it takes a second
        InterlockedExchange(&hurrying, 0);
        return;
    }

    IoQueueWorkItem(work_item, hurry_work_item, DelayedWorkQueue, work_item);
}

// Whether the data of a paging write came only from cached writes. If so, space was reserved for all of it
// (see reserve_data_space) and note_write_time was called. Neither is true for data from a mapped view.
static bool written_through_cache(fcb* fcb, uint64_t start, uint64_t end) {
    uint64_t sector = fcb->Vcb->superblock.sectorsize;
    bool ret;

    // The memory manager sometimes writes a page twice, if the cache still had it mapped the first time.
    // There's no longer a reservation for it then, but it's the same data as before if nobody has mapped the
    // file.
    if (fcb->ads || !fcb->mapped_for_writing)
        return true;

    if (!fcb->reserved.list.Flink)
        return false;

    start &= ~(sector - 1);
    end = min(sector_align(end, sector), sector_align((uint64_t)fcb->Header.FileSize.QuadPart, sector));

    if (end <= start)
        return true;

    ExAcquireFastMutex(&fcb->Vcb->reserve_mutex);
    ret = reserved_overlap(fcb, start, end) == end - start;
    ExReleaseFastMutex(&fcb->Vcb->reserve_mutex);

    return ret;
}

typedef struct {
    uint64_t size;
    LARGE_INTEGER allocation_size, file_size, valid_data_length;
} old_sizes;

// A write that would have extended the file failed, and its extents have been rolled back. Restore the old
// size as well, or the file would end in zeroes or partial data. The file is still locked exclusively.
static void undo_growth(PFILE_OBJECT FileObject, const old_sizes* old) {
    fcb* fcb = FileObject->FsContext;
    CC_FILE_SIZES ccfs;

    if (fcb->ads)
        fcb->adsdata.Length = (USHORT)old->size;
    else {
        fcb->inode_item.size = old->size;
        fcb->inode_item_changed = true;

        // cached data past the end won't be written any more
        release_data_space(fcb, sector_align(old->size, fcb->Vcb->superblock.sectorsize), UINT64_MAX);
    }

    fcb->Header.AllocationSize = old->allocation_size;
    fcb->Header.FileSize = old->file_size;
    fcb->Header.ValidDataLength = old->valid_data_length;

    mark_fcb_dirty(fcb);
    InterlockedIncrement(&fcb->cache_writes); // zeroes the rest of the last page

    ccfs.AllocationSize = fcb->Header.AllocationSize;
    ccfs.FileSize = fcb->Header.FileSize;
    ccfs.ValidDataLength = fcb->Header.ValidDataLength;

    try {
        CcSetFileSizes(FileObject, &ccfs);
    } except (EXCEPTION_EXECUTE_HANDLER) {
        ERR("CcSetFileSizes threw exception %08lx\n", GetExceptionCode());
    }
}

// Whether we can write the data before locking the file (see write_beside). It has to be whole sectors within
// the file which get allocated new space. The caller holds the file's lock.
static bool goes_elsewhere(fcb* fcb, uint64_t start, uint64_t end) {
    LIST_ENTRY* le;

    if (fcb->deleted || fcb->subvol->dropped || end > fcb->inode_item.size || fcb->inode_item.flags & BTRFS_INODE_NODATACOW ||
        may_be_inline(fcb, fcb->inode_item.size) || fcb_is_inline(fcb) || write_fcb_compressed(fcb))
        return false;

    // We'd have to flush the cache first, with the file locked. Or somebody has the old data mapped, and it has to be
    // changed there (see write_file2).
    if (cache_may_be_dirty(fcb) || (fcb->purge_failed && fcb->nonpaged->segment_object.DataSectionObject))
        return false;

    le = first_extent_for(fcb, start);
    while (le != &fcb->extents) {
        extent* ext = CONTAINING_RECORD(le, extent, list_entry);

        if (ext->ignore) {
            le = le->Flink;
            continue;
        }

        if (ext->offset >= end)
            break;

        // preallocated extents get written in place
        if (ext->extent_data.type == BTRFS_FILE_EXTENT_PREALLOC && ext->offset + ext->extent_data.num_bytes > start)
            return false;

        le = le->Flink;
    }

    return true;
}

// Allocates contiguous data space from an existing chunk.
static chunk* take_data_space(device_extension* Vcb, uint64_t length, uint64_t* address, LIST_ENTRY* rollback) {
    chunk* found = NULL;
    LIST_ENTRY* le;

    ExAcquireResourceSharedLite(&Vcb->chunk_lock, true);

    le = Vcb->chunks.Flink;
    while (le != &Vcb->chunks && !found) {
        chunk* c = CONTAINING_RECORD(le, chunk, list_entry);

        if (!chunk_may_have_room(c, Vcb->data_flags, length)) {
            le = le->Flink;
            continue;
        }

        acquire_chunk_lock(c, Vcb);

        if (chunk_may_have_room(c, Vcb->data_flags, length) && find_data_address_in_chunk(Vcb, c, length, address) &&
            NT_SUCCESS(space_list_subtract(c, *address, length, rollback))) {
            c->used += length;
            found = c;
        }

        release_chunk_lock(c, Vcb);

        le = le->Flink;
    }

    ExReleaseResourceLite(&Vcb->chunk_lock);

    return found;
}

// Allocating and freeing a megabyte takes longer than copying one, so keep the buffers of larger writes until
// the flush thread next runs.
#define COPY_BUFFER_SIZE 0x100000
#define MIN_COPY_BUFFERED 0x10000 // for anything smaller, the pool is fast enough
#define MAX_COPY_BUFFERS 4

static uint8_t* take_copy_buffer(device_extension* Vcb, ULONG length) {
    if (length >= MIN_COPY_BUFFERED && length <= COPY_BUFFER_SIZE) {
        PSLIST_ENTRY kept = InterlockedPopEntrySList(&Vcb->copy_buffers);

        if (kept)
            return (uint8_t*)kept;

        length = COPY_BUFFER_SIZE;
    }

    return ExAllocatePoolWithTag(NonPagedPool, length, ALLOC_TAG);
}

static void free_copy_buffer(device_extension* Vcb, uint8_t* data, ULONG length) {
    if (length >= MIN_COPY_BUFFERED && length <= COPY_BUFFER_SIZE && QueryDepthSList(&Vcb->copy_buffers) < MAX_COPY_BUFFERS)
        InterlockedPushEntrySList(&Vcb->copy_buffers, (PSLIST_ENTRY)data);
    else
        ExFreePool(data);
}

void free_copy_buffers(device_extension* Vcb) {
    PSLIST_ENTRY kept;

    while ((kept = InterlockedPopEntrySList(&Vcb->copy_buffers))) {
        ExFreePool(kept);
    }

    while ((kept = InterlockedPopEntrySList(&Vcb->kept_side_writes))) {
        ExFreePool(kept);
    }
}

// Programs can change their buffer while it's being written, as can anybody writing to the file through the
// cache or a mapped view. The data on disk then wouldn't match its checksum and would become unreadable, or
// the copies on different disks would differ. So we write a copy instead. Returns NULL if out of memory, in
// which case the original is written, as writing is what frees memory.
//
// For paging writes no copy is needed if only the cache manager writes to the cache, as it has to take the
// file's lock, which the caller holds exclusively.
static uint8_t* copy_changing_data(fcb* fcb, const void* buf, ULONG length, bool paging_io, bool pagefile) {
    uint64_t copies = BTRFS_BLOCK_GROUP_RAID1 | BTRFS_BLOCK_GROUP_DUP | BTRFS_BLOCK_GROUP_RAID10 | BTRFS_BLOCK_GROUP_RAID5 |
                      BTRFS_BLOCK_GROUP_RAID6 | BTRFS_BLOCK_GROUP_RAID1C3 | BTRFS_BLOCK_GROUP_RAID1C4;
    uint8_t* data;

    if (pagefile || (fcb->inode_item.flags & BTRFS_INODE_NODATASUM && !(fcb->Vcb->data_flags & copies)))
        return NULL;

    if (paging_io && !fcb->mapped_for_writing && !fcb->written_unlocked && ExIsResourceAcquiredExclusiveLite(fcb->Header.Resource))
        return NULL;

    data = take_copy_buffer(fcb->Vcb, length);
    if (!data)
        return NULL;

    try {
        RtlCopyMemory(data, buf, length);
    } except (EXCEPTION_EXECUTE_HANDLER) { // do_write_file will hit the same exception
        free_copy_buffer(fcb->Vcb, data, length);
        data = NULL;
    }

    return data;
}

static bool may_write_beside(device_extension* Vcb, PFILE_OBJECT FileObject, uint64_t start, ULONG length) {
    fcb* fcb = FileObject->FsContext;
    ccb* ccb = FileObject->FsContext2;

    return ccb && ccb->fileref && !fcb->ads && fcb->type == BTRFS_FT_REG_FILE && !(fcb->Header.Flags2 & FSRTL_FLAG2_IS_PAGING_FILE) &&
           !((start | length) & (Vcb->superblock.sectorsize - 1)) && length <= MAX_EXTENT_SIZE &&
           !ExIsResourceAcquiredSharedLite(&Vcb->tree_lock) && !ExIsResourceAcquiredSharedLite(fcb->Header.Resource);
}

// The second half of write_beside: makes the file refer to data that has been written to address. The caller
// holds tree_lock, and the file's lock exclusively. If this succeeds the checksums belong to the file, and
// *csum gets set to NULL. Otherwise the caller has to call do_rollback before unlocking the file, but not while
// the data is still being written.
static NTSTATUS refer_to_data(device_extension* Vcb, PFILE_OBJECT FileObject, PIRP Irp, uint64_t start, ULONG length, chunk* c, uint64_t address,
                              void** csum, LIST_ENTRY* rollback) {
    fcb* fcb = FileObject->FsContext;
    ccb* ccb = FileObject->FsContext2;
    uint64_t end = start + length;
    struct btrfs_file_extent_item ed;
    NTSTATUS Status;
    PKTHREAD outer_writer;
    LARGE_INTEGER time;
    struct btrfs_timespec now;

    // the file might have been truncated, deleted or cached in the meantime
    if (!goes_elsewhere(fcb, start, end) || !*csum != !!(fcb->inode_item.flags & BTRFS_INODE_NODATASUM))
        return STATUS_NOT_SUPPORTED;

    outer_writer = fcb->plain_writer;
    fcb->plain_writer = KeGetCurrentThread(); // see write_file2
    add_log_range(fcb, start, end);

    Status = excise_extents(Vcb, fcb, start, end, Irp, rollback);

    if (NT_SUCCESS(Status)) {
        RtlZeroMemory(&ed, sizeof(ed));
        ed.generation = Vcb->superblock.generation;
        ed.ram_bytes = ed.disk_num_bytes = ed.num_bytes = length;
        ed.compression = BTRFS_COMPRESS_NONE;
        ed.type = BTRFS_FILE_EXTENT_REG;
        ed.disk_bytenr = address;

        Status = add_extent_to_fcb(fcb, start, &ed, sizeof(ed), true, *csum, rollback);
    }

    if (NT_SUCCESS(Status)) {
        *csum = NULL; // belongs to the extent now
        fcb->inode_item.nbytes += length;

        ExAcquireResourceExclusiveLite(&c->changed_extents_lock, true);
        Status = add_changed_extent_ref(c, address, length, fcb->subvol->id, fcb->inode, start, 1,
                                        fcb->inode_item.flags & BTRFS_INODE_NODATASUM, rollback);
        ExReleaseResourceLite(&c->changed_extents_lock);
    }

    if (NT_SUCCESS(Status)) {
        note_data_allocation(Vcb, length);

        KeQuerySystemTime(&time);
        win_time_to_unix(time, &now);

        fcb->inode_item.transid = Vcb->superblock.generation;
        fcb->inode_item.sequence++;

        if (!ccb->user_set_change_time)
            fcb->inode_item.ctime = now;

        if (!ccb->user_set_write_time) {
            fcb->inode_item.mtime = now;
            queue_notification_fcb(ccb->fileref, FILE_NOTIFY_CHANGE_LAST_WRITE, FILE_ACTION_MODIFIED, NULL);
        }

        fcb->subvol->root_item.ctransid = Vcb->superblock.generation;
        fcb->subvol->root_item.ctime = now;

        Irp->IoStatus.Information = length;
    } else {
        ERR("could not update file to refer to its new data (%08lx)\n", Status);
        fcb->log_full = true;
    }

    fcb->extents_changed = true;
    fcb->inode_item_changed = true;
    mark_fcb_dirty(fcb);

    fcb->plain_writer = outer_writer;

    return Status;
}

// Allows databases and virtual machines to have several non-cached writes to a file in progress. The data
// gets newly allocated space, so it can be written without locking the file. We then lock it only to change
// its extents. Until then readers see the old data. tree_lock is held throughout, so that a commit includes
// either all of the write or none of it.
//
// STATUS_NOT_SUPPORTED means that nothing was changed, and that the write has to be done the normal way.
static NTSTATUS write_beside(device_extension* Vcb, PFILE_OBJECT FileObject, PIRP Irp, uint64_t start, ULONG length, void* buf,
                             LIST_ENTRY* rollback) {
    fcb* fcb = FileObject->FsContext;
    uint64_t address;
    ULONG sectors = length >> Vcb->sector_shift;
    NTSTATUS Status;
    void* csum = NULL;
    uint8_t* copy;
    chunk* c;
    bool possible;

    if (!may_write_beside(Vcb, FileObject, start, length) || !Irp->MdlAddress ||
        !(Irp->MdlAddress->MdlFlags & (MDL_PAGES_LOCKED | MDL_PARTIAL | MDL_SOURCE_IS_NONPAGED_POOL)))
        return STATUS_NOT_SUPPORTED;

    Status = flush_for_direct_io(fcb, start, length);
    if (!NT_SUCCESS(Status)) {
        ERR("flush_for_direct_io returned %08lx\n", Status);
        return Status;
    }

    ExAcquireResourceSharedLite(&Vcb->tree_lock, true);

    ExAcquireResourceSharedLite(fcb->Header.Resource, true);
    possible = !Vcb->readonly && !Vcb->removing && goes_elsewhere(fcb, start, start + length);
    ExReleaseResourceLite(fcb->Header.Resource);

    c = possible ? take_data_space(Vcb, length, &address, rollback) : NULL;

    if (!c) {
        do_rollback(Vcb, rollback);
        ExReleaseResourceLite(&Vcb->tree_lock);
        return STATUS_NOT_SUPPORTED;
    }

    copy = copy_changing_data(fcb, buf, length, false, false);
    if (copy)
        buf = copy;

    if (!(fcb->inode_item.flags & BTRFS_INODE_NODATASUM)) {
        csum = alloc_patiently(PagedPool, sectors * Vcb->csum_size);
        if (!csum) {
            Status = STATUS_INSUFFICIENT_RESOURCES;
            goto fail;
        }
    }

    if (c->chunk_item->type & (BTRFS_BLOCK_GROUP_RAID5 | BTRFS_BLOCK_GROUP_RAID6)) {
        if (csum)
            do_calc_job(Vcb, buf, sectors, csum);

        Status = write_data_complete(Vcb, address, buf, length, Irp, c, !copy, 0, NormalPagePriority);
    } else { // the disk can write the data while we calculate its checksums
        write_data_context wtc;

        init_write_context(&wtc);
        Status = start_write(Vcb, address, buf, length, &wtc, Irp, c, !copy, 0, NormalPagePriority);

        if (NT_SUCCESS(Status)) {
            if (csum)
                do_calc_job(Vcb, buf, sectors, csum);

            Status = finish_write(Vcb, c, &wtc);
        }
    }

    if (!NT_SUCCESS(Status)) {
        ERR("writing %lx bytes to %I64x returned %08lx\n", length, address, Status);
        goto fail;
    }

    ExAcquireResourceExclusiveLite(fcb->Header.Resource, true);
    if (!cache_may_be_dirty(fcb) && discard_cached_pages(fcb, start, length, true))
        Status = refer_to_data(Vcb, FileObject, Irp, start, length, c, address, &csum, rollback);
    else
        Status = STATUS_NOT_SUPPORTED;
    if (!NT_SUCCESS(Status))
        do_rollback(Vcb, rollback);
    ExReleaseResourceLite(fcb->Header.Resource);

fail:
    if (!NT_SUCCESS(Status))
        do_rollback(Vcb, rollback);
    ExReleaseResourceLite(&Vcb->tree_lock);

    if (csum)
        ExFreePool(csum);

    if (copy)
        free_copy_buffer(Vcb, copy, length);

    return Status;
}

__attribute__((nonnull(1,2,4,5,11)))
NTSTATUS write_file2(device_extension* Vcb, PIRP Irp, LARGE_INTEGER offset, void* buf, ULONG* length, bool paging_io, bool no_cache,
                     bool wait, bool deferred_write, bool write_irp, LIST_ENTRY* rollback) {
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    PFILE_OBJECT FileObject = IrpSp->FileObject;
    struct btrfs_file_extent_item* ed2;
    uint64_t off64, newlength, start_data, end_data;
    uint32_t bufhead;
    bool make_inline;
    struct btrfs_inode_item* origii;
    bool changed_length = false;
    NTSTATUS Status;
    LARGE_INTEGER time;
    struct btrfs_timespec now;
    fcb* fcb;
    ccb* ccb;
    file_ref* fileref;
    bool paging_lock = false, acquired_fcb_lock = false, acquired_tree_lock = false, pagefile, reserved = false;
    bool append = offset.LowPart == FILE_WRITE_TO_END_OF_FILE && offset.HighPart == -1;
    ULONG filter = 0, orig_length = *length;
    old_sizes old;
    bool grown = false, write_out = false, logging = false;
    PKTHREAD outer_writer = NULL;

    TRACE("(%p, %p, %I64x, %p, %lx, %u, %u)\n", Vcb, FileObject, offset.QuadPart, buf, *length, paging_io, no_cache);

    if (*length == 0) {
        TRACE("returning success for zero-length write\n");
        return STATUS_SUCCESS;
    }

    if (!FileObject) {
        ERR("error - FileObject was NULL\n");
        return STATUS_ACCESS_DENIED;
    }

    fcb = FileObject->FsContext;
    ccb = FileObject->FsContext2;
    fileref = ccb ? ccb->fileref : NULL;

    if (!has_data(fcb)) {
        WARN("tried to write to something other than a file or symlink (inode %I64x, type %u, %p, %p)\n", fcb->inode, fcb->type, &fcb->type, fcb);
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    if (append)
        offset = fcb->Header.FileSize; // only provisional, we check again below with the file locked

    off64 = offset.QuadPart;

    // check this before the cache or the reservation use it. extend_file refuses it too.
    if (offset.QuadPart < 0)
        return STATUS_INVALID_PARAMETER;
    else if (!paging_io && off64 + *length > MAX_FILE_SIZE && off64 + *length > (uint64_t)fcb->Header.FileSize.QuadPart)
        return STATUS_DISK_FULL;

    TRACE("fcb->Header.Flags = %x\n", fcb->Header.Flags);

    if (!no_cache && !CcCanIWrite(FileObject, *length, wait, deferred_write))
        return STATUS_PENDING;

    if (!wait && no_cache)
        return STATUS_PENDING;

    if (!paging_io && !fcb->ads && !Vcb->readonly) {
        LONG commits = Vcb->num_commits;

        Status = reserve_data_space(fcb, off64, off64 + *length, true);

        if (Status == STATUS_DISK_FULL && (!IoGetTopLevelIrp() || IoGetTopLevelIrp() == Irp) &&
            !ExIsResourceAcquiredSharedLite(&Vcb->tree_lock) && !ExIsResourceAcquiredSharedLite(fcb->Header.Resource) &&
            !ExIsResourceAcquiredSharedLite(fcb->Header.PagingIoResource)) {
            if (!wait)
                return STATUS_PENDING;

            Status = reserve_except_in_place(fcb, off64, off64 + *length);

            if (Status == STATUS_DISK_FULL) {
                bool done_already = commit_for_space(Vcb, Irp, &commits);

                Status = reserve_except_in_place(fcb, off64, off64 + *length);

                if (Status == STATUS_DISK_FULL && done_already) {
                    commit_for_space(Vcb, Irp, NULL);
                    Status = reserve_except_in_place(fcb, off64, off64 + *length);
                }
            }
        }

        if (!NT_SUCCESS(Status)) {
            TRACE("no space for %lx bytes at %I64x\n", *length, off64);
            return Status;
        }

        reserved = true;
    }

    if (write_irp && no_cache && reserved && !append && !Irp->AssociatedIrp.SystemBuffer) {
        Status = write_beside(Vcb, FileObject, Irp, off64, *length, buf, rollback);

        if (Status != STATUS_NOT_SUPPORTED)
            goto end;
    }

    if (paging_io) {
        if (!ExAcquireResourceSharedLite(fcb->Header.PagingIoResource, wait)) {
            Status = STATUS_PENDING;
            goto end;
        } else
            paging_lock = true;
    }

    pagefile = fcb->Header.Flags2 & FSRTL_FLAG2_IS_PAGING_FILE && paging_io;

    if (!pagefile && !ExIsResourceAcquiredExclusiveLite(&Vcb->tree_lock)) {
        if (!ExAcquireResourceSharedLite(&Vcb->tree_lock, wait)) {
            Status = STATUS_PENDING;
            goto end;
        } else
            acquired_tree_lock = true;
    }

    if (pagefile) {
        if (!ExAcquireResourceSharedLite(fcb->Header.Resource, wait)) {
            Status = STATUS_PENDING;
            goto end;
        } else
            acquired_fcb_lock = true;
    } else if (!ExIsResourceAcquiredExclusiveLite(fcb->Header.Resource)) {
        if (!ExAcquireResourceExclusiveLite(fcb->Header.Resource, wait)) {
            Status = STATUS_PENDING;
            goto end;
        } else
            acquired_fcb_lock = true;
    }

    // Get the end of the file again, now that nobody else can change it. Otherwise two threads appending
    // could get the same offset, and one would overwrite the other's data.
    if (append && offset.QuadPart != fcb->Header.FileSize.QuadPart) {
        offset = fcb->Header.FileSize;
        off64 = offset.QuadPart;

        // the reservation for the old offset belongs to the data that others have since cached there
        if (reserved) {
            Status = reserve_data_space(fcb, off64, off64 + *length, true);

            if (!NT_SUCCESS(Status)) {
                TRACE("no space for %lx bytes at %I64x\n", *length, off64);
                reserved = false; // nothing to release
                goto end;
            }
        }
    }

    // This has to come after tree_lock and the main resource. The lazy writer takes those two first (see
    // acquire_for_lazy_write), and then PagingIoResource in its paging write, so taking PagingIoResource
    // first caused a deadlock. The paging writes caused by the flush are on this thread, which already owns
    // all three.
    if (no_cache && !paging_io && FileObject->SectionObjectPointer->DataSectionObject) {
        IO_STATUS_BLOCK iosb;

        ExAcquireResourceExclusiveLite(fcb->Header.PagingIoResource, true);
        paging_lock = true;

        CcFlushCache(FileObject->SectionObjectPointer, &offset, *length, &iosb);

        if (!NT_SUCCESS(iosb.Status)) {
            ERR("CcFlushCache returned %08lx\n", iosb.Status);
            Status = iosb.Status;
            goto end;
        }

        fcb->purge_failed = !CcPurgeCacheSection(FileObject->SectionObjectPointer, &offset, *length, false);

        // The purge failed because somebody has this part mapped. The pages stay in memory with the old data,
        // even for anybody mapping the file later. So write to the pages, and flush them to disk.
        if (fcb->purge_failed) {
            // don't hold this while pages are read in, as another thread reading the same page would wait for
            // it, and we'd wait for that thread
            ExReleaseResourceLite(fcb->Header.PagingIoResource);
            paging_lock = false;

            no_cache = false;
            write_out = true;
        }
    }

    if (!paging_io && !fcb->ads && fcb->type == BTRFS_FT_SYMLINK)
        symlink_to_file(fcb, fileref, ccb);

    newlength = fcb->ads ? fcb->adsdata.Length : fcb->inode_item.size;

    if (fcb->deleted)
        newlength = 0;

    TRACE("newlength = %I64x\n", newlength);

    if (off64 + *length > newlength) {
        if (paging_io) {
            uint64_t behind = max(off64, newlength);

            // the page containing the end of the file was already dealt with when it was truncated
            behind = (behind + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);

            if (!fcb->ads && behind < off64 + *length)
                fcb->stale_from = min(fcb->stale_from, behind);

            if (off64 >= newlength) {
                TRACE("paging IO tried to write beyond end of file (file size = %I64x, offset = %I64x, length = %lx)\n", newlength, off64, *length);
                TRACE("FileObject: AllocationSize = %I64x, FileSize = %I64x, ValidDataLength = %I64x\n",
                    fcb->Header.AllocationSize.QuadPart, fcb->Header.FileSize.QuadPart, fcb->Header.ValidDataLength.QuadPart);
                Irp->IoStatus.Information = 0;
                Status = STATUS_SUCCESS;
                goto end;
            }

            *length = (ULONG)(newlength - off64);
        } else {
            newlength = off64 + *length;
            changed_length = true;

            TRACE("extending length to %I64x\n", newlength);
        }
    }

    if (fcb->ads)
        make_inline = false;
    else
        make_inline = may_be_inline(fcb, newlength);

    // From here on, the changes this thread makes to the file are recorded for the log (see logtree.c).
    // Inline data isn't logged. Writes to a pagefile only hold the lock shared, and change nothing but data.
    if (!fcb->ads && !pagefile && !make_inline && !fcb_is_inline(fcb) && ExIsResourceAcquiredExclusiveLite(fcb->Header.Resource)) {
        outer_writer = fcb->plain_writer; // copying to the cache can trigger a paging write on the same thread
        fcb->plain_writer = KeGetCurrentThread();
        logging = true;

        if (changed_length)
            add_log_range(fcb, fcb->inode_item.size & ~(uint64_t)(Vcb->superblock.sectorsize - 1),
                          sector_align(newlength, Vcb->superblock.sectorsize));
    }

    if (changed_length) {
        if (newlength > (uint64_t)fcb->Header.AllocationSize.QuadPart) {
            if (!acquired_tree_lock) {
                // We need to acquire the tree lock if we don't have it already -
                // we can't give an inline file proper extents at the same time as we're
                // doing a flush.
                if (!ExAcquireResourceSharedLite(&Vcb->tree_lock, wait)) {
                    Status = STATUS_PENDING;
                    goto end;
                } else
                    acquired_tree_lock = true;
            }
        }

        old.size = fcb->ads ? fcb->adsdata.Length : fcb->inode_item.size;
        old.allocation_size = fcb->Header.AllocationSize;
        old.file_size = fcb->Header.FileSize;
        old.valid_data_length = fcb->Header.ValidDataLength;
        grown = true;

        if (!fcb->ads)
            drop_stale_pages(fcb, newlength);

        if (newlength > (uint64_t)fcb->Header.AllocationSize.QuadPart) {
            Status = extend_file(fcb, fileref, newlength, false, Irp, rollback);
            if (!NT_SUCCESS(Status)) {
                ERR("extend_file returned %08lx\n", Status);
                goto end;
            }
        } else if (!fcb->ads)
            fcb->inode_item.size = newlength;

        fcb->Header.FileSize.QuadPart = newlength;
        fcb->Header.ValidDataLength.QuadPart = newlength;

        // we've got our offset now, and mustn't append again if the request is retried (see write_file)
        if (append && write_irp)
            IrpSp->Parameters.Write.ByteOffset = offset;

        TRACE("AllocationSize = %I64x\n", fcb->Header.AllocationSize.QuadPart);
        TRACE("FileSize = %I64x\n", fcb->Header.FileSize.QuadPart);
        TRACE("ValidDataLength = %I64x\n", fcb->Header.ValidDataLength.QuadPart);
    }

    if (!no_cache) {
        Status = STATUS_SUCCESS;

        InterlockedIncrement(&fcb->cache_writes);

        try {
            if (!FileObject->PrivateCacheMap || changed_length) {
                CC_FILE_SIZES ccfs;

                ccfs.AllocationSize = fcb->Header.AllocationSize;
                ccfs.FileSize = fcb->Header.FileSize;
                ccfs.ValidDataLength = fcb->Header.ValidDataLength;

                if (!FileObject->PrivateCacheMap)
                    init_file_cache(FileObject, &ccfs);

                CcSetFileSizes(FileObject, &ccfs);
            }

            if (IrpSp->MinorFunction & IRP_MN_MDL) {
                fcb->written_unlocked = true;

                CcPrepareMdlWrite(FileObject, &offset, *length, &Irp->MdlAddress, &Irp->IoStatus);

                Status = Irp->IoStatus.Status;

                if (NT_SUCCESS(Status))
                    note_write_time(fcb, ccb);

                goto end;
            } else {
                /* We have to wait in CcCopyWrite - if we return STATUS_PENDING and add this to the work queue,
                 * it can result in CcFlushCache being called before the job has run. See ifstest ReadWriteTest. */

                if (fCcCopyWriteEx) {
                    TRACE("CcCopyWriteEx(%p, %I64x, %lx, %u, %p, %p)\n", FileObject, off64, *length, true, buf, Irp->Tail.Overlay.Thread);
                    if (!fCcCopyWriteEx(FileObject, &offset, *length, true, buf, Irp->Tail.Overlay.Thread)) {
                        Status = STATUS_PENDING;
                        goto end;
                    }
                    TRACE("CcCopyWriteEx finished\n");
                } else {
                    TRACE("CcCopyWrite(%p, %I64x, %lx, %u, %p)\n", FileObject, off64, *length, true, buf);
                    if (!CcCopyWrite(FileObject, &offset, *length, true, buf)) {
                        Status = STATUS_PENDING;
                        goto end;
                    }
                    TRACE("CcCopyWrite finished\n");
                }

                Irp->IoStatus.Information = *length;

                note_write_time(fcb, ccb);
                hurry_lazy_writer(*length);

                if (write_out) {
                    IO_STATUS_BLOCK iosb;

                    CcFlushCache(FileObject->SectionObjectPointer, &offset, *length, &iosb);
                    Status = iosb.Status;

                    if (!NT_SUCCESS(Status))
                        ERR("CcFlushCache returned %08lx\n", Status);
                }
            }
        } except (EXCEPTION_EXECUTE_HANDLER) {
            Status = GetExceptionCode();
        }

        if (changed_length && NT_SUCCESS(Status)) {
            queue_notification_fcb(fcb->ads ? fileref->parent : fileref, fcb->ads ? FILE_NOTIFY_CHANGE_STREAM_SIZE : FILE_NOTIFY_CHANGE_SIZE,
                                   fcb->ads ? FILE_ACTION_MODIFIED_STREAM : FILE_ACTION_MODIFIED, fcb->ads && fileref->dc ? &fileref->dc->name : NULL);
        }

        goto end;
    }

    if (fcb->ads) {
        if (changed_length) {
            char* data2;

            if (newlength > fcb->adsmaxlen) {
                ERR("error - xattr too long (%I64u > %lu)\n", newlength, fcb->adsmaxlen);
                Status = STATUS_DISK_FULL;
                goto end;
            }

            data2 = alloc_patiently(PagedPool, (ULONG)newlength);
            if (!data2) {
                ERR("out of memory\n");
                Status = STATUS_INSUFFICIENT_RESOURCES;
                goto end;
            }

            if (fcb->adsdata.Buffer) {
                RtlCopyMemory(data2, fcb->adsdata.Buffer, fcb->adsdata.Length);
                ExFreePool(fcb->adsdata.Buffer);
            }

            if (newlength > fcb->adsdata.Length)
                RtlZeroMemory(&data2[fcb->adsdata.Length], (ULONG)(newlength - fcb->adsdata.Length));


            fcb->adsdata.Buffer = data2;
            fcb->adsdata.Length = fcb->adsdata.MaximumLength = (USHORT)newlength;

            fcb->Header.AllocationSize.QuadPart = newlength;
            fcb->Header.FileSize.QuadPart = newlength;
            fcb->Header.ValidDataLength.QuadPart = newlength;
        }

        if (*length > 0)
            RtlCopyMemory(&fcb->adsdata.Buffer[off64], buf, *length);

        fcb->Header.ValidDataLength.QuadPart = newlength;

        mark_fcb_dirty(fcb);

        if (fileref)
            mark_fileref_dirty(fileref);
    } else {
        bool compress = write_fcb_compressed(fcb), no_buf = false, copied = false;
        uint8_t* data;
        uint8_t compress_type;
        unsigned int inline_len;

        if (make_inline) {
            start_data = 0;
            end_data = sector_align(newlength, fcb->Vcb->superblock.sectorsize);
            bufhead = offsetof(struct btrfs_file_extent_item, disk_bytenr);
        } else if (compress) {
            start_data = off64 & ~(uint64_t)(COMPRESSED_EXTENT_SIZE - 1);
            end_data = min(sector_align(off64 + *length, COMPRESSED_EXTENT_SIZE),
                           sector_align(newlength, fcb->Vcb->superblock.sectorsize));
            bufhead = 0;
        } else {
            start_data = off64 & ~(uint64_t)(fcb->Vcb->superblock.sectorsize - 1);
            end_data = sector_align(off64 + *length, fcb->Vcb->superblock.sectorsize);
            bufhead = 0;
        }

        // an inline extent can only be replaced as a whole
        if (!make_inline && fcb_is_inline(fcb)) {
            uint64_t inline_end = sector_align(first_live_extent(fcb)->extent_data.ram_bytes, Vcb->superblock.sectorsize);

            if (start_data < inline_end) {
                start_data = 0;
                end_data = max(end_data, inline_end);
            }
        }

        if (logging)
            add_log_range(fcb, start_data, end_data);

        fcb->Header.ValidDataLength.QuadPart = newlength;
        TRACE("fcb %p FileSize = %I64x\n", fcb, fcb->Header.FileSize.QuadPart);

        if (!make_inline && !compress && off64 == start_data && off64 + *length == end_data) {
            data = copy_changing_data(fcb, buf, *length, paging_io, pagefile);
            copied = data != NULL;
            no_buf = !copied;

            if (no_buf)
                data = buf;
        } else {
            data = alloc_patiently(PagedPool, (ULONG)(end_data - start_data + bufhead));
            if (!data) {
                ERR("out of memory\n");
                Status = STATUS_INSUFFICIENT_RESOURCES;
                goto end;
            }

            if (off64 > start_data || off64 + *length < end_data)
                RtlZeroMemory(data + bufhead, (ULONG)(end_data - start_data));

            TRACE("start_data = %I64x\n", start_data);
            TRACE("end_data = %I64x\n", end_data);

            if (off64 > start_data || off64 + *length < end_data) {
                if (changed_length) {
                    if (fcb->inode_item.size > start_data)
                        Status = read_file(fcb, data + bufhead, start_data, fcb->inode_item.size - start_data, NULL, Irp);
                    else
                        Status = STATUS_SUCCESS;
                } else
                    Status = read_file(fcb, data + bufhead, start_data, end_data - start_data, NULL, Irp);

                if (!NT_SUCCESS(Status)) {
                    ERR("read_file returned %08lx\n", Status);
                    ExFreePool(data);
                    goto end;
                }
            }

            RtlCopyMemory(data + bufhead + off64 - start_data, buf, *length);

            if (make_inline) {
                if (compress) {
                    Status = compress_inline(fcb, data + bufhead, newlength,
                                             &compress_type, &inline_len);
                    if (!NT_SUCCESS(Status)) {
                        ExFreePool(data);
                        goto end;
                    }
                } else {
                    compress_type = BTRFS_COMPRESS_NONE;
                    inline_len = newlength;
                }
            }
        }

        if (make_inline) {
            Status = excise_extents(fcb->Vcb, fcb, start_data, end_data, Irp, rollback);
            if (!NT_SUCCESS(Status)) {
                ERR("error - excise_extents returned %08lx\n", Status);
                ExFreePool(data);
                goto end;
            }

            ed2 = (struct btrfs_file_extent_item*)data;
            ed2->generation = fcb->Vcb->superblock.generation;
            ed2->ram_bytes = newlength;
            ed2->compression = compress_type;
            ed2->encryption = 0;
            ed2->other_encoding = 0;
            ed2->type = BTRFS_FILE_EXTENT_INLINE;

            Status = add_extent_to_fcb(fcb, 0, ed2, (uint16_t)(offsetof(struct btrfs_file_extent_item, disk_bytenr) + inline_len),
                                       false, NULL, rollback);
            if (!NT_SUCCESS(Status)) {
                ERR("add_extent_to_fcb returned %08lx\n", Status);
                ExFreePool(data);
                goto end;
            }

            fcb->inode_item.nbytes += newlength;
        } else if (compress) {
            Status = write_compressed(fcb, start_data, end_data, data, Irp, rollback);

            if (!NT_SUCCESS(Status)) {
                ERR("write_compressed returned %08lx\n", Status);
                ExFreePool(data);
                goto end;
            }
        } else {
            if (write_irp && Irp->MdlAddress && no_buf) {
                // nonpaged pool can't be locked. Kernel drivers might write from it, e.g. those for virtual
                // disks.
                bool locked = Irp->MdlAddress->MdlFlags & (MDL_PAGES_LOCKED | MDL_PARTIAL | MDL_SOURCE_IS_NONPAGED_POOL);

                if (!locked) {
                    Status = STATUS_SUCCESS;

                    try {
                        MmProbeAndLockPages(Irp->MdlAddress, KernelMode, IoReadAccess);
                    } except (EXCEPTION_EXECUTE_HANDLER) {
                        Status = GetExceptionCode();
                    }

                    if (!NT_SUCCESS(Status)) {
                        ERR("MmProbeAndLockPages threw exception %08lx\n", Status);
                        goto end;
                    }
                }

                try {
                    Status = do_write_file(fcb, start_data, end_data, data, Irp, true, 0, rollback);
                } except (EXCEPTION_EXECUTE_HANDLER) {
                    Status = GetExceptionCode();
                }

                if (!locked)
                    MmUnlockPages(Irp->MdlAddress);
            } else {
                try {
                    Status = do_write_file(fcb, start_data, end_data, data, Irp, false, 0, rollback);
                } except (EXCEPTION_EXECUTE_HANDLER) {
                    Status = GetExceptionCode();
                }
            }

            if (!NT_SUCCESS(Status)) {
                ERR("do_write_file returned %08lx\n", Status);

                if (copied)
                    free_copy_buffer(Vcb, data, *length);
                else if (!no_buf)
                    ExFreePool(data);

                goto end;
            }
        }

        if (copied)
            free_copy_buffer(Vcb, data, *length);
        else if (!no_buf)
            ExFreePool(data);
    }

    KeQuerySystemTime(&time);
    win_time_to_unix(time, &now);

    if (!pagefile) {
        bool set_times = !paging_io || !written_through_cache(fcb, off64, off64 + *length);

        if (fcb->ads) {
            if (fileref && fileref->parent)
                origii = &fileref->parent->fcb->inode_item;
            else {
                ERR("no parent fcb found for stream\n");
                Status = STATUS_INTERNAL_ERROR;
                goto end;
            }
        } else
            origii = &fcb->inode_item;

        origii->transid = Vcb->superblock.generation;
        origii->sequence++;

        if (set_times && !ccb->user_set_change_time)
            origii->ctime = now;

        if (!fcb->ads) {
            if (changed_length) {
                TRACE("setting size to %I64x\n", newlength);
                origii->size = newlength;
                filter |= FILE_NOTIFY_CHANGE_SIZE;
            }

            fcb->inode_item_changed = true;
        } else {
            fileref->parent->fcb->inode_item_changed = true;

            if (changed_length)
                filter |= FILE_NOTIFY_CHANGE_STREAM_SIZE;

            filter |= FILE_NOTIFY_CHANGE_STREAM_WRITE;
        }

        if (!ccb->user_set_write_time) {
            if (set_times)
                origii->mtime = now;

            // only notify once for a cached write, which might already have happened when the handle was
            // closed
            if (set_times || fcb->ads || !fileref || InterlockedExchange(&fileref->write_to_tell, 0))
                filter |= FILE_NOTIFY_CHANGE_LAST_WRITE;
        }

        mark_fcb_dirty(fcb->ads ? fileref->parent->fcb : fcb);
    }

    if (changed_length) {
        CC_FILE_SIZES ccfs;

        ccfs.AllocationSize = fcb->Header.AllocationSize;
        ccfs.FileSize = fcb->Header.FileSize;
        ccfs.ValidDataLength = fcb->Header.ValidDataLength;

        try {
            CcSetFileSizes(FileObject, &ccfs);
        } except (EXCEPTION_EXECUTE_HANDLER) {
            Status = GetExceptionCode();
            goto end;
        }
    }

    fcb->subvol->root_item.ctransid = Vcb->superblock.generation;
    fcb->subvol->root_item.ctime = now;

    Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = *length;

    if (filter != 0)
        queue_notification_fcb(fcb->ads ? fileref->parent : fileref, filter, fcb->ads ? FILE_ACTION_MODIFIED_STREAM : FILE_ACTION_MODIFIED,
                               fcb->ads && fileref->dc ? &fileref->dc->name : NULL);

end:
    // A non-cached write has allocated its space by now, or has failed. A paging write has written the data
    // that the space was reserved for.
    if ((reserved && no_cache) || (paging_io && NT_SUCCESS(Status) && !fcb->ads)) {
        uint64_t covered = release_data_space2(fcb, off64, off64 + orig_length, NT_SUCCESS(Status));

        // this data is from a mapped view, so has no reservation. See note_data_allocation.
        if (paging_io && NT_SUCCESS(Status) && !fcb->ads && !(fcb->inode_item.flags & BTRFS_INODE_NODATACOW) &&
            covered < sector_align(orig_length, Vcb->superblock.sectorsize))
            note_unreserved_write(Vcb, false);
    }

    if (paging_io && Status == STATUS_DISK_FULL)
        note_unreserved_write(Vcb, true);

    // only a write request moves the file pointer, not an FSCTL writing a reparse point
    if (NT_SUCCESS(Status) && FileObject->Flags & FO_SYNCHRONOUS_IO && !paging_io && write_irp) {
        TRACE("CurrentByteOffset was: %I64x\n", FileObject->CurrentByteOffset.QuadPart);
        FileObject->CurrentByteOffset.QuadPart = offset.QuadPart + (NT_SUCCESS(Status) ? *length : 0);
        TRACE("CurrentByteOffset now: %I64x\n", FileObject->CurrentByteOffset.QuadPart);
    }

    // Do this while the file is still locked, as a commit would free the extents that we need to restore.
    if (!NT_SUCCESS(Status)) {
        do_rollback(Vcb, rollback);

        if (grown) {
            undo_growth(FileObject, &old);

            // another thread might append before the request is retried (see write_file), so get the offset
            // again
            if (append && write_irp) {
                IrpSp->Parameters.Write.ByteOffset.LowPart = FILE_WRITE_TO_END_OF_FILE;
                IrpSp->Parameters.Write.ByteOffset.HighPart = -1;
            }
        }
    }

    if (logging) {
        fcb->plain_writer = outer_writer;

        if (!NT_SUCCESS(Status))
            fcb->log_full = true;
    }

    if (acquired_fcb_lock)
        ExReleaseResourceLite(fcb->Header.Resource);

    if (acquired_tree_lock)
        ExReleaseResourceLite(&Vcb->tree_lock);

    if (paging_lock)
        ExReleaseResourceLite(fcb->Header.PagingIoResource);

    // STATUS_PENDING means nothing has been written yet, and the request will be retried
    if (Vcb->quick_removal && NT_SUCCESS(Status) && Status != STATUS_PENDING && !paging_io && write_irp && IoGetTopLevelIrp() == Irp) {
        if (no_cache)
            commit_soon(Vcb, false);
        else
            Status = write_promptly(FileObject, offset.QuadPart, offset.QuadPart + *length);
    }

    return Status;
}

static void count_write(device_extension* Vcb, PIRP Irp) {
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    fcb* fcb = IrpSp->FileObject ? IrpSp->FileObject->FsContext : NULL;

    if (Irp->Flags & IRP_NOCACHE && fcb && fcb != Vcb->volume_fcb)
        count_disk_io(Vcb, true, IrpSp->Parameters.Write.Length);

    if (diskacc && Irp->Flags & IRP_NOCACHE) {
        PETHREAD thread = NULL;

        if (Irp->Tail.Overlay.Thread && !IoIsSystemThread(Irp->Tail.Overlay.Thread))
            thread = Irp->Tail.Overlay.Thread;
        else if (!IoIsSystemThread(PsGetCurrentThread()))
            thread = PsGetCurrentThread();
        else if (IoIsSystemThread(PsGetCurrentThread()) && IoGetTopLevelIrp() == Irp)
            thread = PsGetCurrentThread();

        if (thread)
            fPsUpdateDiskCounters(PsGetThreadProcess(thread), 0, IrpSp->Parameters.Write.Length, 0, 1, 0);
    }
}

__attribute__((nonnull(1,2)))
static NTSTATUS write_file_once(device_extension* Vcb, PIRP Irp, bool wait, bool deferred_write) {
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    void* buf;
    NTSTATUS Status;
    LARGE_INTEGER offset = IrpSp->Parameters.Write.ByteOffset;
    PFILE_OBJECT FileObject = IrpSp->FileObject;
    fcb* fcb = FileObject ? FileObject->FsContext : NULL;
    LIST_ENTRY rollback;

    InitializeListHead(&rollback);

    TRACE("write\n");

    Irp->IoStatus.Information = 0;

    TRACE("offset = %I64x\n", offset.QuadPart);
    TRACE("length = %lx\n", IrpSp->Parameters.Write.Length);

    if (!Irp->AssociatedIrp.SystemBuffer) {
        buf = map_user_buffer(Irp, fcb && fcb->Header.Flags2 & FSRTL_FLAG2_IS_PAGING_FILE ? HighPagePriority : NormalPagePriority);

        if (Irp->MdlAddress && !buf) {
            ERR("MmGetSystemAddressForMdlSafe returned NULL\n");
            Status = STATUS_INSUFFICIENT_RESOURCES;
            goto exit;
        }
    } else
        buf = Irp->AssociatedIrp.SystemBuffer;

    TRACE("buf = %p\n", buf);

    if (fcb && !(Irp->Flags & IRP_PAGING_IO) && !FsRtlCheckLockForWriteAccess(&fcb->lock, Irp)) {
        WARN("tried to write to locked region\n");
        Status = STATUS_FILE_LOCK_CONFLICT;
        goto exit;
    }

    Status = write_file2(Vcb, Irp, offset, buf, &IrpSp->Parameters.Write.Length, Irp->Flags & IRP_PAGING_IO, Irp->Flags & IRP_NOCACHE,
                         wait, deferred_write, true, &rollback);

    if (Status == STATUS_PENDING)
        goto exit;
    else if (!NT_SUCCESS(Status)) {
        ERR("write_file2 returned %08lx\n", Status);
        goto exit;
    }

    count_write(Vcb, Irp);

exit:
    if (NT_SUCCESS(Status))
        clear_rollback(&rollback);
    else
        do_rollback(Vcb, &rollback);

    return Status;
}

// Programs can ask for write-through when they open a file, or with each write to an I/O ring.
static bool is_write_through(PIRP Irp) {
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);

    return IrpSp->FileObject->Flags & FO_WRITE_THROUGH || IrpSp->Flags & SL_WRITE_THROUGH;
}

// The data of a write-through write has to be on disk, and findable, when the call returns. The cache manager
// only knows about it if it's for the whole handle, and otherwise hasn't written the data yet.
static NTSTATUS finish_write_through(device_extension* Vcb, PIRP Irp) {
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    fcb* fcb = IrpSp->FileObject->FsContext;

    if (!(Irp->Flags & IRP_NOCACHE) && !(IrpSp->FileObject->Flags & FO_WRITE_THROUGH)) {
        LONGLONG start = IrpSp->Parameters.Write.ByteOffset.QuadPart;
        NTSTATUS Status = flush_cached_data(fcb, start < 0 ? 0 : start, start < 0 ? 0 : IrpSp->Parameters.Write.Length);

        if (!NT_SUCCESS(Status))
            return Status;
    }

    return commit_for_flush(Vcb, fcb, Flush_File, Irp);
}

NTSTATUS write_file(device_extension* Vcb, PIRP Irp, bool wait, bool deferred_write) {
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS Status = write_file_once(Vcb, Irp, wait, deferred_write);

    // The cache and memory managers can raise STATUS_CANT_WAIT even if the copy was allowed to wait, e.g.
    // when flushing for a write-through write. write_file2 catches this and releases all its locks. Retry the
    // request, as would happen if it had been posted.
    if (Status == STATUS_CANT_WAIT && !(Irp->Flags & IRP_PAGING_IO) && IoGetTopLevelIrp() == Irp) {
        ULONG tries = 0;

        do {
            LARGE_INTEGER delay;

            if (tries == 0)
                WARN("cache manager couldn't wait, retrying write\n");

            tries++;
            delay.QuadPart = -10000LL * (tries < 20 ? tries : 20); // ms
            KeDelayExecutionThread(KernelMode, false, &delay);

            Status = write_file_once(Vcb, Irp, wait, deferred_write);
        } while (Status == STATUS_CANT_WAIT && tries < 50);
    }

    // for an MDL write, the caller hasn't filled the pages yet
    if (NT_SUCCESS(Status) && Status != STATUS_PENDING && is_write_through(Irp) && !(IrpSp->MinorFunction & IRP_MN_MDL) &&
        !(Irp->Flags & IRP_PAGING_IO) && IoGetTopLevelIrp() == Irp)
        Status = finish_write_through(Vcb, Irp);

    return Status;
}

// Small non-cached writes that the caller doesn't wait for. A worker thread takes longer than a fast disk to
// write 4 KB, so we do without one. As in write_beside the data gets newly allocated space. But we change the
// file's extents while the data is still on its way, so that the request can be completed as soon as the disk
// is done.
//
// In the meantime nobody can use the data's address:
//
// - tree_lock is still held, by the side_write rather than by the caller's thread. So a commit, or anything
//   else which needs it exclusively, waits until all of these writes are done.
// - read_data calls wait_for_side_writes.
//
// If the disk can't write the data then the file's old data is lost, as if it had been overwritten in place.
// The write returns an error, and so does reading it, because of the checksum.

#define MAX_SIDE_WRITE 0x10000 // 64 KB
#define MAX_KEPT_SIDE_WRITES 64

typedef struct {
    SLIST_ENTRY kept; // has to be first
    write_data_context wtc;
    LIST_ENTRY list_entry;
    device_extension* Vcb;
    PIRP Irp;
    chunk* c;
    uint64_t address;
    ULONG length;
    uint8_t* copy; // small_copy if it fits
    WORK_QUEUE_ITEM item;
    uint8_t small_copy[0x1000];
} side_write;

#define side_write_owner(sw) ((ULONG_PTR)(sw) | 3) // the lowest bits tell it from a thread

// These get allocated on one processor and freed on another, which the pool is slow at. So we keep them until
// the flush thread next runs.
static side_write* new_side_write(device_extension* Vcb, ULONG length) {
    side_write* sw = (side_write*)InterlockedPopEntrySList(&Vcb->kept_side_writes);

    if (!sw)
        sw = ExAllocatePoolWithTag(NonPagedPool, sizeof(side_write), ALLOC_TAG);

    if (!sw)
        return NULL;

    sw->Vcb = Vcb;
    sw->length = length;
    sw->copy = length <= sizeof(sw->small_copy) ? sw->small_copy : take_copy_buffer(Vcb, length);

    if (!sw->copy) {
        ExFreePool(sw);
        return NULL;
    }

    return sw;
}

static void free_side_write(side_write* sw) {
    device_extension* Vcb = sw->Vcb;

    if (sw->copy != sw->small_copy)
        free_copy_buffer(Vcb, sw->copy, sw->length);

    if (QueryDepthSList(&Vcb->kept_side_writes) < MAX_KEPT_SIDE_WRITES)
        InterlockedPushEntrySList(&Vcb->kept_side_writes, &sw->kept);
    else
        ExFreePool(sw);
}

void init_side_writes(device_extension* Vcb) {
    InitializeSListHead(&Vcb->kept_side_writes);
    InitializeListHead(&Vcb->side_writes);
    KeInitializeSpinLock(&Vcb->side_writes_lock);
    KeInitializeEvent(&Vcb->side_write_done, NotificationEvent, false);
}

// Whether some of this data is still being written.
bool is_side_write(device_extension* Vcb, uint64_t address, uint64_t length) {
    LIST_ENTRY* le;
    KIRQL irql;
    bool found = false;

    if (IsListEmpty(&Vcb->side_writes))
        return false;

    KeAcquireSpinLock(&Vcb->side_writes_lock, &irql);

    le = Vcb->side_writes.Flink;
    while (le != &Vcb->side_writes && !found) {
        side_write* sw = CONTAINING_RECORD(le, side_write, list_entry);

        found = sw->address < address + length && address < sw->address + sw->length;

        le = le->Flink;
    }

    KeReleaseSpinLock(&Vcb->side_writes_lock, irql);

    return found;
}

// Waits until none of this data is still being written.
void wait_for_side_writes(device_extension* Vcb, uint64_t address, uint64_t length) {
    while (!IsListEmpty(&Vcb->side_writes)) {
        LIST_ENTRY* le;
        KIRQL irql;
        bool found = false;

        KeAcquireSpinLock(&Vcb->side_writes_lock, &irql);

        le = Vcb->side_writes.Flink;
        while (le != &Vcb->side_writes && !found) {
            side_write* sw = CONTAINING_RECORD(le, side_write, list_entry);

            found = sw->address < address + length && address < sw->address + sw->length;

            le = le->Flink;
        }

        if (found)
            KeClearEvent(&Vcb->side_write_done);

        KeReleaseSpinLock(&Vcb->side_writes_lock, irql);

        if (!found)
            break;

        KeWaitForSingleObject(&Vcb->side_write_done, Executive, KernelMode, false, NULL);
    }
}

static void forget_side_write(side_write* sw) {
    device_extension* Vcb = sw->Vcb;
    KIRQL irql;

    KeAcquireSpinLock(&Vcb->side_writes_lock, &irql);
    RemoveEntryList(&sw->list_entry);
    KeSetEvent(&Vcb->side_write_done, 0, false);
    KeReleaseSpinLock(&Vcb->side_writes_lock, irql);
}

// Called at up to DISPATCH_LEVEL, with the stripes already freed.
static void complete_side_write(side_write* sw, NTSTATUS Status) {
    device_extension* Vcb = sw->Vcb;
    PIRP Irp = sw->Irp;

    forget_side_write(sw);
    ExReleaseResourceForThreadLite(&Vcb->tree_lock, side_write_owner(sw));

    free_side_write(sw);

    Irp->IoStatus.Information = NT_SUCCESS(Status) ? IoGetCurrentIrpStackLocation(Irp)->Parameters.Write.Length : 0;
    Irp->IoStatus.Status = Status;

    IoCompleteRequest(Irp, IO_DISK_INCREMENT); // the volume can go away after this
}

_Function_class_(WORKER_THREAD_ROUTINE)
static void __stdcall side_write_failed(void* context) {
    side_write* sw = context;
    NTSTATUS Status;

    FsRtlEnterFileSystem();

    Status = finish_write(sw->Vcb, sw->c, &sw->wtc);

    if (!NT_SUCCESS(Status))
        ERR("writing %x bytes to %I64x failed with %08lx\n", sw->length, sw->address, Status);

    complete_side_write(sw, Status);

    FsRtlExitFileSystem();
}

static void side_write_done(write_data_context* wtc) {
    side_write* sw = CONTAINING_RECORD(wtc, side_write, wtc);
    LIST_ENTRY* le;

    le = wtc->stripes.Flink;
    while (le != &wtc->stripes) {
        // the errors get counted, which can't be done here
        if (CONTAINING_RECORD(le, write_data_stripe, list_entry)->status != WriteDataStatus_Success) {
            // threads of the other queue might be waiting for this in read_data
            ExInitializeWorkItem(&sw->item, side_write_failed, sw);
            ExQueueWorkItem(&sw->item, CriticalWorkQueue);
            return;
        }

        le = le->Flink;
    }

    free_write_data_stripes(wtc);
    complete_side_write(sw, STATUS_SUCCESS);
}

// Returns false if nothing has changed, and the request has to be done by a worker thread. This includes all
// cases where we'd have to wait for a lock. Otherwise the request is pending, and might already have been completed.
static bool start_side_write(device_extension* Vcb, PIRP Irp) {
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    PFILE_OBJECT FileObject = IrpSp->FileObject;
    fcb* fcb = FileObject->FsContext;
    uint64_t start = IrpSp->Parameters.Write.ByteOffset.QuadPart;
    ULONG length = IrpSp->Parameters.Write.Length;
    side_write* sw;
    void *buf, *csum = NULL;
    LIST_ENTRY rollback;
    NTSTATUS Status;
    KIRQL irql;

    if (!(Irp->Flags & IRP_NOCACHE) || Irp->Flags & IRP_PAGING_IO || is_write_through(Irp) || !Irp->MdlAddress ||
        !(Irp->MdlAddress->MdlFlags & (MDL_PAGES_LOCKED | MDL_PARTIAL | MDL_SOURCE_IS_NONPAGED_POOL)) || length == 0 ||
        length > MAX_SIDE_WRITE || IrpSp->Parameters.Write.ByteOffset.QuadPart < 0 || IoGetTopLevelIrp() != Irp ||
        !may_write_beside(Vcb, FileObject, start, length) || !FsRtlCheckLockForWriteAccess(&fcb->lock, Irp))
        return false;

    buf = map_user_buffer(Irp, NormalPagePriority);
    if (!buf)
        return false;

    sw = new_side_write(Vcb, length);
    if (!sw)
        return false;

    sw->Irp = Irp;
    InitializeListHead(&rollback);

    if (!NT_SUCCESS(reserve_data_space(fcb, start, start + length, true)))
        goto fail;

    if (!ExAcquireResourceSharedLite(&Vcb->tree_lock, false))
        goto fail2;

    if (!ExAcquireResourceExclusiveLite(fcb->Header.Resource, false))
        goto fail3;

    if (Vcb->readonly || Vcb->removing || !goes_elsewhere(fcb, start, start + length) ||
        !discard_cached_pages(fcb, start, length, false))
        goto fail4;

    sw->c = take_data_space(Vcb, length, &sw->address, &rollback);

    // a write to these has to lock and read the rest of the stripe first
    if (!sw->c || sw->c->chunk_item->type & (BTRFS_BLOCK_GROUP_RAID5 | BTRFS_BLOCK_GROUP_RAID6))
        goto fail4;

    RtlCopyMemory(sw->copy, buf, length);

    if (!(fcb->inode_item.flags & BTRFS_INODE_NODATASUM)) {
        ULONG sectors = length >> Vcb->sector_shift;

        csum = ExAllocatePoolWithTag(PagedPool, sectors * Vcb->csum_size, ALLOC_TAG);
        if (!csum)
            goto fail4;

        do_calc_job(Vcb, sw->copy, sectors, csum);
    }

    init_write_context(&sw->wtc);
    sw->wtc.when_done = side_write_done;
    sw->wtc.stripes_left = 1; // so that it isn't done before we are

    KeAcquireSpinLock(&Vcb->side_writes_lock, &irql);
    InsertTailList(&Vcb->side_writes, &sw->list_entry);
    KeReleaseSpinLock(&Vcb->side_writes_lock, irql);

    Status = start_write(Vcb, sw->address, sw->copy, length, &sw->wtc, NULL, sw->c, false, 0, NormalPagePriority);
    if (!NT_SUCCESS(Status)) {
        forget_side_write(sw);
        goto fail4;
    }

    Status = refer_to_data(Vcb, FileObject, Irp, start, length, sw->c, sw->address, &csum, &rollback);

    if (!NT_SUCCESS(Status)) {
        sw->wtc.when_done = NULL; // nobody looks at this until stripes_left is 0

        if (InterlockedDecrement(&sw->wtc.stripes_left) == 0)
            KeSetEvent(&sw->wtc.Event, 0, false);

        finish_write(Vcb, sw->c, &sw->wtc);
        forget_side_write(sw);
        goto fail4;
    }

    clear_rollback(&rollback);
    release_data_space2(fcb, start, start + length, true);
    ExReleaseResourceLite(fcb->Header.Resource);

    count_write(Vcb, Irp);

    if (Vcb->quick_removal)
        commit_soon(Vcb, false);

    IoMarkIrpPending(Irp);
    ExSetResourceOwnerPointer(&Vcb->tree_lock, (void*)side_write_owner(sw));

    // It can complete as of here, and then we can't touch the file or the volume any more.
    if (InterlockedDecrement(&sw->wtc.stripes_left) == 0) {
        KeRaiseIrql(DISPATCH_LEVEL, &irql);
        side_write_done(&sw->wtc);
        KeLowerIrql(irql);
    }

    return true;

fail4:
    do_rollback(Vcb, &rollback);
    ExReleaseResourceLite(fcb->Header.Resource);

fail3:
    ExReleaseResourceLite(&Vcb->tree_lock);

fail2:
    release_data_space2(fcb, start, start + length, false);

fail:
    if (csum)
        ExFreePool(csum);

    free_side_write(sw);

    return false;
}

// Even without waiting, Windows still tries every single page, which takes 40 seconds for 16 MB. So
// flush_cached_data gives up once it couldn't write as many different places in a row. Attempts for the same
// place only count once, or else a few bad sectors would keep the good ones after them from being written.
//
// Programs get the error either way, and have to write the data again: after a failed flush Windows treats the
// pages as if they had been written.
static bool has_flush_failed(fcb* fcb) {
    return fcb->flushing_thread == KeGetCurrentThread() && fcb->failed_flushes > MAX_FAILED_WRITES;
}

static NTSTATUS check_failing_device(device_extension* Vcb, fcb* fcb, uint64_t offset, NTSTATUS Status) {
    bool flushing = fcb->flushing_thread == KeGetCurrentThread();

    if (NT_SUCCESS(Status)) {
        InterlockedExchange(&Vcb->failed_writes, 0);

        if (flushing)
            fcb->failed_flushes = 0;
    } else if (Status == STATUS_CRC_ERROR || Status == STATUS_DEVICE_DATA_ERROR) {
        if (flushing && fcb->failed_at != offset) {
            fcb->failed_at = offset;
            fcb->failed_flushes++;
        }

        if (InterlockedIncrement(&Vcb->failed_writes) > MAX_FAILED_WRITES)
            return STATUS_IO_DEVICE_ERROR;
    }

    return Status;
}

_Dispatch_type_(IRP_MJ_WRITE)
_Function_class_(DRIVER_DISPATCH)
__attribute__((nonnull(1,2)))
NTSTATUS __stdcall drv_write(IN PDEVICE_OBJECT DeviceObject, IN PIRP Irp) {
    NTSTATUS Status;
    bool top_level;
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    device_extension* Vcb = DeviceObject->DeviceExtension;
    PFILE_OBJECT FileObject = IrpSp->FileObject;
    fcb* fcb = FileObject ? FileObject->FsContext : NULL;
    ccb* ccb = FileObject ? FileObject->FsContext2 : NULL;
    bool wait = FileObject ? IoIsOperationSynchronous(Irp) : true;

    FsRtlEnterFileSystem();

    top_level = is_top_level(Irp);

    if (Vcb && Vcb->type == VCB_TYPE_VOLUME) {
        Status = vol_write(DeviceObject, Irp);
        goto exit;
    } else if (!Vcb || Vcb->type != VCB_TYPE_FS) {
        Status = STATUS_INVALID_PARAMETER;
        goto end;
    }

    if (!fcb) {
        ERR("fcb was NULL\n");
        Status = STATUS_INVALID_PARAMETER;
        goto end;
    }

    if (!ccb) {
        ERR("ccb was NULL\n");
        Status = STATUS_INVALID_PARAMETER;
        goto end;
    }

    if (Irp->RequestorMode == UserMode && !(ccb->access & (FILE_WRITE_DATA | FILE_APPEND_DATA))) {
        WARN("insufficient permissions\n");
        Status = STATUS_ACCESS_DENIED;
        goto end;
    }

    if (fcb == Vcb->volume_fcb) {
        if (!Vcb->locked || Vcb->locked_fileobj != FileObject) {
            ERR("trying to write to volume when not locked, or locked with another FileObject\n");
            Status = STATUS_ACCESS_DENIED;
            goto end;
        }

        TRACE("writing directly to volume\n");

        IoSkipCurrentIrpStackLocation(Irp);

        Status = IoCallDriver(Vcb->Vpb->RealDevice, Irp);
        goto exit;
    }

    if (fcb->discard_writes && Irp->Flags & IRP_PAGING_IO) {
        Irp->IoStatus.Information = IrpSp->Parameters.Write.Length;
        Status = STATUS_SUCCESS;
        goto end;
    }

    // The volume was dismounted, or lost its disk, while this file was open. We still get paging writes from
    // the flush during a dismount (invalidate_volumes). But if the device has a different VPB, the same disk
    // might have been mounted again, and we'd be writing to it at the same time as the new mount.
    if (Vcb->removing && (!(Irp->Flags & IRP_PAGING_IO) || Vcb->Vpb->RealDevice->Vpb != Vcb->Vpb)) {
        Status = STATUS_VOLUME_DISMOUNTED;
        goto end;
    }

    // The file is gone, and anything written would never be freed. This is either a stream, or a file whose
    // creation failed after somebody else had opened it. A file deleted while open is an orphan until closed,
    // and isn't affected.
    if (fcb->deleted && !(Irp->Flags & IRP_PAGING_IO)) {
        Status = STATUS_FILE_DELETED;
        goto end;
    }

    // cached or mapped pages of a file whose subvolume has been deleted, so discard them
    if (fcb->subvol->dropped && Irp->Flags & IRP_PAGING_IO) {
        Irp->IoStatus.Information = IrpSp->Parameters.Write.Length;
        Status = STATUS_SUCCESS;
        goto end;
    }

    // data cached before the subvolume was made readonly still has to be written
    if (is_subvol_readonly(fcb->subvol, Irp) &&
        !(Irp->Flags & IRP_PAGING_IO && written_through_cache(fcb, IrpSp->Parameters.Write.ByteOffset.QuadPart,
                                                              IrpSp->Parameters.Write.ByteOffset.QuadPart + IrpSp->Parameters.Write.Length))) {
        Status = STATUS_ACCESS_DENIED;
        goto end;
    }

    if (Vcb->readonly) {
        Status = STATUS_MEDIA_WRITE_PROTECTED;
        goto end;
    }

    if (Irp->Flags & IRP_PAGING_IO && has_flush_failed(fcb)) {
        Status = STATUS_IO_DEVICE_ERROR;
        goto end;
    }

    try {
        if (IrpSp->MinorFunction & IRP_MN_COMPLETE) {
            CcMdlWriteComplete(IrpSp->FileObject, &IrpSp->Parameters.Write.ByteOffset, Irp->MdlAddress);

            Irp->MdlAddress = NULL;
            Status = STATUS_SUCCESS;

            if (is_write_through(Irp) && top_level)
                Status = finish_write_through(Vcb, Irp);
        } else {
            Status = Irp->Flags & IRP_PAGING_IO ? STATUS_SUCCESS : wait_for_oplock(fcb, Irp, false);

            // Don't offload jobs when doing paging IO - otherwise this can lead to
            // deadlocks in CcCopyWrite.
            if (Irp->Flags & IRP_PAGING_IO)
                wait = true;

            if (NT_SUCCESS(Status) && !wait && start_side_write(Vcb, Irp)) {
                Status = STATUS_PENDING;
                goto exit;
            }

            if (NT_SUCCESS(Status))
                Status = write_file(Vcb, Irp, wait, false);
        }
    } except (EXCEPTION_EXECUTE_HANDLER) {
        Status = GetExceptionCode();
    }

    if (Irp->Flags & IRP_PAGING_IO)
        Status = check_failing_device(Vcb, fcb, IrpSp->Parameters.Write.ByteOffset.QuadPart, Status);

end:
    Irp->IoStatus.Status = Status;

    TRACE("wrote %Iu bytes\n", Irp->IoStatus.Information);

    if (Status != STATUS_PENDING)
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
    else
        Status = post_request(Vcb, Irp);

exit:
    if (top_level)
        IoSetTopLevelIrp(NULL);

    TRACE("returning %08lx\n", Status);

    FsRtlExitFileSystem();

    return Status;
}
