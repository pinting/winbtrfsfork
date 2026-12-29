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

/* Space for cached writes.
 *
 * A cached write only copies its data into the cache: the extents are allocated when the pages are
 * written out, which can be many seconds later. If there's no room left by then, that paging write
 * fails, and the dirty pages can be neither written nor dropped - while the program has been told that
 * its data was written. The cache manager then holds back every writer of the volume in CcCanIWrite,
 * for good. So the space is reserved when the data enters the cache, and a write that doesn't fit
 * fails there with STATUS_DISK_FULL.
 *
 * Each FCB keeps a sorted list of the ranges of its cached data that space has been reserved for, and
 * Vcb->data_reserved is their total. A range is released when it's been written out, or when the file is
 * truncated or freed. As Btrfs copies on write, an overwrite needs space as much as an extension does,
 * except where the data is written in place (see reserve_except_in_place). */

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

/* How much data could be written now: what's free in the data chunks, and the unallocated space,
 * except for what metadata needs. A commit fails, and the volume drops into readonly mode, if the
 * metadata left free and the metadata chunks that could still be allocated are less than the reserve
 * test_not_full works out - so data has to leave that much, and some more for the metadata that's
 * written in the meantime. */
static uint64_t data_space_available(device_extension* Vcb) {
    uint64_t data_free = 0, meta_free = 0, unalloc = 0, meta_need, keep, nfactor, dfactor;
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

        if (dev->devobj && !dev->readonly && !dev->reloc) {
            LIST_ENTRY* le2 = dev->space.list.Flink;

            while (le2 != &dev->space.list) {
                space* s = CONTAINING_RECORD(le2, space, list_entry);

                unalloc += s->size;

                le2 = le2->Flink;
            }
        }

        le = le->Flink;
    }

    ExReleaseResourceLite(&Vcb->chunk_lock);

    // the same reserve as in test_not_full
    meta_need = Vcb->extent_root->root_item.bytes_used + Vcb->root_root->root_item.bytes_used;
    if (Vcb->checksum_root)
        meta_need += Vcb->checksum_root->root_item.bytes_used;

    meta_need = max(meta_need, 0x1000000); // 16 MB
    meta_need = min(meta_need, 0x20000000); // 512 MB
    meta_need += max(META_MARGIN, meta_need / 4);

    if (mixed) {
        profile_factor(Vcb, Vcb->data_flags, &nfactor, &dfactor);
        data_free += unalloc * nfactor / dfactor;

        return data_free > meta_need ? data_free - meta_need : 0;
    }

    if (meta_free >= meta_need)
        keep = 0;
    else {
        // the unallocated space that metadata chunks need
        profile_factor(Vcb, Vcb->metadata_flags, &nfactor, &dfactor);

        if (meta_free + (unalloc * nfactor / dfactor) < meta_need)
            return 0;

        keep = (meta_need - meta_free) * dfactor / nfactor;
    }

    profile_factor(Vcb, Vcb->data_flags, &nfactor, &dfactor);

    return data_free + ((unalloc - keep) * nfactor / dfactor);
}

static uint64_t reserved_overlap(fcb* fcb, uint64_t start, uint64_t end) {
    uint64_t overlap = 0;

    for (space* s = find_space(&fcb->reserved, start); s && s->address < end; s = next_space(&fcb->reserved, s)) {
        if (s->address + s->size > start)
            overlap += min(s->address + s->size, end) - max(s->address, start);
    }

    return overlap;
}

/* Reserves space for the data that's about to be cached in [start, end) of the file. With may_recalc
 * false (fast I/O), it relies on the figure worked out last time, and never waits for a lock but
 * the reservations' own. */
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

/* Releases the reservations in [start, end) of the file. written says whether the data has been
 * written out: it's taken up about as much space as was reserved for it then. Returns how much
 * of the range was reserved. */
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
        // if there's no memory for a second piece, it all stays reserved, which is merely too careful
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

/* Space that's allocated here and now, for a file's preallocated extents: only what hasn't been reserved for
 * cached data, which couldn't be written out any more. It counts as reserved until end_taking_space. */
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

/* Data written into an extent that's preallocated, or of a nodatacow file, goes where the extent
 * is - as do_write_file decides - and needs no new space. So when there's not enough space, try again
 * without such extents. Takes the FCB's lock, so the caller mustn't hold any of its locks. */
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

/* Copy on write: data written now takes new space, and the extents it replaces are freed only by the
 * next commit. Cached and non-cached writes reserve their space first, and commit to make room when
 * that fails (commit_for_space). Data written through a mapped view reserves nothing: it reaches the
 * disk as paging writes, which can't commit - they hold locks a commit needs - and fail with
 * STATUS_DISK_FULL once the space that only a commit frees has run out, although a commit would free
 * plenty. So, once such a write has been seen since the last commit, the flush thread is woken to
 * commit early when the data allocated since the last commit reaches a quarter of what data could use
 * then (not of the volume's free space: what's free in metadata chunks, and kept for metadata, isn't
 * for data). Without mapped writes, nothing changes: committing every second or so under HLK DiskIO,
 * which writes through the cache, had it run out of space on a 1.5 GB volume where it hadn't before. */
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

// A paging write has written data that no reservation covered - or failed for want of space.
void note_unreserved_write(device_extension* Vcb, bool failed) {
    InterlockedExchange(&Vcb->unreserved_since_commit, 1);

    if (failed || (uint64_t)Vcb->data_since_commit > Vcb->data_free_at_commit / 4)
        wake_flush_thread(Vcb);
}

// After a commit: what it freed can be used now (see note_data_allocation).
void note_commit(device_extension* Vcb) {
    Vcb->data_free_at_commit = data_space_available(Vcb);
    InterlockedExchange64(&Vcb->data_since_commit, 0);
    InterlockedExchange64(&Vcb->data_to_free, 0);
    InterlockedExchange(&Vcb->unreserved_since_commit, 0);
    InterlockedExchange(&Vcb->commit_wanted, 0);
}

// Space that's been freed only becomes usable once the transaction that freed it has been written.
static void commit_for_space(device_extension* Vcb, PIRP Irp) {
    ExAcquireResourceExclusiveLite(&Vcb->tree_lock, true);

    if (!Vcb->removing && !Vcb->readonly && Vcb->need_write) {
        NTSTATUS Status = do_write(Vcb, Irp);

        if (!NT_SUCCESS(Status))
            ERR("do_write returned %08lx\n", Status);

        trim_memory(Vcb);
    }

    ExReleaseResourceLite(&Vcb->tree_lock);
}

/* How much more data can be written, for programs that ask: what's free or will be with the next commit (which a
 * writer who finds the disk full waits for), less what's been promised to cached data. */
uint64_t data_space_to_use(device_extension* Vcb) {
    uint64_t avail;
    LONG64 to_free = Vcb->data_to_free;

    // (not to wait for a commit, which holds the lock)
    if (ExAcquireResourceSharedLite(&Vcb->chunk_lock, false)) {
        avail = data_space_available(Vcb);
        ExReleaseResourceLite(&Vcb->chunk_lock);
    } else
        avail = Vcb->data_avail;

    if (to_free > 0)
        avail += to_free;

    return avail > Vcb->data_reserved ? avail - Vcb->data_reserved : 0;
}

/* A request found the disk full: commits, if this thread may do that, as what's been deleted since the last commit
 * can be used only then. Returns whether it's worth another try. */
bool commit_to_make_room(device_extension* Vcb, fcb* fcb, PIRP Irp) {
    if (Vcb->readonly || !Vcb->need_write || (IoGetTopLevelIrp() && IoGetTopLevelIrp() != Irp) ||
        ExIsResourceAcquiredSharedLite(&Vcb->tree_lock) || ExIsResourceAcquiredSharedLite(fcb->Header.Resource) ||
        ExIsResourceAcquiredSharedLite(fcb->Header.PagingIoResource))
        return false;

    commit_for_space(Vcb, Irp);

    return true;
}

/* The file is about to be mapped for writing, and may be made longer for that, with locks held that a commit needs:
 * if there's little space left, what's been deleted is committed before. */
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

/* Every address that's looked at needs its chunk, of which a disk has one for each gigabyte: this makes the array that
 * get_chunk_from_address searches. Has to be called, holding chunk_lock exclusively, whenever Vcb->chunks has changed. */
void index_chunks(device_extension* Vcb) {
    ULONG num = 0;

    for (LIST_ENTRY* le = Vcb->chunks.Flink; le != &Vcb->chunks; le = le->Flink) {
        num++;
    }

    Vcb->chunk_index_ok = false;

    if (num > Vcb->chunk_index_size) {
        ULONG size = num + 64;
        chunk_place* index = alloc_patiently(NonPagedPool, size * sizeof(chunk_place));

        if (!index) // the list will do
            return;

        if (Vcb->chunk_index)
            ExFreePool(Vcb->chunk_index);

        Vcb->chunk_index = index;
        Vcb->chunk_index_size = size;
    }

    num = 0;

    for (LIST_ENTRY* le = Vcb->chunks.Flink; le != &Vcb->chunks; le = le->Flink) {
        chunk* c = CONTAINING_RECORD(le, chunk, list_entry);
        chunk_place* p = &Vcb->chunk_index[num];

        p->start = c->offset;
        p->end = c->offset + c->chunk_item->length;
        p->c = c;

        if (num > 0 && p->start < Vcb->chunk_index[num - 1].end) // (only if the volume is damaged)
            return;

        num++;
    }

    Vcb->chunk_index_num = num;
    Vcb->chunk_index_ok = true;
}

/* Whether it's worth to lock the chunk and to look for so much space in it. On a disk that's nearly full, most of the
 * chunks that an allocation passes aren't. Without the lock, this is only a hint: who gets true has to look again. */
bool chunk_may_have_room(const chunk* c, uint64_t type, uint64_t length) {
    return !c->readonly && !c->reloc && c->chunk_item->type == type && c->chunk_item->length - c->used >= length;
}

__attribute__((nonnull(1)))
chunk* get_chunk_from_address(device_extension* Vcb, uint64_t address) {
    LIST_ENTRY* le2;

    // Ahead of a thread waiting for chunk_lock exclusively (balance, alloc_chunk), unless one holds it:
    // this is called holding other locks. update_changed_extent_ref reads the extent tree (read_data,
    // here) holding a chunk's changed_extents_lock, while insert_extent holds chunk_lock shared and waits
    // for that changed_extents_lock: with an exclusive waiter queued between them, a plain shared acquire
    // here waited behind it, and the writers, the balance and the flush thread hung for good. We hold
    // chunk_lock only for the search, so the waiter is held up for no longer than that.
    ExAcquireSharedStarveExclusive(&Vcb->chunk_lock, true);

    if (Vcb->chunk_index_ok) {
        ULONG first = 0, behind = Vcb->chunk_index_num; // it's one of those from first on, before behind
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

            // if this commit fails, the chunks that it has dropped are used again, at their addresses
            for (LIST_ENTRY* le2 = Vcb->dropped_chunks.Flink; le2 != &Vcb->dropped_chunks; le2 = le2->Flink) {
                chunk* c2 = CONTAINING_RECORD(le2, chunk, list_entry);

                if (c2->offset < lastaddr + size && c2->offset + c2->chunk_item->length > lastaddr)
                    lastaddr = c2->offset + c2->chunk_item->length;
            }

            if (lastaddr == start)
                return lastaddr;
        } else {
            lastaddr = max(lastaddr, c->offset + c->chunk_item->length);
            le = le->Flink;
        }
    }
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
            uint64_t usage = (dev->devitem.bytes_used * 4096) / dev->devitem.total_bytes;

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

            if (!dev->readonly && !dev->reloc) {
                if (!IsListEmpty(&dev->space.list)) {
                    LIST_ENTRY* le2;
                    space *dh1 = NULL, *dh2 = NULL;

                    le2 = dev->space.list.Flink;
                    while (le2 != &dev->space.list) {
                        space* dh = CONTAINING_RECORD(le2, space, list_entry);

                        if (!dh1 || !dh2 || dh->size < dh1->size) {
                            dh2 = dh1;
                            dh1 = dh;
                        }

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
            usage = (dev->devitem.bytes_used * 4096) / dev->devitem.total_bytes;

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

    if (flags & BTRFS_BLOCK_GROUP_DUP) {
        min_stripes = 2;
        max_stripes = 2;
        sub_stripes = 0;
        type = BTRFS_BLOCK_GROUP_DUP;
        allowed_missing = 0;
    } else if (flags & BTRFS_BLOCK_GROUP_RAID0) {
        min_stripes = 2;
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
        min_stripes = 4;
        max_stripes = (uint16_t)min(0xffff, Vcb->superblock.num_devices);
        sub_stripes = 2;
        type = BTRFS_BLOCK_GROUP_RAID10;
        allowed_missing = 1;
    } else if (flags & BTRFS_BLOCK_GROUP_RAID5) {
        min_stripes = 3;
        max_stripes = (uint16_t)min(0xffff, Vcb->superblock.num_devices);
        sub_stripes = 1;
        type = BTRFS_BLOCK_GROUP_RAID5;
        allowed_missing = 1;
    } else if (flags & BTRFS_BLOCK_GROUP_RAID6) {
        min_stripes = 4;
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
        for (i = 0; i < max_stripes; i++) {
            if (!find_new_stripe(Vcb, stripes, i, max_stripe_size, false, full_size))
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

    if (type == BTRFS_BLOCK_GROUP_RAID0)
        factor = num_stripes;
    else if (type == BTRFS_BLOCK_GROUP_RAID10)
        factor = num_stripes / sub_stripes;
    else if (type == BTRFS_BLOCK_GROUP_RAID5)
        factor = num_stripes - 1;
    else if (type == BTRFS_BLOCK_GROUP_RAID6)
        factor = num_stripes - 2;
    else
        factor = 1; // SINGLE, DUPLICATE, RAID1, RAID1C3, RAID1C4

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
    c->cache = c->old_cache = NULL;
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
        Vcb->superblock.incompat_flags |= BTRFS_FEATURE_INCOMPAT_RAID56;

end:
    if (!NT_SUCCESS(Status)) {
        /* What a chunk that couldn't be made had taken back: the devices' bytes_used, which a later commit
         * writes to their device items, and their free space (which can only be left out until the next mount
         * if memory is too short for it); its locks, which Windows keeps a list of until they're deleted (Driver
         * Verifier: bugcheck C4/0xD2 under its low-resources simulation); and all of its free space entries,
         * which protect_superblocks may have split - or freed: s isn't freed on its own. */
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

    stripeoff = alloc_patiently(PagedPool, sizeof(uint64_t) * c->chunk_item->num_stripes);
    if (!stripeoff) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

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
        NTSTATUS Status = STATUS_SUCCESS;

        master_mdl = alloc_mdl_patiently(data, length);
        if (!master_mdl) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        try {
            MmProbeAndLockPages(master_mdl, KernelMode, IoReadAccess);
        } except (EXCEPTION_EXECUTE_HANDLER) {
            Status = GetExceptionCode();
        }

        if (!NT_SUCCESS(Status)) {
            ERR("MmProbeAndLockPages threw exception %08lx\n", Status);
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
                ExFreePool(stripeoff);
                return STATUS_INSUFFICIENT_RESOURCES;
            }
        }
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
        NTSTATUS Status = STATUS_SUCCESS;

        master_mdl = alloc_mdl_patiently(data, length);
        if (!master_mdl) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        try {
            MmProbeAndLockPages(master_mdl, KernelMode, IoReadAccess);
        } except (EXCEPTION_EXECUTE_HANDLER) {
            Status = GetExceptionCode();
        }

        if (!NT_SUCCESS(Status)) {
            ERR("MmProbeAndLockPages threw exception %08lx\n", Status);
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

        Status = STATUS_SUCCESS;

        try {
            MmProbeAndLockPages(master_mdl, KernelMode, IoReadAccess);
        } except (EXCEPTION_EXECUTE_HANDLER) {
            Status = GetExceptionCode();
        }

        if (!NT_SUCCESS(Status)) {
            ERR("MmProbeAndLockPages threw exception %08lx\n", Status);
            IoFreeMdl(master_mdl);
            return Status;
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

        Status = STATUS_SUCCESS;

        try {
            MmProbeAndLockPages(master_mdl, KernelMode, IoReadAccess);
        } except (EXCEPTION_EXECUTE_HANDLER) {
            Status = GetExceptionCode();
        }

        if (!NT_SUCCESS(Status)) {
            ERR("MmProbeAndLockPages threw exception %08lx\n", Status);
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

        allowed_missing = 0;
    } else if (c->chunk_item->type & BTRFS_BLOCK_GROUP_RAID10) {
        Status = prepare_raid10_write(c, address, data, length, stripes, file_write ? Irp : NULL, irp_offset, wtc);
        if (!NT_SUCCESS(Status)) {
            ERR("prepare_raid10_write returned %08lx\n", Status);
            goto prepare_failed;
        }

        allowed_missing = 1;
    } else if (c->chunk_item->type & BTRFS_BLOCK_GROUP_RAID5) {
        Status = prepare_raid5_write(Vcb, c, address, data, length, stripes, file_write ? Irp : NULL, irp_offset, priority, wtc);
        if (!NT_SUCCESS(Status)) {
            ERR("prepare_raid5_write returned %08lx\n", Status);
            goto prepare_failed;
        }

        allowed_missing = 1;
    } else if (c->chunk_item->type & BTRFS_BLOCK_GROUP_RAID6) {
        Status = prepare_raid6_write(Vcb, c, address, data, length, stripes, file_write ? Irp : NULL, irp_offset, priority, wtc);
        if (!NT_SUCCESS(Status)) {
            ERR("prepare_raid6_write returned %08lx\n", Status);
            goto prepare_failed;
        }

        allowed_missing = 2;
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

                    Status = STATUS_SUCCESS;

                    try {
                        MmProbeAndLockPages(stripes[i].mdl, KernelMode, IoReadAccess);
                    } except (EXCEPTION_EXECUTE_HANDLER) {
                        Status = GetExceptionCode();
                    }

                    if (!NT_SUCCESS(Status)) {
                        ERR("MmProbeAndLockPages threw exception %08lx\n", Status);
                        IoFreeMdl(stripes[i].mdl);
                        stripes[i].mdl = NULL;
                        goto prepare_failed;
                    }
                }
            }
        }

        allowed_missing = c->chunk_item->num_stripes - 1;
    }

    if (c->chunk_item->type & (BTRFS_BLOCK_GROUP_RAID0 | BTRFS_BLOCK_GROUP_RAID10 | BTRFS_BLOCK_GROUP_RAID5 | BTRFS_BLOCK_GROUP_RAID6)) {
        for (i = 0; i < c->chunk_item->num_stripes; i++) {
            if (stripes[i].mdl)
                stripes[i].mdl->MdlFlags |= MDL_PARTIAL; // IoFreeMdl unmaps it, if the device mapped it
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
            stripe->mdl = stripes[i].mdl; // to be freed, if there is one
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
        /* free_write_data_stripes frees the MDLs of the stripes on wtc->stripes; those from stripe i on
         * aren't there yet. Left locked, the buffer they describe was freed with its pages still locked
         * (bugcheck 4E, PFN_LIST_CORRUPT, under Driver Verifier's low-resources simulation). */
        for (uint32_t j = i; j < c->chunk_item->num_stripes; j++) {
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
}

/* Sends a write to the devices. If that succeeds, finish_write has to follow. */
static NTSTATUS start_write(device_extension* Vcb, uint64_t address, void* data, uint32_t length, write_data_context* wtc, PIRP Irp,
                            chunk* c, bool file_write, uint64_t irp_offset, ULONG priority) {
    NTSTATUS Status;
    bool sent = false;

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

    for (LIST_ENTRY* le = wtc->stripes.Flink; le != &wtc->stripes; le = le->Flink) {
        write_data_stripe* stripe = CONTAINING_RECORD(le, write_data_stripe, list_entry);

        if (stripe->status != WriteDataStatus_Ignore) {
            call_device(stripe->device, stripe->Irp);
            sent = true;
        }
    }

    if (!sent)
        KeSetEvent(&wtc->Event, 0, false);

    return STATUS_SUCCESS;
}

static NTSTATUS finish_write(device_extension* Vcb, chunk* c, write_data_context* wtc) {
    NTSTATUS Status;

    if (IsListEmpty(&wtc->stripes))
        return STATUS_SUCCESS;

    KeWaitForSingleObject(&wtc->Event, Executive, KernelMode, false, NULL);

    // A paging write that fails loses the cached data: not because of one copy, if there's another one.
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

/* The parts of a write that go to different places on the disk are written at the same time. Each of them is started as soon
 * as its place is known, and all are waited for at the end, before anybody hears that the write is done. */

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
        ERR("a part of a write failed with %08lx\n", Status);
        batch->Status = Status;
    }

    ExFreePool(bw);
    batch->num--;
}

/* Waits for all of a batch's writes, and returns whether one failed. */
NTSTATUS finish_write_batch(device_extension* Vcb, write_batch* batch) {
    while (!IsListEmpty(&batch->writes)) {
        finish_first_write(Vcb, batch);
    }

    return batch->Status;
}

/* write_data_complete for a part of a write. The data has to stay where it is until finish_write_batch. */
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

    // two parts may be in the same stripe, whose parity both change
    if (!(c->chunk_item->type & (BTRFS_BLOCK_GROUP_RAID5 | BTRFS_BLOCK_GROUP_RAID6)))
        bw = ExAllocatePoolWithTag(NonPagedPool, sizeof(batched_write), ALLOC_TAG);

    if (!bw) // (or there's no memory)
        return write_data_complete(Vcb, address, data, length, Irp, c, file_write, irp_offset, priority);

    if (batch->num == MAX_BATCHED_WRITES)
        finish_first_write(Vcb, batch);

    init_write_context(&bw->wtc);
    bw->c = c;

    Status = start_write(Vcb, address, data, length, &bw->wtc, Irp, c, file_write, irp_offset, priority);

    if (!NT_SUCCESS(Status)) {
        ExFreePool(bw);

        // The others may have what it lacked.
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

    // The other stripes go on if this one failed: a mirror's good copy has to be written all the same.
    stripe->iosb = Irp->IoStatus;
    stripe->status = NT_SUCCESS(Irp->IoStatus.Status) ? WriteDataStatus_Success : WriteDataStatus_Error;

    if (InterlockedDecrement(&context->stripes_left) == 0)
        KeSetEvent(&context->Event, 0, false);

    return STATUS_MORE_PROCESSING_REQUIRED;
}

__attribute__((nonnull(1)))
void free_write_data_stripes(write_data_context* wtc) {
    LIST_ENTRY* le;
    PMDL last_mdl = NULL;

    // the stripes' first: they describe pages of the others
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

    // NULLs: write_data frees a context it failed to fill, and its caller frees it again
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
#define EXTENT_INDEX_MAX 65536

/* Called before extents are taken out of the list and freed, which only happens with nobody else looking at it. */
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

static void make_extent_index(fcb* fcb) {
    extent_index* idx;
    LIST_ENTRY* le;
    uint64_t end = fcb->inode_item.size, n = 0;
    uint32_t num = EXTENT_INDEX_MIN;
    uint8_t shift = fcb->Vcb->sector_shift;
    size_t size;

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

    size = offsetof(extent_index, ext) + (num * sizeof(extent*));

    idx = alloc_patiently(PagedPool, size);
    if (!idx) // then it's slower
        return;

    RtlZeroMemory(idx, size);
    idx->num = num;
    idx->shift = shift;

    for (le = fcb->extents.Blink; le != &fcb->extents; le = le->Blink) {
        extent* ext = CONTAINING_RECORD(le, extent, list_entry);

        if (!ext->ignore)
            idx->ext[extent_index_slot(idx, ext->offset)] = ext;
    }

    // readers of the file, who only share the lock, may get here at the same time
    if (InterlockedCompareExchangePointer((void**)&fcb->extent_index, idx, NULL))
        ExFreePool(idx);
}

/* Where to begin looking for the extents at offset and after it: at the last one that begins there or before. As
 * extents that count (ignore isn't set) don't overlap, no earlier one can reach that far. A fragmented file has a
 * hundred thousand extents and more, and going through them for each read and write made those slower and slower.
 * The index is only a hint, that gets better with the walks: extents that have been inserted since aren't in it. The
 * extents in it are in the list, as they're only freed after drop_extent_index. */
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

                // (past the end that the index was made for, the last one is of most use)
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
            make_extent_index(fcb);
    } else if (found != &fcb->extents) {
        extent* ext = CONTAINING_RECORD(found, extent, list_entry);
        uint32_t slot = extent_index_slot(idx, offset);

        // nothing begins there (a hole, or a long extent): the next one needn't go back through empty slots either
        if (!idx->ext[slot] && !ext->ignore && ext->offset <= offset)
            idx->ext[slot] = ext;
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

// (its checksums only)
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

/* Gives newext, a part of ext, its checksums: length bytes from start on. Not a copy, unless it's short. An extent has up
 * to 128 KB of them. With thousands of holes punched in it, or blocks overwritten, all in one transaction, each of its
 * remainders had a copy, and memory ran out. Called with the file's lock held exclusively. */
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

/* excise_extents changes the inode's nbytes only as the rollback will undo it: by the bytes of an extent
 * whose removal or insertion is recorded, once it's recorded. It used to take off the bytes it cut out
 * first, and to put in the pieces of a split extent unrecorded, so that a failure - an allocation, under
 * memory pressure - left nbytes wrong (btrfs check: "nbytes wrong", harness F17), or a rollback left the
 * old extent and its pieces both in the file. */
static void count_removed_extent(fcb* fcb, extent* ext) {
    if (ext->extent_data.disk_num_bytes != 0) {
        fcb->inode_item.nbytes -= ext->extent_data.num_bytes;
        fcb->inode_item_changed = true;
    }
}

// newext, a piece of a split extent, is in fcb->extents: if it can't be recorded, it's taken out and freed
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

    if (fcb->subvol->dropped) // drop_root has given up its extents already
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

    // counted with its rollback item, which takes it off again (before, a failure below took off what wasn't counted)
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

                // (one that was too small as a whole for the write hasn't been looked into yet)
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
                            break; // the same piece would be tried again and again: on to the next chunk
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

        // One more chunk, if there's room, only when it's needed: what's left of the disk may have to become metadata.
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

        // With no room left for another chunk, what's free in the existing ones may still be enough, in pieces.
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

/* A program writes into a mapped view without being told of a full disk: once the pages are to be written out, there's
 * nobody left to tell, and the data is lost. NTFS gives a file its clusters when it's made longer. Here, space for
 * cached writes is reserved as they come, and what a program has made longer gets preallocated extents when it's
 * mapped for writing, which are then written in place. (Holes from before, as in a disk image that Linux made, stay.)
 * tree_lock is held, and the FCB's lock exclusively. */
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
        LIST_ENTRY* le = fcb->extents.Flink;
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

        if (hole_end == 0) // there's an extent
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

        /* With no room left for another chunk, what's free in the existing ones may still be enough,
         * in pieces: see insert_chunk_fragmented below. Failing here instead, a paging write would lose
         * the cached data that the program was told had been written. */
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

// Zeroes the rest of the sector that a file will end in. Otherwise what was there would be back
// if the file got longer again.
static NTSTATUS zero_end_of_sector(fcb* fcb, uint64_t end, PIRP Irp, LIST_ENTRY* rollback) {
    NTSTATUS Status;
    uint32_t sectorsize = fcb->Vcb->superblock.sectorsize;
    uint64_t start = end & ~(uint64_t)(sectorsize - 1);
    LIST_ENTRY* le;
    bool found = false;
    uint8_t* buf;

    for (le = fcb->extents.Flink; le != &fcb->extents; le = le->Flink) {
        extent* ext = CONTAINING_RECORD(le, extent, list_entry);
        struct btrfs_file_extent_item* ed = &ext->extent_data;

        if (ext->ignore)
            continue;

        if (ext->offset > start)
            break;

        // sparse and preallocated extents read as zeroes anyway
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

// The file's first extent, NULL if it has none.
static extent* first_live_extent(fcb* fcb) {
    for (LIST_ENTRY* le = fcb->extents.Flink; le != &fcb->extents; le = le->Flink) {
        extent* ext = CONTAINING_RECORD(le, extent, list_entry);

        if (!ext->ignore)
            return ext;
    }

    return NULL;
}

/* Whether the data of a file of that size is to be in an inline extent. That has to be the file's only one: with space
 * preallocated behind it, the file could grow to any size, and all of it was taken for the small file that an inline
 * extent stands for, and read into one buffer. */
bool may_be_inline(fcb* fcb, uint64_t size) {
    if (size > fcb->Vcb->options.max_inline)
        return false;

    for (LIST_ENTRY* le = fcb->extents.Blink; le != &fcb->extents; le = le->Blink) {
        extent* ext = CONTAINING_RECORD(le, extent, list_entry);

        if (!ext->ignore) {
            return ext->extent_data.type == BTRFS_FILE_EXTENT_INLINE ||
                   ext->offset + ext->extent_data.num_bytes <= sector_align(size, fcb->Vcb->superblock.sectorsize);
        }
    }

    return true;
}

/* Moves what a file has in an inline extent to one of its own. To be called before a file is changed whose data is
 * inline, and may not be (see may_be_inline): it's to grow, or it's one that earlier versions have written. */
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

// The file's only extent is inline, and becomes one of `end` bytes: inline again, or if that's too much a sector of its own.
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

    // cached data beyond the end won't be written now
    release_data_space(fcb, sector_align(end, fcb->Vcb->superblock.sectorsize), UINT64_MAX);

    // FIXME - convert into inline extent if short enough

    // (it's the only extent, or the others are cut off with the rest: see may_be_inline)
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

        // also what's allocated beyond the file's size
        Status = excise_extents(fcb->Vcb, fcb, sector_align(end, fcb->Vcb->superblock.sectorsize),
                                fcb_extents_end(fcb), Irp, rollback);
        if (!NT_SUCCESS(Status)) {
            ERR("excise_extents returned %08lx\n", Status);
            return Status;
        }
    }

    // however it was done: the file ends here now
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

        if (prealloc) // space can't be kept for an xattr, and it's no longer for having some
            return STATUS_SUCCESS;

        return stream_set_end_of_file_information(fcb->Vcb, (uint16_t)end, fcb, fileref);
    } else {
        extent* ext = NULL;
        LIST_ENTRY* le;

        if (end > MAX_FILE_SIZE && end > fcb->inode_item.size)
            return STATUS_DISK_FULL; // (as NTFS says)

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

            // so little needs no space of its own (and the file's size stays what it is)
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
            } else if (!prealloc) { // (as above)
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
                    // the write can start inside the extent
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

    // in any case: the data and the places on the disk are the caller's again afterwards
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
            }

            break;
    }

    ExFreePool(scratch);

    return Status;
}

// The file was written through this handle now: that's what its times say, unless the handle's user looks after them.
// Not when the cache's data reaches the disk, which can be long after, and after somebody else has set the times.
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

        // when the data goes to the disk, or a handle is closed: whichever is first
        if (ccb->fileref)
            InterlockedExchange(&ccb->fileref->write_to_tell, 1);
    }

    fcb->inode_item_changed = true;
}

#define WRITE_AT_ONCE 0x100000 // 1 MB

/* Writes out what the cache has of a file (length 0: of all from start on), and returns the first error.
 *
 * CcFlushCache would take the file's lock for that itself (see fast_io_acquire_for_ccflush), but only once it has chosen the
 * pages. If the file was cut in between, those behind its new end weren't thrown away: they were taken for written, and
 * were there again when the file grew. So everybody comes here who doesn't hold the lock already. In pieces, for those who
 * want to read meanwhile. */
#define FLUSH_PIECE 0x1000000 // 16 MB

NTSTATUS flush_cached_data(fcb* fcb, uint64_t start, uint64_t length) {
    NTSTATUS Status = STATUS_SUCCESS;
    uint64_t end = length == 0 || start + length < start ? UINT64_MAX : start + length;
    bool more = true;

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

            CcFlushCache(&fcb->nonpaged->segment_object, &offset, (ULONG)piece, &iosb);

            start += piece;
        }

        ExReleaseResourceLite(fcb->Header.Resource);

        if (lock_tree)
            ExReleaseResourceLite(&fcb->Vcb->tree_lock);

        if (!NT_SUCCESS(iosb.Status) && NT_SUCCESS(Status))
            Status = iosb.Status;
    }

    return Status;
}

/* Others can have the cache flushed, too, without the file's lock: a filter driver, say. If write_file2 is given pages behind
 * the end then, they go before the file has something there again. The caller holds the file's lock exclusively. */
void drop_stale_pages(fcb* fcb, uint64_t new_size) {
    LARGE_INTEGER offset;

    if (new_size <= fcb->stale_from)
        return;

    offset.QuadPart = (LONGLONG)fcb->stale_from;

    if (CcPurgeCacheSection(&fcb->nonpaged->segment_object, &offset, 0, false))
        fcb->stale_from = UINT64_MAX;
    else
        WARN("inode %I64x: the cache still has what was behind %I64x\n", fcb->inode, fcb->stale_from);
}

/* Called after a write to a disk with the "quick removal" policy, without locks. Such a disk may be pulled out without
 * notice, so nothing waits in the cache for long there. Whoever writes much waits for it to be on the disk, megabyte by
 * megabyte, and hears of it if that fails; in smaller pieces each would become an extent of its own. What is less than
 * that is written by the flush thread, which also commits, within a second (see commit_soon and write_unwritten).
 *
 * That costs speed, which is what the policy asks for: other disks, and those set to "better performance", are written
 * to by the cache manager as it sees fit. */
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

// Whether a paging write's data came through the cache only: then space was reserved for all of it (see
// reserve_data_space), and note_write_time was called. Data from a mapped view has neither.
static bool written_through_cache(fcb* fcb, uint64_t start, uint64_t end) {
    uint64_t sector = fcb->Vcb->superblock.sectorsize;
    bool ret;

    // The memory manager writes some pages twice, if they were still mapped by the cache the first time. The space for
    // them isn't reserved any more then, but if no program has ever mapped the file, it's the same data again.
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

/* A write that was to make the file longer failed, and its extents have been rolled back: the file gets its old
 * size back, or it would end in zeros or in part of the data. The file is still locked exclusively. */
static void undo_growth(PFILE_OBJECT FileObject, const old_sizes* old) {
    fcb* fcb = FileObject->FsContext;
    CC_FILE_SIZES ccfs;

    if (fcb->ads)
        fcb->adsdata.Length = (USHORT)old->size;
    else {
        fcb->inode_item.size = old->size;
        fcb->inode_item_changed = true;

        // cached data beyond the end won't be written now
        release_data_space(fcb, sector_align(old->size, fcb->Vcb->superblock.sectorsize), UINT64_MAX);
    }

    fcb->Header.AllocationSize = old->allocation_size;
    fcb->Header.FileSize = old->file_size;
    fcb->Header.ValidDataLength = old->valid_data_length;

    mark_fcb_dirty(fcb);

    ccfs.AllocationSize = fcb->Header.AllocationSize;
    ccfs.FileSize = fcb->Header.FileSize;
    ccfs.ValidDataLength = fcb->Header.ValidDataLength;

    try {
        CcSetFileSizes(FileObject, &ccfs);
    } except (EXCEPTION_EXECUTE_HANDLER) {
        ERR("CcSetFileSizes threw exception %08lx\n", GetExceptionCode());
    }
}

/* Whether data for [start, end) of the file can be written before the file's lock is taken (see write_beside): it's whole
 * sectors within the file, which get a new place on the disk. The caller holds the file's lock. */
static bool goes_elsewhere(PFILE_OBJECT FileObject, fcb* fcb, uint64_t start, uint64_t end) {
    if (fcb->deleted || fcb->subvol->dropped || end > fcb->inode_item.size || fcb->inode_item.flags & BTRFS_INODE_NODATACOW ||
        may_be_inline(fcb, fcb->inode_item.size) || fcb_is_inline(fcb) || write_fcb_compressed(fcb))
        return false;

    // the cache would have to be flushed and purged first, with the file locked
    if (FileObject->SectionObjectPointer->DataSectionObject)
        return false;

    for (LIST_ENTRY* le = first_extent_for(fcb, start); le != &fcb->extents; le = le->Flink) {
        extent* ext = CONTAINING_RECORD(le, extent, list_entry);

        if (ext->ignore)
            continue;

        if (ext->offset >= end)
            break;

        // preallocated space is there to be written to
        if (ext->extent_data.type == BTRFS_FILE_EXTENT_PREALLOC && ext->offset + ext->extent_data.num_bytes > start)
            return false;
    }

    return true;
}

/* Takes space for data in one piece out of a chunk that's there already. */
static chunk* take_data_space(device_extension* Vcb, uint64_t length, uint64_t* address, LIST_ENTRY* rollback) {
    chunk* found = NULL;

    ExAcquireResourceSharedLite(&Vcb->chunk_lock, true);

    for (LIST_ENTRY* le = Vcb->chunks.Flink; le != &Vcb->chunks && !found; le = le->Flink) {
        chunk* c = CONTAINING_RECORD(le, chunk, list_entry);

        if (!chunk_may_have_room(c, Vcb->data_flags, length))
            continue;

        acquire_chunk_lock(c, Vcb);

        if (chunk_may_have_room(c, Vcb->data_flags, length) && find_data_address_in_chunk(Vcb, c, length, address) &&
            NT_SUCCESS(space_list_subtract(c, *address, length, rollback))) {
            c->used += length;
            found = c;
        }

        release_chunk_lock(c, Vcb);
    }

    ExReleaseResourceLite(&Vcb->chunk_lock);

    return found;
}

/* Getting a megabyte of memory from Windows and giving it back takes longer than copying one. So those of bigger writes are
 * kept for the next ones, until the flush thread comes by. */
#define COPY_BUFFER_SIZE 0x100000
#define MIN_COPY_BUFFERED 0x10000 // smaller ones the pool has at hand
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
}

/* A program can change its buffer while it's written, and so can whoever writes to the file through the cache or a mapped
 * view. What reached the disk wouldn't fit its checksum then, and couldn't be read any more; or the copies on several
 * disks would differ. So a copy is written. If there's no memory for one, NULL: the data is written as it is, which is
 * how memory gets free again.
 *
 * What the cache writes (paging_io) nobody changes meanwhile, as long as only the cache manager writes into it: that takes
 * the file's lock, which the caller holds exclusively. */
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
    } except (EXCEPTION_EXECUTE_HANDLER) { // do_write_file will find that, too
        free_copy_buffer(fcb->Vcb, data, length);
        data = NULL;
    }

    return data;
}

/* Non-cached writes into a file, as databases and virtual machines send many of at a time: they get new places on the disk,
 * so the data can be written there without the file being locked. Only then the file is locked, for as long as it takes to
 * have it refer to them. Until that, readers find the old data. tree_lock is held all the time: a commit has either all of
 * it or nothing.
 *
 * STATUS_NOT_SUPPORTED: nothing has been changed, and the write has to be done in the ordinary way. */
static NTSTATUS write_beside(device_extension* Vcb, PFILE_OBJECT FileObject, PIRP Irp, uint64_t start, ULONG length, void* buf,
                             LIST_ENTRY* rollback) {
    fcb* fcb = FileObject->FsContext;
    ccb* ccb = FileObject->FsContext2;
    uint64_t end = start + length, address;
    struct btrfs_file_extent_item ed;
    NTSTATUS Status;
    void* csum = NULL;
    uint8_t* copy;
    chunk* c;
    PKTHREAD outer_writer;
    LARGE_INTEGER time;
    struct btrfs_timespec now;
    bool possible;

    if (!ccb || !ccb->fileref || fcb->ads || fcb->type != BTRFS_FT_REG_FILE || fcb->Header.Flags2 & FSRTL_FLAG2_IS_PAGING_FILE ||
        (start | length) & (Vcb->superblock.sectorsize - 1) || length > MAX_EXTENT_SIZE || !Irp->MdlAddress ||
        !(Irp->MdlAddress->MdlFlags & (MDL_PAGES_LOCKED | MDL_PARTIAL | MDL_SOURCE_IS_NONPAGED_POOL)) ||
        ExIsResourceAcquiredSharedLite(&Vcb->tree_lock) || ExIsResourceAcquiredSharedLite(fcb->Header.Resource))
        return STATUS_NOT_SUPPORTED;

    ExAcquireResourceSharedLite(&Vcb->tree_lock, true);

    ExAcquireResourceSharedLite(fcb->Header.Resource, true);
    possible = !Vcb->readonly && !Vcb->removing && goes_elsewhere(FileObject, fcb, start, end);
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
        ULONG sectors = length >> Vcb->sector_shift;

        csum = alloc_patiently(PagedPool, sectors * Vcb->csum_size);
        if (!csum) {
            Status = STATUS_INSUFFICIENT_RESOURCES;
            goto fail;
        }

        do_calc_job(Vcb, buf, sectors, csum);
    }

    Status = write_data_complete(Vcb, address, buf, length, Irp, c, !copy, 0, NormalPagePriority);
    if (!NT_SUCCESS(Status)) {
        ERR("write_data_complete returned %08lx\n", Status);
        goto fail;
    }

    ExAcquireResourceExclusiveLite(fcb->Header.Resource, true);

    // it may have been cut off, deleted or cached meanwhile
    if (!goes_elsewhere(FileObject, fcb, start, end) || !csum != !!(fcb->inode_item.flags & BTRFS_INODE_NODATASUM)) {
        ExReleaseResourceLite(fcb->Header.Resource);
        Status = STATUS_NOT_SUPPORTED;
        goto fail;
    }

    outer_writer = fcb->plain_writer;
    fcb->plain_writer = KeGetCurrentThread(); // (see write_file2)
    add_log_range(fcb, start, end);

    Status = excise_extents(Vcb, fcb, start, end, Irp, rollback);

    if (NT_SUCCESS(Status)) {
        RtlZeroMemory(&ed, sizeof(ed));
        ed.generation = Vcb->superblock.generation;
        ed.ram_bytes = ed.disk_num_bytes = ed.num_bytes = length;
        ed.compression = BTRFS_COMPRESS_NONE;
        ed.type = BTRFS_FILE_EXTENT_REG;
        ed.disk_bytenr = address;

        Status = add_extent_to_fcb(fcb, start, &ed, sizeof(ed), true, csum, rollback);
    }

    if (NT_SUCCESS(Status)) {
        csum = NULL; // the extent's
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
        ERR("the file couldn't be made to refer to its new data (%08lx)\n", Status);
        do_rollback(Vcb, rollback);
        fcb->log_full = true;
    }

    fcb->extents_changed = true;
    fcb->inode_item_changed = true;
    mark_fcb_dirty(fcb);

    fcb->plain_writer = outer_writer;

    ExReleaseResourceLite(fcb->Header.Resource);
    ExReleaseResourceLite(&Vcb->tree_lock);

    if (csum)
        ExFreePool(csum);

    if (copy)
        free_copy_buffer(Vcb, copy, length);

    return Status;

fail:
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
        offset = fcb->Header.FileSize; // for now: see below, where the file is locked

    off64 = offset.QuadPart;

    // before the cache or the reservation reckon with it (extend_file refuses it, too)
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
        Status = reserve_data_space(fcb, off64, off64 + *length, true);

        if (Status == STATUS_DISK_FULL && (!IoGetTopLevelIrp() || IoGetTopLevelIrp() == Irp) &&
            !ExIsResourceAcquiredSharedLite(&Vcb->tree_lock) && !ExIsResourceAcquiredSharedLite(fcb->Header.Resource) &&
            !ExIsResourceAcquiredSharedLite(fcb->Header.PagingIoResource)) {
            if (!wait)
                return STATUS_PENDING;

            Status = reserve_except_in_place(fcb, off64, off64 + *length);

            if (Status == STATUS_DISK_FULL) {
                commit_for_space(Vcb, Irp);
                Status = reserve_except_in_place(fcb, off64, off64 + *length);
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

    /* The end of the file as it is now that nobody else can move it. Taken before the lock only, two
     * appending writers could get the same offset, and the second one's data replaced the first one's. */
    if (append && offset.QuadPart != fcb->Header.FileSize.QuadPart) {
        offset = fcb->Header.FileSize;
        off64 = offset.QuadPart;

        // what was reserved for the old place is what the writers who got there first have cached there
        if (reserved) {
            Status = reserve_data_space(fcb, off64, off64 + *length, true);

            if (!NT_SUCCESS(Status)) {
                TRACE("no space for %lx bytes at %I64x\n", *length, off64);
                reserved = false; // (nothing of ours to release)
                goto end;
            }
        }
    }

    // Only now, after tree_lock and the main resource: the lazy writer takes those two first
    // (acquire_for_lazy_write) and PagingIoResource after them (in its paging write), so taking
    // PagingIoResource first deadlocked a non-cached write against a lazy write of the same file.
    // The flush's paging writes come back on this thread, which already owns all three.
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

        // Somebody has mapped this part: its pages stay in memory with the old data, also for whoever maps the file
        // later. So it's written into them, and from there to the disk.
        if (!CcPurgeCacheSection(FileObject->SectionObjectPointer, &offset, *length, false)) {
            // (not while pages are read in: another thread's read of the same page would wait for it, and we for that)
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

            // (the page that the end is in was cleaned up when the file was cut)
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

    /* From here to the end, what this thread changes in the file is noted for the log: see logtree.c. Data within the inode
     * isn't logged. (A page file's writes hold the file's lock shared, and change nothing but the data.) */
    if (!fcb->ads && !pagefile && !make_inline && !fcb_is_inline(fcb) && ExIsResourceAcquiredExclusiveLite(fcb->Header.Resource)) {
        outer_writer = fcb->plain_writer; // (the copy to the cache can bring a paging write of its own)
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

        // this place is ours now: should the request be run again (see write_file), it mustn't append once more
        if (append && write_irp)
            IrpSp->Parameters.Write.ByteOffset = offset;

        TRACE("AllocationSize = %I64x\n", fcb->Header.AllocationSize.QuadPart);
        TRACE("FileSize = %I64x\n", fcb->Header.FileSize.QuadPart);
        TRACE("ValidDataLength = %I64x\n", fcb->Header.ValidDataLength.QuadPart);
    }

    if (!no_cache) {
        Status = STATUS_SUCCESS;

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
                // nonpaged pool, which a kernel driver may write from (e.g. a virtual disk's), can't be locked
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

            // (a cached write is told about once: perhaps that was when its handle was closed)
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
    // A non-cached write has allocated its space by now (or failed), and a paging write has written
    // out the data that space was reserved for.
    if ((reserved && no_cache) || (paging_io && NT_SUCCESS(Status) && !fcb->ads)) {
        uint64_t covered = release_data_space2(fcb, off64, off64 + orig_length, NT_SUCCESS(Status));

        // data from a mapped view: nothing reserved space for it (see note_data_allocation)
        if (paging_io && NT_SUCCESS(Status) && !fcb->ads && !(fcb->inode_item.flags & BTRFS_INODE_NODATACOW) &&
            covered < sector_align(orig_length, Vcb->superblock.sectorsize))
            note_unreserved_write(Vcb, false);
    }

    if (paging_io && Status == STATUS_DISK_FULL)
        note_unreserved_write(Vcb, true);

    // only a write request moves the file pointer: not the data of a reparse point that an FSCTL writes
    if (NT_SUCCESS(Status) && FileObject->Flags & FO_SYNCHRONOUS_IO && !paging_io && write_irp) {
        TRACE("CurrentByteOffset was: %I64x\n", FileObject->CurrentByteOffset.QuadPart);
        FileObject->CurrentByteOffset.QuadPart = offset.QuadPart + (NT_SUCCESS(Status) ? *length : 0);
        TRACE("CurrentByteOffset now: %I64x\n", FileObject->CurrentByteOffset.QuadPart);
    }

    // While the file is still locked: a commit would free the extents that are to be brought back.
    if (!NT_SUCCESS(Status)) {
        do_rollback(Vcb, rollback);

        if (grown) {
            undo_growth(FileObject, &old);

            // somebody else may append before the request is run again (see write_file): then it's a new place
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

    // (STATUS_PENDING: nothing has been written yet, the request will be run again)
    if (Vcb->quick_removal && NT_SUCCESS(Status) && Status != STATUS_PENDING && !paging_io && write_irp && IoGetTopLevelIrp() == Irp) {
        if (no_cache)
            commit_soon(Vcb, false);
        else
            Status = write_promptly(FileObject, offset.QuadPart, offset.QuadPart + *length);
    }

    return Status;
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

    if (NT_SUCCESS(Status)) {
        if (Irp->Flags & IRP_NOCACHE && fcb && fcb != Vcb->volume_fcb)
            count_disk_io(Vcb, true, IrpSp->Parameters.Write.Length);

        if (diskacc && Status != STATUS_PENDING && Irp->Flags & IRP_NOCACHE) {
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

exit:
    if (NT_SUCCESS(Status))
        clear_rollback(&rollback);
    else
        do_rollback(Vcb, &rollback);

    return Status;
}

NTSTATUS write_file(device_extension* Vcb, PIRP Irp, bool wait, bool deferred_write) {
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS Status = write_file_once(Vcb, Irp, wait, deferred_write);

    // The cache and memory managers can raise STATUS_CANT_WAIT out of a copy that was allowed to
    // wait (a write-through write's flush, say). write_file2 catches it and lets go of every lock:
    // run the request again, as it would run if it had been posted, rather than fail it.
    if (Status == STATUS_CANT_WAIT && !(Irp->Flags & IRP_PAGING_IO) && IoGetTopLevelIrp() == Irp) {
        ULONG tries = 0;

        do {
            LARGE_INTEGER delay;

            if (tries == 0)
                WARN("the cache manager couldn't wait; trying the write again\n");

            tries++;
            delay.QuadPart = -10000LL * (tries < 20 ? tries : 20); // ms
            KeDelayExecutionThread(KernelMode, false, &delay);

            Status = write_file_once(Vcb, Irp, wait, deferred_write);
        } while (Status == STATUS_CANT_WAIT && tries < 50);
    }

    // FILE_FLAG_WRITE_THROUGH: what the call wrote is on the disk when it returns, and can be found there
    if (NT_SUCCESS(Status) && Status != STATUS_PENDING && IrpSp->FileObject->Flags & FO_WRITE_THROUGH &&
        !(Irp->Flags & IRP_PAGING_IO) && IoGetTopLevelIrp() == Irp)
        Status = commit_for_flush(Vcb, IrpSp->FileObject->FsContext, false, Irp);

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

    // The volume has been dismounted (or lost its disk) while this file was open. Paging writes still
    // come from the flush of a dismount (invalidate_volumes), but not once the device has another VPB,
    // which a fresh mount of the same disk may be using: a write then would be a second writer to it.
    if (Vcb->removing && (!(Irp->Flags & IRP_PAGING_IO) || Vcb->Vpb->RealDevice->Vpb != Vcb->Vpb)) {
        Status = STATUS_VOLUME_DISMOUNTED;
        goto end;
    }

    // It's gone, and nothing written would be freed any more. (A file deleted while others have it open is an orphan until
    // they have closed it: this is one whose creation has failed after somebody had opened it, or a stream.)
    if (fcb->deleted && !(Irp->Flags & IRP_PAGING_IO)) {
        Status = STATUS_FILE_DELETED;
        goto end;
    }

    // cached or mapped pages of a file whose subvolume has been deleted: they go with it
    if (fcb->subvol->dropped && Irp->Flags & IRP_PAGING_IO) {
        Irp->IoStatus.Information = IrpSp->Parameters.Write.Length;
        Status = STATUS_SUCCESS;
        goto end;
    }

    // (what was written to the cache before the subvolume became read-only still has to reach the disk)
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

    try {
        if (IrpSp->MinorFunction & IRP_MN_COMPLETE) {
            CcMdlWriteComplete(IrpSp->FileObject, &IrpSp->Parameters.Write.ByteOffset, Irp->MdlAddress);

            Irp->MdlAddress = NULL;
            Status = STATUS_SUCCESS;

            if (FileObject->Flags & FO_WRITE_THROUGH && top_level)
                Status = commit_for_flush(Vcb, fcb, false, Irp);
        } else {
            Status = Irp->Flags & IRP_PAGING_IO ? STATUS_SUCCESS : wait_for_oplock(fcb, Irp, false);

            // Don't offload jobs when doing paging IO - otherwise this can lead to
            // deadlocks in CcCopyWrite.
            if (Irp->Flags & IRP_PAGING_IO)
                wait = true;

            if (NT_SUCCESS(Status))
                Status = write_file(Vcb, Irp, wait, false);
        }
    } except (EXCEPTION_EXECUTE_HANDLER) {
        Status = GetExceptionCode();
    }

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
