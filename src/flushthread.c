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
#include "zstd/lib/common/xxhash.h"
#include "crc32c.h"
#include <ata.h>
#include <ntddscsi.h>
#include <ntddstor.h>

// Maximum number of checksums in one item. This is what btrfs check allows for 4 KB nodes, the smallest size,
// and we use the same for larger ones. It's one fewer than would fit.
#define MAX_CSUM_ITEMS(csum_size) ((4096 - sizeof(struct btrfs_header) - (2 * sizeof(struct btrfs_item))) / (csum_size) - 1)

// #define DEBUG_WRITE_LOOPS


typedef struct {
    KEVENT Event;
    IO_STATUS_BLOCK iosb;
} write_context;

typedef struct {
    struct btrfs_extent_item extent_item;
    struct btrfs_tree_block_info tbi;
    struct btrfs_extent_inline_ref eir;
} EXTENT_ITEM_TREE2;

static_assert(sizeof(EXTENT_ITEM_TREE2) == 51, "EXTENT_ITEM_TREE2 has wrong size");

typedef struct {
    struct btrfs_extent_item ei;
    struct btrfs_extent_inline_ref eir;
} EXTENT_ITEM_SKINNY_METADATA;

static_assert(sizeof(EXTENT_ITEM_SKINNY_METADATA) == 33, "EXTENT_ITEM_SKINNY_METADATA has wrong size");

static NTSTATUS create_chunk(device_extension* Vcb, chunk* c, PIRP Irp);
static NTSTATUS update_tree_extents(device_extension* Vcb, tree* t, PIRP Irp);

static NTSTATUS insert_tree_item_batch(LIST_ENTRY* batchlist, device_extension* Vcb, root* r, uint64_t objid,
                                       uint8_t objtype, uint64_t offset, _In_opt_ _When_(return >= 0, __drv_aliasesMem) void* data,
                                       uint16_t datalen, enum batch_operation operation);

_Function_class_(IO_COMPLETION_ROUTINE)
static NTSTATUS __stdcall write_completion(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID conptr) {
    write_context* context = conptr;

    UNUSED(DeviceObject);

    context->iosb = Irp->IoStatus;
    KeSetEvent(&context->Event, 0, false);

    return STATUS_MORE_PROCESSING_REQUIRED;
}

NTSTATUS write_data_phys(_In_ PDEVICE_OBJECT device, _In_ PFILE_OBJECT fileobj, _In_ uint64_t address,
                         _In_reads_bytes_(length) void* data, _In_ uint32_t length) {
    NTSTATUS Status;
    LARGE_INTEGER offset;
    PIRP Irp;
    PIO_STACK_LOCATION IrpSp;
    write_context context;

    TRACE("(%p, %I64x, %p, %x)\n", device, address, data, length);

    RtlZeroMemory(&context, sizeof(write_context));

    KeInitializeEvent(&context.Event, NotificationEvent, false);

    offset.QuadPart = address;

    Irp = alloc_irp_patiently(device->StackSize);

    if (!Irp) {
        ERR("IoAllocateIrp failed\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    IrpSp = IoGetNextIrpStackLocation(Irp);
    IrpSp->MajorFunction = IRP_MJ_WRITE;
    IrpSp->FileObject = fileobj;

    if (device->Flags & DO_BUFFERED_IO) {
        Irp->AssociatedIrp.SystemBuffer = data;

        Irp->Flags = IRP_BUFFERED_IO;
    } else if (device->Flags & DO_DIRECT_IO) {
        Irp->MdlAddress = alloc_mdl_patiently(data, length);
        if (!Irp->MdlAddress) {
            DbgPrint("IoAllocateMdl failed\n");
            Status = STATUS_INSUFFICIENT_RESOURCES;
            goto exit;
        }

        Status = lock_pages_patiently(Irp->MdlAddress, IoReadAccess);
        if (!NT_SUCCESS(Status)) {
            ERR("lock_pages_patiently returned %08lx\n", Status);
            IoFreeMdl(Irp->MdlAddress);
            goto exit;
        }
    } else {
        Irp->UserBuffer = data;
    }

    IrpSp->Parameters.Write.Length = length;
    IrpSp->Parameters.Write.ByteOffset = offset;

    Irp->UserIosb = &context.iosb;

    Irp->UserEvent = &context.Event;

    IoSetCompletionRoutine(Irp, write_completion, &context, true, true, true);

    Status = IoCallDriver(device, Irp);

    if (Status == STATUS_PENDING) {
        KeWaitForSingleObject(&context.Event, Executive, KernelMode, false, NULL);
        Status = context.iosb.Status;
    }

    if (!NT_SUCCESS(Status)) {
        ERR("IoCallDriver returned %08lx\n", Status);
    }

    if (device->Flags & DO_DIRECT_IO) {
        MmUnlockPages(Irp->MdlAddress);
        IoFreeMdl(Irp->MdlAddress);
    }

exit:
    IoFreeIrp(Irp);

    return Status;
}

static void add_trim_entry(device* dev, uint64_t address, uint64_t size) {
    space* s = alloc_patiently(PagedPool, sizeof(space));
    if (!s) {
        ERR("out of memory\n");
        return;
    }

    s->address = address;
    s->size = size;
    dev->num_trim_entries++;

    InsertTailList(&dev->trim_list, &s->list_entry);
}

static void trim_chunk_range(chunk* c, uint64_t address, uint64_t size) {
    ULONG type;

    if (c->chunk_item->type & BTRFS_BLOCK_GROUP_DUP)
        type = BTRFS_BLOCK_GROUP_DUP;
    else if (c->chunk_item->type & BTRFS_BLOCK_GROUP_RAID0)
        type = BTRFS_BLOCK_GROUP_RAID0;
    else if (c->chunk_item->type & BTRFS_BLOCK_GROUP_RAID1)
        type = BTRFS_BLOCK_GROUP_DUP;
    else if (c->chunk_item->type & BTRFS_BLOCK_GROUP_RAID10)
        type = BTRFS_BLOCK_GROUP_RAID10;
    else if (c->chunk_item->type & BTRFS_BLOCK_GROUP_RAID5)
        type = BTRFS_BLOCK_GROUP_RAID5;
    else if (c->chunk_item->type & BTRFS_BLOCK_GROUP_RAID6)
        type = BTRFS_BLOCK_GROUP_RAID6;
    else if (c->chunk_item->type & BTRFS_BLOCK_GROUP_RAID1C3)
        type = BTRFS_BLOCK_GROUP_DUP;
    else if (c->chunk_item->type & BTRFS_BLOCK_GROUP_RAID1C4)
        type = BTRFS_BLOCK_GROUP_DUP;
    else // SINGLE
        type = BTRFS_BLOCK_GROUP_DUP;

    if (type == BTRFS_BLOCK_GROUP_DUP) {
        uint16_t i;

        for (i = 0; i < c->chunk_item->num_stripes; i++) {
            if (c->devices[i] && c->devices[i]->devobj && !c->devices[i]->readonly && c->devices[i]->trim)
                add_trim_entry(c->devices[i], address - c->offset + c->chunk_item->stripe[i].offset, size);
        }
    } else if (type == BTRFS_BLOCK_GROUP_RAID0) {
        uint64_t startoff, endoff;
        uint16_t startoffstripe, endoffstripe, i;

        get_raid0_offset(address - c->offset, c->chunk_item->stripe_len, c->chunk_item->num_stripes, &startoff, &startoffstripe);
        get_raid0_offset(address - c->offset + size - 1, c->chunk_item->stripe_len, c->chunk_item->num_stripes, &endoff, &endoffstripe);

        for (i = 0; i < c->chunk_item->num_stripes; i++) {
            if (c->devices[i] && c->devices[i]->devobj && !c->devices[i]->readonly && c->devices[i]->trim) {
                uint64_t stripestart, stripeend;

                if (startoffstripe > i)
                    stripestart = startoff - (startoff % c->chunk_item->stripe_len) + c->chunk_item->stripe_len;
                else if (startoffstripe == i)
                    stripestart = startoff;
                else
                    stripestart = startoff - (startoff % c->chunk_item->stripe_len);

                if (endoffstripe > i)
                    stripeend = endoff - (endoff % c->chunk_item->stripe_len) + c->chunk_item->stripe_len;
                else if (endoffstripe == i)
                    stripeend = endoff + 1;
                else
                    stripeend = endoff - (endoff % c->chunk_item->stripe_len);

                if (stripestart != stripeend)
                    add_trim_entry(c->devices[i], stripestart + c->chunk_item->stripe[i].offset, stripeend - stripestart);
            }
        }
    } else if (type == BTRFS_BLOCK_GROUP_RAID10) {
        uint64_t startoff, endoff;
        uint16_t sub_stripes, startoffstripe, endoffstripe, i;

        sub_stripes = max(1, c->chunk_item->sub_stripes);

        get_raid0_offset(address - c->offset, c->chunk_item->stripe_len, c->chunk_item->num_stripes / sub_stripes, &startoff, &startoffstripe);
        get_raid0_offset(address - c->offset + size - 1, c->chunk_item->stripe_len, c->chunk_item->num_stripes / sub_stripes, &endoff, &endoffstripe);

        startoffstripe *= sub_stripes;
        endoffstripe *= sub_stripes;

        for (i = 0; i < c->chunk_item->num_stripes; i += sub_stripes) {
            ULONG j;
            uint64_t stripestart, stripeend;

            if (startoffstripe > i)
                stripestart = startoff - (startoff % c->chunk_item->stripe_len) + c->chunk_item->stripe_len;
            else if (startoffstripe == i)
                stripestart = startoff;
            else
                stripestart = startoff - (startoff % c->chunk_item->stripe_len);

            if (endoffstripe > i)
                stripeend = endoff - (endoff % c->chunk_item->stripe_len) + c->chunk_item->stripe_len;
            else if (endoffstripe == i)
                stripeend = endoff + 1;
            else
                stripeend = endoff - (endoff % c->chunk_item->stripe_len);

            if (stripestart != stripeend) {
                for (j = 0; j < sub_stripes; j++) {
                    if (c->devices[i+j] && c->devices[i+j]->devobj && !c->devices[i+j]->readonly && c->devices[i+j]->trim)
                        add_trim_entry(c->devices[i+j], stripestart + c->chunk_item->stripe[i+j].offset, stripeend - stripestart);
                }
            }
        }
    }
    // FIXME - RAID5(?), RAID6(?)
}

typedef struct {
    DEVICE_MANAGE_DATA_SET_ATTRIBUTES* dmdsa;
    PIRP Irp;
    IO_STATUS_BLOCK iosb;
#ifdef DEBUG_TRIM_EMULATION
    PMDL mdl;
    void* buf;
#endif
} trim_context_stripe;

typedef struct {
    KEVENT Event;
    LONG left;
    trim_context_stripe* stripes;
} trim_context;

typedef struct {
    device* dev;
    PIRP Irp;
    IO_STATUS_BLOCK iosb;
} flush_context_stripe;

typedef struct {
    KEVENT Event;
    LONG left;
    flush_context_stripe* stripes;
} flush_context;

_Function_class_(IO_COMPLETION_ROUTINE)
static NTSTATUS __stdcall trim_completion(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID conptr) {
    trim_context* context = (trim_context*)conptr;
    LONG left2 = InterlockedDecrement(&context->left);

    UNUSED(DeviceObject);
    UNUSED(Irp);

    if (left2 == 0)
        KeSetEvent(&context->Event, 0, false);

    return STATUS_MORE_PROCESSING_REQUIRED;
}

_Function_class_(IO_COMPLETION_ROUTINE)
static NTSTATUS __stdcall flush_completion(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID conptr) {
    flush_context* context = (flush_context*)conptr;
    LONG left2 = InterlockedDecrement(&context->left);

    UNUSED(DeviceObject);
    UNUSED(Irp);

    if (left2 == 0)
        KeSetEvent(&context->Event, 0, false);

    return STATUS_MORE_PROCESSING_REQUIRED;
}

#ifdef DEBUG_TRIM_EMULATION
static void trim_emulation(device* dev) {
    LIST_ENTRY* le;
    trim_context context;
    unsigned int i = 0, count = 0;

    le = dev->trim_list.Flink;
    while (le != &dev->trim_list) {
        count++;
        le = le->Flink;
    }

    context.left = count;

    KeInitializeEvent(&context.Event, NotificationEvent, false);

    context.stripes = alloc_patiently(NonPagedPool, sizeof(trim_context_stripe) * context.left);
    if (!context.stripes) {
        ERR("out of memory\n");
        return;
    }

    RtlZeroMemory(context.stripes, sizeof(trim_context_stripe) * context.left);

    i = 0;
    le = dev->trim_list.Flink;
    while (le != &dev->trim_list) {
        trim_context_stripe* stripe = &context.stripes[i];
        space* s = CONTAINING_RECORD(le, space, list_entry);

        WARN("(%I64x, %I64x)\n", s->address, s->size);

        stripe->Irp = alloc_irp_patiently(dev->devobj->StackSize);

        if (!stripe->Irp) {
            ERR("IoAllocateIrp failed\n");
        } else {
            PIO_STACK_LOCATION IrpSp = IoGetNextIrpStackLocation(stripe->Irp);
            IrpSp->MajorFunction = IRP_MJ_WRITE;
            IrpSp->FileObject = dev->fileobj;

            stripe->buf = alloc_patiently(NonPagedPool, (uint32_t)s->size);

            if (!stripe->buf) {
                ERR("out of memory\n");
            } else {
                RtlZeroMemory(stripe->buf, (uint32_t)s->size); // FIXME - randomize instead?

                stripe->mdl = alloc_mdl_patiently(stripe->buf, (uint32_t)s->size);

                if (!stripe->mdl) {
                    ERR("IoAllocateMdl failed\n");
                } else {
                    MmBuildMdlForNonPagedPool(stripe->mdl);

                    stripe->Irp->MdlAddress = stripe->mdl;

                    IrpSp->Parameters.Write.ByteOffset.QuadPart = s->address;
                    IrpSp->Parameters.Write.Length = s->size;

                    stripe->Irp->UserIosb = &stripe->iosb;

                    IoSetCompletionRoutine(stripe->Irp, trim_completion, &context, true, true, true);

                    IoCallDriver(dev->devobj, stripe->Irp);
                }
            }
        }

        i++;

        le = le->Flink;
    }

    KeWaitForSingleObject(&context.Event, Executive, KernelMode, false, NULL);

    for (i = 0; i < count; i++) {
        trim_context_stripe* stripe = &context.stripes[i];

        if (stripe->mdl)
            IoFreeMdl(stripe->mdl);

        if (stripe->buf)
            ExFreePool(stripe->buf);
    }

    ExFreePool(context.stripes);
}
#endif

#ifndef DEBUG_TRIM_EMULATION
// Called if we ran out of memory while sending a device its TRIM. The device has already been counted, so
// without this we'd wait forever for the others.
static void trim_not_sent(trim_context* context) {
    if (InterlockedDecrement(&context->left) == 0)
        KeSetEvent(&context->Event, 0, false);
}
#endif

// Sends the TRIMs in each device's trim_list and waits for them. Nothing may be written there until they're
// done.
static void send_trims(device_extension* Vcb) {
    LIST_ENTRY* le;
#ifndef DEBUG_TRIM_EMULATION
    ULONG num;
#endif

    if (Vcb->trim && !Vcb->options.no_trim) {
#ifndef DEBUG_TRIM_EMULATION
        trim_context context;
        ULONG total_num;

        context.left = 0;

        le = Vcb->devices.Flink;
        while (le != &Vcb->devices) {
            device* dev = CONTAINING_RECORD(le, device, list_entry);

            if (dev->devobj && !dev->readonly && dev->trim && dev->num_trim_entries > 0)
                context.left++;

            le = le->Flink;
        }

        if (context.left == 0)
            return;

        total_num = context.left;
        num = 0;

        KeInitializeEvent(&context.Event, NotificationEvent, false);

        context.stripes = alloc_patiently(NonPagedPool, sizeof(trim_context_stripe) * context.left);
        if (!context.stripes) {
            ERR("out of memory\n");
            return; // no need to go readonly, just skip TRIM
        }

        RtlZeroMemory(context.stripes, sizeof(trim_context_stripe) * context.left);
#endif

        le = Vcb->devices.Flink;
        while (le != &Vcb->devices) {
            device* dev = CONTAINING_RECORD(le, device, list_entry);

            if (dev->devobj && !dev->readonly && dev->trim && dev->num_trim_entries > 0) {
#ifdef DEBUG_TRIM_EMULATION
                trim_emulation(dev);
#else
                LIST_ENTRY* le2;
                trim_context_stripe* stripe = &context.stripes[num];
                DEVICE_DATA_SET_RANGE* ranges;
                ULONG datalen = (ULONG)sector_align(sizeof(DEVICE_MANAGE_DATA_SET_ATTRIBUTES), sizeof(uint64_t)) + (dev->num_trim_entries * sizeof(DEVICE_DATA_SET_RANGE)), i;
                PIO_STACK_LOCATION IrpSp;

                stripe->dmdsa = alloc_patiently(NonPagedPool, datalen); // nonpaged like any other SystemBuffer, as drivers can read it at DISPATCH_LEVEL
                if (!stripe->dmdsa) {
                    ERR("out of memory\n");
                    trim_not_sent(&context);
                    goto nextdev;
                }

                stripe->dmdsa->Size = sizeof(DEVICE_MANAGE_DATA_SET_ATTRIBUTES);
                stripe->dmdsa->Action = DeviceDsmAction_Trim;
                stripe->dmdsa->Flags = DEVICE_DSM_FLAG_TRIM_NOT_FS_ALLOCATED;
                stripe->dmdsa->ParameterBlockOffset = 0;
                stripe->dmdsa->ParameterBlockLength = 0;
                stripe->dmdsa->DataSetRangesOffset = (ULONG)sector_align(sizeof(DEVICE_MANAGE_DATA_SET_ATTRIBUTES), sizeof(uint64_t));
                stripe->dmdsa->DataSetRangesLength = dev->num_trim_entries * sizeof(DEVICE_DATA_SET_RANGE);

                ranges = (DEVICE_DATA_SET_RANGE*)((uint8_t*)stripe->dmdsa + stripe->dmdsa->DataSetRangesOffset);

                i = 0;

                le2 = dev->trim_list.Flink;
                while (le2 != &dev->trim_list) {
                    space* s = CONTAINING_RECORD(le2, space, list_entry);

                    ranges[i].StartingOffset = s->address;
                    ranges[i].LengthInBytes = s->size;
                    i++;

                    le2 = le2->Flink;
                }

                stripe->Irp = alloc_irp_patiently(dev->devobj->StackSize);

                if (!stripe->Irp) {
                    ERR("IoAllocateIrp failed\n");
                    trim_not_sent(&context);
                    goto nextdev;
                }

                IrpSp = IoGetNextIrpStackLocation(stripe->Irp);
                IrpSp->MajorFunction = IRP_MJ_DEVICE_CONTROL;
                IrpSp->FileObject = dev->fileobj;

                IrpSp->Parameters.DeviceIoControl.IoControlCode = IOCTL_STORAGE_MANAGE_DATA_SET_ATTRIBUTES;
                IrpSp->Parameters.DeviceIoControl.InputBufferLength = datalen;
                IrpSp->Parameters.DeviceIoControl.OutputBufferLength = 0;

                stripe->Irp->AssociatedIrp.SystemBuffer = stripe->dmdsa;
                stripe->Irp->Flags |= IRP_BUFFERED_IO;
                stripe->Irp->UserBuffer = NULL;
                stripe->Irp->UserIosb = &stripe->iosb;

                IoSetCompletionRoutine(stripe->Irp, trim_completion, &context, true, true, true);

                IoCallDriver(dev->devobj, stripe->Irp);

nextdev:
#endif
                while (!IsListEmpty(&dev->trim_list)) {
                    space* s = CONTAINING_RECORD(RemoveHeadList(&dev->trim_list), space, list_entry);
                    ExFreePool(s);
                }

                dev->num_trim_entries = 0;

#ifndef DEBUG_TRIM_EMULATION
                num++;
#endif
            }

            le = le->Flink;
        }

#ifndef DEBUG_TRIM_EMULATION
        KeWaitForSingleObject(&context.Event, Executive, KernelMode, false, NULL);

        for (num = 0; num < total_num; num++) {
            if (context.stripes[num].dmdsa)
                ExFreePool(context.stripes[num].dmdsa);

            if (context.stripes[num].Irp)
                IoFreeIrp(context.stripes[num].Irp);
        }

        ExFreePool(context.stripes);
#endif
    }
}

// Sends TRIMs for space that has been freed since the last time and is still free. This is done periodically
// by the flush thread rather than by every commit. Otherwise a program that keeps saving a file would wait
// for it each time, although most of the space freed by a commit is soon used again. Called after a commit
// with tree_lock held exclusively, so that nobody can allocate the space in the meantime.
static void trim_freed_space(device_extension* Vcb) {
    LIST_ENTRY* le;

    if (Vcb->num_untrimmed == 0)
        return;

    Vcb->num_untrimmed = 0;

    ExAcquireResourceSharedLite(&Vcb->chunk_lock, true);

    le = Vcb->chunks.Flink;
    while (le != &Vcb->chunks) {
        chunk* c = CONTAINING_RECORD(le, chunk, list_entry);
        LIST_ENTRY* le2;

        if (IsListEmpty(&c->untrimmed.list)) {
            le = le->Flink;
            continue;
        }

        acquire_chunk_lock(c, Vcb);

        for (le2 = c->untrimmed.list.Flink; le2 != &c->untrimmed.list; le2 = le2->Flink) {
            space* s = CONTAINING_RECORD(le2, space, list_entry);
            space* s2 = find_space(&c->space, s->address);

            while (s2 && s2->address < s->address + s->size) {
                uint64_t start = max(s->address, s2->address), end = min(s->address + s->size, s2->address + s2->size);

                if (start < end)
                    trim_chunk_range(c, start, end - start);

                s2 = next_space(&c->space, s2);
            }
        }

        clear_space_list(&c->untrimmed);

        release_chunk_lock(c, Vcb);

        le = le->Flink;
    }

    ExReleaseResourceLite(&Vcb->chunk_lock);

    send_trims(Vcb);
}

static NTSTATUS clean_space_cache(device_extension* Vcb) {
    NTSTATUS Status;
    LIST_ENTRY* le;
    chunk* c;

    TRACE("(%p)\n", Vcb);

    ExAcquireResourceSharedLite(&Vcb->chunk_lock, true);

    le = Vcb->chunks.Flink;
    while (le != &Vcb->chunks) {
        c = CONTAINING_RECORD(le, chunk, list_entry);

        if (c->space_changed) {
            acquire_chunk_lock(c, Vcb);

            if (c->space_changed) {
                Status = space_list_merge(&c->space,
                                          &c->deleting);
                if (!NT_SUCCESS(Status)) {
                    release_chunk_lock(c, Vcb);
                    ExReleaseResourceLite(&Vcb->chunk_lock);
                    return Status;
                }

                if (Vcb->trim && !Vcb->options.no_trim && !IsListEmpty(&c->deleting.list) &&
                    (!Vcb->options.no_barrier || !(c->chunk_item->type & BTRFS_BLOCK_GROUP_METADATA))) {
                    if (NT_SUCCESS(space_list_merge(&c->untrimmed, &c->deleting)))
                        Vcb->num_untrimmed++;
                }

                clear_space_list(&c->deleting);
            }

            c->space_changed = false;

            release_chunk_lock(c, Vcb);
        }

        le = le->Flink;
    }

    ExReleaseResourceLite(&Vcb->chunk_lock);

    send_trims(Vcb); // for dropped chunks, as their space could be given to new chunks straight away

    return STATUS_SUCCESS;
}

static bool trees_consistent(device_extension* Vcb) {
    ULONG maxsize = Vcb->superblock.nodesize - sizeof(struct btrfs_header);
    LIST_ENTRY* le;

    le = Vcb->dirty_trees.Flink;
    while (le != &Vcb->dirty_trees) {
        tree* t = CONTAINING_RECORD(le, tree, list_entry_dirty);

        if (t->write) {
            if (t->header.nritems == 0 && t->parent) {
#ifdef DEBUG_WRITE_LOOPS
                ERR("empty tree found, looping again\n");
#endif
                return false;
            }

            if (t->size > maxsize) {
#ifdef DEBUG_WRITE_LOOPS
                ERR("overlarge tree found (%u > %u), looping again\n", t->size, maxsize);
#endif
                return false;
            }

            if (!t->has_new_address) {
#ifdef DEBUG_WRITE_LOOPS
                ERR("tree found without new address, looping again\n");
#endif
                return false;
            }
        }

        le = le->Flink;
    }

    return true;
}

static NTSTATUS add_parents(device_extension* Vcb, PIRP Irp) {
    ULONG level;
    LIST_ENTRY* le;

    for (level = 0; level <= 255; level++) {
        bool nothing_found = true;

        TRACE("level = %lu\n", level);

        le = Vcb->dirty_trees.Flink;
        while (le != &Vcb->dirty_trees) {
            tree* t = CONTAINING_RECORD(le, tree, list_entry_dirty);

            if (t->write && t->header.level == level) {
                TRACE("tree %p: root = %I64x, level = %x, parent = %p\n", t, t->header.owner, t->header.level, t->parent);

                nothing_found = false;

                if (t->parent) {
                    if (!t->parent->write)
                        TRACE("adding tree %p (level %x)\n", t->parent, t->header.level);

                    set_tree_dirty(t->parent);
                } else if (t->root != Vcb->root_root && t->root != Vcb->chunk_root) {
                    struct btrfs_key searchkey;
                    traverse_ptr tp;
                    NTSTATUS Status;

                    searchkey.objectid = t->root->id;
                    searchkey.type = BTRFS_ROOT_ITEM_KEY;
                    searchkey.offset = 0xffffffffffffffff;

                    Status = find_item(Vcb, Vcb->root_root, &tp, &searchkey, false, Irp);
                    if (!NT_SUCCESS(Status)) {
                        ERR("error - find_item returned %08lx\n", Status);
                        return Status;
                    }

                    if (tp.item->key.objectid != searchkey.objectid || tp.item->key.type != searchkey.type) {
                        ERR("could not find ROOT_ITEM for tree %I64x\n", searchkey.objectid);
                        return STATUS_INTERNAL_ERROR;
                    }

                    if (tp.item->size < sizeof(struct btrfs_root_item)) { // if not full length, delete and create new entry
                        struct btrfs_root_item* ri = alloc_patiently(PagedPool, sizeof(struct btrfs_root_item));

                        if (!ri) {
                            ERR("out of memory\n");
                            return STATUS_INSUFFICIENT_RESOURCES;
                        }

                        RtlCopyMemory(ri, &t->root->root_item, sizeof(struct btrfs_root_item));

                        Status = delete_tree_item(Vcb, &tp);
                        if (!NT_SUCCESS(Status)) {
                            ERR("delete_tree_item returned %08lx\n", Status);
                            ExFreePool(ri);
                            return Status;
                        }

                        Status = insert_tree_item(Vcb, Vcb->root_root, tp.item->key.objectid, tp.item->key.type, tp.item->key.offset, ri, sizeof(struct btrfs_root_item), NULL, Irp);
                        if (!NT_SUCCESS(Status)) {
                            ERR("insert_tree_item returned %08lx\n", Status);
                            ExFreePool(ri);
                            return Status;
                        }
                    }

                    tree* t2 = tp.tree;
                    while (t2) {
                        set_tree_dirty(t2);

                        t2 = t2->parent;
                    }
                }
            }

            le = le->Flink;
        }

        if (nothing_found)
            break;
    }

    return STATUS_SUCCESS;
}

static void add_parents_to_cache(tree* t) {
    while (t->parent) {
        t = t->parent;
        set_tree_dirty(t);
    }
}

static NTSTATUS insert_tree_extent_skinny(device_extension* Vcb, uint8_t level,
                                          uint64_t root_id, chunk* c, uint64_t address,
                                          PIRP Irp) {
    NTSTATUS Status;
    EXTENT_ITEM_SKINNY_METADATA* eism;
    traverse_ptr insert_tp;

    eism = alloc_patiently(PagedPool, sizeof(EXTENT_ITEM_SKINNY_METADATA));
    if (!eism) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    eism->ei.refs = 1;
    eism->ei.generation = Vcb->superblock.generation;
    eism->ei.flags = BTRFS_EXTENT_FLAG_TREE_BLOCK;
    eism->eir.type = BTRFS_TREE_BLOCK_REF_KEY;
    eism->eir.offset = root_id;

    Status = insert_tree_item(Vcb, Vcb->extent_root, address, BTRFS_METADATA_ITEM_KEY, level, eism, sizeof(EXTENT_ITEM_SKINNY_METADATA), &insert_tp, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("insert_tree_item returned %08lx\n", Status);
        ExFreePool(eism);
        return Status;
    }

    acquire_chunk_lock(c, Vcb);

    Status = space_list_subtract(c, address, Vcb->superblock.nodesize, NULL);
    if (!NT_SUCCESS(Status)) {
        release_chunk_lock(c, Vcb);
        return Status;
    }

    release_chunk_lock(c, Vcb);

    add_parents_to_cache(insert_tp.tree);

    return STATUS_SUCCESS;
}

bool find_metadata_address_in_chunk(device_extension* Vcb, chunk* c, uint64_t* address) {
    space* s;

    TRACE("(%p, %I64x, %p)\n", Vcb, c->offset, address);

    if (Vcb->superblock.nodesize > c->chunk_item->length - c->used)
        return false;

    if (!c->cache_loaded) {
        NTSTATUS Status = load_cache_chunk(Vcb, c, NULL);

        if (!NT_SUCCESS(Status)) {
            ERR("load_cache_chunk returned %08lx\n", Status);
            return false;
        }
    }

    if (IsListEmpty(&c->space.list))
        return false;

    if (!c->last_alloc_set) {
        s = CONTAINING_RECORD(c->space.list.Blink, space, list_entry);

        c->last_alloc = s->address;
        c->last_alloc_set = true;
    }

    s = find_space(&c->space, c->last_alloc);

    if (s && s->address <= c->last_alloc && s->address + s->size >= c->last_alloc + Vcb->superblock.nodesize) {
        *address = c->last_alloc;
        c->last_alloc += Vcb->superblock.nodesize;
        return true;
    }

    s = find_space_of_size(&c->space, Vcb->superblock.nodesize);
    if (!s)
        return false;

    *address = s->address;
    c->last_alloc = s->address + Vcb->superblock.nodesize;

    return true;
}

static NTSTATUS insert_tree_extent(device_extension* Vcb, uint8_t level,
                                   uint64_t root_id, chunk* c, uint64_t* new_address,
                                   PIRP Irp) {
    NTSTATUS Status;
    uint64_t address;
    EXTENT_ITEM_TREE2* eit2;
    traverse_ptr insert_tp;

    TRACE("(%p, %x, %I64x, %p, %p, %p)\n", Vcb, level, root_id, c, new_address, Irp);

    if (!find_metadata_address_in_chunk(Vcb, c, &address))
        return STATUS_DISK_FULL;

    if (Vcb->superblock.incompat_flags & BTRFS_FEATURE_INCOMPAT_SKINNY_METADATA) {
        Status = insert_tree_extent_skinny(Vcb, level, root_id, c, address, Irp);

        if (NT_SUCCESS(Status))
            *new_address = address;

        return Status;
    }

    eit2 = alloc_patiently(PagedPool, sizeof(EXTENT_ITEM_TREE2));
    if (!eit2) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    eit2->extent_item.refs = 1;
    eit2->extent_item.generation = Vcb->superblock.generation;
    eit2->extent_item.flags = BTRFS_EXTENT_FLAG_TREE_BLOCK;
    eit2->tbi.level = level;
    eit2->eir.type = BTRFS_TREE_BLOCK_REF_KEY;
    eit2->eir.offset = root_id;

    Status = insert_tree_item(Vcb, Vcb->extent_root, address, BTRFS_EXTENT_ITEM_KEY, Vcb->superblock.nodesize, eit2, sizeof(EXTENT_ITEM_TREE2), &insert_tp, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("insert_tree_item returned %08lx\n", Status);
        ExFreePool(eit2);
        return Status;
    }

    acquire_chunk_lock(c, Vcb);

    Status = space_list_subtract(c, address, Vcb->superblock.nodesize, NULL);
    if (!NT_SUCCESS(Status)) {
        release_chunk_lock(c, Vcb);
        return Status;
    }

    release_chunk_lock(c, Vcb);

    add_parents_to_cache(insert_tp.tree);

    *new_address = address;

    return STATUS_SUCCESS;
}

NTSTATUS get_tree_new_address(device_extension* Vcb, tree* t, PIRP Irp) {
    NTSTATUS Status;
    chunk *origchunk = NULL, *c;
    LIST_ENTRY* le;
    uint64_t flags, addr;

    if (t->root->id == BTRFS_CHUNK_TREE_OBJECTID)
        flags = Vcb->system_flags;
    else
        flags = Vcb->metadata_flags;

    if (t->has_address) {
        origchunk = get_chunk_from_address(Vcb, t->header.bytenr);

        if (origchunk && !origchunk->readonly && !origchunk->reloc && origchunk->chunk_item->type == flags) {
            Status = insert_tree_extent(Vcb, t->header.level, t->root->id,
                                        origchunk, &addr, Irp);
            if (NT_SUCCESS(Status)) {
                t->new_address = addr;
                t->has_new_address = true;
                return STATUS_SUCCESS;
            } else if (Status != STATUS_DISK_FULL)
                return Status;
        }
    }

    ExAcquireResourceExclusiveLite(&Vcb->chunk_lock, true);

    le = Vcb->chunks.Flink;
    while (le != &Vcb->chunks) {
        c = CONTAINING_RECORD(le, chunk, list_entry);

        if (chunk_may_have_room(c, flags, Vcb->superblock.nodesize)) {
            acquire_chunk_lock(c, Vcb);

            if (c != origchunk && c->chunk_item->type == flags && (c->chunk_item->length - c->used) >= Vcb->superblock.nodesize) {
                Status = insert_tree_extent(Vcb, t->header.level, t->root->id,
                                            c, &addr, Irp);
                if (NT_SUCCESS(Status)) {
                    release_chunk_lock(c, Vcb);
                    ExReleaseResourceLite(&Vcb->chunk_lock);
                    t->new_address = addr;
                    t->has_new_address = true;
                    return STATUS_SUCCESS;
                } else if (Status != STATUS_DISK_FULL) {
                    release_chunk_lock(c, Vcb);
                    ExReleaseResourceLite(&Vcb->chunk_lock);
                    return Status;
                }
            }

            release_chunk_lock(c, Vcb);
        }

        le = le->Flink;
    }

    // allocate new chunk if necessary

    Status = alloc_chunk(Vcb, flags, &c, false);

    if (!NT_SUCCESS(Status)) {
        ERR("alloc_chunk returned %08lx\n", Status);
        ExReleaseResourceLite(&Vcb->chunk_lock);
        return Status;
    }

    acquire_chunk_lock(c, Vcb);

    if ((c->chunk_item->length - c->used) >= Vcb->superblock.nodesize) {
        Status = insert_tree_extent(Vcb, t->header.level, t->root->id, c,
                                    &addr, Irp);
        if (NT_SUCCESS(Status)) {
            release_chunk_lock(c, Vcb);
            ExReleaseResourceLite(&Vcb->chunk_lock);
            t->new_address = addr;
            t->has_new_address = true;
            return STATUS_SUCCESS;
        } else if (Status != STATUS_DISK_FULL) {
            release_chunk_lock(c, Vcb);
            ExReleaseResourceLite(&Vcb->chunk_lock);
            return Status;
        }
    }

    release_chunk_lock(c, Vcb);

    ExReleaseResourceLite(&Vcb->chunk_lock);

    ERR("couldn't find any metadata chunks with %x bytes free\n", Vcb->superblock.nodesize);

    return STATUS_DISK_FULL;
}

static NTSTATUS reduce_tree_extent(device_extension* Vcb, uint64_t address, tree* t,
                                   uint64_t parent_root, PIRP Irp) {
    NTSTATUS Status;
    uint64_t rc, root;

    TRACE("(%p, %I64x, %p)\n", Vcb, address, t);

    Status = get_extent_refcount(Vcb, address, Vcb->superblock.nodesize, &rc, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("get_extent_refcount returned %08lx\n", Status);
        return Status;
    }

    if (rc == 0) {
        ERR("error - refcount for extent %I64x was 0\n", address);
        return STATUS_INTERNAL_ERROR;
    }

    if (!t || t->parent)
        root = parent_root;
    else
        root = t->header.owner;

    Status = decrease_extent_refcount_tree(Vcb, address, root, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("decrease_extent_refcount_tree returned %08lx\n", Status);
        return Status;
    }

    if (rc == 1) {
        chunk* c = get_chunk_from_address(Vcb, address);

        if (c) {
            acquire_chunk_lock(c, Vcb);

            if (!c->cache_loaded) {
                Status = load_cache_chunk(Vcb, c, NULL);

                if (!NT_SUCCESS(Status)) {
                    ERR("load_cache_chunk returned %08lx\n", Status);
                    release_chunk_lock(c, Vcb);
                    return Status;
                }
            }

            c->used -= Vcb->superblock.nodesize;

            Status = space_list_add(c, address, Vcb->superblock.nodesize, NULL);
            if (!NT_SUCCESS(Status)) {
                release_chunk_lock(c, Vcb);
                return Status;
            }

            release_chunk_lock(c, Vcb);
        } else
            ERR("could not find chunk for address %I64x\n", address);
    }

    return STATUS_SUCCESS;
}

static NTSTATUS add_changed_extent_ref_edr(changed_extent* ce, struct btrfs_extent_data_ref* edr, bool old) {
    LIST_ENTRY *le2, *list;
    changed_extent_ref* cer;

    list = old ? &ce->old_refs : &ce->refs;

    le2 = list->Flink;
    while (le2 != list) {
        cer = CONTAINING_RECORD(le2, changed_extent_ref, list_entry);

        if (cer->type == BTRFS_EXTENT_DATA_REF_KEY && cer->edr.root == edr->root && cer->edr.objectid == edr->objectid && cer->edr.offset == edr->offset) {
            cer->edr.count += edr->count;
            goto end;
        }

        le2 = le2->Flink;
    }

    cer = alloc_patiently(PagedPool, sizeof(changed_extent_ref));
    if (!cer) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    cer->type = BTRFS_EXTENT_DATA_REF_KEY;
    RtlCopyMemory(&cer->edr, edr, sizeof(struct btrfs_extent_data_ref));
    InsertTailList(list, &cer->list_entry);

end:
    if (old)
        ce->old_count += edr->count;
    else
        ce->count += edr->count;

    return STATUS_SUCCESS;
}

static NTSTATUS add_changed_extent_ref_sdr(changed_extent* ce, uint64_t offset,
                                           uint32_t count, bool old) {
    LIST_ENTRY *le2, *list;
    changed_extent_ref* cer;

    list = old ? &ce->old_refs : &ce->refs;

    le2 = list->Flink;
    while (le2 != list) {
        cer = CONTAINING_RECORD(le2, changed_extent_ref, list_entry);

        if (cer->type == BTRFS_SHARED_DATA_REF_KEY && cer->offset == offset) {
            cer->sdr.count += count;
            goto end;
        }

        le2 = le2->Flink;
    }

    cer = alloc_patiently(PagedPool, sizeof(changed_extent_ref));
    if (!cer) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    cer->type = BTRFS_SHARED_DATA_REF_KEY;
    cer->offset = offset;
    cer->sdr.count = count;

    InsertTailList(list, &cer->list_entry);

end:
    if (old)
        ce->old_count += count;
    else
        ce->count += count;

    return STATUS_SUCCESS;
}

static bool shared_tree_is_unique(device_extension* Vcb, tree* t, PIRP Irp) {
    struct btrfs_key searchkey;
    traverse_ptr tp;
    NTSTATUS Status;

    if (!t->updated_extents && t->has_address) {
        Status = update_tree_extents(Vcb, t, Irp);
        if (!NT_SUCCESS(Status)) {
            ERR("update_tree_extents returned %08lx\n", Status);
            return false;
        }
    }

    searchkey.objectid = t->header.bytenr;
    searchkey.type = Vcb->superblock.incompat_flags & BTRFS_FEATURE_INCOMPAT_SKINNY_METADATA ? BTRFS_METADATA_ITEM_KEY : BTRFS_EXTENT_ITEM_KEY;
    searchkey.offset = 0xffffffffffffffff;

    Status = find_item(Vcb, Vcb->extent_root, &tp, &searchkey, false, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("error - find_item returned %08lx\n", Status);
        return false;
    }

    if (tp.item->key.objectid == t->header.bytenr && (tp.item->key.type == BTRFS_METADATA_ITEM_KEY || tp.item->key.type == BTRFS_EXTENT_ITEM_KEY))
        return false;
    else
        return true;
}

static NTSTATUS update_tree_extents(device_extension* Vcb, tree* t, PIRP Irp) {
    NTSTATUS Status;
    uint64_t rc, flags;

    Status = get_extent_refcount(Vcb, t->header.bytenr, Vcb->superblock.nodesize, &rc, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("get_extent_refcount returned %08lx\n", Status);
        return Status;
    }

    Status = get_extent_flags(Vcb, t->header.bytenr, &flags, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("get_extent_flags returned %08lx\n", Status);
        return Status;
    }

    if (rc == 0) {
        ERR("refcount for extent %I64x was 0\n", t->header.bytenr);
        return STATUS_INTERNAL_ERROR;
    }

    if (flags & BTRFS_BLOCK_FLAG_FULL_BACKREF || t->header.flags & BTRFS_HEADER_FLAG_RELOC || !(t->header.flags & BTRFS_BACKREF_REV_MASK)) {
        bool unique = rc > 1 ? false : (t->parent ? shared_tree_is_unique(Vcb, t->parent, Irp) : false);
        bool disposed = false;
        uint64_t offset;

        if (t->header.level == 0) {
            LIST_ENTRY* le;

            le = t->itemlist.Flink;
            while (le != &t->itemlist) {
                tree_data* td = CONTAINING_RECORD(le, tree_data, list_entry);

                if (!td->inserted && td->key.type == BTRFS_EXTENT_DATA_KEY && td->size >= sizeof(struct btrfs_file_extent_item)) {
                    struct btrfs_file_extent_item* ed = (struct btrfs_file_extent_item*)td->data;

                    if (ed->type == BTRFS_FILE_EXTENT_REG || ed->type == BTRFS_FILE_EXTENT_PREALLOC) {
                        if (ed->disk_num_bytes > 0) {
                            struct btrfs_extent_data_ref edr;
                            changed_extent* ce = NULL;
                            chunk* c = get_chunk_from_address(Vcb, ed->disk_bytenr);

                            if (c) {
                                LIST_ENTRY* le2;

                                le2 = c->changed_extents.Flink;
                                while (le2 != &c->changed_extents) {
                                    changed_extent* ce2 = CONTAINING_RECORD(le2, changed_extent, list_entry);

                                    if (ce2->address == ed->disk_bytenr) {
                                        ce = ce2;
                                        break;
                                    }

                                    le2 = le2->Flink;
                                }
                            }

                            edr.root = t->root->id;
                            edr.objectid = td->key.objectid;
                            edr.offset = td->key.offset - ed->offset;
                            edr.count = 1;

                            if (ce) {
                                Status = add_changed_extent_ref_edr(ce, &edr, true);
                                if (!NT_SUCCESS(Status)) {
                                    ERR("add_changed_extent_ref_edr returned %08lx\n", Status);
                                    return Status;
                                }

                                Status = add_changed_extent_ref_edr(ce, &edr, false);
                                if (!NT_SUCCESS(Status)) {
                                    ERR("add_changed_extent_ref_edr returned %08lx\n", Status);
                                    return Status;
                                }
                            }

                            Status = increase_extent_refcount_data(Vcb, ed->disk_bytenr, ed->disk_num_bytes,
                                                                   edr.root, edr.objectid, edr.offset,
                                                                   edr.count, Irp);
                            if (!NT_SUCCESS(Status)) {
                                ERR("increase_extent_refcount_data returned %08lx\n", Status);
                                return Status;
                            }

                            if ((flags & BTRFS_BLOCK_FLAG_FULL_BACKREF && unique) || !(t->header.flags & BTRFS_BACKREF_REV_MASK)) {
                                uint32_t sdrrc;

                                Status = find_extent_shared_data_refcount(Vcb, ed->disk_bytenr, t->header.bytenr, &sdrrc, Irp);
                                if (!NT_SUCCESS(Status)) {
                                    ERR("find_extent_shared_data_refcount returned %08lx\n", Status);
                                    return Status;
                                }

                                if (sdrrc > 0) {
                                    Status = decrease_extent_refcount_shared_data(Vcb, ed->disk_bytenr,
                                                                                  ed->disk_num_bytes,
                                                                                  t->header.bytenr, 1,
                                                                                  ce ? ce->superseded : false,
                                                                                  Irp);
                                    if (!NT_SUCCESS(Status)) {
                                        ERR("decrease_extent_refcount_shared_data returned %08lx\n", Status);
                                        return Status;
                                    }

                                    if (ce) {
                                        LIST_ENTRY* le2;

                                        // The shared ref is gone from the extent item, so adjust the counts
                                        // whether or not it has an entry in the lists. ce->count and
                                        // ce->old_count were initialized from the item's refs.
                                        ce->count--;
                                        ce->old_count--;

                                        le2 = ce->refs.Flink;
                                        while (le2 != &ce->refs) {
                                            changed_extent_ref* cer = CONTAINING_RECORD(le2, changed_extent_ref, list_entry);

                                            if (cer->type == BTRFS_SHARED_DATA_REF_KEY && cer->offset == t->header.bytenr) {
                                                cer->sdr.count--;
                                                break;
                                            }

                                            le2 = le2->Flink;
                                        }

                                        le2 = ce->old_refs.Flink;
                                        while (le2 != &ce->old_refs) {
                                            changed_extent_ref* cer = CONTAINING_RECORD(le2, changed_extent_ref, list_entry);

                                            if (cer->type == BTRFS_SHARED_DATA_REF_KEY && cer->offset == t->header.bytenr) {

                                                if (cer->sdr.count > 1)
                                                    cer->sdr.count--;
                                                else {
                                                    RemoveEntryList(&cer->list_entry);
                                                    ExFreePool(cer);
                                                }

                                                break;
                                            }

                                            le2 = le2->Flink;
                                        }
                                    }
                                }
                            }

                            // FIXME - clear shared flag if unique?
                        }
                    }
                }

                le = le->Flink;
            }
        } else {
            LIST_ENTRY* le;

            le = t->itemlist.Flink;
            while (le != &t->itemlist) {
                tree_data* td = CONTAINING_RECORD(le, tree_data, list_entry);

                if (!td->inserted) {
                    Status = increase_extent_refcount_tree(Vcb, td->treeholder.address,
                                                           t->root->id, &td->key,
                                                           t->header.level - 1, Irp);
                    if (!NT_SUCCESS(Status)) {
                        ERR("increase_extent_refcount_tree returned %08lx\n", Status);
                        return Status;
                    }

                    if (unique || !(t->header.flags & BTRFS_BACKREF_REV_MASK)) {
                        uint64_t sbrrc;

                        Status = find_extent_shared_tree_refcount(Vcb, td->treeholder.address, t->header.bytenr, &sbrrc, Irp);
                        if (!NT_SUCCESS(Status)) {
                            ERR("find_extent_shared_tree_refcount returned %08lx\n", Status);
                            return Status;
                        }

                        if (sbrrc > 0) {
                            Status = decrease_extent_refcount_shared_block(Vcb, td->treeholder.address,
                                                                           t->header.bytenr, Irp);
                            if (!NT_SUCCESS(Status)) {
                                ERR("decrease_extent_refcount_shared_block returned %08lx\n", Status);
                                return Status;
                            }
                        }
                    }

                    // FIXME - clear shared flag if unique?
                }

                le = le->Flink;
            }
        }

        if (unique) {
            uint64_t sbrrc;

            Status = find_extent_shared_tree_refcount(Vcb, t->header.bytenr, t->parent->header.bytenr, &sbrrc, Irp);
            if (!NT_SUCCESS(Status)) {
                ERR("find_extent_shared_tree_refcount returned %08lx\n", Status);
                return Status;
            }

            if (sbrrc == 1) {
                Status = decrease_extent_refcount_shared_block(Vcb, t->header.bytenr,
                                                               t->parent->header.bytenr,
                                                               Irp);
                if (!NT_SUCCESS(Status)) {
                    ERR("decrease_extent_refcount_shared_block returned %08lx\n", Status);
                    return Status;
                }
            } else if (sbrrc == 0 && t->header.owner != t->root->id) {
                Status = reduce_tree_extent(Vcb, t->header.bytenr, t, t->root->id,
                                            Irp);

                if (!NT_SUCCESS(Status)) {
                    ERR("reduce_tree_extent returned %08lx\n", Status);
                    return Status;
                }

                disposed = true;
            }
        }

        if (!disposed) {
            if (t->parent)
                offset = t->parent->header.owner;
            else
                offset = t->header.owner;

            Status = increase_extent_refcount_tree(Vcb, t->header.bytenr, offset,
                                                   t->parent ? &t->paritem->key : NULL,
                                                   t->header.level, Irp);
            if (!NT_SUCCESS(Status)) {
                ERR("increase_extent_refcount returned %08lx\n", Status);
                return Status;
            }
        }

        // FIXME - clear shared flag if unique?

        t->header.flags &= ~BTRFS_HEADER_FLAG_RELOC;
    }

    if (rc > 1 || t->header.owner == t->root->id) {
        Status = reduce_tree_extent(Vcb, t->header.bytenr, t, t->parent ? t->parent->header.owner : t->header.owner,
                                    Irp);

        if (!NT_SUCCESS(Status)) {
            ERR("reduce_tree_extent returned %08lx\n", Status);
            return Status;
        }
    }

    t->has_address = false;

    if ((rc > 1 || t->header.owner != t->root->id) && !(flags & BTRFS_BLOCK_FLAG_FULL_BACKREF)) {
        if (t->header.owner == t->root->id) {
            flags |= BTRFS_BLOCK_FLAG_FULL_BACKREF;

            Status = update_extent_flags(Vcb, t->header.bytenr, flags, Irp);
            if (!NT_SUCCESS(Status)) {
                ERR("update_extent_flags returned %08lx\n", Status);
                return Status;
            }
        }

        if (t->header.level > 0) {
            LIST_ENTRY* le;

            le = t->itemlist.Flink;
            while (le != &t->itemlist) {
                tree_data* td = CONTAINING_RECORD(le, tree_data, list_entry);

                if (!td->inserted) {
                    if (t->header.owner == t->root->id) {
                        Status = increase_extent_refcount_shared_block(Vcb, td->treeholder.address,
                                                                       t->header.bytenr, &td->key,
                                                                       t->header.level - 1, Irp);
                        if (!NT_SUCCESS(Status)) {
                            ERR("increase_extent_refcount_shared_block returned %08lx\n", Status);
                            return Status;
                        }
                    } else {
                        Status = increase_extent_refcount_tree(Vcb, td->treeholder.address,
                                                               t->root->id, &td->key,
                                                               t->header.level - 1, Irp);
                        if (!NT_SUCCESS(Status)) {
                            ERR("increase_extent_refcount_tree returned %08lx\n", Status);
                            return Status;
                        }
                    }
                }

                le = le->Flink;
            }
        } else {
            LIST_ENTRY* le;

            le = t->itemlist.Flink;
            while (le != &t->itemlist) {
                tree_data* td = CONTAINING_RECORD(le, tree_data, list_entry);

                if (!td->inserted && td->key.type == BTRFS_EXTENT_DATA_KEY && td->size >= sizeof(struct btrfs_file_extent_item)) {
                    struct btrfs_file_extent_item* ed = (struct btrfs_file_extent_item*)td->data;

                    if (ed->type == BTRFS_FILE_EXTENT_REG || ed->type == BTRFS_FILE_EXTENT_PREALLOC) {
                        if (ed->disk_num_bytes > 0) {
                            changed_extent* ce = NULL;
                            chunk* c = get_chunk_from_address(Vcb, ed->disk_bytenr);

                            if (c) {
                                LIST_ENTRY* le2;

                                le2 = c->changed_extents.Flink;
                                while (le2 != &c->changed_extents) {
                                    changed_extent* ce2 = CONTAINING_RECORD(le2, changed_extent, list_entry);

                                    if (ce2->address == ed->disk_bytenr) {
                                        ce = ce2;
                                        break;
                                    }

                                    le2 = le2->Flink;
                                }
                            }

                            if (t->header.owner == t->root->id) {
                                if (ce) {
                                    Status = add_changed_extent_ref_sdr(ce, t->header.bytenr, 1, true);
                                    if (!NT_SUCCESS(Status)) {
                                        ERR("add_changed_extent_ref_edr returned %08lx\n", Status);
                                        return Status;
                                    }

                                    Status = add_changed_extent_ref_sdr(ce, t->header.bytenr, 1, false);
                                    if (!NT_SUCCESS(Status)) {
                                        ERR("add_changed_extent_ref_edr returned %08lx\n", Status);
                                        return Status;
                                    }
                                }

                                Status = increase_extent_refcount_shared_data(Vcb, ed->disk_bytenr,
                                                                              ed->disk_num_bytes, t->header.bytenr,
                                                                              1, Irp);
                                if (!NT_SUCCESS(Status)) {
                                    ERR("increase_extent_refcount_shared_data returned %08lx\n", Status);
                                    return Status;
                                }
                            } else {
                                struct btrfs_extent_data_ref edr;

                                edr.root = t->root->id;
                                edr.objectid = td->key.objectid;
                                edr.offset = td->key.offset - ed->offset;
                                edr.count = 1;

                                if (ce) {
                                    Status = add_changed_extent_ref_edr(ce, &edr, true);
                                    if (!NT_SUCCESS(Status)) {
                                        ERR("add_changed_extent_ref_edr returned %08lx\n", Status);
                                        return Status;
                                    }

                                    Status = add_changed_extent_ref_edr(ce, &edr, false);
                                    if (!NT_SUCCESS(Status)) {
                                        ERR("add_changed_extent_ref_edr returned %08lx\n", Status);
                                        return Status;
                                    }
                                }

                                Status = increase_extent_refcount_data(Vcb, ed->disk_bytenr, ed->disk_num_bytes,
                                                                       edr.root, edr.objectid, edr.offset,
                                                                       edr.count, Irp);
                                if (!NT_SUCCESS(Status)) {
                                    ERR("increase_extent_refcount_data returned %08lx\n", Status);
                                    return Status;
                                }
                            }

                        }
                    }
                }

                le = le->Flink;
            }
        }
    }

    t->updated_extents = true;
    t->header.owner = t->root->id;

    return STATUS_SUCCESS;
}

static NTSTATUS allocate_tree_extents(device_extension* Vcb, PIRP Irp) {
    LIST_ENTRY* le;
    NTSTATUS Status;
    bool changed = false;
    uint8_t max_level = 0, level;

    TRACE("(%p)\n", Vcb);

    le = Vcb->dirty_trees.Flink;
    while (le != &Vcb->dirty_trees) {
        tree* t = CONTAINING_RECORD(le, tree, list_entry_dirty);

        if (t->write && !t->has_new_address) {
            chunk* c;

            if (t->has_address) {
                c = get_chunk_from_address(Vcb, t->header.bytenr);

                if (c) {
                    if (!c->cache_loaded) {
                        acquire_chunk_lock(c, Vcb);

                        if (!c->cache_loaded) {
                            Status = load_cache_chunk(Vcb, c, NULL);

                            if (!NT_SUCCESS(Status)) {
                                ERR("load_cache_chunk returned %08lx\n", Status);
                                release_chunk_lock(c, Vcb);
                                return Status;
                            }
                        }

                        release_chunk_lock(c, Vcb);
                    }
                }
            }

            Status = get_tree_new_address(Vcb, t, Irp);
            if (!NT_SUCCESS(Status)) {
                ERR("get_tree_new_address returned %08lx\n", Status);
                return Status;
            }

            TRACE("allocated extent %I64x\n", t->new_address);

            c = get_chunk_from_address(Vcb, t->new_address);

            if (c)
                c->used += Vcb->superblock.nodesize;
            else {
                ERR("could not find chunk for address %I64x\n", t->new_address);
                return STATUS_INTERNAL_ERROR;
            }

            changed = true;

            if (t->header.level > max_level)
                max_level = t->header.level;
        }

        le = le->Flink;
    }

    if (!changed)
        return STATUS_SUCCESS;

    level = max_level;
    do {
        le = Vcb->dirty_trees.Flink;
        while (le != &Vcb->dirty_trees) {
            tree* t = CONTAINING_RECORD(le, tree, list_entry_dirty);

            if (t->write && !t->updated_extents && t->has_address && t->header.level == level) {
                Status = update_tree_extents(Vcb, t, Irp);
                if (!NT_SUCCESS(Status)) {
                    ERR("update_tree_extents returned %08lx\n", Status);
                    return Status;
                }
            }

            le = le->Flink;
        }

        if (level == 0)
            break;

        level--;
    } while (true);

    return STATUS_SUCCESS;
}

static NTSTATUS update_root_root(device_extension* Vcb, bool no_cache, PIRP Irp) {
    LIST_ENTRY* le;
    NTSTATUS Status;

    TRACE("(%p)\n", Vcb);

    le = Vcb->dirty_trees.Flink;
    while (le != &Vcb->dirty_trees) {
        tree* t = CONTAINING_RECORD(le, tree, list_entry_dirty);

        if (t->write && !t->parent) {
            if (t->root != Vcb->root_root && t->root != Vcb->chunk_root) {
                struct btrfs_key searchkey;
                traverse_ptr tp;

                searchkey.objectid = t->root->id;
                searchkey.type = BTRFS_ROOT_ITEM_KEY;
                searchkey.offset = 0xffffffffffffffff;

                Status = find_item(Vcb, Vcb->root_root, &tp, &searchkey, false, Irp);
                if (!NT_SUCCESS(Status)) {
                    ERR("error - find_item returned %08lx\n", Status);
                    return Status;
                }

                if (tp.item->key.objectid != searchkey.objectid || tp.item->key.type != searchkey.type) {
                    ERR("could not find ROOT_ITEM for tree %I64x\n", searchkey.objectid);
                    return STATUS_INTERNAL_ERROR;
                }

                TRACE("updating the address for root %I64x to %I64x\n", searchkey.objectid, t->new_address);

                t->root->root_item.bytenr = t->new_address;
                t->root->root_item.level = t->header.level;
                t->root->root_item.generation = Vcb->superblock.generation;
                t->root->root_item.generation_v2 = Vcb->superblock.generation;

                // item is guaranteed to be at least sizeof(struct btrfs_root_item), due to add_parents

                RtlCopyMemory(tp.item->data, &t->root->root_item, sizeof(struct btrfs_root_item));
            }

            t->root->treeholder.address = t->new_address;
            t->root->treeholder.generation = Vcb->superblock.generation;
        }

        le = le->Flink;
    }

    if (!no_cache && !(Vcb->superblock.compat_ro_flags & BTRFS_FEATURE_COMPAT_RO_FREE_SPACE_TREE)) {
        ExAcquireResourceSharedLite(&Vcb->chunk_lock, true);
        Status = update_chunk_caches(Vcb, Irp);
        ExReleaseResourceLite(&Vcb->chunk_lock);

        if (!NT_SUCCESS(Status)) {
            ERR("update_chunk_caches returned %08lx\n", Status);
            return Status;
        }
    }

    return STATUS_SUCCESS;
}

// Checks whether the data that wtc wrote to c can be read back. Returns the error of a failed write if
// there's no other copy or parity to make up for it. wtc->stripes has an entry for each of the chunk's
// stripes, in order (see write_data).
NTSTATUS check_write(device_extension* Vcb, chunk* c, write_data_context* wtc) {
    NTSTATUS Status = STATUS_SUCCESS, group_status = STATUS_SUCCESS, error = STATUS_SUCCESS;
    uint16_t copies, i = 0, failed = 0, allowed = 0;
    bool group_ok = false;
    LIST_ENTRY* le;

    if (c->chunk_item->type & BTRFS_BLOCK_GROUP_RAID5)
        allowed = 1;
    else if (c->chunk_item->type & BTRFS_BLOCK_GROUP_RAID6)
        allowed = 2;

    // number of adjacent stripes with the same contents
    if (allowed > 0 || c->chunk_item->type & BTRFS_BLOCK_GROUP_RAID0)
        copies = 1;
    else if (c->chunk_item->type & BTRFS_BLOCK_GROUP_RAID10)
        copies = max(c->chunk_item->sub_stripes, 1);
    else
        copies = c->chunk_item->num_stripes;

    le = wtc->stripes.Flink;
    while (le != &wtc->stripes) {
        write_data_stripe* stripe = CONTAINING_RECORD(le, write_data_stripe, list_entry);

        if (i % copies == 0) {
            group_ok = false;
            group_status = STATUS_SUCCESS;
        }

        if (stripe->status == WriteDataStatus_Error) {
            stripe->iosb.Status = repeat_if_no_memory(stripe->device, stripe->Irp, IRP_MJ_WRITE, 0, stripe->address,
                                                      stripe->length, stripe->iosb.Status);
        }

        if (stripe->status == WriteDataStatus_Ignore) {
            if (allowed > 0 && !c->devices[i]->devobj)
                failed++;
        } else if (NT_SUCCESS(stripe->iosb.Status))
            group_ok = true;
        else {
            log_device_error(Vcb, stripe->device, BTRFS_DEV_STAT_WRITE_ERRS);
            group_status = error = stripe->iosb.Status;
            failed++;
        }

        i++;

        if (allowed == 0 && i % copies == 0 && !group_ok && !NT_SUCCESS(group_status))
            Status = group_status;

        le = le->Flink;
    }

    // the missing devices can come after the ones that failed, so we only know this now
    if (allowed > 0 && failed > allowed)
        Status = error;

    return Status;
}

#define MAX_JOINED_WRITE 0x400000

// Merges tw with the writes following it that are contiguous on disk. The list is sorted by address. This way
// each block is only copied once. If we're out of memory leave them as they are, which only means more
// writes.
static void join_tree_writes(LIST_ENTRY* tree_writes, tree_write* tw, bool no_free) {
    uint32_t length = tw->length, done;
    LIST_ENTRY* le;
    uint8_t* data;

    for (le = tw->list_entry.Flink; le != tree_writes; le = le->Flink) {
        tree_write* next = CONTAINING_RECORD(le, tree_write, list_entry);

        if (next->address != tw->address + length || next->address >= tw->c->offset + tw->c->chunk_item->length ||
            length + next->length > MAX_JOINED_WRITE)
            break;

        length += next->length;
    }

    if (length == tw->length)
        return;

    data = ExAllocatePoolWithTag(NonPagedPool, length, ALLOC_TAG);
    if (!data)
        return;

    RtlCopyMemory(data, tw->data, tw->length);

    if (!no_free || tw->allocated)
        ExFreePool(tw->data);

    for (done = tw->length; done < length;) {
        tree_write* next = CONTAINING_RECORD(tw->list_entry.Flink, tree_write, list_entry);

        RtlCopyMemory(data + done, next->data, next->length);
        done += next->length;

        if (!no_free || next->allocated)
            ExFreePool(next->data);

        RemoveEntryList(&next->list_entry);
        ExFreePool(next);
    }

    tw->data = data;
    tw->length = length;
    tw->allocated = true;
}

NTSTATUS do_tree_writes(device_extension* Vcb, LIST_ENTRY* tree_writes, bool no_free) {
    chunk* c;
    LIST_ENTRY* le;
    tree_write* tw;
    NTSTATUS Status;
    ULONG i, num_bits;
    write_data_context* wtc;
    ULONG bit_num = 0;
    bool raid56 = false;

    for (le = tree_writes->Flink; le != tree_writes; le = le->Flink) {
        tw = CONTAINING_RECORD(le, tree_write, list_entry);

        tw->c = c = get_chunk_from_address(Vcb, tw->address);

        if (c->chunk_item->type & (BTRFS_BLOCK_GROUP_RAID5 | BTRFS_BLOCK_GROUP_RAID6))
            raid56 = true;

        join_tree_writes(tree_writes, tw, no_free);
    }

    le = tree_writes->Flink;
    while (le != tree_writes) {
        tw = CONTAINING_RECORD(le, tree_write, list_entry);

        add_stat(&Vcb->stats.MetaDataWrites, 1);
        add_stat(&Vcb->stats.MetaDataWriteBytes, tw->length);
        add_stat(&Vcb->stats.MetaDataDiskWrites, 1);

        le = le->Flink;
    }

    num_bits = 0;

    le = tree_writes->Flink;
    while (le != tree_writes) {
        tw = CONTAINING_RECORD(le, tree_write, list_entry);

        num_bits++;

        le = le->Flink;
    }

    wtc = alloc_patiently(NonPagedPool, sizeof(write_data_context) * num_bits);
    if (!wtc) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    le = tree_writes->Flink;

    while (le != tree_writes) {
        tw = CONTAINING_RECORD(le, tree_write, list_entry);

        TRACE("address: %I64x, size: %x\n", tw->address, tw->length);

        KeInitializeEvent(&wtc[bit_num].Event, NotificationEvent, false);
        InitializeListHead(&wtc[bit_num].stripes);
        wtc[bit_num].need_wait = false;
        wtc[bit_num].stripes_left = 0;
        wtc[bit_num].when_done = NULL;
        wtc[bit_num].parity1 = wtc[bit_num].parity2 = wtc[bit_num].scratch = NULL;
        wtc[bit_num].mdl = wtc[bit_num].parity1_mdl = wtc[bit_num].parity2_mdl = NULL;

        Status = write_data(Vcb, tw->address, tw->data, tw->length, &wtc[bit_num], NULL, NULL, false, 0, HighPagePriority);
        if (!NT_SUCCESS(Status)) {
            ERR("write_data returned %08lx\n", Status);

            // only the contexts up to this one have been initialized
            for (i = 0; i <= bit_num; i++) {
                free_write_data_stripes(&wtc[i]);
            }
            ExFreePool(wtc);

            return Status;
        }

        bit_num++;

        le = le->Flink;
    }

    for (i = 0; i < num_bits; i++) {
        if (wtc[i].stripes.Flink != &wtc[i].stripes) {
            // launch writes and wait
            le = wtc[i].stripes.Flink;
            while (le != &wtc[i].stripes) {
                write_data_stripe* stripe = CONTAINING_RECORD(le, write_data_stripe, list_entry);

                if (stripe->status != WriteDataStatus_Ignore) {
                    wtc[i].need_wait = true;
                    call_device(stripe->device, stripe->Irp);
                }

                le = le->Flink;
            }
        }
    }

    for (i = 0; i < num_bits; i++) {
        if (wtc[i].need_wait)
            KeWaitForSingleObject(&wtc[i].Event, Executive, KernelMode, false, NULL);
    }

    Status = STATUS_SUCCESS;
    le = tree_writes->Flink;

    for (i = 0; i < num_bits; i++) {
        NTSTATUS Status2;

        tw = CONTAINING_RECORD(le, tree_write, list_entry);

        Status2 = check_write(Vcb, tw->c, &wtc[i]);
        if (!NT_SUCCESS(Status2)) {
            ERR("writing trees at %I64x (%x bytes) returned %08lx\n", tw->address, tw->length, Status2);
            Status = Status2;
        }

        free_write_data_stripes(&wtc[i]);

        le = le->Flink;
    }

    ExFreePool(wtc);

    // the superblock mustn't point to a tree that hasn't been written
    if (!NT_SUCCESS(Status))
        return Status;

    if (raid56) {
        c = NULL;

        le = tree_writes->Flink;
        while (le != tree_writes) {
            tw = CONTAINING_RECORD(le, tree_write, list_entry);

            if (tw->c != c) {
                c = tw->c;

                ExAcquireResourceExclusiveLite(&c->partial_stripes_lock, true);

                while (!IsListEmpty(&c->partial_stripes)) {
                    partial_stripe* ps = CONTAINING_RECORD(RemoveHeadList(&c->partial_stripes), partial_stripe, list_entry);

                    Status = flush_partial_stripe(Vcb, c, ps);

                    if (ps->bmparr)
                        ExFreePool(ps->bmparr);

                    ExFreePool(ps);

                    if (!NT_SUCCESS(Status)) {
                        ERR("flush_partial_stripe returned %08lx\n", Status);
                        ExReleaseResourceLite(&c->partial_stripes_lock);
                        return Status;
                    }
                }

                ExReleaseResourceLite(&c->partial_stripes_lock);
            }

            le = le->Flink;
        }
    }

    return STATUS_SUCCESS;
}

void calc_tree_checksum(device_extension* Vcb, struct btrfs_header* th) {
    switch (Vcb->superblock.csum_type) {
        case BTRFS_CSUM_TYPE_CRC32:
            *((uint32_t*)th) = ~calc_crc32c(0xffffffff, (uint8_t*)&th->fsid, Vcb->superblock.nodesize - sizeof(th->csum));
        break;

        case BTRFS_CSUM_TYPE_XXHASH:
            *((uint64_t*)th) = XXH64((uint8_t*)&th->fsid, Vcb->superblock.nodesize - sizeof(th->csum), 0);
        break;

        case BTRFS_CSUM_TYPE_SHA256:
            calc_sha256((uint8_t*)th, &th->fsid, Vcb->superblock.nodesize - sizeof(th->csum));
        break;

        case BTRFS_CSUM_TYPE_BLAKE2:
            blake2b((uint8_t*)th, BLAKE2_HASH_SIZE, &th->fsid, Vcb->superblock.nodesize - sizeof(th->csum));
        break;
    }
}

static NTSTATUS write_trees(device_extension* Vcb, PIRP Irp) {
    ULONG level;
    uint8_t *data, *body;
    NTSTATUS Status;
    LIST_ENTRY* le;
    LIST_ENTRY tree_writes;
    tree_write* tw;

    TRACE("(%p)\n", Vcb);

    InitializeListHead(&tree_writes);

    for (level = 0; level <= 255; level++) {
        bool nothing_found = true;

        TRACE("level = %lu\n", level);

        le = Vcb->dirty_trees.Flink;
        while (le != &Vcb->dirty_trees) {
            tree* t = CONTAINING_RECORD(le, tree, list_entry_dirty);

            if (t->write && t->header.level == level) {
                struct btrfs_key firstitem = {0, 0, 0}, searchkey; // an empty tree has none
                LIST_ENTRY* le2;
                traverse_ptr tp;

                if (!t->has_new_address) {
                    ERR("error - tried to write tree with no new address\n");
                    return STATUS_INTERNAL_ERROR;
                }

                le2 = t->itemlist.Flink;
                while (le2 != &t->itemlist) {
                    tree_data* td = CONTAINING_RECORD(le2, tree_data, list_entry);
                    if (!td->ignore) {
                        firstitem = td->key;
                        break;
                    }
                    le2 = le2->Flink;
                }

                if (t->parent) {
                    t->paritem->key = firstitem;
                    t->paritem->treeholder.address = t->new_address;
                    t->paritem->treeholder.generation = Vcb->superblock.generation;
                }

                if (!(Vcb->superblock.incompat_flags & BTRFS_FEATURE_INCOMPAT_SKINNY_METADATA)) {
                    struct btrfs_extent_item* ei;
                    struct btrfs_tree_block_info* tbi;

                    searchkey.objectid = t->new_address;
                    searchkey.type = BTRFS_EXTENT_ITEM_KEY;
                    searchkey.offset = Vcb->superblock.nodesize;

                    Status = find_item(Vcb, Vcb->extent_root, &tp, &searchkey, false, Irp);
                    if (!NT_SUCCESS(Status)) {
                        ERR("error - find_item returned %08lx\n", Status);
                        return Status;
                    }

                    if (keycmp(searchkey, tp.item->key)) {
                        ERR("could not find %I64x,%x,%I64x in extent_root (found %I64x,%x,%I64x instead)\n", searchkey.objectid, searchkey.type, searchkey.offset, tp.item->key.objectid, tp.item->key.type, tp.item->key.offset);
                        return STATUS_INTERNAL_ERROR;
                    }

                    if (tp.item->size < sizeof(struct btrfs_extent_item) + sizeof(struct btrfs_tree_block_info)) {
                        ERR("(%I64x,%x,%I64x) was %u bytes, expected at least %Iu\n", tp.item->key.objectid, tp.item->key.type, tp.item->key.offset, tp.item->size, sizeof(struct btrfs_extent_item) + sizeof(struct btrfs_tree_block_info));
                        return STATUS_INTERNAL_ERROR;
                    }

                    ei = (struct btrfs_extent_item*)tp.item->data;
                    tbi = (struct btrfs_tree_block_info*)&ei[1];

                    tbi->key = firstitem;
                }

                nothing_found = false;
            }

            le = le->Flink;
        }

        if (nothing_found)
            break;
    }

    TRACE("allocated tree extents\n");

    le = Vcb->dirty_trees.Flink;
    while (le != &Vcb->dirty_trees) {
        tree* t = CONTAINING_RECORD(le, tree, list_entry_dirty);
        LIST_ENTRY* le2;
#ifdef DEBUG_PARANOID
        uint32_t num_items = 0, size = 0;
        bool crash = false;
#endif

        if (t->write) {
#ifdef DEBUG_PARANOID
            bool first = true;
            struct btrfs_key lastkey;

            le2 = t->itemlist.Flink;
            while (le2 != &t->itemlist) {
                tree_data* td = CONTAINING_RECORD(le2, tree_data, list_entry);
                if (!td->ignore) {
                    num_items++;

                    if (!first) {
                        if (keycmp(td->key, lastkey) == 0) {
                            ERR("(%I64x,%x,%I64x): duplicate key\n", td->key.objectid, td->key.type, td->key.offset);
                            crash = true;
                        } else if (keycmp(td->key, lastkey) == -1) {
                            ERR("(%I64x,%x,%I64x): key out of order\n", td->key.objectid, td->key.type, td->key.offset);
                            crash = true;
                        }
                    } else
                        first = false;

                    lastkey = td->key;

                    if (t->header.level == 0)
                        size += td->size;
                }
                le2 = le2->Flink;
            }

            if (t->header.level == 0)
                size += num_items * sizeof(struct btrfs_item);
            else
                size += num_items * sizeof(struct btrfs_key_ptr);

            if (num_items != t->header.nritems) {
                ERR("tree %I64x, level %x: num_items was %x, expected %x\n", t->root->id, t->header.level, num_items, t->header.nritems);
                crash = true;
            }

            if (size != t->size) {
                ERR("tree %I64x, level %x: size was %x, expected %x\n", t->root->id, t->header.level, size, t->size);
                crash = true;
            }

            if (t->header.nritems == 0 && t->parent) {
                ERR("tree %I64x, level %x: tried to write empty tree with parent\n", t->root->id, t->header.level);
                crash = true;
            }

            if (t->size > Vcb->superblock.nodesize - sizeof(struct btrfs_header)) {
                ERR("tree %I64x, level %x: tried to write overlarge tree (%x > %Ix)\n", t->root->id, t->header.level, t->size, Vcb->superblock.nodesize - sizeof(struct btrfs_header));
                crash = true;
            }

            if (crash) {
                ERR("tree %p\n", t);
                le2 = t->itemlist.Flink;
                while (le2 != &t->itemlist) {
                    tree_data* td = CONTAINING_RECORD(le2, tree_data, list_entry);
                    if (!td->ignore) {
                        ERR("%I64x,%x,%I64x inserted=%u\n", td->key.objectid, td->key.type, td->key.offset, td->inserted);
                    }
                    le2 = le2->Flink;
                }
                int3;
            }
#endif
            t->header.bytenr = t->new_address;
            t->header.generation = Vcb->superblock.generation;
            t->header.owner = t->root->id;
            t->header.flags |= BTRFS_MIXED_BACKREF_REV << BTRFS_BACKREF_REV_SHIFT;
            memcpy(t->header.fsid, Vcb->superblock.metadata_uuid, BTRFS_UUID_SIZE);
            t->has_address = true;

            data = alloc_patiently(NonPagedPool, Vcb->superblock.nodesize);
            if (!data) {
                ERR("out of memory\n");
                Status = STATUS_INSUFFICIENT_RESOURCES;
                goto end;
            }

            body = data + sizeof(struct btrfs_header);

            RtlCopyMemory(data, &t->header, sizeof(struct btrfs_header));
            RtlZeroMemory(body, Vcb->superblock.nodesize - sizeof(struct btrfs_header));

            if (t->header.level == 0) {
                struct btrfs_item* itemptr = (struct btrfs_item*)body;
                int i = 0;
                uint8_t* dataptr = data + Vcb->superblock.nodesize;

                le2 = t->itemlist.Flink;
                while (le2 != &t->itemlist) {
                    tree_data* td = CONTAINING_RECORD(le2, tree_data, list_entry);
                    if (!td->ignore) {
                        dataptr = dataptr - td->size;

                        itemptr[i].key = td->key;
                        itemptr[i].offset = (uint32_t)((uint8_t*)dataptr - (uint8_t*)body);
                        itemptr[i].size = td->size;
                        i++;

                        if (td->size > 0)
                            RtlCopyMemory(dataptr, td->data, td->size);
                    }

                    le2 = le2->Flink;
                }
            } else {
                struct btrfs_key_ptr* itemptr = (struct btrfs_key_ptr*)body;
                int i = 0;

                le2 = t->itemlist.Flink;
                while (le2 != &t->itemlist) {
                    tree_data* td = CONTAINING_RECORD(le2, tree_data, list_entry);
                    if (!td->ignore) {
                        itemptr[i].key = td->key;
                        itemptr[i].blockptr = td->treeholder.address;
                        itemptr[i].generation = td->treeholder.generation;
                        i++;
                    }

                    le2 = le2->Flink;
                }
            }

            calc_tree_checksum(Vcb, (struct btrfs_header*)data);

            tw = alloc_patiently(PagedPool, sizeof(tree_write));
            if (!tw) {
                ERR("out of memory\n");
                ExFreePool(data);
                Status = STATUS_INSUFFICIENT_RESOURCES;
                goto end;
            }

            tw->address = t->new_address;
            tw->length = Vcb->superblock.nodesize;
            tw->data = data;
            tw->allocated = false;

            Vcb->log.commit_size += tw->length;

            // sorted by address. New blocks mostly arrive in this order.
            for (le2 = tree_writes.Blink; le2 != &tree_writes; le2 = le2->Blink) {
                if (CONTAINING_RECORD(le2, tree_write, list_entry)->address < tw->address)
                    break;
            }

            InsertHeadList(le2, &tw->list_entry);
        }

        le = le->Flink;
    }

    Status = do_tree_writes(Vcb, &tree_writes, false);
    if (!NT_SUCCESS(Status)) {
        ERR("do_tree_writes returned %08lx\n", Status);
        goto end;
    }

    Status = STATUS_SUCCESS;

end:
    while (!IsListEmpty(&tree_writes)) {
        le = RemoveHeadList(&tree_writes);
        tw = CONTAINING_RECORD(le, tree_write, list_entry);

        if (tw->data)
            ExFreePool(tw->data);

        ExFreePool(tw);
    }

    return Status;
}

static void update_backup_superblock(device_extension* Vcb, struct btrfs_root_backup* sb, PIRP Irp) {
    struct btrfs_key searchkey;
    traverse_ptr tp;

    RtlZeroMemory(sb, sizeof(struct btrfs_root_backup));

    sb->tree_root = Vcb->superblock.root;
    sb->tree_root_gen = Vcb->superblock.generation;
    sb->tree_root_level = Vcb->superblock.root_level;

    sb->chunk_root = Vcb->superblock.chunk_root;
    sb->chunk_root_gen = Vcb->superblock.chunk_root_generation;
    sb->chunk_root_level = Vcb->superblock.chunk_root_level;

    searchkey.objectid = BTRFS_EXTENT_TREE_OBJECTID;
    searchkey.type = BTRFS_ROOT_ITEM_KEY;
    searchkey.offset = 0xffffffffffffffff;

    if (NT_SUCCESS(find_item(Vcb, Vcb->root_root, &tp, &searchkey, false, Irp))) {
        if (tp.item->key.objectid == searchkey.objectid && tp.item->key.type == searchkey.type && tp.item->size >= sizeof(struct btrfs_root_item)) {
            struct btrfs_root_item* ri = (struct btrfs_root_item*)tp.item->data;

            sb->extent_root = ri->bytenr;
            sb->extent_root_gen = ri->generation;
            sb->extent_root_level = ri->level;
        }
    }

    searchkey.objectid = BTRFS_FS_TREE_OBJECTID;

    if (NT_SUCCESS(find_item(Vcb, Vcb->root_root, &tp, &searchkey, false, Irp))) {
        if (tp.item->key.objectid == searchkey.objectid && tp.item->key.type == searchkey.type && tp.item->size >= sizeof(struct btrfs_root_item)) {
            struct btrfs_root_item* ri = (struct btrfs_root_item*)tp.item->data;

            sb->fs_root = ri->bytenr;
            sb->fs_root_gen = ri->generation;
            sb->fs_root_level = ri->level;
        }
    }

    searchkey.objectid = BTRFS_DEV_TREE_OBJECTID;

    if (NT_SUCCESS(find_item(Vcb, Vcb->root_root, &tp, &searchkey, false, Irp))) {
        if (tp.item->key.objectid == searchkey.objectid && tp.item->key.type == searchkey.type && tp.item->size >= sizeof(struct btrfs_root_item)) {
            struct btrfs_root_item* ri = (struct btrfs_root_item*)tp.item->data;

            sb->dev_root = ri->bytenr;
            sb->dev_root_gen = ri->generation;
            sb->dev_root_level = ri->level;
        }
    }

    searchkey.objectid = BTRFS_CSUM_TREE_OBJECTID;

    if (NT_SUCCESS(find_item(Vcb, Vcb->root_root, &tp, &searchkey, false, Irp))) {
        if (tp.item->key.objectid == searchkey.objectid && tp.item->key.type == searchkey.type && tp.item->size >= sizeof(struct btrfs_root_item)) {
            struct btrfs_root_item* ri = (struct btrfs_root_item*)tp.item->data;

            sb->csum_root = ri->bytenr;
            sb->csum_root_gen = ri->generation;
            sb->csum_root_level = ri->level;
        }
    }

    sb->total_bytes = Vcb->superblock.total_bytes;
    sb->bytes_used = Vcb->superblock.bytes_used;
    sb->num_devices = Vcb->superblock.num_devices;
}

typedef struct {
    void* context;
    uint8_t* buf;
    PMDL mdl;
    device* device;
    NTSTATUS Status;
    PIRP Irp;
    LIST_ENTRY list_entry;
} write_superblocks_stripe;

typedef struct _write_superblocks_context {
    KEVENT Event;
    LIST_ENTRY stripes;
    LONG left;
} write_superblocks_context;

_Function_class_(IO_COMPLETION_ROUTINE)
static NTSTATUS __stdcall write_superblock_completion(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID conptr) {
    write_superblocks_stripe* stripe = conptr;
    write_superblocks_context* context = stripe->context;

    UNUSED(DeviceObject);

    stripe->Status = Irp->IoStatus.Status;

    if (InterlockedDecrement(&context->left) == 0)
        KeSetEvent(&context->Event, 0, false);

    return STATUS_MORE_PROCESSING_REQUIRED;
}

static void calc_superblock_checksum(struct btrfs_super_block* sb) {
    switch (sb->csum_type) {
        case BTRFS_CSUM_TYPE_CRC32:
            *(uint32_t*)sb = ~calc_crc32c(0xffffffff, (uint8_t*)&sb->fsid, (ULONG)sizeof(struct btrfs_super_block) - sizeof(sb->csum));
        break;

        case BTRFS_CSUM_TYPE_XXHASH:
            *(uint64_t*)sb = XXH64(&sb->fsid, sizeof(struct btrfs_super_block) - sizeof(sb->csum), 0);
        break;

        case BTRFS_CSUM_TYPE_SHA256:
            calc_sha256((uint8_t*)sb, &sb->fsid, sizeof(struct btrfs_super_block) - sizeof(sb->csum));
        break;

        case BTRFS_CSUM_TYPE_BLAKE2:
            blake2b((uint8_t*)sb, BLAKE2_HASH_SIZE, &sb->fsid, sizeof(struct btrfs_super_block) - sizeof(sb->csum));
        break;
    }
}

// If copies is true, write all superblocks but the first, otherwise only that one. values is the superblock's
// contents, except for the fields specific to the device.
static NTSTATUS write_superblock(device_extension* Vcb, device* device, const struct btrfs_super_block* values,
                                 const struct btrfs_dev_item* devitem, bool copies, write_superblocks_context* context) {
    unsigned int i = copies ? 1 : 0;

    // All the documentation says that the Linux driver only writes one superblock
    // if it thinks a disk is an SSD, but this doesn't seem to be the case!

    while (superblock_addrs[i] > 0 && device->devitem.total_bytes >= superblock_addrs[i] + sizeof(struct btrfs_super_block)) {
        ULONG sblen = (ULONG)sector_align(sizeof(struct btrfs_super_block), Vcb->superblock.sectorsize);
        struct btrfs_super_block* sb;
        write_superblocks_stripe* stripe;
        PIO_STACK_LOCATION IrpSp;

        sb = alloc_patiently(NonPagedPool, sblen);
        if (!sb) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        RtlCopyMemory(sb, values, sizeof(struct btrfs_super_block));

        if (sblen > sizeof(struct btrfs_super_block))
            RtlZeroMemory((uint8_t*)sb + sizeof(struct btrfs_super_block), sblen - sizeof(struct btrfs_super_block));

        RtlCopyMemory(&sb->dev_item, devitem, sizeof(struct btrfs_dev_item));
        sb->bytenr = superblock_addrs[i];

        calc_superblock_checksum(sb);

        if (i == 0 && device->removable) { // from here on, the medium could have either the old or the new one
            RtlCopyMemory(device->sb_csum[1], device->sb_known ? device->sb_csum[0] : sb->csum, sizeof(sb->csum));
            RtlCopyMemory(device->sb_csum[0], sb->csum, sizeof(sb->csum));
            device->sb_known = true;
        }

        stripe = alloc_patiently(NonPagedPool, sizeof(write_superblocks_stripe));
        if (!stripe) {
            ERR("out of memory\n");
            ExFreePool(sb);
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        stripe->buf = (uint8_t*)sb;

        stripe->Irp = alloc_irp_patiently(device->devobj->StackSize);
        if (!stripe->Irp) {
            ERR("IoAllocateIrp failed\n");
            ExFreePool(stripe);
            ExFreePool(sb);
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        IrpSp = IoGetNextIrpStackLocation(stripe->Irp);
        IrpSp->MajorFunction = IRP_MJ_WRITE;
        IrpSp->FileObject = device->fileobj;

        if (i == 0)
            IrpSp->Flags |= SL_WRITE_THROUGH;

        if (device->devobj->Flags & DO_BUFFERED_IO) {
            stripe->Irp->AssociatedIrp.SystemBuffer = sb;
            stripe->mdl = NULL;

            stripe->Irp->Flags = IRP_BUFFERED_IO;
        } else if (device->devobj->Flags & DO_DIRECT_IO) {
            stripe->mdl = alloc_mdl_patiently(sb, sblen);
            if (!stripe->mdl) {
                ERR("IoAllocateMdl failed\n");
                IoFreeIrp(stripe->Irp);
                ExFreePool(stripe);
                ExFreePool(sb);
                return STATUS_INSUFFICIENT_RESOURCES;
            }

            stripe->Irp->MdlAddress = stripe->mdl;

            MmBuildMdlForNonPagedPool(stripe->mdl);
        } else {
            stripe->Irp->UserBuffer = sb;
            stripe->mdl = NULL;
        }

        IrpSp->Parameters.Write.Length = sblen;
        IrpSp->Parameters.Write.ByteOffset.QuadPart = superblock_addrs[i];

        IoSetCompletionRoutine(stripe->Irp, write_superblock_completion, stripe, true, true, true);

        stripe->context = context;
        stripe->device = device;
        InsertTailList(&context->stripes, &stripe->list_entry);

        context->left++;

        i++;

        if (!copies)
            break;
    }

    if (i == 0)
        ERR("no superblocks written!\n");

    return STATUS_SUCCESS;
}

static NTSTATUS flush_disk_caches(device_extension* Vcb, bool log);

static bool has_superblock_copy(const device* dev) {
    return dev->devobj && !dev->readonly &&
           dev->devitem.total_bytes >= superblock_addrs[1] + sizeof(struct btrfs_super_block);
}

// Whether a commit can go on after dev failed. It can if everything written since the last one is also on other
// devices. If the volume gets mounted with dev later, its superblock is older than the others' and doesn't get
// used. This isn't the case if a log can't be written, as the superblocks of the same commit can have
// different logs. In that case there has to be a commit instead.
static bool can_do_without(device_extension* Vcb, device* dev, int error, bool log) {
    log_device_error(Vcb, dev, error);

    if (log || !can_write_all_chunks(Vcb))
        return false;

    WARN("device %I64x failed, carrying on without it\n", dev->devitem.devid);

    return true;
}

static NTSTATUS send_superblocks2(device_extension* Vcb, const struct btrfs_super_block* values, bool log, bool copies) {
    NTSTATUS Status;
    LIST_ENTRY* le;
    write_superblocks_context context;
    bool written = false;

    KeInitializeEvent(&context.Event, NotificationEvent, false);
    InitializeListHead(&context.stripes);
    context.left = 0;

    le = Vcb->devices.Flink;
    while (le != &Vcb->devices) {
        device* dev = CONTAINING_RECORD(le, device, list_entry);

        if (dev->devobj && !dev->readonly && (!copies || has_superblock_copy(dev))) {
            Status = write_superblock(Vcb, dev, values, log ? &dev->committed_devitem : &dev->devitem, copies, &context);
            if (!NT_SUCCESS(Status)) {
                ERR("write_superblock returned %08lx\n", Status);
                goto end;
            }
        }

        le = le->Flink;
    }

    if (IsListEmpty(&context.stripes)) {
        ERR("error - not writing any superblocks\n");
        Status = STATUS_INTERNAL_ERROR;
        goto end;
    }

    le = context.stripes.Flink;
    while (le != &context.stripes) {
        write_superblocks_stripe* stripe = CONTAINING_RECORD(le, write_superblocks_stripe, list_entry);

        call_device(stripe->device, stripe->Irp);

        le = le->Flink;
    }

    KeWaitForSingleObject(&context.Event, Executive, KernelMode, false, NULL);

    le = context.stripes.Flink;
    while (le != &context.stripes) {
        write_superblocks_stripe* stripe = CONTAINING_RECORD(le, write_superblocks_stripe, list_entry);

        if (!NT_SUCCESS(stripe->Status)) {
            uint64_t bytenr = ((struct btrfs_super_block*)stripe->buf)->bytenr;

            stripe->Status = repeat_if_no_memory(stripe->device, stripe->Irp, IRP_MJ_WRITE,
                                                 bytenr == superblock_addrs[0] ? SL_WRITE_THROUGH : 0, bytenr,
                                                 (uint32_t)sector_align(sizeof(struct btrfs_super_block), Vcb->superblock.sectorsize),
                                                 stripe->Status);
        }

        if (!NT_SUCCESS(stripe->Status)) {
            ERR("device %I64x returned %08lx\n", stripe->device->devitem.devid, stripe->Status);
            Status = stripe->Status;

            if (!can_do_without(Vcb, stripe->device, BTRFS_DEV_STAT_WRITE_ERRS, log))
                goto end;
        } else
            written = true;

        le = le->Flink;
    }

    if (written)
        Status = STATUS_SUCCESS;

end:
    while (!IsListEmpty(&context.stripes)) {
        write_superblocks_stripe* stripe = CONTAINING_RECORD(RemoveHeadList(&context.stripes), write_superblocks_stripe, list_entry);

        if (stripe->mdl) {
            if (stripe->mdl->MdlFlags & MDL_PAGES_LOCKED)
                MmUnlockPages(stripe->mdl);

            IoFreeMdl(stripe->mdl);
        }

        if (stripe->Irp)
            IoFreeIrp(stripe->Irp);

        if (stripe->buf)
            ExFreePool(stripe->buf);

        ExFreePool(stripe);
    }

    return Status;
}

// A power cut can leave a superblock partially written, as only sectors are written atomically. We can't rely
// on what disks say about their physical sectors: Windows reports 4 KB for some that only guarantee 512
// bytes. So a commit writes the copies before the main superblock, and one of them is always intact. For the
// log see update_superblock_copies.
static NTSTATUS send_superblocks(device_extension* Vcb, const struct btrfs_super_block* values, bool log) {
    bool copies = false;
    LIST_ENTRY* le;

    le = Vcb->devices.Flink;
    while (le != &Vcb->devices && !log && !copies) {
        copies = has_superblock_copy(CONTAINING_RECORD(le, device, list_entry));

        le = le->Flink;
    }

    if (copies) {
        NTSTATUS Status = send_superblocks2(Vcb, values, false, true);

        if (NT_SUCCESS(Status) && !Vcb->options.no_barrier)
            Status = flush_disk_caches(Vcb, false);

        if (!NT_SUCCESS(Status))
            return Status;
    }

    return send_superblocks2(Vcb, values, log, false);
}

static NTSTATUS write_superblocks(device_extension* Vcb, PIRP Irp) {
    uint64_t i;
    LIST_ENTRY* le;

    TRACE("(%p)\n", Vcb);

    le = Vcb->dirty_trees.Flink;
    while (le != &Vcb->dirty_trees) {
        tree* t = CONTAINING_RECORD(le, tree, list_entry_dirty);

        if (t->write && !t->parent) {
            if (t->root == Vcb->root_root) {
                Vcb->superblock.root = t->new_address;
                Vcb->superblock.root_level = t->header.level;
            } else if (t->root == Vcb->chunk_root) {
                Vcb->superblock.chunk_root = t->new_address;
                Vcb->superblock.chunk_root_generation = t->header.generation;
                Vcb->superblock.chunk_root_level = t->header.level;
            }
        }

        le = le->Flink;
    }

    for (i = 0; i < BTRFS_NUM_BACKUP_ROOTS - 1; i++) {
        RtlCopyMemory(&Vcb->superblock.super_roots[i], &Vcb->superblock.super_roots[i+1], sizeof(struct btrfs_root_backup));
    }

    update_backup_superblock(Vcb, &Vcb->superblock.super_roots[BTRFS_NUM_BACKUP_ROOTS - 1], Irp);

    return send_superblocks(Vcb, &Vcb->superblock, false);
}

static NTSTATUS flush_changed_extent(device_extension* Vcb, chunk* c, changed_extent* ce,
                                     PIRP Irp) {
    LIST_ENTRY *le, *le2;
    NTSTATUS Status;
    uint64_t old_size;

    if (ce->count == 0 && ce->old_count == 0) {
        while (!IsListEmpty(&ce->refs)) {
            changed_extent_ref* cer = CONTAINING_RECORD(RemoveHeadList(&ce->refs), changed_extent_ref, list_entry);
            ExFreePool(cer);
        }

        while (!IsListEmpty(&ce->old_refs)) {
            changed_extent_ref* cer = CONTAINING_RECORD(RemoveHeadList(&ce->old_refs), changed_extent_ref, list_entry);
            ExFreePool(cer);
        }

        Status = STATUS_SUCCESS;
        goto end;
    }

    le = ce->refs.Flink;
    while (le != &ce->refs) {
        changed_extent_ref* cer = CONTAINING_RECORD(le, changed_extent_ref, list_entry);
        uint32_t old_count = 0;

        if (cer->type == BTRFS_EXTENT_DATA_REF_KEY) {
            le2 = ce->old_refs.Flink;
            while (le2 != &ce->old_refs) {
                changed_extent_ref* cer2 = CONTAINING_RECORD(le2, changed_extent_ref, list_entry);

                if (cer2->type == BTRFS_EXTENT_DATA_REF_KEY && cer2->edr.root == cer->edr.root && cer2->edr.objectid == cer->edr.objectid && cer2->edr.offset == cer->edr.offset) {
                    old_count = cer2->edr.count;
                    break;
                }

                le2 = le2->Flink;
            }

            old_size = ce->old_count > 0 ? ce->old_size : ce->size;

            if (cer->edr.count > old_count) {
                Status = increase_extent_refcount_data(Vcb, ce->address, old_size, cer->edr.root, cer->edr.objectid, cer->edr.offset, cer->edr.count - old_count, Irp);

                if (!NT_SUCCESS(Status)) {
                    ERR("increase_extent_refcount_data returned %08lx\n", Status);
                    return Status;
                }
            }
        } else if (cer->type == BTRFS_SHARED_DATA_REF_KEY) {
            le2 = ce->old_refs.Flink;
            while (le2 != &ce->old_refs) {
                changed_extent_ref* cer2 = CONTAINING_RECORD(le2, changed_extent_ref, list_entry);

                if (cer2->type == BTRFS_SHARED_DATA_REF_KEY && cer2->offset == cer->offset) {
                    RemoveEntryList(&cer2->list_entry);
                    ExFreePool(cer2);
                    break;
                }

                le2 = le2->Flink;
            }
        }

        le = le->Flink;
    }

    le = ce->refs.Flink;
    while (le != &ce->refs) {
        changed_extent_ref* cer = CONTAINING_RECORD(le, changed_extent_ref, list_entry);
        LIST_ENTRY* le3 = le->Flink;
        uint32_t old_count = 0;

        if (cer->type == BTRFS_EXTENT_DATA_REF_KEY) {
            le2 = ce->old_refs.Flink;
            while (le2 != &ce->old_refs) {
                changed_extent_ref* cer2 = CONTAINING_RECORD(le2, changed_extent_ref, list_entry);

                if (cer2->type == BTRFS_EXTENT_DATA_REF_KEY && cer2->edr.root == cer->edr.root && cer2->edr.objectid == cer->edr.objectid && cer2->edr.offset == cer->edr.offset) {
                    old_count = cer2->edr.count;

                    RemoveEntryList(&cer2->list_entry);
                    ExFreePool(cer2);
                    break;
                }

                le2 = le2->Flink;
            }

            old_size = ce->old_count > 0 ? ce->old_size : ce->size;

            if (cer->edr.count < old_count) {
                Status = decrease_extent_refcount_data(Vcb, ce->address, old_size, cer->edr.root, cer->edr.objectid, cer->edr.offset,
                                                       old_count - cer->edr.count, ce->superseded, Irp);

                if (!NT_SUCCESS(Status)) {
                    ERR("decrease_extent_refcount_data returned %08lx\n", Status);
                    return Status;
                }
            }

            if (ce->size != ce->old_size && ce->old_count > 0) {
                struct btrfs_key searchkey;
                traverse_ptr tp;
                void* data;

                searchkey.objectid = ce->address;
                searchkey.type = BTRFS_EXTENT_ITEM_KEY;
                searchkey.offset = ce->old_size;

                Status = find_item(Vcb, Vcb->extent_root, &tp, &searchkey, false, Irp);
                if (!NT_SUCCESS(Status)) {
                    ERR("error - find_item returned %08lx\n", Status);
                    return Status;
                }

                if (keycmp(searchkey, tp.item->key)) {
                    ERR("could not find (%I64x,%x,%I64x) in extent tree\n", searchkey.objectid, searchkey.type, searchkey.offset);
                    return STATUS_INTERNAL_ERROR;
                }

                if (tp.item->size > 0) {
                    data = alloc_patiently(PagedPool, tp.item->size);

                    if (!data) {
                        ERR("out of memory\n");
                        return STATUS_INSUFFICIENT_RESOURCES;
                    }

                    RtlCopyMemory(data, tp.item->data, tp.item->size);
                } else
                    data = NULL;

                Status = insert_tree_item(Vcb, Vcb->extent_root, ce->address, BTRFS_EXTENT_ITEM_KEY, ce->size, data, tp.item->size, NULL, Irp);
                if (!NT_SUCCESS(Status)) {
                    ERR("insert_tree_item returned %08lx\n", Status);
                    if (data) ExFreePool(data);
                    return Status;
                }

                Status = delete_tree_item(Vcb, &tp);
                if (!NT_SUCCESS(Status)) {
                    ERR("delete_tree_item returned %08lx\n", Status);
                    return Status;
                }
            }
        }

        RemoveEntryList(&cer->list_entry);
        ExFreePool(cer);

        le = le3;
    }

#ifdef DEBUG_PARANOID
    if (!IsListEmpty(&ce->old_refs))
        WARN("old_refs not empty\n");
#endif

    Status = STATUS_SUCCESS;

end:
    if (ce->count == 0 && !ce->superseded) {
        c->used -= ce->size;
        Status = space_list_add(c, ce->address, ce->size, NULL);
    }

    remove_changed_extent(c, ce);
    ExFreePool(ce);

    return Status;
}

NTSTATUS add_checksum_entry(device_extension* Vcb, uint64_t address, ULONG length,
                            void* csum, PIRP Irp) {
    struct btrfs_key searchkey;
    traverse_ptr tp;
    NTSTATUS Status;
    uint64_t startaddr, endaddr;
    ULONG len;
    RTL_BITMAP bmp;
    ULONG* bmparr;
    ULONG runlength, index;

    TRACE("(%p, %I64x, %lx, %p, %p)\n", Vcb, address, length, csum, Irp);

    searchkey.objectid = BTRFS_EXTENT_CSUM_OBJECTID;
    searchkey.type = BTRFS_EXTENT_CSUM_KEY;
    searchkey.offset = address;

    // FIXME - create checksum_root if it doesn't exist at all

    Status = find_item(Vcb, Vcb->checksum_root, &tp, &searchkey, false, Irp);
    if (Status == STATUS_NOT_FOUND) { // tree is completely empty
        if (csum) { // not deleted
            ULONG length2 = length;
            uint64_t off = address;
            void* data = csum;

            do {
                uint16_t il = (uint16_t)min(length2, MAX_CSUM_ITEMS(Vcb->csum_size));

                void* checksums = alloc_patiently(PagedPool, il * Vcb->csum_size);
                if (!checksums) {
                    ERR("out of memory\n");
                    return STATUS_INSUFFICIENT_RESOURCES;
                }

                RtlCopyMemory(checksums, data, il * Vcb->csum_size);

                Status = insert_tree_item(Vcb, Vcb->checksum_root, BTRFS_EXTENT_CSUM_OBJECTID, BTRFS_EXTENT_CSUM_KEY, off, checksums,
                                          il * Vcb->csum_size, NULL, Irp);
                if (!NT_SUCCESS(Status)) {
                    ERR("insert_tree_item returned %08lx\n", Status);
                    ExFreePool(checksums);
                    return Status;
                }

                length2 -= il;

                if (length2 > 0) {
                    off += (uint64_t)il << Vcb->sector_shift;
                    data = (uint8_t*)data + (il * Vcb->csum_size);
                }
            } while (length2 > 0);
        }
    } else if (!NT_SUCCESS(Status)) {
        ERR("find_item returned %08lx\n", Status);
        return Status;
    } else {
        uint32_t tplen;
        bool end;
        void* checksums;

        // FIXME - check entry is BTRFS_EXTENT_CSUM_KEY?

        if (tp.item->key.offset < address && tp.item->key.offset + (((uint64_t)tp.item->size << Vcb->sector_shift) / Vcb->csum_size) >= address)
            startaddr = tp.item->key.offset;
        else
            startaddr = address;

        searchkey.objectid = BTRFS_EXTENT_CSUM_OBJECTID;
        searchkey.type = BTRFS_EXTENT_CSUM_KEY;
        searchkey.offset = address + (length << Vcb->sector_shift);

        Status = find_item(Vcb, Vcb->checksum_root, &tp, &searchkey, false, Irp);
        if (!NT_SUCCESS(Status)) {
            ERR("find_item returned %08lx\n", Status);
            return Status;
        }

        tplen = tp.item->size / Vcb->csum_size;

        if (tp.item->key.offset + (tplen << Vcb->sector_shift) >= address + (length << Vcb->sector_shift))
            endaddr = tp.item->key.offset + (tplen << Vcb->sector_shift);
        else
            endaddr = address + (length << Vcb->sector_shift);

        TRACE("cs starts at %I64x (%lx sectors)\n", address, length);
        TRACE("startaddr = %I64x\n", startaddr);
        TRACE("endaddr = %I64x\n", endaddr);

        len = (ULONG)((endaddr - startaddr) >> Vcb->sector_shift);

        checksums = alloc_patiently(PagedPool, Vcb->csum_size * len);
        if (!checksums) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        bmparr = alloc_patiently(PagedPool, sizeof(ULONG) * ((len/8)+1));
        if (!bmparr) {
            ERR("out of memory\n");
            ExFreePool(checksums);
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        RtlInitializeBitMap(&bmp, bmparr, len);
        RtlSetAllBits(&bmp);

        searchkey.objectid = BTRFS_EXTENT_CSUM_OBJECTID;
        searchkey.type = BTRFS_EXTENT_CSUM_KEY;
        searchkey.offset = address;

        Status = find_item(Vcb, Vcb->checksum_root, &tp, &searchkey, false, Irp);
        if (!NT_SUCCESS(Status)) {
            ERR("find_item returned %08lx\n", Status);
            ExFreePool(checksums);
            ExFreePool(bmparr);
            return Status;
        }

        // set bit = free space, cleared bit = allocated sector

        while (tp.item->key.offset < endaddr) {
            if (tp.item->key.offset >= startaddr) {
                if (tp.item->size > 0) {
                    ULONG itemlen = (ULONG)min((len - ((tp.item->key.offset - startaddr) >> Vcb->sector_shift)) * Vcb->csum_size, tp.item->size);

                    RtlCopyMemory((uint8_t*)checksums + (((tp.item->key.offset - startaddr) * Vcb->csum_size) >> Vcb->sector_shift),
                                  tp.item->data, itemlen);
                    RtlClearBits(&bmp, (ULONG)((tp.item->key.offset - startaddr) >> Vcb->sector_shift), itemlen / Vcb->csum_size);
                }

                Status = delete_tree_item(Vcb, &tp);
                if (!NT_SUCCESS(Status)) {
                    ERR("delete_tree_item returned %08lx\n", Status);
                    ExFreePool(checksums);
                    ExFreePool(bmparr);
                    return Status;
                }
            }

            Status = advance_item(Vcb, &tp, &end, Irp);
            if (!NT_SUCCESS(Status)) {
                ExFreePool(checksums);
                ExFreePool(bmparr);
                return Status;
            }

            if (end)
                break;
        }

        if (!csum) { // deleted
            RtlSetBits(&bmp, (ULONG)((address - startaddr) >> Vcb->sector_shift), length);
        } else {
            RtlCopyMemory((uint8_t*)checksums + (((address - startaddr) * Vcb->csum_size) >> Vcb->sector_shift),
                          csum, length * Vcb->csum_size);
            RtlClearBits(&bmp, (ULONG)((address - startaddr) >> Vcb->sector_shift), length);
        }

        runlength = RtlFindFirstRunClear(&bmp, &index);

        while (runlength != 0) {
            if (index >= len)
                break;

            if (index + runlength >= len) {
                runlength = len - index;

                if (runlength == 0)
                    break;
            }

            do {
                uint16_t rl;
                uint64_t off;
                void* data;

                rl = (uint16_t)min(runlength, MAX_CSUM_ITEMS(Vcb->csum_size));

                data = alloc_patiently(PagedPool, Vcb->csum_size * rl);
                if (!data) {
                    ERR("out of memory\n");
                    ExFreePool(bmparr);
                    ExFreePool(checksums);
                    return STATUS_INSUFFICIENT_RESOURCES;
                }

                RtlCopyMemory(data, (uint8_t*)checksums + (Vcb->csum_size * index), Vcb->csum_size * rl);

                off = startaddr + ((uint64_t)index << Vcb->sector_shift);

                Status = insert_tree_item(Vcb, Vcb->checksum_root, BTRFS_EXTENT_CSUM_OBJECTID, BTRFS_EXTENT_CSUM_KEY, off, data, Vcb->csum_size * rl, NULL, Irp);
                if (!NT_SUCCESS(Status)) {
                    ERR("insert_tree_item returned %08lx\n", Status);
                    ExFreePool(data);
                    ExFreePool(bmparr);
                    ExFreePool(checksums);
                    return Status;
                }

                runlength -= rl;
                index += rl;
            } while (runlength > 0);

            runlength = RtlFindNextForwardRunClear(&bmp, index, &index);
        }

        ExFreePool(bmparr);
        ExFreePool(checksums);
    }

    return STATUS_SUCCESS;
}

static NTSTATUS update_chunk_usage(device_extension* Vcb, PIRP Irp) {
    LIST_ENTRY *le = Vcb->chunks.Flink, *le2;
    chunk* c;
    struct btrfs_key searchkey;
    traverse_ptr tp;
    struct btrfs_block_group_item* bgi;
    NTSTATUS Status;

    TRACE("(%p)\n", Vcb);

    ExAcquireResourceSharedLite(&Vcb->chunk_lock, true);

    while (le != &Vcb->chunks) {
        unsigned int pass;

        c = CONTAINING_RECORD(le, chunk, list_entry);

        acquire_chunk_lock(c, Vcb);

        if (!c->cache_loaded && (!IsListEmpty(&c->changed_extents) || c->used != c->oldused)) {
            Status = load_cache_chunk(Vcb, c, NULL);

            if (!NT_SUCCESS(Status)) {
                ERR("load_cache_chunk returned %08lx\n", Status);
                release_chunk_lock(c, Vcb);
                goto end;
            }
        }

        // Start with the extents that nothing refers to any more, as the list isn't in that order. A new
        // extent can begin at the same address as an old one but with a different length, as
        // rationalize_extents joins neighbours, and there can only be one extent item per address.
        for (pass = 0; pass < 2; pass++) {
            le2 = c->changed_extents.Flink;
            while (le2 != &c->changed_extents) {
                LIST_ENTRY* le3 = le2->Flink;
                changed_extent* ce = CONTAINING_RECORD(le2, changed_extent, list_entry);

                if (pass == 0 && ce->count > 0) {
                    le2 = le3;
                    continue;
                }

                Status = flush_changed_extent(Vcb, c, ce, Irp);
                if (!NT_SUCCESS(Status)) {
                    ERR("flush_changed_extent returned %08lx\n", Status);
                    release_chunk_lock(c, Vcb);
                    goto end;
                }

                le2 = le3;
            }
        }

        // This is usually done by update_chunks, but we have to check again in case any new chunks
        // have been allocated since.
        if (c->created) {
            Status = create_chunk(Vcb, c, Irp);
            if (!NT_SUCCESS(Status)) {
                ERR("create_chunk returned %08lx\n", Status);
                release_chunk_lock(c, Vcb);
                goto end;
            }
        }

        if (c->used != c->oldused) {
            root* r = Vcb->block_group_root ? Vcb->block_group_root : Vcb->extent_root;

            searchkey.objectid = c->offset;
            searchkey.type = BTRFS_BLOCK_GROUP_ITEM_KEY;
            searchkey.offset = c->chunk_item->length;

            Status = find_item(Vcb, r, &tp, &searchkey, false, Irp);
            if (!NT_SUCCESS(Status)) {
                ERR("error - find_item returned %08lx\n", Status);
                release_chunk_lock(c, Vcb);
                goto end;
            }

            if (keycmp(searchkey, tp.item->key)) {
                ERR("could not find (%I64x;%I64x,%x,%I64x)\n", r->id, searchkey.objectid, searchkey.type, searchkey.offset);
                Status = STATUS_INTERNAL_ERROR;
                release_chunk_lock(c, Vcb);
                goto end;
            }

            if (tp.item->size < sizeof(struct btrfs_block_group_item)) {
                ERR("(%I64x,%x,%I64x) was %u bytes, expected %Iu\n", tp.item->key.objectid, tp.item->key.type, tp.item->key.offset, tp.item->size, sizeof(struct btrfs_block_group_item));
                Status = STATUS_INTERNAL_ERROR;
                release_chunk_lock(c, Vcb);
                goto end;
            }

            bgi = alloc_patiently(PagedPool, tp.item->size);
            if (!bgi) {
                ERR("out of memory\n");
                Status = STATUS_INSUFFICIENT_RESOURCES;
                release_chunk_lock(c, Vcb);
                goto end;
            }

            RtlCopyMemory(bgi, tp.item->data, tp.item->size);
            bgi->used = c->used;

#ifdef DEBUG_PARANOID
            if (bgi->used & 0x8000000000000000) {
                ERR("refusing to write BLOCK_GROUP_ITEM with negative usage value (%I64x)\n", bgi->used);
                int3;
            }
#endif

            TRACE("adjusting usage of chunk %I64x to %I64x\n", c->offset, c->used);

            Status = delete_tree_item(Vcb, &tp);
            if (!NT_SUCCESS(Status)) {
                ERR("delete_tree_item returned %08lx\n", Status);
                ExFreePool(bgi);
                release_chunk_lock(c, Vcb);
                goto end;
            }

            Status = insert_tree_item(Vcb, r, searchkey.objectid, searchkey.type, searchkey.offset, bgi, tp.item->size, NULL, Irp);
            if (!NT_SUCCESS(Status)) {
                ERR("insert_tree_item returned %08lx\n", Status);
                ExFreePool(bgi);
                release_chunk_lock(c, Vcb);
                goto end;
            }

            Vcb->superblock.bytes_used += c->used - c->oldused;
            c->oldused = c->used;
        }

        release_chunk_lock(c, Vcb);

        le = le->Flink;
    }

    Status = STATUS_SUCCESS;

end:
    ExReleaseResourceLite(&Vcb->chunk_lock);

    return Status;
}

static void get_first_item(tree* t, struct btrfs_key* key) {
    LIST_ENTRY* le;

    le = t->itemlist.Flink;
    while (le != &t->itemlist) {
        tree_data* td = CONTAINING_RECORD(le, tree_data, list_entry);

        *key = td->key;
        return;
    }
}

static NTSTATUS split_tree_at(device_extension* Vcb, tree* t, tree_data* newfirstitem, uint32_t numitems, uint32_t size) {
    tree *nt, *pt;
    tree_data* td;
    tree_data* oldlastitem;

    TRACE("splitting tree in %I64x at (%I64x,%x,%I64x)\n", t->root->id, newfirstitem->key.objectid, newfirstitem->key.type, newfirstitem->key.offset);

    nt = alloc_patiently(PagedPool, sizeof(tree));
    if (!nt) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    if (t->header.level > 0) {
        nt->nonpaged = alloc_patiently(NonPagedPool, sizeof(tree_nonpaged));
        if (!nt->nonpaged) {
            ERR("out of memory\n");
            ExFreePool(nt);
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        ExInitializeFastMutex(&nt->nonpaged->mutex);
    } else
        nt->nonpaged = NULL;

    RtlCopyMemory(&nt->header, &t->header, sizeof(struct btrfs_header));
    nt->header.bytenr = 0;
    nt->header.generation = Vcb->superblock.generation;
    nt->header.nritems = t->header.nritems - numitems;
    nt->header.flags = (BTRFS_MIXED_BACKREF_REV << BTRFS_BACKREF_REV_SHIFT) | BTRFS_HEADER_FLAG_WRITTEN;

    nt->has_address = false;
    nt->Vcb = Vcb;
    nt->parent = t->parent;
    nt->paritem = NULL; // free_tree looks at this if we run out of memory before it's set

#ifdef DEBUG_PARANOID
    if (nt->parent && nt->parent->header.level <= nt->header.level) int3;
#endif

    nt->root = t->root;
    nt->new_address = 0;
    nt->has_new_address = false;
    nt->updated_extents = false;
    nt->uniqueness_determined = true;
    nt->is_unique = true;
    nt->own_data = t->own_data;
    nt->list_entry_hash.Flink = NULL;
    nt->buf = NULL;
    InitializeListHead(&nt->itemlist);
    nt->marks = NULL;
    nt->num_marks = nt->max_marks = 0;
    drop_tree_marks(t);

    oldlastitem = CONTAINING_RECORD(newfirstitem->list_entry.Blink, tree_data, list_entry);

    nt->itemlist.Flink = &newfirstitem->list_entry;
    nt->itemlist.Blink = t->itemlist.Blink;
    nt->itemlist.Flink->Blink = &nt->itemlist;
    nt->itemlist.Blink->Flink = &nt->itemlist;

    t->itemlist.Blink = &oldlastitem->list_entry;
    t->itemlist.Blink->Flink = &t->itemlist;

    nt->size = t->size - size;
    t->size = size;
    t->header.nritems = numitems;
    nt->write = false;
    nt->used = true;

    InsertTailList(&Vcb->trees, &nt->list_entry);
    set_tree_dirty(nt);

    if (nt->header.level > 0) {
        LIST_ENTRY* le = nt->itemlist.Flink;

        while (le != &nt->itemlist) {
            tree_data* td2 = CONTAINING_RECORD(le, tree_data, list_entry);

            if (td2->treeholder.tree) {
                td2->treeholder.tree->parent = nt;
#ifdef DEBUG_PARANOID
                if (td2->treeholder.tree->parent && td2->treeholder.tree->parent->header.level <= td2->treeholder.tree->header.level) int3;
#endif
            }

            le = le->Flink;
        }
    } else if (!nt->own_data) {
        // Don't start from the beginning again for each node. If many files were created, a leaf of many
        // megabytes has to be split.
        LIST_ENTRY* le = nt->itemlist.Flink;

        while (le != &nt->itemlist) {
            tree_data* td2 = CONTAINING_RECORD(le, tree_data, list_entry);

            if (!td2->inserted && td2->data) {
                uint8_t* data = alloc_patiently(PagedPool, td2->size);

                if (!data) {
                    ERR("out of memory\n");
                    return STATUS_INSUFFICIENT_RESOURCES;
                }

                RtlCopyMemory(data, td2->data, td2->size);
                td2->data = data;
                td2->inserted = true;
            }

            le = le->Flink;
        }

        nt->own_data = true;
    }

    if (nt->parent) {
        td = alloc_item_patiently(&Vcb->tree_data_lookaside);
        if (!td) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        td->key = newfirstitem->key;

        InsertHeadList(&t->paritem->list_entry, &td->list_entry);

        td->ignore = false;
        td->inserted = true;
        td->treeholder.tree = nt;
        nt->paritem = td;

        nt->parent->header.nritems++;
        nt->parent->size += sizeof(struct btrfs_key_ptr);

        goto end;
    }

    TRACE("adding new tree parent\n");

    if (nt->header.level == 255) {
        ERR("cannot add parent to tree at level 255\n");
        return STATUS_INTERNAL_ERROR;
    }

    pt = alloc_patiently(PagedPool, sizeof(tree));
    if (!pt) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    pt->nonpaged = alloc_patiently(NonPagedPool, sizeof(tree_nonpaged));
    if (!pt->nonpaged) {
        ERR("out of memory\n");
        ExFreePool(pt);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    ExInitializeFastMutex(&pt->nonpaged->mutex);

    RtlCopyMemory(&pt->header, &nt->header, sizeof(struct btrfs_header));
    pt->header.bytenr = 0;
    pt->header.nritems = 2;
    pt->header.level = nt->header.level + 1;
    pt->header.flags = (BTRFS_MIXED_BACKREF_REV << BTRFS_BACKREF_REV_SHIFT) | BTRFS_HEADER_FLAG_WRITTEN;

    pt->has_address = false;
    pt->Vcb = Vcb;
    pt->parent = NULL;
    pt->paritem = NULL;
    pt->root = t->root;
    pt->new_address = 0;
    pt->has_new_address = false;
    pt->updated_extents = false;
    pt->size = pt->header.nritems * sizeof(struct btrfs_key_ptr);
    pt->uniqueness_determined = true;
    pt->is_unique = true;
    pt->own_data = true;
    pt->write = false;
    pt->used = true;
    pt->list_entry_hash.Flink = NULL;
    pt->buf = NULL;
    InitializeListHead(&pt->itemlist);
    pt->marks = NULL;
    pt->num_marks = pt->max_marks = 0;

    InsertTailList(&Vcb->trees, &pt->list_entry);

    td = alloc_item_patiently(&Vcb->tree_data_lookaside);
    if (!td) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    get_first_item(t, &td->key);
    td->ignore = false;
    td->inserted = false;
    td->treeholder.address = 0;
    td->treeholder.generation = Vcb->superblock.generation;
    td->treeholder.tree = t;
    InsertTailList(&pt->itemlist, &td->list_entry);
    t->paritem = td;

    td = alloc_item_patiently(&Vcb->tree_data_lookaside);
    if (!td) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    td->key = newfirstitem->key;
    td->ignore = false;
    td->inserted = false;
    td->treeholder.address = 0;
    td->treeholder.generation = Vcb->superblock.generation;
    td->treeholder.tree = nt;
    InsertTailList(&pt->itemlist, &td->list_entry);
    nt->paritem = td;

    set_tree_dirty(pt);

    t->root->treeholder.tree = pt;

    t->parent = pt;
    nt->parent = pt;

    // the new root is another node
    t->root->root_item.bytes_used += Vcb->superblock.nodesize;

#ifdef DEBUG_PARANOID
    if (t->parent && t->parent->header.level <= t->header.level) int3;
    if (nt->parent && nt->parent->header.level <= nt->header.level) int3;
#endif

end:
    t->root->root_item.bytes_used += Vcb->superblock.nodesize;

    return STATUS_SUCCESS;
}

static NTSTATUS split_tree(device_extension* Vcb, tree* t) {
    LIST_ENTRY* le;
    uint32_t size, ds, numitems;

    size = 0;
    numitems = 0;

    // FIXME - naïve implementation: maximizes number of filled trees

    le = t->itemlist.Flink;
    while (le != &t->itemlist) {
        tree_data* td = CONTAINING_RECORD(le, tree_data, list_entry);

        if (!td->ignore) {
            if (t->header.level == 0)
                ds = sizeof(struct btrfs_item) + td->size;
            else
                ds = sizeof(struct btrfs_key_ptr);

            if (numitems == 0 && ds > Vcb->superblock.nodesize - sizeof(struct btrfs_header)) {
                ERR("(%I64x,%x,%I64x) in tree %I64x is too large (%x > %Ix)\n",
                    td->key.objectid, td->key.type, td->key.offset, t->root->id,
                    ds, Vcb->superblock.nodesize - sizeof(struct btrfs_header));
                return STATUS_INTERNAL_ERROR;
            }

            // FIXME - move back if previous item was deleted item with same key
            if (size + ds > Vcb->superblock.nodesize - sizeof(struct btrfs_header))
                return split_tree_at(Vcb, t, td, numitems, size);

            size += ds;
            numitems++;
        }

        le = le->Flink;
    }

    return STATUS_SUCCESS;
}

bool is_tree_unique(device_extension* Vcb, tree* t, PIRP Irp) {
    struct btrfs_key searchkey;
    traverse_ptr tp;
    NTSTATUS Status;
    bool ret = false;
    struct btrfs_extent_item* ei;
    uint8_t* type;

    if (t->uniqueness_determined)
        return t->is_unique;

    if (t->parent && !is_tree_unique(Vcb, t->parent, Irp))
        goto end;

    if (t->has_address) {
        searchkey.objectid = t->header.bytenr;
        searchkey.type = Vcb->superblock.incompat_flags & BTRFS_FEATURE_INCOMPAT_SKINNY_METADATA ? BTRFS_METADATA_ITEM_KEY : BTRFS_EXTENT_ITEM_KEY;
        searchkey.offset = 0xffffffffffffffff;

        Status = find_item(Vcb, Vcb->extent_root, &tp, &searchkey, false, Irp);
        if (!NT_SUCCESS(Status)) {
            ERR("error - find_item returned %08lx\n", Status);
            goto end;
        }

        if (tp.item->key.objectid != t->header.bytenr || (tp.item->key.type != BTRFS_METADATA_ITEM_KEY && tp.item->key.type != BTRFS_EXTENT_ITEM_KEY))
            goto end;

        if (tp.item->key.type == BTRFS_EXTENT_ITEM_KEY && tp.item->size == sizeof(struct btrfs_extent_item_v0))
            goto end;

        if (tp.item->size < sizeof(struct btrfs_extent_item))
            goto end;

        ei = (struct btrfs_extent_item*)tp.item->data;

        if (ei->refs > 1)
            goto end;

        if (tp.item->key.type == BTRFS_EXTENT_ITEM_KEY && ei->flags & BTRFS_EXTENT_FLAG_TREE_BLOCK) {
            struct btrfs_tree_block_info* ei2;

            if (tp.item->size < sizeof(struct btrfs_extent_item) + sizeof(struct btrfs_tree_block_info))
                goto end;

            ei2 = (struct btrfs_tree_block_info*)&ei[1];
            type = (uint8_t*)&ei2[1];
        } else
            type = (uint8_t*)&ei[1];

        if (type >= tp.item->data + tp.item->size || *type != BTRFS_TREE_BLOCK_REF_KEY)
            goto end;
    }

    ret = true;

end:
    t->is_unique = ret;
    t->uniqueness_determined = true;

    return ret;
}

static NTSTATUS try_tree_amalgamate(device_extension* Vcb, tree* t, bool* done,
                                    bool* done_deletions, PIRP Irp) {
    LIST_ENTRY* le;
    tree_data* nextparitem = NULL;
    NTSTATUS Status;
    tree *next_tree, *par;

    *done = false;

    TRACE("trying to amalgamate tree in root %I64x, level %x (size %u)\n", t->root->id, t->header.level, t->size);

    // FIXME - doesn't capture everything, as it doesn't ascend
    le = t->paritem->list_entry.Flink;
    while (le != &t->parent->itemlist) {
        tree_data* td = CONTAINING_RECORD(le, tree_data, list_entry);

        if (!td->ignore) {
            nextparitem = td;
            break;
        }

        le = le->Flink;
    }

    if (!nextparitem)
        return STATUS_SUCCESS;

    TRACE("nextparitem: key = %I64x,%x,%I64x\n", nextparitem->key.objectid, nextparitem->key.type, nextparitem->key.offset);

    if (!nextparitem->treeholder.tree) {
        Status = do_load_tree(Vcb, &nextparitem->treeholder, t->root, t->parent, nextparitem, NULL);
        if (!NT_SUCCESS(Status)) {
            ERR("do_load_tree returned %08lx\n", Status);
            return Status;
        }
    }

    if (!is_tree_unique(Vcb, nextparitem->treeholder.tree, Irp))
        return STATUS_SUCCESS;

    next_tree = nextparitem->treeholder.tree;

    if (!next_tree->updated_extents && next_tree->has_address) {
        Status = update_tree_extents(Vcb, next_tree, Irp);
        if (!NT_SUCCESS(Status)) {
            ERR("update_tree_extents returned %08lx\n", Status);
            return Status;
        }
    }

    if (t->size + next_tree->size <= Vcb->superblock.nodesize - sizeof(struct btrfs_header)) {
        // merge two trees into one

        t->header.nritems += next_tree->header.nritems;
        t->size += next_tree->size;

        if (next_tree->header.level > 0) {
            le = next_tree->itemlist.Flink;

            while (le != &next_tree->itemlist) {
                tree_data* td2 = CONTAINING_RECORD(le, tree_data, list_entry);

                if (td2->treeholder.tree) {
                    td2->treeholder.tree->parent = t;
#ifdef DEBUG_PARANOID
                    if (td2->treeholder.tree->parent && td2->treeholder.tree->parent->header.level <= td2->treeholder.tree->header.level) int3;
#endif
                }

                td2->inserted = true;
                le = le->Flink;
            }
        } else {
            le = next_tree->itemlist.Flink;

            while (le != &next_tree->itemlist) {
                tree_data* td2 = CONTAINING_RECORD(le, tree_data, list_entry);

                if (!td2->inserted && td2->data) {
                    uint8_t* data = alloc_patiently(PagedPool, td2->size);

                    if (!data) {
                        ERR("out of memory\n");
                        return STATUS_INSUFFICIENT_RESOURCES;
                    }

                    RtlCopyMemory(data, td2->data, td2->size);
                    td2->data = data;
                    td2->inserted = true;
                }

                le = le->Flink;
            }
        }

        drop_tree_marks(next_tree);

        t->itemlist.Blink->Flink = next_tree->itemlist.Flink;
        t->itemlist.Blink->Flink->Blink = t->itemlist.Blink;
        t->itemlist.Blink = next_tree->itemlist.Blink;
        t->itemlist.Blink->Flink = &t->itemlist;

        next_tree->itemlist.Flink = next_tree->itemlist.Blink = &next_tree->itemlist;

        next_tree->header.nritems = 0;
        next_tree->size = 0;

        if (next_tree->has_new_address) { // delete associated EXTENT_ITEM
            Status = reduce_tree_extent(Vcb, next_tree->new_address, next_tree,
                                        next_tree->parent->header.owner, Irp);

            if (!NT_SUCCESS(Status)) {
                ERR("reduce_tree_extent returned %08lx\n", Status);
                return Status;
            }
        } else if (next_tree->has_address) {
            Status = reduce_tree_extent(Vcb, next_tree->header.bytenr, next_tree,
                                        next_tree->parent->header.owner, Irp);

            if (!NT_SUCCESS(Status)) {
                ERR("reduce_tree_extent returned %08lx\n", Status);
                return Status;
            }
        }

        if (!nextparitem->ignore) {
            nextparitem->ignore = true;
            next_tree->parent->header.nritems--;
            next_tree->parent->size -= sizeof(struct btrfs_key_ptr);

            *done_deletions = true;
        }

        par = next_tree->parent;
        while (par) {
            set_tree_dirty(par);
            par = par->parent;
        }

        drop_tree_marks(next_tree->parent);
        RemoveEntryList(&nextparitem->list_entry);
        ExFreePool(next_tree->paritem);
        next_tree->paritem = NULL;

        next_tree->root->root_item.bytes_used -= Vcb->superblock.nodesize;

        free_tree(next_tree);

        *done = true;
    } else {
        // rebalance by moving items from second tree into first
        ULONG avg_size = (t->size + next_tree->size) / 2;
        struct btrfs_key firstitem = {0, 0, 0};
        bool changed = false;

        TRACE("attempting rebalance\n");

        drop_tree_marks(next_tree);

        le = next_tree->itemlist.Flink;
        while (le != &next_tree->itemlist && t->size < avg_size && next_tree->header.nritems > 1) {
            tree_data* td = CONTAINING_RECORD(le, tree_data, list_entry);
            ULONG size;

            if (!td->ignore) {
                if (next_tree->header.level == 0)
                    size = sizeof(struct btrfs_item) + td->size;
                else
                    size = sizeof(struct btrfs_key_ptr);
            } else
                size = 0;

            if (t->size + size < Vcb->superblock.nodesize - sizeof(struct btrfs_header)) {
                RemoveEntryList(&td->list_entry);
                InsertTailList(&t->itemlist, &td->list_entry);

                if (next_tree->header.level > 0 && td->treeholder.tree) {
                    td->treeholder.tree->parent = t;
#ifdef DEBUG_PARANOID
                    if (td->treeholder.tree->parent && td->treeholder.tree->parent->header.level <= td->treeholder.tree->header.level) int3;
#endif
                } else if (next_tree->header.level == 0 && !td->inserted && td->size > 0) {
                    uint8_t* data = alloc_patiently(PagedPool, td->size);

                    if (!data) {
                        ERR("out of memory\n");
                        return STATUS_INSUFFICIENT_RESOURCES;
                    }

                    RtlCopyMemory(data, td->data, td->size);
                    td->data = data;
                }

                td->inserted = true;

                if (!td->ignore) {
                    next_tree->size -= size;
                    t->size += size;
                    next_tree->header.nritems--;
                    t->header.nritems++;
                }

                changed = true;
            } else
                break;

            le = next_tree->itemlist.Flink;
        }

        le = next_tree->itemlist.Flink;
        while (le != &next_tree->itemlist) {
            tree_data* td = CONTAINING_RECORD(le, tree_data, list_entry);

            if (!td->ignore) {
                firstitem = td->key;
                break;
            }

            le = le->Flink;
        }

        // FIXME - once ascension is working, make this work with parent's parent, etc.
        if (next_tree->paritem)
            next_tree->paritem->key = firstitem;

        par = next_tree;
        while (par) {
            set_tree_dirty(par);
            par = par->parent;
        }

        if (changed)
            *done = true;
    }

    return STATUS_SUCCESS;
}

static NTSTATUS update_extent_level(device_extension* Vcb, uint64_t address, tree* t, uint8_t level, PIRP Irp) {
    struct btrfs_key searchkey;
    traverse_ptr tp;
    NTSTATUS Status;

    if (Vcb->superblock.incompat_flags & BTRFS_FEATURE_INCOMPAT_SKINNY_METADATA) {
        searchkey.objectid = address;
        searchkey.type = BTRFS_METADATA_ITEM_KEY;
        searchkey.offset = t->header.level;

        Status = find_item(Vcb, Vcb->extent_root, &tp, &searchkey, false, Irp);
        if (!NT_SUCCESS(Status)) {
            ERR("error - find_item returned %08lx\n", Status);
            return Status;
        }

        if (!keycmp(tp.item->key, searchkey)) {
            EXTENT_ITEM_SKINNY_METADATA* eism;

            if (tp.item->size > 0) {
                eism = alloc_patiently(PagedPool, tp.item->size);

                if (!eism) {
                    ERR("out of memory\n");
                    return STATUS_INSUFFICIENT_RESOURCES;
                }

                RtlCopyMemory(eism, tp.item->data, tp.item->size);
            } else
                eism = NULL;

            Status = delete_tree_item(Vcb, &tp);
            if (!NT_SUCCESS(Status)) {
                ERR("delete_tree_item returned %08lx\n", Status);
                if (eism) ExFreePool(eism);
                return Status;
            }

            Status = insert_tree_item(Vcb, Vcb->extent_root, address, BTRFS_METADATA_ITEM_KEY, level, eism, tp.item->size, NULL, Irp);
            if (!NT_SUCCESS(Status)) {
                ERR("insert_tree_item returned %08lx\n", Status);
                if (eism) ExFreePool(eism);
                return Status;
            }

            return STATUS_SUCCESS;
        }
    }

    searchkey.objectid = address;
    searchkey.type = BTRFS_EXTENT_ITEM_KEY;
    searchkey.offset = 0xffffffffffffffff;

    Status = find_item(Vcb, Vcb->extent_root, &tp, &searchkey, false, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("error - find_item returned %08lx\n", Status);
        return Status;
    }

    if (tp.item->key.objectid == searchkey.objectid && tp.item->key.type == searchkey.type) {
        struct btrfs_extent_item* ei;
        struct btrfs_tree_block_info* tbi;

        if (tp.item->size < sizeof(struct btrfs_extent_item) + sizeof(struct btrfs_tree_block_info)) {
            ERR("(%I64x,%x,%I64x) was %u bytes, expected at least %Iu\n", tp.item->key.objectid, tp.item->key.type, tp.item->key.offset, tp.item->size, sizeof(struct btrfs_extent_item) + sizeof(struct btrfs_tree_block_info));
            return STATUS_INTERNAL_ERROR;
        }

        ei = alloc_patiently(PagedPool, tp.item->size);

        if (!ei) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        RtlCopyMemory(ei, tp.item->data, tp.item->size);

        Status = delete_tree_item(Vcb, &tp);
        if (!NT_SUCCESS(Status)) {
            ERR("delete_tree_item returned %08lx\n", Status);
            ExFreePool(ei);
            return Status;
        }

        tbi = (struct btrfs_tree_block_info*)&ei[1];

        tbi->level = level;

        Status = insert_tree_item(Vcb, Vcb->extent_root, tp.item->key.objectid, tp.item->key.type, tp.item->key.offset, ei, tp.item->size, NULL, Irp);
        if (!NT_SUCCESS(Status)) {
            ERR("insert_tree_item returned %08lx\n", Status);
            ExFreePool(ei);
            return Status;
        }

        return STATUS_SUCCESS;
    }

    ERR("could not find EXTENT_ITEM for address %I64x\n", address);

    return STATUS_INTERNAL_ERROR;
}

static NTSTATUS update_tree_extents_recursive(device_extension* Vcb, tree* t,
                                              PIRP Irp) {
    NTSTATUS Status;

    if (t->parent && !t->parent->updated_extents && t->parent->has_address) {
        Status = update_tree_extents_recursive(Vcb, t->parent, Irp);
        if (!NT_SUCCESS(Status))
            return Status;
    }

    Status = update_tree_extents(Vcb, t, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("update_tree_extents returned %08lx\n", Status);
        return Status;
    }

    return STATUS_SUCCESS;
}

static NTSTATUS do_splits(device_extension* Vcb, PIRP Irp) {
    ULONG level, max_level;
    uint32_t min_size, min_size_fst;
    bool empty, done_deletions = false;
    NTSTATUS Status;
    tree* t;

    TRACE("(%p)\n", Vcb);

    max_level = 0;

    for (level = 0; level <= 255; level++) {
        LIST_ENTRY *le, *nextle;

        empty = true;

        TRACE("doing level %lu\n", level);

        le = Vcb->dirty_trees.Flink;

        while (le != &Vcb->dirty_trees) {
            t = CONTAINING_RECORD(le, tree, list_entry_dirty);

            nextle = le->Flink;

            if (t->write && t->header.level == level) {
                empty = false;

                if (t->header.nritems == 0) {
                    if (t->parent) {
                        done_deletions = true;

                        TRACE("deleting tree in root %I64x\n", t->root->id);

                        t->root->root_item.bytes_used -= Vcb->superblock.nodesize;

                        if (t->has_new_address) { // delete associated EXTENT_ITEM
                            Status = reduce_tree_extent(Vcb, t->new_address, t,
                                                        t->parent->header.owner,
                                                        Irp);

                            if (!NT_SUCCESS(Status)) {
                                ERR("reduce_tree_extent returned %08lx\n", Status);
                                return Status;
                            }

                            t->has_new_address = false;
                        } else if (t->has_address) {
                            Status = reduce_tree_extent(Vcb,t->header.bytenr, t,
                                                        t->parent->header.owner,
                                                        Irp);

                            if (!NT_SUCCESS(Status)) {
                                ERR("reduce_tree_extent returned %08lx\n", Status);
                                return Status;
                            }

                            t->has_address = false;
                        }

                        if (!t->paritem->ignore) {
                            t->paritem->ignore = true;
                            t->parent->header.nritems--;
                            t->parent->size -= sizeof(struct btrfs_key_ptr);
                        }

                        drop_tree_marks(t->parent);
                        RemoveEntryList(&t->paritem->list_entry);
                        ExFreePool(t->paritem);
                        t->paritem = NULL;

                        free_tree(t);
                    } else if (t->header.level != 0) {
                        if (t->has_new_address) {
                            Status = update_extent_level(Vcb, t->new_address, t, 0, Irp);

                            if (!NT_SUCCESS(Status)) {
                                ERR("update_extent_level returned %08lx\n", Status);
                                return Status;
                            }
                        }

                        t->header.level = 0;
                    }
                } else if (t->size > Vcb->superblock.nodesize - sizeof(struct btrfs_header)) {
                    TRACE("splitting overlarge tree (%x > %Ix)\n", t->size, Vcb->superblock.nodesize - sizeof(struct btrfs_header));

                    if (!t->updated_extents && t->has_address) {
                        Status = update_tree_extents_recursive(Vcb, t, Irp);
                        if (!NT_SUCCESS(Status)) {
                            ERR("update_tree_extents_recursive returned %08lx\n", Status);
                            return Status;
                        }
                    }

                    Status = split_tree(Vcb, t);

                    if (!NT_SUCCESS(Status)) {
                        ERR("split_tree returned %08lx\n", Status);
                        return Status;
                    }

                    nextle = le->Flink; // everything else goes into a new node, which might itself need splitting
                }
            }

            le = nextle;
        }

        if (!empty) {
            max_level = level;
        } else {
            TRACE("nothing found for level %lu\n", level);
            break;
        }
    }

    min_size = (Vcb->superblock.nodesize - sizeof(struct btrfs_header)) / 2;
    min_size_fst = (Vcb->superblock.nodesize - sizeof(struct btrfs_header)) / 4;

    for (level = 0; level <= max_level; level++) {
        LIST_ENTRY* le;

        le = Vcb->dirty_trees.Flink;

        while (le != &Vcb->dirty_trees) {
            t = CONTAINING_RECORD(le, tree, list_entry_dirty);

            if (t->write && t->header.level == level && t->header.nritems > 0 && t->parent &&
                ((t->size < min_size && t->root->id != BTRFS_FREE_SPACE_TREE_OBJECTID) || (t->size < min_size_fst && t->root->id == BTRFS_FREE_SPACE_TREE_OBJECTID)) &&
                is_tree_unique(Vcb, t, Irp)) {
                bool done;

                do {
                    Status = try_tree_amalgamate(Vcb, t, &done, &done_deletions,
                                                 Irp);
                    if (!NT_SUCCESS(Status)) {
                        ERR("try_tree_amalgamate returned %08lx\n", Status);
                        return Status;
                    }
                } while (done && t->size < min_size);
            }

            le = le->Flink;
        }
    }

    // simplify trees if top tree only has one entry

    if (done_deletions) {
        for (level = max_level; level > 0; level--) {
            LIST_ENTRY *le, *nextle;

            le = Vcb->dirty_trees.Flink;
            while (le != &Vcb->dirty_trees) {
                nextle = le->Flink;
                t = CONTAINING_RECORD(le, tree, list_entry_dirty);

                if (t->write && t->header.level == level) {
                    // If there's no new address it has just become the root, and allocate_tree_extents has to
                    // see it first.
                    if (!t->parent && t->header.nritems == 1 && t->has_new_address) {
                        LIST_ENTRY* le2 = t->itemlist.Flink;
                        tree_data* td = NULL;
                        tree* child_tree = NULL;

                        while (le2 != &t->itemlist) {
                            td = CONTAINING_RECORD(le2, tree_data, list_entry);
                            if (!td->ignore)
                                break;
                            le2 = le2->Flink;
                        }

                        TRACE("deleting top-level tree in root %I64x with one item\n", t->root->id);

                        // delete associated EXTENT_ITEM
                        Status = reduce_tree_extent(Vcb, t->new_address, t, t->header.owner, Irp);
                        if (!NT_SUCCESS(Status)) {
                            ERR("reduce_tree_extent returned %08lx\n", Status);
                            return Status;
                        }

                        t->has_new_address = false;

                        if (!td->treeholder.tree) { // load first item if not already loaded
                            struct btrfs_key searchkey = {0,0,0};
                            traverse_ptr tp;

                            Status = find_item(Vcb, t->root, &tp, &searchkey, false, Irp);
                            if (!NT_SUCCESS(Status)) {
                                ERR("error - find_item returned %08lx\n", Status);
                                return Status;
                            }
                        }

                        child_tree = td->treeholder.tree;

                        if (!child_tree) {
                            ERR("only child of root %I64x's top tree isn't loaded\n", t->root->id);
                            return STATUS_INTERNAL_ERROR;
                        }

                        child_tree->parent = NULL;
                        child_tree->paritem = NULL;

                        // Do this even if nothing in it has changed. The ROOT_ITEM only gets updated for
                        // trees that are written, and would otherwise still point to the block that we've
                        // just freed.
                        set_tree_dirty(child_tree);

                        t->root->root_item.bytes_used -= Vcb->superblock.nodesize;

                        free_tree(t);

                        child_tree->root->treeholder.tree = child_tree;
                    }
                }

                le = nextle;
            }
        }
    }

    return STATUS_SUCCESS;
}

static NTSTATUS remove_root_extents(device_extension* Vcb, root* r, tree_holder* th,
                                    uint8_t level, tree* parent, PIRP Irp) {
    NTSTATUS Status;

    if (!th->tree) {
        uint8_t* buf;
        chunk* c;

        buf = alloc_patiently(PagedPool, Vcb->superblock.nodesize);
        if (!buf) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        Status = read_data(Vcb, th->address, Vcb->superblock.nodesize, NULL, true, buf, NULL,
                           &c, Irp, th->generation, false, NormalPagePriority);
        if (!NT_SUCCESS(Status)) {
            ERR("read_data returned 0x%08lx\n", Status);
            ExFreePool(buf);
            return Status;
        }

        Status = load_tree(Vcb, th->address, buf, r, &th->tree);

        if (!th->tree || th->tree->buf != buf)
            ExFreePool(buf);

        if (!NT_SUCCESS(Status)) {
            ERR("load_tree(%I64x) returned %08lx\n", th->address, Status);
            return Status;
        }
    }

    if (level > 0) {
        LIST_ENTRY* le = th->tree->itemlist.Flink;

        while (le != &th->tree->itemlist) {
            tree_data* td = CONTAINING_RECORD(le, tree_data, list_entry);

            if (!td->ignore) {
                Status = remove_root_extents(Vcb, r, &td->treeholder, th->tree->header.level - 1,
                                             th->tree, Irp);

                if (!NT_SUCCESS(Status)) {
                    ERR("remove_root_extents returned %08lx\n", Status);
                    return Status;
                }
            }

            le = le->Flink;
        }
    }

    if (th->tree && !th->tree->updated_extents && th->tree->has_address) {
        Status = update_tree_extents(Vcb, th->tree, Irp);
        if (!NT_SUCCESS(Status)) {
            ERR("update_tree_extents returned %08lx\n", Status);
            return Status;
        }
    }

    if (!th->tree || th->tree->has_address) {
        Status = reduce_tree_extent(Vcb, th->address, NULL, parent ? parent->header.owner : r->id,
                                    Irp);

        if (!NT_SUCCESS(Status)) {
            ERR("reduce_tree_extent(%I64x) returned %08lx\n", th->address, Status);
            return Status;
        }
    }

    return STATUS_SUCCESS;
}

static NTSTATUS drop_root(device_extension* Vcb, root* r, PIRP Irp) {
    NTSTATUS Status;
    struct btrfs_key searchkey;
    traverse_ptr tp;

    Status = remove_root_extents(Vcb, r, &r->treeholder, r->root_item.level,
                                 NULL, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("remove_root_extents returned %08lx\n", Status);
        return Status;
    }

    // remove entries in uuid root (tree 9)
    if (Vcb->uuid_root) {
        RtlCopyMemory(&searchkey.objectid, &r->root_item.uuid[0], sizeof(uint64_t));
        searchkey.type = BTRFS_UUID_KEY_SUBVOL;
        RtlCopyMemory(&searchkey.offset, &r->root_item.uuid[sizeof(uint64_t)],
                      sizeof(uint64_t));

        if (searchkey.objectid != 0 || searchkey.offset != 0) {
            Status = find_item(Vcb, Vcb->uuid_root, &tp, &searchkey, false, Irp);
            if (!NT_SUCCESS(Status)) {
                WARN("find_item returned %08lx\n", Status);
            } else {
                if (!keycmp(tp.item->key, searchkey)) {
                    Status = delete_tree_item(Vcb, &tp);
                    if (!NT_SUCCESS(Status)) {
                        ERR("delete_tree_item returned %08lx\n", Status);
                        return Status;
                    }
                } else
                    WARN("could not find (%I64x,%x,%I64x) in uuid tree\n", searchkey.objectid, searchkey.type, searchkey.offset);
            }
        }

        if (r->root_item.rtransid > 0) {
            RtlCopyMemory(&searchkey.objectid, &r->root_item.received_uuid[0],
                          sizeof(uint64_t));
            searchkey.type = BTRFS_UUID_KEY_RECEIVED_SUBVOL;
            RtlCopyMemory(&searchkey.offset, &r->root_item.received_uuid[sizeof(uint64_t)],
                          sizeof(uint64_t));

            Status = find_item(Vcb, Vcb->uuid_root, &tp, &searchkey, false, Irp);
            if (!NT_SUCCESS(Status))
                WARN("find_item returned %08lx\n", Status);
            else {
                if (!keycmp(tp.item->key, searchkey)) {
                    if (tp.item->size == sizeof(uint64_t)) {
                        uint64_t* id = (uint64_t*)tp.item->data;

                        if (*id == r->id) {
                            Status = delete_tree_item(Vcb, &tp);
                            if (!NT_SUCCESS(Status)) {
                                ERR("delete_tree_item returned %08lx\n", Status);
                                return Status;
                            }
                        }
                    } else if (tp.item->size > sizeof(uint64_t)) {
                        ULONG i;
                        uint64_t* ids = (uint64_t*)tp.item->data;

                        for (i = 0; i < tp.item->size / sizeof(uint64_t); i++) {
                            if (ids[i] == r->id) {
                                uint64_t* ne;

                                ne = alloc_patiently(PagedPool, tp.item->size - sizeof(uint64_t));
                                if (!ne) {
                                    ERR("out of memory\n");
                                    return STATUS_INSUFFICIENT_RESOURCES;
                                }

                                if (i > 0)
                                    RtlCopyMemory(ne, ids, sizeof(uint64_t) * i);

                                if ((i + 1) * sizeof(uint64_t) < tp.item->size)
                                    RtlCopyMemory(&ne[i], &ids[i + 1], tp.item->size - ((i + 1) * sizeof(uint64_t)));

                                Status = delete_tree_item(Vcb, &tp);
                                if (!NT_SUCCESS(Status)) {
                                    ERR("delete_tree_item returned %08lx\n", Status);
                                    ExFreePool(ne);
                                    return Status;
                                }

                                Status = insert_tree_item(Vcb, Vcb->uuid_root, tp.item->key.objectid, tp.item->key.type, tp.item->key.offset,
                                                          ne, tp.item->size - sizeof(uint64_t), NULL, Irp);
                                if (!NT_SUCCESS(Status)) {
                                    ERR("insert_tree_item returned %08lx\n", Status);
                                    ExFreePool(ne);
                                    return Status;
                                }

                                break;
                            }
                        }
                    }
                } else
                    WARN("could not find (%I64x,%x,%I64x) in uuid tree\n", searchkey.objectid, searchkey.type, searchkey.offset);
            }
        }
    }

    // delete ROOT_ITEM

    searchkey.objectid = r->id;
    searchkey.type = BTRFS_ROOT_ITEM_KEY;
    searchkey.offset = 0xffffffffffffffff;

    Status = find_item(Vcb, Vcb->root_root, &tp, &searchkey, false, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("find_item returned %08lx\n", Status);
        return Status;
    }

    if (tp.item->key.objectid == searchkey.objectid && tp.item->key.type == searchkey.type) {
        Status = delete_tree_item(Vcb, &tp);

        if (!NT_SUCCESS(Status)) {
            ERR("delete_tree_item returned %08lx\n", Status);
            return Status;
        }
    } else
        WARN("could not find (%I64x,%x,%I64x) in root_root\n", searchkey.objectid, searchkey.type, searchkey.offset);

    // delete items in tree cache

    free_trees_root(Vcb, r);

    return STATUS_SUCCESS;
}

static NTSTATUS drop_roots(device_extension* Vcb, PIRP Irp) {
    LIST_ENTRY *le = Vcb->drop_roots.Flink, *le2;
    NTSTATUS Status;

    while (le != &Vcb->drop_roots) {
        root* r = CONTAINING_RECORD(le, root, list_entry);

        le2 = le->Flink;

        Status = drop_root(Vcb, r, Irp);
        if (!NT_SUCCESS(Status)) {
            ERR("drop_root(%I64x) returned %08lx\n", r->id, Status);
            return Status;
        }

        le = le2;
    }

    return STATUS_SUCCESS;
}

NTSTATUS update_dev_item(device_extension* Vcb, device* device, PIRP Irp) {
    struct btrfs_key searchkey;
    traverse_ptr tp;
    struct btrfs_dev_item* di;
    NTSTATUS Status;

    searchkey.objectid = 1;
    searchkey.type = BTRFS_DEV_ITEM_KEY;
    searchkey.offset = device->devitem.devid;

    Status = find_item(Vcb, Vcb->chunk_root, &tp, &searchkey, false, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("error - find_item returned %08lx\n", Status);
        return Status;
    }

    if (keycmp(tp.item->key, searchkey)) {
        ERR("error - could not find btrfs_dev_item for device %I64x\n", device->devitem.devid);
        return STATUS_INTERNAL_ERROR;
    }

    Status = delete_tree_item(Vcb, &tp);
    if (!NT_SUCCESS(Status)) {
        ERR("delete_tree_item returned %08lx\n", Status);
        return Status;
    }

    di = alloc_patiently(PagedPool, sizeof(struct btrfs_dev_item));
    if (!di) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlCopyMemory(di, &device->devitem, sizeof(struct btrfs_dev_item));

    Status = insert_tree_item(Vcb, Vcb->chunk_root, 1, BTRFS_DEV_ITEM_KEY, device->devitem.devid, di, sizeof(struct btrfs_dev_item), NULL, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("insert_tree_item returned %08lx\n", Status);
        ExFreePool(di);
        return Status;
    }

    return STATUS_SUCCESS;
}

static void regen_bootstrap(device_extension* Vcb) {
    sys_chunk* sc2;
    USHORT i = 0;
    LIST_ENTRY* le;

    i = 0;
    le = Vcb->sys_chunks.Flink;
    while (le != &Vcb->sys_chunks) {
        sc2 = CONTAINING_RECORD(le, sys_chunk, list_entry);

        TRACE("%I64x,%x,%I64x\n", sc2->key.objectid, sc2->key.type, sc2->key.offset);

        RtlCopyMemory(&Vcb->superblock.sys_chunk_array[i], &sc2->key, sizeof(struct btrfs_key));
        i += sizeof(struct btrfs_key);

        RtlCopyMemory(&Vcb->superblock.sys_chunk_array[i], sc2->data, sc2->size);
        i += sc2->size;

        le = le->Flink;
    }
}

static NTSTATUS add_to_bootstrap(device_extension* Vcb, uint64_t objectid, uint8_t type, uint64_t offset, void* data, uint16_t size) {
    sys_chunk* sc;
    LIST_ENTRY* le;

    if (Vcb->superblock.sys_chunk_array_size + sizeof(struct btrfs_key) + size > BTRFS_SYSTEM_CHUNK_ARRAY_SIZE) {
        ERR("error - bootstrap is full\n");
        return STATUS_INTERNAL_ERROR;
    }

    sc = alloc_patiently(PagedPool, sizeof(sys_chunk));
    if (!sc) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    sc->key.objectid = objectid;
    sc->key.type = type;
    sc->key.offset = offset;
    sc->size = size;
    sc->data = alloc_patiently(PagedPool, sc->size);
    if (!sc->data) {
        ERR("out of memory\n");
        ExFreePool(sc);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlCopyMemory(sc->data, data, sc->size);

    le = Vcb->sys_chunks.Flink;
    while (le != &Vcb->sys_chunks) {
        sys_chunk* sc2 = CONTAINING_RECORD(le, sys_chunk, list_entry);

        if (keycmp(sc2->key, sc->key) == 1)
            break;

        le = le->Flink;
    }
    InsertTailList(le, &sc->list_entry);

    Vcb->superblock.sys_chunk_array_size += sizeof(struct btrfs_key) + size;

    regen_bootstrap(Vcb);

    return STATUS_SUCCESS;
}

static NTSTATUS create_chunk(device_extension* Vcb, chunk* c, PIRP Irp) {
    struct btrfs_chunk* ci;
    struct btrfs_block_group_item* bgi;
    uint16_t i, factor;
    NTSTATUS Status;

    ci = alloc_patiently(PagedPool, c->size);
    if (!ci) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlCopyMemory(ci, c->chunk_item, c->size);

    Status = insert_tree_item(Vcb, Vcb->chunk_root, 0x100, BTRFS_CHUNK_ITEM_KEY, c->offset, ci, c->size, NULL, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("insert_tree_item failed\n");
        ExFreePool(ci);
        return Status;
    }

    if (c->chunk_item->type & BTRFS_BLOCK_GROUP_SYSTEM) {
        Status = add_to_bootstrap(Vcb, 0x100, BTRFS_CHUNK_ITEM_KEY, c->offset, ci, c->size);
        if (!NT_SUCCESS(Status)) {
            ERR("add_to_bootstrap returned %08lx\n", Status);
            return Status;
        }
    }

    // add BLOCK_GROUP_ITEM to tree 2

    bgi = alloc_patiently(PagedPool, sizeof(struct btrfs_block_group_item));
    if (!bgi) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    bgi->used = c->used;
    bgi->chunk_objectid = 0x100;
    bgi->flags = c->chunk_item->type;

    Status = insert_tree_item(Vcb, Vcb->block_group_root ? Vcb->block_group_root : Vcb->extent_root, c->offset,
                              BTRFS_BLOCK_GROUP_ITEM_KEY, c->chunk_item->length, bgi, sizeof(struct btrfs_block_group_item), NULL, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("insert_tree_item failed\n");
        ExFreePool(bgi);
        return Status;
    }

    if (c->chunk_item->type & BTRFS_BLOCK_GROUP_RAID0)
        factor = c->chunk_item->num_stripes;
    else if (c->chunk_item->type & BTRFS_BLOCK_GROUP_RAID10)
        factor = c->chunk_item->num_stripes / c->chunk_item->sub_stripes;
    else if (c->chunk_item->type & BTRFS_BLOCK_GROUP_RAID5)
        factor = c->chunk_item->num_stripes - 1;
    else if (c->chunk_item->type & BTRFS_BLOCK_GROUP_RAID6)
        factor = c->chunk_item->num_stripes - 2;
    else // SINGLE, DUPLICATE, RAID1, RAID1C3, RAID1C4
        factor = 1;

    // add DEV_EXTENTs to tree 4

    for (i = 0; i < c->chunk_item->num_stripes; i++) {
        struct btrfs_dev_extent* de;

        de = alloc_patiently(PagedPool, sizeof(struct btrfs_dev_extent));
        if (!de) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        de->chunk_tree = Vcb->chunk_root->id;
        de->chunk_objectid = 0x100;
        de->chunk_offset = c->offset;
        de->length = c->chunk_item->length / factor;
        memcpy(de->chunk_tree_uuid, Vcb->chunk_root->treeholder.tree->header.chunk_tree_uuid,
               BTRFS_UUID_SIZE);

        Status = insert_tree_item(Vcb, Vcb->dev_root, c->devices[i]->devitem.devid, BTRFS_DEV_EXTENT_KEY, c->chunk_item->stripe[i].offset, de, sizeof(struct btrfs_dev_extent), NULL, Irp);
        if (!NT_SUCCESS(Status)) {
            ERR("insert_tree_item returned %08lx\n", Status);
            ExFreePool(de);
            return Status;
        }

        // FIXME - no point in calling this twice for the same device
        Status = update_dev_item(Vcb, c->devices[i], Irp);
        if (!NT_SUCCESS(Status)) {
            ERR("update_dev_item returned %08lx\n", Status);
            return Status;
        }
    }

    c->created = false;
    c->oldused = c->used;

    Vcb->superblock.bytes_used += c->used;

    return STATUS_SUCCESS;
}

static void remove_from_bootstrap(device_extension* Vcb, uint64_t objectid, uint8_t type, uint64_t offset) {
    sys_chunk* sc2;
    LIST_ENTRY* le;

    le = Vcb->sys_chunks.Flink;
    while (le != &Vcb->sys_chunks) {
        sc2 = CONTAINING_RECORD(le, sys_chunk, list_entry);

        if (sc2->key.objectid == objectid && sc2->key.type == type && sc2->key.offset == offset) {
            RemoveEntryList(&sc2->list_entry);

            Vcb->superblock.sys_chunk_array_size -= sizeof(struct btrfs_key) + sc2->size;

            ExFreePool(sc2->data);
            ExFreePool(sc2);
            regen_bootstrap(Vcb);
            return;
        }

        le = le->Flink;
    }
}

static NTSTATUS set_xattr(device_extension* Vcb, LIST_ENTRY* batchlist, root* subvol, uint64_t inode, char* name, uint16_t namelen,
                          uint32_t crc32, uint8_t* data, uint32_t datalen) {
    NTSTATUS Status;
    uint16_t xasize;
    struct btrfs_dir_item* xa;

    TRACE("(%p, %I64x, %I64x, %.*s, %08x, %p, %u)\n", Vcb, subvol->id, inode, namelen, name, crc32, data, datalen);

    // this is checked when the xattr is set, so it shouldn't happen
    if (datalen > max_xattr_value(Vcb, namelen)) {
        ERR("xattr %.*s of inode %I64x is too long (%u bytes)\n", namelen, name, inode, datalen);
        return STATUS_INTERNAL_ERROR;
    }

    xasize = (uint16_t)(sizeof(struct btrfs_dir_item) + namelen + datalen);

    xa = alloc_patiently(PagedPool, xasize);
    if (!xa) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    xa->location.objectid = 0;
    xa->location.type = 0;
    xa->location.offset = 0;
    xa->transid = Vcb->superblock.generation;
    xa->data_len = (uint16_t)datalen;
    xa->name_len = namelen;
    xa->type = BTRFS_FT_XATTR;
    RtlCopyMemory(&xa[1], name, namelen);
    RtlCopyMemory((uint8_t*)&xa[1] + namelen, data, datalen);

    Status = insert_tree_item_batch(batchlist, Vcb, subvol, inode, BTRFS_XATTR_ITEM_KEY, crc32, xa, xasize, Batch_SetXattr);
    if (!NT_SUCCESS(Status)) {
        ERR("insert_tree_item_batch returned %08lx\n", Status);
        ExFreePool(xa);
        return Status;
    }

    return STATUS_SUCCESS;
}

static NTSTATUS delete_xattr(device_extension* Vcb, LIST_ENTRY* batchlist, root* subvol, uint64_t inode, char* name,
                             uint16_t namelen, uint32_t crc32) {
    NTSTATUS Status;
    uint16_t xasize;
    struct btrfs_dir_item* xa;

    TRACE("(%p, %I64x, %I64x, %.*s, %08x)\n", Vcb, subvol->id, inode, namelen, name, crc32);

    xasize = (uint16_t)sizeof(struct btrfs_dir_item) + namelen;

    xa = alloc_patiently(PagedPool, xasize);
    if (!xa) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    xa->location.objectid = 0;
    xa->location.type = 0;
    xa->location.offset = 0;
    xa->transid = Vcb->superblock.generation;
    xa->data_len = 0;
    xa->name_len = namelen;
    xa->type = BTRFS_FT_XATTR;
    RtlCopyMemory(&xa[1], name, namelen);

    Status = insert_tree_item_batch(batchlist, Vcb, subvol, inode, BTRFS_XATTR_ITEM_KEY, crc32, xa, xasize, Batch_DeleteXattr);
    if (!NT_SUCCESS(Status)) {
        ERR("insert_tree_item_batch returned %08lx\n", Status);
        ExFreePool(xa);
        return Status;
    }

    return STATUS_SUCCESS;
}

static NTSTATUS insert_sparse_extent(fcb* fcb, LIST_ENTRY* batchlist, uint64_t start, uint64_t length) {
    NTSTATUS Status;
    struct btrfs_file_extent_item* ed;

    TRACE("((%I64x, %I64x), %I64x, %I64x)\n", fcb->subvol->id, fcb->inode, start, length);

    ed = alloc_patiently(PagedPool, sizeof(struct btrfs_file_extent_item));
    if (!ed) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    ed->generation = fcb->Vcb->superblock.generation;
    ed->ram_bytes = length;
    ed->compression = BTRFS_COMPRESS_NONE;
    ed->encryption = 0;
    ed->other_encoding = 0;
    ed->type = BTRFS_FILE_EXTENT_REG;
    ed->disk_bytenr = 0;
    ed->disk_num_bytes = 0;
    ed->offset = 0;
    ed->num_bytes = length;

    Status = insert_tree_item_batch(batchlist, fcb->Vcb, fcb->subvol, fcb->inode, BTRFS_EXTENT_DATA_KEY, start, ed, sizeof(struct btrfs_file_extent_item), Batch_Insert);
    if (!NT_SUCCESS(Status)) {
        ERR("insert_tree_item_batch returned %08lx\n", Status);
        ExFreePool(ed);
        return Status;
    }

    return STATUS_SUCCESS;
}

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(suppress: 28194)
#endif
static NTSTATUS insert_tree_item_batch(LIST_ENTRY* batchlist, device_extension* Vcb, root* r, uint64_t objid,
                                       uint8_t objtype, uint64_t offset, _In_opt_ _When_(return >= 0, __drv_aliasesMem) void* data,
                                       uint16_t datalen, enum batch_operation operation) {
    LIST_ENTRY* le;
    batch_root* br = NULL;
    batch_item* bi;

    le = batchlist->Flink;
    while (le != batchlist) {
        batch_root* br2 = CONTAINING_RECORD(le, batch_root, list_entry);

        if (br2->r == r) {
            br = br2;
            break;
        }

        le = le->Flink;
    }

    if (!br) {
        br = alloc_patiently(PagedPool, sizeof(batch_root));
        if (!br) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        br->r = r;
        InitializeListHead(&br->items);
        br->unsorted = false;
        InsertTailList(batchlist, &br->list_entry);
    }

    bi = alloc_item_patiently(&Vcb->batch_item_lookaside);
    if (!bi) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    bi->key.objectid = objid;
    bi->key.type = objtype;
    bi->key.offset = offset;
    bi->data = data;
    bi->datalen = datalen;
    bi->operation = operation;

    if (!IsListEmpty(&br->items) && compare_batch_items(CONTAINING_RECORD(br->items.Blink, batch_item, list_entry), bi) > 0)
        br->unsorted = true;

    InsertTailList(&br->items, &bi->list_entry);

    return STATUS_SUCCESS;
}
#ifdef _MSC_VER
#pragma warning(pop)
#endif

typedef struct {
    uint64_t address;
    uint64_t length;
    uint64_t offset;
    bool changed;
    chunk* chunk;
    uint64_t skip_start;
    uint64_t skip_end;
    uint32_t first; // index of the first of the sorted extents in this item
    uint32_t num;
} extent_range;


static __inline bool extent_before(const extent* a, const extent* b, bool by_csum) {
    if (by_csum)
        return csum_address(a) < csum_address(b);

    if (a->extent_data.disk_bytenr != b->extent_data.disk_bytenr)
        return a->extent_data.disk_bytenr < b->extent_data.disk_bytenr;

    return a->offset < b->offset;
}

static void sift_extent_down(extent** exts, uint32_t pos, uint32_t num, bool by_csum) {
    extent* ext = exts[pos];

    while (true) {
        uint32_t child = (2 * pos) + 1;

        if (child >= num)
            break;

        if (child + 1 < num && extent_before(exts[child], exts[child + 1], by_csum))
            child++;

        if (!extent_before(ext, exts[child], by_csum))
            break;

        exts[pos] = exts[child];
        pos = child;
    }

    exts[pos] = ext;
}

// Sorts by the extent's address, or by the address its checksums are for. This is a heapsort, as it needs
// neither recursion nor extra memory.
static void sort_extents(extent** exts, uint32_t num, bool by_csum) {
    uint32_t i;

    for (i = num / 2; i > 0; i--) {
        sift_extent_down(exts, i - 1, num, by_csum);
    }

    for (i = num; i > 1; i--) {
        extent* last = exts[i - 1];

        exts[i - 1] = exts[0];
        exts[0] = last;
        sift_extent_down(exts, 0, i - 1, by_csum);
    }
}

#define CSUM_RUN_SECTORS 65536

// Adds the checksums of newly written data to the checksum tree. Space is mostly allocated in the order of
// the writes, so data written at random offsets in a file is usually contiguous on disk. Going by address
// lets us add the checksums together, rather than replacing an item with one slightly longer for each write.
static NTSTATUS add_new_checksums(fcb* fcb, PIRP Irp) {
    device_extension* Vcb = fcb->Vcb;
    extent** exts;
    uint8_t* run = NULL;
    uint32_t num_exts = 0;
    uint64_t count = 0, total = 0;
    NTSTATUS Status = STATUS_SUCCESS;
    LIST_ENTRY* le;
    uint32_t i;

    le = fcb->extents.Flink;
    while (le != &fcb->extents) {
        extent* ext = CONTAINING_RECORD(le, extent, list_entry);

        if (has_new_checksums(ext)) {
            count++;
            total += csum_sectors(fcb, ext);
        }

        le = le->Flink;
    }

    if (count == 0)
        return STATUS_SUCCESS;

    exts = count > 1 && count < 0x7fffffff ? alloc_patiently(PagedPool, (SIZE_T)count * sizeof(extent*)) : NULL;

    if (!exts) { // do them one at a time instead
        le = fcb->extents.Flink;
        while (le != &fcb->extents) {
            extent* ext = CONTAINING_RECORD(le, extent, list_entry);

            if (has_new_checksums(ext)) {
                Status = add_checksum_entry(Vcb, csum_address(ext), (ULONG)csum_sectors(fcb, ext), ext->csum, Irp);
                if (!NT_SUCCESS(Status))
                    return Status;
            }

            le = le->Flink;
        }

        return STATUS_SUCCESS;
    }

    le = fcb->extents.Flink;
    while (le != &fcb->extents) {
        extent* ext = CONTAINING_RECORD(le, extent, list_entry);

        if (has_new_checksums(ext))
            exts[num_exts++] = ext;

        le = le->Flink;
    }

    sort_extents(exts, num_exts, true);

    run = alloc_patiently(PagedPool, (SIZE_T)min(total, CSUM_RUN_SECTORS) * Vcb->csum_size);

    for (i = 0; i < num_exts; ) {
        uint64_t address = csum_address(exts[i]), sectors = 0;
        uint32_t first = i;

        while (i < num_exts && csum_address(exts[i]) == address + (sectors << Vcb->sector_shift)) {
            uint64_t n = csum_sectors(fcb, exts[i]);

            if (!run || sectors + n > min(total, CSUM_RUN_SECTORS))
                break;

            RtlCopyMemory(run + (sectors * Vcb->csum_size), exts[i]->csum, (SIZE_T)n * Vcb->csum_size);
            sectors += n;
            i++;
        }

        if (i == first) { // too long to be combined with others
            Status = add_checksum_entry(Vcb, address, (ULONG)csum_sectors(fcb, exts[i]), exts[i]->csum, Irp);
            i++;
        } else
            Status = add_checksum_entry(Vcb, address, (ULONG)sectors, run, Irp);

        if (!NT_SUCCESS(Status))
            break;
    }

    if (run)
        ExFreePool(run);

    ExFreePool(exts);

    return Status;
}

static __inline bool can_rationalize(const extent* ext) {
    const struct btrfs_file_extent_item* ed = &ext->extent_data;

    return (ed->type == BTRFS_FILE_EXTENT_REG || ed->type == BTRFS_FILE_EXTENT_PREALLOC) &&
           ed->compression == BTRFS_COMPRESS_NONE && ext->unique && ed->disk_num_bytes != 0;
}

// Frees length bytes at address, which is the unused beginning or end of an extent.
static NTSTATUS free_extent_part(fcb* fcb, chunk* c, uint64_t address, uint64_t length) {
    NTSTATUS Status;

    if (!(fcb->inode_item.flags & BTRFS_INODE_NODATASUM)) {
        Status = add_checksum_entry(fcb->Vcb, address, (ULONG)(length >> fcb->Vcb->sector_shift), NULL, NULL);
        if (!NT_SUCCESS(Status))
            return Status;
    }

    acquire_chunk_lock(c, fcb->Vcb);

    if (!c->cache_loaded) {
        Status = load_cache_chunk(fcb->Vcb, c, NULL);

        if (!NT_SUCCESS(Status)) {
            ERR("load_cache_chunk returned %08lx\n", Status);
            release_chunk_lock(c, fcb->Vcb);
            return Status;
        }
    }

    c->used -= length;

    Status = space_list_add(c, address, length, NULL);

    release_chunk_lock(c, fcb->Vcb);

    return Status;
}

// Changes a file's reference to part of an extent so that it refers to the extent of new_length bytes at
// new_address.
static NTSTATUS move_extent_ref(fcb* fcb, chunk* c, extent* ext, uint64_t new_address, uint64_t new_length, PIRP Irp) {
    struct btrfs_file_extent_item* ed = &ext->extent_data;
    NTSTATUS Status;

    Status = update_changed_extent_ref(fcb->Vcb, c, ed->disk_bytenr, ed->disk_num_bytes, fcb->subvol->id,
                                       fcb->inode, ext->offset - ed->offset, -1,
                                       fcb->inode_item.flags & BTRFS_INODE_NODATASUM, true, Irp, NULL);
    if (!NT_SUCCESS(Status)) {
        ERR("update_changed_extent_ref returned %08lx\n", Status);
        return Status;
    }

    ed->offset = ed->disk_bytenr + ed->offset - new_address;
    ed->disk_bytenr = new_address;
    ed->disk_num_bytes = new_length;
    ed->ram_bytes = new_length;

    return add_changed_extent_ref(c, new_address, new_length, fcb->subvol->id, fcb->inode, ext->offset - ed->offset,
                                  1, fcb->inode_item.flags & BTRFS_INODE_NODATASUM, NULL);
}

// Whether the parts of the file in er account for every reference to the extent. If somebody else had one, we
// mustn't move or trim it.
static bool has_all_refs(fcb* fcb, const extent_range* er, extent** exts, PIRP Irp) {
    const extent* ext = exts[er->first];
    bool no_csum = fcb->inode_item.flags & BTRFS_INODE_NODATASUM;
    changed_extent* ce;

    // this doesn't change anything, but loads the number of references
    if (!NT_SUCCESS(update_changed_extent_ref(fcb->Vcb, er->chunk, er->address, er->length, fcb->subvol->id, fcb->inode,
                                              ext->offset - ext->extent_data.offset, 0, no_csum, false, Irp, NULL)))
        return false;

    ce = get_changed_extent_item(er->chunk, er->address, er->length, no_csum);

    if (!ce || ce->count != er->num) {
        ERR("extent %I64x of inode %I64x in subvol %I64x has %I64u references, expected %u\n", er->address, fcb->inode,
            fcb->subvol->id, ce ? ce->count : 0, er->num);
        return false;
    }

    return true;
}

// Trims unused space from the beginning and end of the file's extents, and merges those which are contiguous
// both on disk and in the file. If we're out of memory, leave them as they are.
//
// Don't merge extents from different parts of the file, even if they're next to each other on disk. Random
// writes would then result in huge extents, whose space only gets freed once all of it has been overwritten.
// HLK DiskIO got to a 256 MB file taking up 1.3 GB.
static NTSTATUS rationalize_extents(fcb* fcb, PIRP Irp) {
    extent** exts = NULL;
    extent_range* ranges = NULL;
    uint32_t num_exts = 0, num_ranges = 0, last;
    uint64_t count = 0;
    bool changed = false, truncating = false;
    chunk* c = NULL;
    NTSTATUS Status = STATUS_SUCCESS;
    LIST_ENTRY* le;
    uint32_t i;

    le = fcb->extents.Flink;
    while (le != &fcb->extents) {
        if (can_rationalize(CONTAINING_RECORD(le, extent, list_entry)))
            count++;

        le = le->Flink;
    }

    if (count == 0 || count > 0x7fffffff)
        return STATUS_SUCCESS;

    exts = alloc_patiently(PagedPool, (SIZE_T)count * sizeof(extent*));
    if (!exts) {
        WARN("out of memory\n");
        return STATUS_SUCCESS;
    }

    le = fcb->extents.Flink;
    while (le != &fcb->extents) {
        extent* ext = CONTAINING_RECORD(le, extent, list_entry);

        if (can_rationalize(ext))
            exts[num_exts++] = ext;

        le = le->Flink;
    }

    sort_extents(exts, num_exts, false);

    for (i = 0; i < num_exts; i++) {
        if (i == 0 || exts[i]->extent_data.disk_bytenr != exts[i - 1]->extent_data.disk_bytenr)
            num_ranges++;
    }

    ranges = alloc_patiently(PagedPool, (SIZE_T)num_ranges * sizeof(extent_range));
    if (!ranges) {
        WARN("out of memory\n");
        goto end;
    }

    num_ranges = 0;

    for (i = 0; i < num_exts; i++) {
        struct btrfs_file_extent_item* ed = &exts[i]->extent_data;
        uint64_t skip_end = ed->disk_num_bytes - ed->offset - ed->num_bytes;
        extent_range* er;

        if (num_ranges > 0 && ranges[num_ranges - 1].address == ed->disk_bytenr) {
            er = &ranges[num_ranges - 1];
            er->skip_start = min(er->skip_start, ed->offset);
            er->skip_end = min(er->skip_end, skip_end);
            er->num++;
            continue;
        }

        er = &ranges[num_ranges++];
        er->address = ed->disk_bytenr;
        er->length = ed->disk_num_bytes;
        er->offset = exts[i]->offset - ed->offset;
        er->changed = false;
        er->skip_start = ed->offset;
        er->skip_end = skip_end;
        er->first = i;
        er->num = 1;

        if (!c || er->address < c->offset || er->address >= c->offset + c->chunk_item->length) {
            c = get_chunk_from_address(fcb->Vcb, er->address);

            if (!c) {
                ERR("get_chunk_from_address(%I64x) failed\n", er->address);
                Status = STATUS_INTERNAL_ERROR;
                goto end;
            }
        }

        er->chunk = c;
    }

    for (i = 0; i < num_ranges; i++) {
        if (ranges[i].skip_start != 0 || ranges[i].skip_end != 0)
            truncating = true;
    }

    if (truncating) {
        // truncate beginning or end of extent if unused

        for (i = 0; i < num_ranges; i++) {
            extent_range* er = &ranges[i];
            uint64_t new_address = er->address + er->skip_start;
            uint64_t new_length = er->length - er->skip_start - er->skip_end;
            uint32_t j;

            if ((er->skip_start == 0 && er->skip_end == 0) || !has_all_refs(fcb, er, exts, Irp))
                continue;

            for (j = er->first; j < er->first + er->num; j++) {
                Status = move_extent_ref(fcb, er->chunk, exts[j], new_address, new_length, Irp);
                if (!NT_SUCCESS(Status))
                    goto end;
            }

            if (er->skip_start > 0) {
                Status = free_extent_part(fcb, er->chunk, er->address, er->skip_start);
                if (!NT_SUCCESS(Status))
                    goto end;
            }

            if (er->skip_end > 0) {
                Status = free_extent_part(fcb, er->chunk, new_address + new_length, er->skip_end);
                if (!NT_SUCCESS(Status))
                    goto end;
            }

            er->offset += er->skip_start;
            er->address = new_address;
            er->length = new_length;
        }
    }

    // merge together adjacent extents
    last = 0;

    for (i = 1; i < num_ranges; i++) {
        extent_range* er = &ranges[last];
        extent_range* er2 = &ranges[i];

        if (er->chunk == er2->chunk && er2->address == er->address + er->length &&
            er2->offset == er->offset + er->length && er->length + er2->length <= MAX_EXTENT_SIZE &&
            (er->changed || has_all_refs(fcb, er, exts, Irp)) && has_all_refs(fcb, er2, exts, Irp)) {
            er->length += er2->length;
            er->num += er2->num;
            er->changed = true;
            changed = true;
        } else
            ranges[++last] = *er2;
    }

    if (!changed)
        goto end;

    for (i = 0; i <= last; i++) {
        extent_range* er = &ranges[i];
        uint32_t j;

        if (!er->changed)
            continue;

        for (j = er->first; j < er->first + er->num; j++) {
            Status = move_extent_ref(fcb, er->chunk, exts[j], er->address, er->length, Irp);
            if (!NT_SUCCESS(Status))
                goto end;
        }
    }

end:
    if (ranges)
        ExFreePool(ranges);

    ExFreePool(exts);

    return Status;
}

// Whether next follows on from the first length bytes of ext, both in the file and within the same extent on
// disk.
static bool goes_on(const extent* ext, uint64_t length, const extent* next) {
    const struct btrfs_file_extent_item *ed = &ext->extent_data, *ed2 = &next->extent_data;

    return ed2->type == ed->type && ed2->disk_bytenr == ed->disk_bytenr && ed2->disk_num_bytes == ed->disk_num_bytes &&
           next->offset == ext->offset + length && ed2->offset == ed->offset + length && !next->csum == !ext->csum;
}

// Merges a file's extent records if they're contiguous in the file and belong to the same extent on disk. A
// file written in small pieces has thousands of these in a row, and their checksums get combined all at once
// rather than one record at a time.
static NTSTATUS join_extents(fcb* fcb, PIRP Irp) {
    device_extension* Vcb = fcb->Vcb;
    LIST_ENTRY* le;

    le = fcb->extents.Flink;
    while (le != &fcb->extents) {
        extent* ext = CONTAINING_RECORD(le, extent, list_entry);
        struct btrfs_file_extent_item* ed = &ext->extent_data;
        uint64_t length;
        uint8_t* csum = NULL;
        int32_t joined = 0;
        chunk* c;
        NTSTATUS Status;
        LIST_ENTRY* le2;

        if ((ed->type != BTRFS_FILE_EXTENT_REG && ed->type != BTRFS_FILE_EXTENT_PREALLOC) || ed->disk_num_bytes == 0) {
            le = le->Flink;
            continue;
        }

        length = ed->num_bytes;

        le2 = le->Flink;
        while (le2 != &fcb->extents) {
            extent* next = CONTAINING_RECORD(le2, extent, list_entry);

            if (!goes_on(ext, length, next))
                break;

            length += next->extent_data.num_bytes;
            joined++;

            le2 = le2->Flink;
        }

        if (joined == 0) {
            le = le->Flink;
            continue;
        }

        c = get_chunk_from_address(Vcb, ed->disk_bytenr);
        if (!c) {
            ERR("get_chunk_from_address(%I64x) failed\n", ed->disk_bytenr);
            return STATUS_INTERNAL_ERROR;
        }

        if (ed->compression == BTRFS_COMPRESS_NONE && ext->csum) {
            csum = alloc_patiently(PagedPool, (SIZE_T)(length >> Vcb->sector_shift) * Vcb->csum_size);
            if (!csum) {
                ERR("out of memory\n");
                return STATUS_INSUFFICIENT_RESOURCES;
            }
        }

        Status = update_changed_extent_ref(Vcb, c, ed->disk_bytenr, ed->disk_num_bytes, fcb->subvol->id, fcb->inode,
                                           ext->offset - ed->offset, -joined, fcb->inode_item.flags & BTRFS_INODE_NODATASUM,
                                           false, Irp, NULL);
        if (!NT_SUCCESS(Status)) {
            ERR("update_changed_extent_ref returned %08lx\n", Status);

            if (csum)
                ExFreePool(csum);

            return Status;
        }

        if (csum) {
            RtlCopyMemory(csum, ext->csum, (SIZE_T)(ed->num_bytes >> Vcb->sector_shift) * Vcb->csum_size);
            free_csum(ext);
            ext->csum_owner = NULL;
            ext->csum = csum;
        }

        for (; joined > 0; joined--) {
            extent* next = CONTAINING_RECORD(le->Flink, extent, list_entry);

            if (csum) {
                RtlCopyMemory(csum + ((SIZE_T)(ed->num_bytes >> Vcb->sector_shift) * Vcb->csum_size), next->csum,
                              (SIZE_T)(next->extent_data.num_bytes >> Vcb->sector_shift) * Vcb->csum_size);
            }

            ed->num_bytes += next->extent_data.num_bytes;
            RemoveEntryList(&next->list_entry);

            free_csum(next);

            ExFreePool(next);
        }

        ed->generation = Vcb->superblock.generation;

        le = le->Flink;
    }

    return STATUS_SUCCESS;
}

NTSTATUS flush_fcb(fcb* fcb, bool cache, LIST_ENTRY* batchlist, PIRP Irp) {
    traverse_ptr tp;
    struct btrfs_key searchkey;
    NTSTATUS Status;
    struct btrfs_inode_item* ii;
    uint64_t ii_offset;
#ifdef DEBUG_PARANOID
    uint64_t old_size = 0;
    bool extents_changed;
#endif

    // this handle is still open in a deleted subvolume, whose tree is gone
    if (fcb->subvol->dropped) {
        Status = STATUS_SUCCESS;
        goto end;
    }

    if (fcb->replaced) { // the inode belongs to another fcb now
        Status = STATUS_SUCCESS;
        goto end;
    }

    if (fcb->ads) {
        if (fcb->deleted) {
            Status = delete_xattr(fcb->Vcb, batchlist, fcb->subvol, fcb->inode, fcb->adsxattr.Buffer, fcb->adsxattr.Length, fcb->adshash);
            if (!NT_SUCCESS(Status)) {
                ERR("delete_xattr returned %08lx\n", Status);
                goto end;
            }
        } else {
            Status = set_xattr(fcb->Vcb, batchlist, fcb->subvol, fcb->inode, fcb->adsxattr.Buffer, fcb->adsxattr.Length,
                               fcb->adshash, (uint8_t*)fcb->adsdata.Buffer, fcb->adsdata.Length);
            if (!NT_SUCCESS(Status)) {
                ERR("set_xattr returned %08lx\n", Status);
                goto end;
            }
        }

        Status = STATUS_SUCCESS;
        goto end;
    }

    if (fcb->deleted) {
        // Deleting a file frees its extents, but a request already in progress might have added more since.
        // Free those as well, as nothing refers to them once the inode is gone.
        if (fcb->type != BTRFS_FT_DIR && fcb_extents_end(fcb) > 0) {
            Status = excise_extents(fcb->Vcb, fcb, 0, fcb_extents_end(fcb), Irp, NULL);
            if (!NT_SUCCESS(Status)) {
                ERR("excise_extents returned %08lx\n", Status);
                goto end;
            }
        }

        Status = insert_tree_item_batch(batchlist, fcb->Vcb, fcb->subvol, fcb->inode, BTRFS_INODE_ITEM_KEY, 0xffffffffffffffff, NULL, 0, Batch_DeleteInode);
        if (!NT_SUCCESS(Status)) {
            ERR("insert_tree_item_batch returned %08lx\n", Status);
            goto end;
        }

        if (fcb->marked_as_orphan) {
            Status = insert_tree_item_batch(batchlist, fcb->Vcb, fcb->subvol, BTRFS_ORPHAN_OBJECTID, BTRFS_ORPHAN_ITEM_KEY,
                                            fcb->inode, NULL, 0, Batch_Delete);
            if (!NT_SUCCESS(Status)) {
                ERR("insert_tree_item_batch returned %08lx\n", Status);
                goto end;
            }
        }

        Status = STATUS_SUCCESS;
        goto end;
    }

#ifdef DEBUG_PARANOID
    extents_changed = fcb->extents_changed;
#endif

    if (fcb->extents_changed) {
        LIST_ENTRY* le;
        bool prealloc = false, extents_inline = false;
        uint64_t last_end;

        drop_extent_index(fcb);

        // delete ignored extent items
        le = fcb->extents.Flink;
        while (le != &fcb->extents) {
            LIST_ENTRY* le2 = le->Flink;
            extent* ext = CONTAINING_RECORD(le, extent, list_entry);

            if (ext->ignore) {
                RemoveEntryList(&ext->list_entry);

                free_csum(ext);

                ExFreePool(ext);
            }

            le = le2;
        }

        Status = add_new_checksums(fcb, Irp);
        if (!NT_SUCCESS(Status))
            goto end;

        if (!IsListEmpty(&fcb->extents)) {
            Status = rationalize_extents(fcb, Irp);
            if (!NT_SUCCESS(Status))
                goto end;

            Status = join_extents(fcb, Irp);
            if (!NT_SUCCESS(Status))
                goto end;
        }

        if (!fcb->created) {
            // delete existing EXTENT_DATA items

            Status = insert_tree_item_batch(batchlist, fcb->Vcb, fcb->subvol, fcb->inode, BTRFS_EXTENT_DATA_KEY, 0, NULL, 0, Batch_DeleteExtentData);
            if (!NT_SUCCESS(Status)) {
                ERR("insert_tree_item_batch returned %08lx\n", Status);
                goto end;
            }
        }

        // add new EXTENT_DATAs

        last_end = 0;

        le = fcb->extents.Flink;
        while (le != &fcb->extents) {
            extent* ext = CONTAINING_RECORD(le, extent, list_entry);
            struct btrfs_file_extent_item* ed;

            ext->inserted = false;

            if (!(fcb->Vcb->superblock.incompat_flags & BTRFS_FEATURE_INCOMPAT_NO_HOLES) && ext->offset > last_end) {
                Status = insert_sparse_extent(fcb, batchlist, last_end, ext->offset - last_end);
                if (!NT_SUCCESS(Status)) {
                    ERR("insert_sparse_extent returned %08lx\n", Status);
                    goto end;
                }
            }

            ed = alloc_patiently(PagedPool, ext->datalen);
            if (!ed) {
                ERR("out of memory\n");
                Status = STATUS_INSUFFICIENT_RESOURCES;
                goto end;
            }

            RtlCopyMemory(ed, &ext->extent_data, ext->datalen);

            Status = insert_tree_item_batch(batchlist, fcb->Vcb, fcb->subvol, fcb->inode, BTRFS_EXTENT_DATA_KEY, ext->offset,
                                            ed, ext->datalen, Batch_Insert);
            if (!NT_SUCCESS(Status)) {
                ERR("insert_tree_item_batch returned %08lx\n", Status);
                goto end;
            }

            if (ed->type == BTRFS_FILE_EXTENT_PREALLOC)
                prealloc = true;

            if (ed->type == BTRFS_FILE_EXTENT_INLINE)
                extents_inline = true;

            if (!(fcb->Vcb->superblock.incompat_flags & BTRFS_FEATURE_INCOMPAT_NO_HOLES)) {
                if (ed->type == BTRFS_FILE_EXTENT_INLINE)
                    last_end = ext->offset + ed->ram_bytes;
                else
                    last_end = ext->offset + ed->num_bytes;
            }

            le = le->Flink;
        }

        if (!(fcb->Vcb->superblock.incompat_flags & BTRFS_FEATURE_INCOMPAT_NO_HOLES) && !extents_inline &&
            sector_align(fcb->inode_item.size, fcb->Vcb->superblock.sectorsize) > last_end) {
            Status = insert_sparse_extent(fcb, batchlist, last_end, sector_align(fcb->inode_item.size, fcb->Vcb->superblock.sectorsize) - last_end);
            if (!NT_SUCCESS(Status)) {
                ERR("insert_sparse_extent returned %08lx\n", Status);
                goto end;
            }
        }

        // update prealloc flag in INODE_ITEM

        if (!prealloc)
            fcb->inode_item.flags &= ~BTRFS_INODE_PREALLOC;
        else
            fcb->inode_item.flags |= BTRFS_INODE_PREALLOC;

        fcb->inode_item_changed = true;

        fcb->extents_changed = false;
    }

    if ((!fcb->created && fcb->inode_item_changed) || cache) {
        searchkey.objectid = fcb->inode;
        searchkey.type = BTRFS_INODE_ITEM_KEY;
        searchkey.offset = 0xffffffffffffffff;

        Status = find_item(fcb->Vcb, fcb->subvol, &tp, &searchkey, false, Irp);
        if (!NT_SUCCESS(Status)) {
            ERR("error - find_item returned %08lx\n", Status);
            goto end;
        }

        if (tp.item->key.objectid != searchkey.objectid || tp.item->key.type != searchkey.type) {
            if (cache) {
                ii = alloc_patiently(PagedPool, sizeof(struct btrfs_inode_item));
                if (!ii) {
                    ERR("out of memory\n");
                    Status = STATUS_INSUFFICIENT_RESOURCES;
                    goto end;
                }

                RtlCopyMemory(ii, &fcb->inode_item, sizeof(struct btrfs_inode_item));

                Status = insert_tree_item(fcb->Vcb, fcb->subvol, fcb->inode, BTRFS_INODE_ITEM_KEY, 0, ii, sizeof(struct btrfs_inode_item), NULL, Irp);
                if (!NT_SUCCESS(Status)) {
                    ERR("insert_tree_item returned %08lx\n", Status);
                    goto end;
                }

                ii_offset = 0;
            } else {
                ERR("could not find INODE_ITEM for inode %I64x in subvol %I64x\n", fcb->inode, fcb->subvol->id);
                Status = STATUS_INTERNAL_ERROR;
                goto end;
            }
        } else {
#ifdef DEBUG_PARANOID
            struct btrfs_inode_item* ii2 = (struct btrfs_inode_item*)tp.item->data;

            old_size = ii2->size;
#endif

            ii_offset = tp.item->key.offset;
        }

        if (!cache) {
            Status = delete_tree_item(fcb->Vcb, &tp);
            if (!NT_SUCCESS(Status)) {
                ERR("delete_tree_item returned %08lx\n", Status);
                goto end;
            }
        } else {
            searchkey.objectid = fcb->inode;
            searchkey.type = BTRFS_INODE_ITEM_KEY;
            searchkey.offset = ii_offset;

            Status = find_item(fcb->Vcb, fcb->subvol, &tp, &searchkey, false, Irp);
            if (!NT_SUCCESS(Status)) {
                ERR("error - find_item returned %08lx\n", Status);
                goto end;
            }

            if (keycmp(tp.item->key, searchkey)) {
                ERR("could not find INODE_ITEM for inode %I64x in subvol %I64x\n", fcb->inode, fcb->subvol->id);
                Status = STATUS_INTERNAL_ERROR;
                goto end;
            } else
                RtlCopyMemory(tp.item->data, &fcb->inode_item, min(tp.item->size, sizeof(struct btrfs_inode_item)));
        }

#ifdef DEBUG_PARANOID
        // a cached write can extend the file within the space it already has
        if (!extents_changed && fcb->type != BTRFS_FT_DIR &&
            sector_align(old_size, fcb->Vcb->superblock.sectorsize) != sector_align(fcb->inode_item.size, fcb->Vcb->superblock.sectorsize) &&
            fcb->inode_item.size > fcb_extents_end(fcb)) {
            ERR("error - size has changed but extents not marked as changed\n");
            int3;
        }
#endif
    } else
        ii_offset = 0;

    fcb->created = false;

    if (!cache && fcb->inode_item_changed) {
        ii = alloc_patiently(PagedPool, sizeof(struct btrfs_inode_item));
        if (!ii) {
            ERR("out of memory\n");
            Status = STATUS_INSUFFICIENT_RESOURCES;
            goto end;
        }

        RtlCopyMemory(ii, &fcb->inode_item, sizeof(struct btrfs_inode_item));

        Status = insert_tree_item_batch(batchlist, fcb->Vcb, fcb->subvol, fcb->inode, BTRFS_INODE_ITEM_KEY, ii_offset, ii, sizeof(struct btrfs_inode_item),
                                        Batch_Insert);
        if (!NT_SUCCESS(Status)) {
            ERR("insert_tree_item_batch returned %08lx\n", Status);
            goto end;
        }

        fcb->inode_item_changed = false;
    }

    if (fcb->sd_dirty) {
        if (!fcb->sd_deleted) {
            Status = set_xattr(fcb->Vcb, batchlist, fcb->subvol, fcb->inode, EA_NTACL, sizeof(EA_NTACL) - 1,
                               EA_NTACL_HASH, (uint8_t*)fcb->sd, (uint16_t)RtlLengthSecurityDescriptor(fcb->sd));
            if (!NT_SUCCESS(Status)) {
                ERR("set_xattr returned %08lx\n", Status);
                goto end;
            }
        } else {
            Status = delete_xattr(fcb->Vcb, batchlist, fcb->subvol, fcb->inode, EA_NTACL, sizeof(EA_NTACL) - 1, EA_NTACL_HASH);
            if (!NT_SUCCESS(Status)) {
                ERR("delete_xattr returned %08lx\n", Status);
                goto end;
            }
        }

        fcb->sd_deleted = false;
        fcb->sd_dirty = false;
    }

    if (fcb->atts_changed) {
        if (!fcb->atts_deleted) {
            uint8_t val[16], *val2;
            ULONG atts = fcb->atts;

            TRACE("inserting new DOSATTRIB xattr\n");

            if (fcb->inode == BTRFS_FIRST_FREE_OBJECTID)
                atts &= ~FILE_ATTRIBUTE_READONLY;

            val2 = &val[sizeof(val) - 1];

            do {
                uint8_t c = atts % 16;
                *val2 = c <= 9 ? (c + '0') : (c - 0xa + 'a');

                val2--;
                atts >>= 4;
            } while (atts != 0);

            *val2 = 'x';
            val2--;
            *val2 = '0';

            Status = set_xattr(fcb->Vcb, batchlist, fcb->subvol, fcb->inode, EA_DOSATTRIB, sizeof(EA_DOSATTRIB) - 1,
                               EA_DOSATTRIB_HASH, val2, (uint16_t)(val + sizeof(val) - val2));
            if (!NT_SUCCESS(Status)) {
                ERR("set_xattr returned %08lx\n", Status);
                goto end;
            }
        } else {
            Status = delete_xattr(fcb->Vcb, batchlist, fcb->subvol, fcb->inode, EA_DOSATTRIB, sizeof(EA_DOSATTRIB) - 1, EA_DOSATTRIB_HASH);
            if (!NT_SUCCESS(Status)) {
                ERR("delete_xattr returned %08lx\n", Status);
                goto end;
            }
        }

        fcb->atts_changed = false;
        fcb->atts_deleted = false;
    }

    if (fcb->reparse_xattr_changed) {
        if (fcb->reparse_xattr.Buffer && fcb->reparse_xattr.Length > 0) {
            Status = set_xattr(fcb->Vcb, batchlist, fcb->subvol, fcb->inode, EA_REPARSE, sizeof(EA_REPARSE) - 1,
                               EA_REPARSE_HASH, (uint8_t*)fcb->reparse_xattr.Buffer, (uint16_t)fcb->reparse_xattr.Length);
            if (!NT_SUCCESS(Status)) {
                ERR("set_xattr returned %08lx\n", Status);
                goto end;
            }
        } else {
            Status = delete_xattr(fcb->Vcb, batchlist, fcb->subvol, fcb->inode, EA_REPARSE, sizeof(EA_REPARSE) - 1, EA_REPARSE_HASH);
            if (!NT_SUCCESS(Status)) {
                ERR("delete_xattr returned %08lx\n", Status);
                goto end;
            }
        }

        fcb->reparse_xattr_changed = false;
    }

    if (fcb->ea_changed) {
        if (fcb->ea_xattr.Buffer && fcb->ea_xattr.Length > 0) {
            Status = set_xattr(fcb->Vcb, batchlist, fcb->subvol, fcb->inode, EA_EA, sizeof(EA_EA) - 1,
                               EA_EA_HASH, (uint8_t*)fcb->ea_xattr.Buffer, (uint16_t)fcb->ea_xattr.Length);
            if (!NT_SUCCESS(Status)) {
                ERR("set_xattr returned %08lx\n", Status);
                goto end;
            }
        } else {
            Status = delete_xattr(fcb->Vcb, batchlist, fcb->subvol, fcb->inode, EA_EA, sizeof(EA_EA) - 1, EA_EA_HASH);
            if (!NT_SUCCESS(Status)) {
                ERR("delete_xattr returned %08lx\n", Status);
                goto end;
            }
        }

        fcb->ea_changed = false;
    }

    if (fcb->prop_compression_changed) {
        if (fcb->prop_compression == PropCompression_None) {
            Status = delete_xattr(fcb->Vcb, batchlist, fcb->subvol, fcb->inode, EA_PROP_COMPRESSION, sizeof(EA_PROP_COMPRESSION) - 1, EA_PROP_COMPRESSION_HASH);
            if (!NT_SUCCESS(Status)) {
                ERR("delete_xattr returned %08lx\n", Status);
                goto end;
            }
        } else if (fcb->prop_compression == PropCompression_Zlib) {
            static const char zlib[] = "zlib";

            Status = set_xattr(fcb->Vcb, batchlist, fcb->subvol, fcb->inode, EA_PROP_COMPRESSION, sizeof(EA_PROP_COMPRESSION) - 1,
                               EA_PROP_COMPRESSION_HASH, (uint8_t*)zlib, sizeof(zlib) - 1);
            if (!NT_SUCCESS(Status)) {
                ERR("set_xattr returned %08lx\n", Status);
                goto end;
            }
        } else if (fcb->prop_compression == PropCompression_LZO) {
            static const char lzo[] = "lzo";

            Status = set_xattr(fcb->Vcb, batchlist, fcb->subvol, fcb->inode, EA_PROP_COMPRESSION, sizeof(EA_PROP_COMPRESSION) - 1,
                               EA_PROP_COMPRESSION_HASH, (uint8_t*)lzo, sizeof(lzo) - 1);
            if (!NT_SUCCESS(Status)) {
                ERR("set_xattr returned %08lx\n", Status);
                goto end;
            }
        } else if (fcb->prop_compression == PropCompression_ZSTD) {
            static const char zstd[] = "zstd";

            Status = set_xattr(fcb->Vcb, batchlist, fcb->subvol, fcb->inode, EA_PROP_COMPRESSION, sizeof(EA_PROP_COMPRESSION) - 1,
                               EA_PROP_COMPRESSION_HASH, (uint8_t*)zstd, sizeof(zstd) - 1);
            if (!NT_SUCCESS(Status)) {
                ERR("set_xattr returned %08lx\n", Status);
                goto end;
            }
        }

        fcb->prop_compression_changed = false;
    }

    if (fcb->xattrs_changed) {
        LIST_ENTRY* le;

        le = fcb->xattrs.Flink;
        while (le != &fcb->xattrs) {
            xattr* xa = CONTAINING_RECORD(le, xattr, list_entry);
            LIST_ENTRY* le2 = le->Flink;

            if (xa->dirty) {
                uint32_t hash = calc_crc32c(0xfffffffe, (uint8_t*)xa->data, xa->namelen);

                if (xa->valuelen == 0) {
                    Status = delete_xattr(fcb->Vcb, batchlist, fcb->subvol, fcb->inode, xa->data, xa->namelen, hash);
                    if (!NT_SUCCESS(Status)) {
                        ERR("delete_xattr returned %08lx\n", Status);
                        goto end;
                    }

                    RemoveEntryList(&xa->list_entry);
                    ExFreePool(xa);
                } else {
                    Status = set_xattr(fcb->Vcb, batchlist, fcb->subvol, fcb->inode, xa->data, xa->namelen,
                                       hash, (uint8_t*)&xa->data[xa->namelen], xa->valuelen);
                    if (!NT_SUCCESS(Status)) {
                        ERR("set_xattr returned %08lx\n", Status);
                        goto end;
                    }

                    xa->dirty = false;
                }
            }

            le = le2;
        }

        fcb->xattrs_changed = false;
    }

    if ((fcb->case_sensitive_set && !fcb->case_sensitive)) {
        Status = delete_xattr(fcb->Vcb, batchlist, fcb->subvol, fcb->inode, EA_CASE_SENSITIVE,
                              sizeof(EA_CASE_SENSITIVE) - 1, EA_CASE_SENSITIVE_HASH);
        if (!NT_SUCCESS(Status)) {
            ERR("delete_xattr returned %08lx\n", Status);
            goto end;
        }

        fcb->case_sensitive_set = false;
    } else if ((!fcb->case_sensitive_set && fcb->case_sensitive)) {
        Status = set_xattr(fcb->Vcb, batchlist, fcb->subvol, fcb->inode, EA_CASE_SENSITIVE,
                           sizeof(EA_CASE_SENSITIVE) - 1, EA_CASE_SENSITIVE_HASH, (uint8_t*)"1", 1);
        if (!NT_SUCCESS(Status)) {
            ERR("set_xattr returned %08lx\n", Status);
            goto end;
        }

        fcb->case_sensitive_set = true;
    }

    if (fcb->inode_item.nlink == 0 && !fcb->marked_as_orphan) { // mark as orphan
        Status = insert_tree_item_batch(batchlist, fcb->Vcb, fcb->subvol, BTRFS_ORPHAN_OBJECTID, BTRFS_ORPHAN_ITEM_KEY,
                                        fcb->inode, NULL, 0, Batch_Insert);
        if (!NT_SUCCESS(Status)) {
            ERR("insert_tree_item_batch returned %08lx\n", Status);
            goto end;
        }

        fcb->marked_as_orphan = true;
    }

    Status = STATUS_SUCCESS;

end:
    forget_log_ranges(fcb);

    if (fcb->dirty) {
        bool lock = false;

        fcb->dirty = false;

        if (!ExIsResourceAcquiredExclusiveLite(&fcb->Vcb->dirty_fcbs_lock)) {
            ExAcquireResourceExclusiveLite(&fcb->Vcb->dirty_fcbs_lock, true);
            lock = true;
        }

        RemoveEntryList(&fcb->list_entry_dirty);

        if (lock)
            ExReleaseResourceLite(&fcb->Vcb->dirty_fcbs_lock);
    }

    return Status;
}

void add_trim_entry_avoid_sb(device_extension* Vcb, device* dev, uint64_t address, uint64_t size) {
    int i;
    ULONG sblen = (ULONG)sector_align(sizeof(struct btrfs_super_block), Vcb->superblock.sectorsize);

    i = 0;
    while (superblock_addrs[i] != 0) {
        if (superblock_addrs[i] + sblen >= address && superblock_addrs[i] < address + size) {
            if (superblock_addrs[i] > address)
                add_trim_entry(dev, address, superblock_addrs[i] - address);

            if (size <= superblock_addrs[i] + sblen - address)
                return;

            size -= superblock_addrs[i] + sblen - address;
            address = superblock_addrs[i] + sblen;
        } else if (superblock_addrs[i] > address + size)
            break;

        i++;
    }

    add_trim_entry(dev, address, size);
}

// how much of each device the chunk's stripes use
static uint64_t stripe_length_on_disk(chunk* c) {
    if (c->chunk_item->type & BTRFS_BLOCK_GROUP_RAID0)
        return c->chunk_item->length / c->chunk_item->num_stripes;
    else if (c->chunk_item->type & BTRFS_BLOCK_GROUP_RAID10)
        return c->chunk_item->length / (c->chunk_item->num_stripes / c->chunk_item->sub_stripes);
    else if (c->chunk_item->type & BTRFS_BLOCK_GROUP_RAID5)
        return c->chunk_item->length / (c->chunk_item->num_stripes - 1);
    else if (c->chunk_item->type & BTRFS_BLOCK_GROUP_RAID6)
        return c->chunk_item->length / (c->chunk_item->num_stripes - 2);
    else // SINGLE, DUPLICATE, RAID1, RAID1C3, RAID1C4
        return c->chunk_item->length;
}

// Chunks dropped by a commit stay in Vcb->dropped_chunks and keep their space on the devices until the
// superblock has been written. Until then a power cut takes us back to the previous commit, whose trees might
// still be in them. Also, their space gets trimmed after the commit, which would erase any new chunk that had
// been put there.

static void give_back_chunk_space(device_extension* Vcb, chunk* c) {
    uint64_t len = stripe_length_on_disk(c);
    uint16_t i;

    for (i = 0; i < c->chunk_item->num_stripes; i++) {
        uint64_t start = c->chunk_item->stripe[i].offset, end = start + len;
        device* dev = c->devices[i];

        // the part being removed by shrinking the device isn't free
        if (Vcb->balance.thread && Vcb->balance.shrinking && Vcb->balance.opts[0].devid == dev->devitem.devid)
            end = min(end, Vcb->balance.opts[0].drange_start);

        if (start < end) {
            NTSTATUS Status = space_list_add2(&dev->space, start, end - start, NULL, NULL);

            if (!NT_SUCCESS(Status)) // leave it out until the next mount
                ERR("couldn't give back free space of device %I64x: %08lx\n", dev->devitem.devid, Status);
        }
    }

    c->space_given_back = true;
}

// Used if the disk is so full that there's nowhere else for a new chunk. This makes the space of the chunks
// dropped by the current commit available immediately, but without trimming it. We start with chunks in which
// the last commit had nothing, and only use the others if last_resort is set. Returns whether there's more
// space now.
_Requires_exclusive_lock_held_(Vcb->chunk_lock)
bool reuse_dropped_chunks(device_extension* Vcb, bool last_resort) {
    bool found = false;
    LIST_ENTRY* le;

    le = Vcb->dropped_chunks.Flink;
    while (le != &Vcb->dropped_chunks) {
        chunk* c = CONTAINING_RECORD(le, chunk, list_entry);

        if (!c->space_given_back && (c->oldused == 0 || last_resort)) {
            give_back_chunk_space(Vcb, c);
            found = true;
        }

        le = le->Flink;
    }

    return found;
}

// The commit has been written, so free the chunks that it dropped.
static void release_dropped_chunks(device_extension* Vcb) {
    ExAcquireResourceExclusiveLite(&Vcb->chunk_lock, true);

    while (!IsListEmpty(&Vcb->dropped_chunks)) {
        chunk* c = CONTAINING_RECORD(RemoveHeadList(&Vcb->dropped_chunks), chunk, list_entry);

        if (!c->space_given_back) {
            if (Vcb->trim && !Vcb->options.no_trim) {
                uint16_t i;

                for (i = 0; i < c->chunk_item->num_stripes; i++) {
                    if (c->devices[i]->devobj && !c->devices[i]->readonly && c->devices[i]->trim)
                        add_trim_entry_avoid_sb(Vcb, c->devices[i], c->chunk_item->stripe[i].offset, stripe_length_on_disk(c));
                }
            }

            give_back_chunk_space(Vcb, c);
        }

        free_chunk(c);
    }

    ExReleaseResourceLite(&Vcb->chunk_lock);
}

// The commit failed, so the previous commit's chunks are still in use.
static void restore_dropped_chunks(device_extension* Vcb) {
    ExAcquireResourceExclusiveLite(&Vcb->chunk_lock, true);

    while (!IsListEmpty(&Vcb->dropped_chunks)) {
        chunk* c = CONTAINING_RECORD(RemoveHeadList(&Vcb->dropped_chunks), chunk, list_entry);
        LIST_ENTRY* le = Vcb->chunks.Flink;

        while (le != &Vcb->chunks && CONTAINING_RECORD(le, chunk, list_entry)->offset < c->offset) {
            le = le->Flink;
        }

        InsertTailList(le, &c->list_entry); // inserts before le, to keep the list sorted
    }

    index_chunks(Vcb);

    ExReleaseResourceLite(&Vcb->chunk_lock);
}

static NTSTATUS drop_chunk(device_extension* Vcb, chunk* c, LIST_ENTRY* batchlist,
                           PIRP Irp) {
    NTSTATUS Status;
    struct btrfs_key searchkey;
    traverse_ptr tp;
    uint64_t i;

    TRACE("dropping chunk %I64x\n", c->offset);

    if (!c->cache) {
        Status = load_stored_free_space_cache(Vcb, c, true, Irp);

        if (!NT_SUCCESS(Status) && Status != STATUS_NOT_FOUND)
            WARN("load_stored_free_space_cache returned %08lx\n", Status);
    }

    // remove free space cache
    if (c->cache) {
        c->cache->deleted = true;

        Status = excise_extents(Vcb, c->cache, 0, c->cache->inode_item.size, Irp,
                                NULL);
        if (!NT_SUCCESS(Status)) {
            ERR("excise_extents returned %08lx\n", Status);
            return Status;
        }

        Status = flush_fcb(c->cache, true, batchlist, Irp);

        free_fcb(c->cache);

        if (c->cache->refcount == 0) {
            reap_fcb(c->cache);
            c->cache = NULL;
        }

        if (!NT_SUCCESS(Status)) {
            ERR("flush_fcb returned %08lx\n", Status);
            return Status;
        }

        searchkey.objectid = BTRFS_FREE_SPACE_OBJECTID;
        searchkey.type = 0;
        searchkey.offset = c->offset;

        Status = find_item(Vcb, Vcb->root_root, &tp, &searchkey, false, Irp);
        if (!NT_SUCCESS(Status)) {
            ERR("error - find_item returned %08lx\n", Status);
            return Status;
        }

        if (!keycmp(tp.item->key, searchkey)) {
            Status = delete_tree_item(Vcb, &tp);
            if (!NT_SUCCESS(Status)) {
                ERR("delete_tree_item returned %08lx\n", Status);
                return Status;
            }
        }
    }

    if (Vcb->space_root) {
        Status = insert_tree_item_batch(batchlist, Vcb, Vcb->space_root, c->offset, BTRFS_FREE_SPACE_INFO_KEY, c->chunk_item->length,
                                        NULL, 0, Batch_DeleteFreeSpace);
        if (!NT_SUCCESS(Status)) {
            ERR("insert_tree_item_batch returned %08lx\n", Status);
            return Status;
        }
    }

    for (i = 0; i < c->chunk_item->num_stripes; i++) {
        if (!c->created) {
            // remove DEV_EXTENTs from tree 4
            searchkey.objectid = c->chunk_item->stripe[i].devid;
            searchkey.type = BTRFS_DEV_EXTENT_KEY;
            searchkey.offset = c->chunk_item->stripe[i].offset;

            Status = find_item(Vcb, Vcb->dev_root, &tp, &searchkey, false, Irp);
            if (!NT_SUCCESS(Status)) {
                ERR("error - find_item returned %08lx\n", Status);
                return Status;
            }

            if (!keycmp(tp.item->key, searchkey)) {
                Status = delete_tree_item(Vcb, &tp);
                if (!NT_SUCCESS(Status)) {
                    ERR("delete_tree_item returned %08lx\n", Status);
                    return Status;
                }

                if (tp.item->size >= sizeof(struct btrfs_dev_extent)) {
                    struct btrfs_dev_extent* de = (struct btrfs_dev_extent*)tp.item->data;

                    c->devices[i]->devitem.bytes_used -= de->length;
                }
            } else
                WARN("could not find (%I64x,%x,%I64x) in dev tree\n", searchkey.objectid, searchkey.type, searchkey.offset);
        } else
            c->devices[i]->devitem.bytes_used -= stripe_length_on_disk(c);
    }

    // modify btrfs_dev_items in chunk tree
    for (i = 0; i < c->chunk_item->num_stripes; i++) {
        uint64_t j;

        for (j = 0; j < i; j++) { // only count each device once
            if (c->devices[j] == c->devices[i])
                break;
        }

        if (c->devices[i] && j == i) {
            struct btrfs_dev_item* di;

            searchkey.objectid = 1;
            searchkey.type = BTRFS_DEV_ITEM_KEY;
            searchkey.offset = c->devices[i]->devitem.devid;

            Status = find_item(Vcb, Vcb->chunk_root, &tp, &searchkey, false, Irp);
            if (!NT_SUCCESS(Status)) {
                ERR("error - find_item returned %08lx\n", Status);
                return Status;
            }

            if (!keycmp(tp.item->key, searchkey)) {
                Status = delete_tree_item(Vcb, &tp);
                if (!NT_SUCCESS(Status)) {
                    ERR("delete_tree_item returned %08lx\n", Status);
                    return Status;
                }

                di = alloc_patiently(PagedPool, sizeof(struct btrfs_dev_item));
                if (!di) {
                    ERR("out of memory\n");
                    return STATUS_INSUFFICIENT_RESOURCES;
                }

                RtlCopyMemory(di, &c->devices[i]->devitem, sizeof(struct btrfs_dev_item));

                Status = insert_tree_item(Vcb, Vcb->chunk_root, 1, BTRFS_DEV_ITEM_KEY, c->devices[i]->devitem.devid, di, sizeof(struct btrfs_dev_item), NULL, Irp);
                if (!NT_SUCCESS(Status)) {
                    ERR("insert_tree_item returned %08lx\n", Status);
                    return Status;
                }
            }
        }
    }

    if (!c->created) {
        // remove CHUNK_ITEM from chunk tree
        searchkey.objectid = 0x100;
        searchkey.type = BTRFS_CHUNK_ITEM_KEY;
        searchkey.offset = c->offset;

        Status = find_item(Vcb, Vcb->chunk_root, &tp, &searchkey, false, Irp);
        if (!NT_SUCCESS(Status)) {
            ERR("error - find_item returned %08lx\n", Status);
            return Status;
        }

        if (!keycmp(tp.item->key, searchkey)) {
            Status = delete_tree_item(Vcb, &tp);

            if (!NT_SUCCESS(Status)) {
                ERR("delete_tree_item returned %08lx\n", Status);
                return Status;
            }
        } else
            WARN("could not find CHUNK_ITEM for chunk %I64x\n", c->offset);

        // remove BLOCK_GROUP_ITEM from extent tree
        searchkey.objectid = c->offset;
        searchkey.type = BTRFS_BLOCK_GROUP_ITEM_KEY;
        searchkey.offset = 0xffffffffffffffff;

        Status = find_item(Vcb, Vcb->block_group_root ? Vcb->block_group_root : Vcb->extent_root,
                           &tp, &searchkey, false, Irp);
        if (!NT_SUCCESS(Status)) {
            ERR("error - find_item returned %08lx\n", Status);
            return Status;
        }

        if (tp.item->key.objectid == searchkey.objectid && tp.item->key.type == searchkey.type) {
            Status = delete_tree_item(Vcb, &tp);

            if (!NT_SUCCESS(Status)) {
                ERR("delete_tree_item returned %08lx\n", Status);
                return Status;
            }
        } else
            WARN("could not find BLOCK_GROUP_ITEM for chunk %I64x\n", c->offset);
    }

    if (c->chunk_item->type & BTRFS_BLOCK_GROUP_SYSTEM)
        remove_from_bootstrap(Vcb, 0x100, BTRFS_CHUNK_ITEM_KEY, c->offset);

    RemoveEntryList(&c->list_entry);
    index_chunks(Vcb);

    // clear raid56 incompat flag if dropping last RAID5/6 chunk

    if (c->chunk_item->type & BTRFS_BLOCK_GROUP_RAID5 || c->chunk_item->type & BTRFS_BLOCK_GROUP_RAID6) {
        LIST_ENTRY* le;
        bool clear_flag = true;

        le = Vcb->chunks.Flink;
        while (le != &Vcb->chunks) {
            chunk* c2 = CONTAINING_RECORD(le, chunk, list_entry);

            if (c2->chunk_item->type & BTRFS_BLOCK_GROUP_RAID5 || c2->chunk_item->type & BTRFS_BLOCK_GROUP_RAID6) {
                clear_flag = false;
                break;
            }

            le = le->Flink;
        }

        if (clear_flag)
            Vcb->superblock.incompat_flags &= ~BTRFS_FEATURE_INCOMPAT_RAID56;
    }

    // clear raid1c34 incompat flag if dropping last RAID5/6 chunk

    if (c->chunk_item->type & BTRFS_BLOCK_GROUP_RAID1C3 || c->chunk_item->type & BTRFS_BLOCK_GROUP_RAID1C4) {
        LIST_ENTRY* le;
        bool clear_flag = true;

        le = Vcb->chunks.Flink;
        while (le != &Vcb->chunks) {
            chunk* c2 = CONTAINING_RECORD(le, chunk, list_entry);

            if (c2->chunk_item->type & BTRFS_BLOCK_GROUP_RAID1C3 || c2->chunk_item->type & BTRFS_BLOCK_GROUP_RAID1C4) {
                clear_flag = false;
                break;
            }

            le = le->Flink;
        }

        if (clear_flag)
            Vcb->superblock.incompat_flags &= ~BTRFS_FEATURE_INCOMPAT_RAID1C34;
    }

    Vcb->superblock.bytes_used -= c->oldused;

    // see release_dropped_chunks
    c->space_given_back = false;
    InsertTailList(&Vcb->dropped_chunks, &c->list_entry);

    release_chunk_lock(c, Vcb);

    return STATUS_SUCCESS;
}

// Reconstructs part of a stripe from the other disks. stripe is the one that's missing or wrong. For RAID6
// bad is a second one that can't be trusted, or NO_STRIPE. offset and len are in sectors, with offset
// relative to the beginning of the stripe.
#define NO_STRIPE 0xffff

static NTSTATUS partial_stripe_rebuild(device_extension* Vcb, chunk* c, uint64_t startoff, uint16_t parity, uint16_t stripe, uint16_t bad,
                                       ULONG offset, ULONG len, uint8_t* dest) {
    NTSTATUS Status;
    ULONG readlen = len << Vcb->sector_shift;
    uint64_t off = startoff + ((uint64_t)offset << Vcb->sector_shift);

    if (c->chunk_item->type & BTRFS_BLOCK_GROUP_RAID5) {
        uint16_t i;
        uint8_t* scratch;

        scratch = alloc_patiently(NonPagedPool, readlen);
        if (!scratch) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        for (i = 0; i < c->chunk_item->num_stripes; i++) {
            if (i != stripe) {
                bool first = i == 0 || (stripe == 0 && i == 1);

                if (!c->devices[i]->devobj) {
                    ExFreePool(scratch);
                    return STATUS_UNEXPECTED_IO_ERROR;
                }

                Status = sync_read_phys(c->devices[i]->devobj, c->devices[i]->fileobj, c->chunk_item->stripe[i].offset + off, readlen,
                                        first ? dest : scratch, false);
                if (!NT_SUCCESS(Status)) {
                    ERR("sync_read_phys returned %08lx\n", Status);
                    ExFreePool(scratch);
                    return Status;
                }

                if (!first)
                    do_xor(dest, scratch, readlen);
            }
        }

        ExFreePool(scratch);
    } else {
        uint8_t* scratch;
        uint16_t k, i, logstripe, error_stripe = 0, num_errors = 0;

        scratch = alloc_patiently(NonPagedPool, (c->chunk_item->num_stripes + 2) * readlen);
        if (!scratch) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        i = (parity + 1) % c->chunk_item->num_stripes;
        logstripe = (c->chunk_item->num_stripes + c->chunk_item->num_stripes - 1 - parity + stripe) % c->chunk_item->num_stripes;

        for (k = 0; k < c->chunk_item->num_stripes; k++) {
            if (i != stripe) {
                if (c->devices[i]->devobj && i != bad) {
                    Status = sync_read_phys(c->devices[i]->devobj, c->devices[i]->fileobj, c->chunk_item->stripe[i].offset + off,
                                            readlen, scratch + (k * readlen), false);
                    if (!NT_SUCCESS(Status)) {
                        ERR("sync_read_phys returned %08lx\n", Status);
                        num_errors++;
                        error_stripe = k;
                    }
                } else {
                    num_errors++;
                    error_stripe = k;
                }

                if (num_errors > 1) {
                    ExFreePool(scratch);
                    return STATUS_UNEXPECTED_IO_ERROR;
                }
            }

            i = (i + 1) % c->chunk_item->num_stripes;
        }

        if (num_errors == 0 || error_stripe == c->chunk_item->num_stripes - 1) {
            for (k = 0; k < c->chunk_item->num_stripes - 1; k++) {
                if (k != logstripe) {
                    if (k == 0 || (k == 1 && logstripe == 0))
                        RtlCopyMemory(dest, scratch + (k * readlen), readlen);
                    else
                        do_xor(dest, scratch + (k * readlen), readlen);
                }
            }
        } else {
            raid6_recover2(scratch, c->chunk_item->num_stripes, readlen, logstripe, error_stripe, scratch + (c->chunk_item->num_stripes * readlen));

            RtlCopyMemory(dest, scratch + (c->chunk_item->num_stripes * readlen), readlen);
        }

        ExFreePool(scratch);
    }

    return STATUS_SUCCESS;
}

static NTSTATUS partial_stripe_read(device_extension* Vcb, chunk* c, partial_stripe* ps, uint64_t startoff, uint16_t parity, ULONG offset, ULONG len) {
    NTSTATUS Status;
    ULONG sl = (ULONG)(c->chunk_item->stripe_len >> Vcb->sector_shift);

    while (len > 0) {
        ULONG readlen = min(offset + len, offset + (sl - (offset % sl))) - offset;
        uint16_t stripe;
        bool rebuild;

        stripe = (parity + (offset / sl) + 1) % c->chunk_item->num_stripes;
        rebuild = !c->devices[stripe]->devobj;

        if (!rebuild) {
            Status = sync_read_phys(c->devices[stripe]->devobj, c->devices[stripe]->fileobj, c->chunk_item->stripe[stripe].offset + startoff + ((offset % sl) << Vcb->sector_shift),
                                    readlen << Vcb->sector_shift, ps->data + (offset << Vcb->sector_shift), false);
            if (!NT_SUCCESS(Status)) {
                ERR("sync_read_phys returned %08lx\n", Status);

                log_device_error(Vcb, c->devices[stripe], BTRFS_DEV_STAT_READ_ERRS);
                rebuild = true;
            }
        }

        if (rebuild) {
            Status = partial_stripe_rebuild(Vcb, c, startoff, parity, stripe, NO_STRIPE, offset % sl, readlen, ps->data + (offset << Vcb->sector_shift));
            if (!NT_SUCCESS(Status))
                return Status;
        }

        offset += readlen;
        len -= readlen;
    }

    return STATUS_SUCCESS;
}

// What the trees say about a block of the stripe that isn't being written. This is a checksum for a data
// sector, or the address and generation for a tree block.
typedef struct {
    uint64_t address;
    uint64_t generation; // 0 if not a tree block
    void* csum;
} kept_block;

static bool is_kept_block(device_extension* Vcb, uint8_t* data, const kept_block* kb) {
    struct btrfs_header* th = (struct btrfs_header*)data;

    if (kb->csum)
        return check_sector_csum(Vcb, data, kb->csum);

    return th->bytenr == kb->address && th->generation == kb->generation && check_tree_checksum(Vcb, th);
}

// Checks a block of the stripe, and if it's wrong repairs it using the other disks.
static void repair_kept_block(device_extension* Vcb, chunk* c, partial_stripe* ps, uint64_t startoff, uint16_t parity, ULONG offset, ULONG len,
                              const kept_block* kb) {
    ULONG sl = (ULONG)(c->chunk_item->stripe_len >> Vcb->sector_shift);
    uint8_t* data = ps->data + (offset << Vcb->sector_shift);
    uint16_t stripe = (parity + (offset / sl) + 1) % c->chunk_item->num_stripes;
    uint8_t* buf;
    bool repaired = false;

    if (is_kept_block(Vcb, data, kb))
        return;

    buf = alloc_patiently(NonPagedPool, len << Vcb->sector_shift);
    if (!buf) {
        ERR("out of memory\n");
        return;
    }

    if (NT_SUCCESS(partial_stripe_rebuild(Vcb, c, startoff, parity, stripe, NO_STRIPE, offset % sl, len, buf)))
        repaired = is_kept_block(Vcb, buf, kb);

    if (c->chunk_item->type & BTRFS_BLOCK_GROUP_RAID6) { // another disk might be wrong as well
        uint16_t bad;

        for (bad = 0; bad < c->chunk_item->num_stripes && !repaired; bad++) {
            if (bad != stripe && NT_SUCCESS(partial_stripe_rebuild(Vcb, c, startoff, parity, stripe, bad, offset % sl, len, buf)))
                repaired = is_kept_block(Vcb, buf, kb);
        }
    }

    if (c->devices[stripe]->devobj && (repaired || kb->csum))
        log_device_error(Vcb, c->devices[stripe], kb->csum ? BTRFS_DEV_STAT_CORRUPTION_ERRS : BTRFS_DEV_STAT_GENERATION_ERRS);

    if (repaired) {
        WARN("recovered %I64x, which was wrong on device %I64x\n", kb->address, c->devices[stripe]->devitem.devid);
        RtlCopyMemory(data, buf, len << Vcb->sector_shift);
    } else
        ERR("unrecoverable error at %I64x\n", kb->address);

    ExFreePool(buf);
}

// We always write whole stripes with new parity, even if only part of one has changed. The rest is read from
// the disks, and a disk that was missing for a while might return old data. The new parity would match that,
// and the correct data, which could still be reconstructed from the other disks and the old parity, would be
// lost for good. So check the rest and repair it before writing anything. We can't check anything for which
// there's no checksum, i.e. nodatasum files and extents that have been allocated but not written.
//
// The bits set in ps->bmp are the sectors being kept. Called during a commit with tree_lock held.
static void check_kept_sectors(device_extension* Vcb, chunk* c, partial_stripe* ps, uint64_t startoff, uint16_t parity) {
    NTSTATUS Status;
    struct btrfs_key searchkey;
    traverse_ptr tp, next_tp;
    kept_block kb;
    uint64_t end = ps->address + ((uint64_t)ps->bmplen << Vcb->sector_shift);
    ULONG node_sectors = Vcb->superblock.nodesize >> Vcb->sector_shift;
    ULONG i;

    if (RtlAreBitsClear(&ps->bmp, 0, ps->bmplen))
        return;

    if (c->chunk_item->type & BTRFS_BLOCK_GROUP_DATA && Vcb->checksum_root) {
        searchkey.objectid = BTRFS_EXTENT_CSUM_OBJECTID;
        searchkey.type = BTRFS_EXTENT_CSUM_KEY;
        searchkey.offset = ps->address;

        kb.generation = 0;

        Status = find_item(Vcb, Vcb->checksum_root, &tp, &searchkey, false, NULL);

        while (NT_SUCCESS(Status)) {
            if (tp.item->key.objectid == BTRFS_EXTENT_CSUM_OBJECTID && tp.item->key.type == BTRFS_EXTENT_CSUM_KEY) {
                uint64_t item_end = tp.item->key.offset + ((uint64_t)(tp.item->size / Vcb->csum_size) << Vcb->sector_shift);

                if (tp.item->key.offset >= end)
                    break;

                for (kb.address = max(ps->address, tp.item->key.offset); kb.address < min(end, item_end); kb.address += Vcb->superblock.sectorsize) {
                    ULONG i = (ULONG)((kb.address - ps->address) >> Vcb->sector_shift);

                    if (RtlCheckBit(&ps->bmp, i)) {
                        kb.csum = tp.item->data + (((kb.address - tp.item->key.offset) >> Vcb->sector_shift) * Vcb->csum_size);
                        repair_kept_block(Vcb, c, ps, startoff, parity, i, 1, &kb);
                    }
                }
            }

            if (!find_next_item(Vcb, &tp, &next_tp, false, NULL))
                break;

            tp = next_tp;
        }
    }

    if (!(c->chunk_item->type & (BTRFS_BLOCK_GROUP_METADATA | BTRFS_BLOCK_GROUP_SYSTEM)))
        return;

    kb.csum = NULL;

    for (i = 0; i + node_sectors <= ps->bmplen; i++) {
        struct btrfs_extent_item* ei;

        if (!RtlAreBitsSet(&ps->bmp, i, node_sectors))
            continue;

        kb.address = ps->address + ((uint64_t)i << Vcb->sector_shift);

        searchkey.objectid = kb.address;
        searchkey.type = BTRFS_METADATA_ITEM_KEY;
        searchkey.offset = 0xffffffffffffffff;

        Status = find_item(Vcb, Vcb->extent_root, &tp, &searchkey, false, NULL);
        if (!NT_SUCCESS(Status) || tp.item->key.objectid != kb.address || tp.item->size < sizeof(struct btrfs_extent_item) ||
            (tp.item->key.type != BTRFS_METADATA_ITEM_KEY && tp.item->key.type != BTRFS_EXTENT_ITEM_KEY))
            continue;

        ei = (struct btrfs_extent_item*)tp.item->data;

        // blocks belonging to this commit haven't been written yet
        if (ei->flags & BTRFS_EXTENT_FLAG_TREE_BLOCK && ei->generation != Vcb->superblock.generation) {
            kb.generation = ei->generation;
            repair_kept_block(Vcb, c, ps, startoff, parity, i, node_sectors, &kb);
            i += node_sectors - 1;
        }
    }
}

// Whether the other disks make up for one that we couldn't write to
static bool partial_stripe_write_failed(device_extension* Vcb, device* dev, NTSTATUS Status, uint16_t* failed, uint16_t allowed) {
    ERR("write_data_phys returned %08lx\n", Status);

    log_device_error(Vcb, dev, BTRFS_DEV_STAT_WRITE_ERRS);
    (*failed)++;

    return *failed <= allowed;
}

NTSTATUS flush_partial_stripe(device_extension* Vcb, chunk* c, partial_stripe* ps) {
    NTSTATUS Status;
    uint16_t parity2, stripe, startoffstripe;
    uint8_t* data;
    uint64_t startoff;
    ULONG runlength, index, last1;
    uint16_t k, num_data_stripes = c->chunk_item->num_stripes - (c->chunk_item->type & BTRFS_BLOCK_GROUP_RAID5 ? 1 : 2);
    uint64_t ps_length = num_data_stripes * c->chunk_item->stripe_len;
    ULONG stripe_length = (ULONG)c->chunk_item->stripe_len;
    uint16_t failed = 0, allowed = c->chunk_item->num_stripes - num_data_stripes; // number of disks that miss their part of the write
    uint16_t parity1;

    // FIXME - do writes asynchronously?

    get_raid0_offset(ps->address - c->offset, stripe_length, num_data_stripes, &startoff, &startoffstripe);

    parity2 = (((ps->address - c->offset) / ps_length) + c->chunk_item->num_stripes - 1) % c->chunk_item->num_stripes;

    // read data (or reconstruct if degraded)

    runlength = RtlFindFirstRunClear(&ps->bmp, &index);
    last1 = 0;

    while (runlength != 0) {
        if (index >= ps->bmplen)
            break;

        if (index + runlength >= ps->bmplen) {
            runlength = ps->bmplen - index;

            if (runlength == 0)
                break;
        }

        if (index > last1) {
            Status = partial_stripe_read(Vcb, c, ps, startoff, parity2, last1, index - last1);
            if (!NT_SUCCESS(Status)) {
                ERR("partial_stripe_read returned %08lx\n", Status);
                return Status;
            }
        }

        last1 = index + runlength;

        runlength = RtlFindNextForwardRunClear(&ps->bmp, index + runlength, &index);
    }

    if (last1 < ps_length >> Vcb->sector_shift) {
        Status = partial_stripe_read(Vcb, c, ps, startoff, parity2, last1, (ULONG)((ps_length >> Vcb->sector_shift) - last1));
        if (!NT_SUCCESS(Status)) {
            ERR("partial_stripe_read returned %08lx\n", Status);
            return Status;
        }
    }

    // set unallocated data to 0
    for (space* s = find_space(&c->space, ps->address); s && s->address < ps->address + ps_length; s = next_space(&c->space, s)) {
        uint64_t start = max(ps->address, s->address);
        uint64_t end = min(ps->address + ps_length, s->address + s->size);

        if (start < end) {
            RtlZeroMemory(ps->data + start - ps->address, (ULONG)(end - start));
            RtlClearBits(&ps->bmp, (ULONG)((start - ps->address) >> Vcb->sector_shift), (ULONG)((end - start) >> Vcb->sector_shift));
        }
    }

    for (space* s = find_space(&c->deleting, ps->address); s && s->address < ps->address + ps_length; s = next_space(&c->deleting, s)) {
        uint64_t start = max(ps->address, s->address);
        uint64_t end = min(ps->address + ps_length, s->address + s->size);

        if (start < end) {
            RtlZeroMemory(ps->data + start - ps->address, (ULONG)(end - start));
            RtlClearBits(&ps->bmp, (ULONG)((start - ps->address) >> Vcb->sector_shift), (ULONG)((end - start) >> Vcb->sector_shift));
        }
    }

    check_kept_sectors(Vcb, c, ps, startoff, parity2);

    // Missing disks count as well. Do this before writing anything, as a disk that fails might come before one
    // that's missing.
    for (k = 0; k < c->chunk_item->num_stripes; k++) {
        if (!c->devices[k]->devobj)
            failed++;
    }

    stripe = (parity2 + 1) % c->chunk_item->num_stripes;

    data = ps->data;
    for (k = 0; k < num_data_stripes; k++) {
        if (c->devices[stripe]->devobj) {
            Status = write_data_phys(c->devices[stripe]->devobj, c->devices[stripe]->fileobj, c->chunk_item->stripe[stripe].offset + startoff, data, stripe_length);
            if (!NT_SUCCESS(Status) && !partial_stripe_write_failed(Vcb, c->devices[stripe], Status, &failed, allowed))
                return Status;
        }

        data += stripe_length;
        stripe = (stripe + 1) % c->chunk_item->num_stripes;
    }

    // write parity
    if (c->chunk_item->type & BTRFS_BLOCK_GROUP_RAID5) {
        if (c->devices[parity2]->devobj) {
            uint16_t i;

            for (i = 1; i < c->chunk_item->num_stripes - 1; i++) {
                do_xor(ps->data, ps->data + (i * stripe_length), stripe_length);
            }

            Status = write_data_phys(c->devices[parity2]->devobj, c->devices[parity2]->fileobj, c->chunk_item->stripe[parity2].offset + startoff, ps->data, stripe_length);
            if (!NT_SUCCESS(Status) && !partial_stripe_write_failed(Vcb, c->devices[parity2], Status, &failed, allowed))
                return Status;
        }
    } else {
        parity1 = (parity2 + c->chunk_item->num_stripes - 1) % c->chunk_item->num_stripes;

        if (c->devices[parity1]->devobj || c->devices[parity2]->devobj) {
            uint8_t* scratch;
            uint16_t i;

            scratch = alloc_patiently(NonPagedPool, stripe_length * 2);
            if (!scratch) {
                ERR("out of memory\n");
                return STATUS_INSUFFICIENT_RESOURCES;
            }

            i = c->chunk_item->num_stripes - 3;

            while (true) {
                if (i == c->chunk_item->num_stripes - 3) {
                    RtlCopyMemory(scratch, ps->data + (i * stripe_length), stripe_length);
                    RtlCopyMemory(scratch + stripe_length, ps->data + (i * stripe_length), stripe_length);
                } else {
                    do_xor(scratch, ps->data + (i * stripe_length), stripe_length);

                    galois_double(scratch + stripe_length, stripe_length);
                    do_xor(scratch + stripe_length, ps->data + (i * stripe_length), stripe_length);
                }

                if (i == 0)
                    break;

                i--;
            }

            if (c->devices[parity1]->devobj) {
                Status = write_data_phys(c->devices[parity1]->devobj, c->devices[parity1]->fileobj, c->chunk_item->stripe[parity1].offset + startoff, scratch, stripe_length);
                if (!NT_SUCCESS(Status) && !partial_stripe_write_failed(Vcb, c->devices[parity1], Status, &failed, allowed)) {
                    ExFreePool(scratch);
                    return Status;
                }
            }

            if (c->devices[parity2]->devobj) {
                Status = write_data_phys(c->devices[parity2]->devobj, c->devices[parity2]->fileobj, c->chunk_item->stripe[parity2].offset + startoff,
                                         scratch + stripe_length, stripe_length);
                if (!NT_SUCCESS(Status) && !partial_stripe_write_failed(Vcb, c->devices[parity2], Status, &failed, allowed)) {
                    ExFreePool(scratch);
                    return Status;
                }
            }

            ExFreePool(scratch);
        }
    }

    return STATUS_SUCCESS;
}

static NTSTATUS update_chunks(device_extension* Vcb, LIST_ENTRY* batchlist,
                              PIRP Irp) {
    LIST_ENTRY *le, *le2;
    NTSTATUS Status;
    uint64_t used_minus_cache;

    ExAcquireResourceExclusiveLite(&Vcb->chunk_lock, true);

    // FIXME - do tree chunks before data chunks

    le = Vcb->chunks.Flink;
    while (le != &Vcb->chunks) {
        chunk* c = CONTAINING_RECORD(le, chunk, list_entry);

        le2 = le->Flink;

        if (c->changed) {
            acquire_chunk_lock(c, Vcb);

            // flush partial stripes
            if (!Vcb->readonly && (c->chunk_item->type & BTRFS_BLOCK_GROUP_RAID5 || c->chunk_item->type & BTRFS_BLOCK_GROUP_RAID6)) {
                ExAcquireResourceExclusiveLite(&c->partial_stripes_lock, true);

                while (!IsListEmpty(&c->partial_stripes)) {
                    partial_stripe* ps = CONTAINING_RECORD(RemoveHeadList(&c->partial_stripes), partial_stripe, list_entry);

                    Status = flush_partial_stripe(Vcb, c, ps);

                    if (ps->bmparr)
                        ExFreePool(ps->bmparr);

                    ExFreePool(ps);

                    if (!NT_SUCCESS(Status)) {
                        ERR("flush_partial_stripe returned %08lx\n", Status);
                        ExReleaseResourceLite(&c->partial_stripes_lock);
                        release_chunk_lock(c, Vcb);
                        ExReleaseResourceLite(&Vcb->chunk_lock);
                        return Status;
                    }
                }

                ExReleaseResourceLite(&c->partial_stripes_lock);
            }

            if (c->list_entry_balance.Flink) {
                release_chunk_lock(c, Vcb);
                le = le2;
                continue;
            }

            if (c->space_changed || c->created) {
                bool created = c->created;

                used_minus_cache = c->used;

                // subtract self-hosted cache
                if (used_minus_cache > 0 && c->chunk_item->type & BTRFS_BLOCK_GROUP_DATA && c->cache && c->cache->inode_item.size == c->used) {
                    LIST_ENTRY* le3;

                    le3 = c->cache->extents.Flink;
                    while (le3 != &c->cache->extents) {
                        extent* ext = CONTAINING_RECORD(le3, extent, list_entry);
                        struct btrfs_file_extent_item* ed = &ext->extent_data;

                        if (!ext->ignore) {
                            if (ed->type == BTRFS_FILE_EXTENT_REG || ed->type == BTRFS_FILE_EXTENT_PREALLOC) {
                                if (ed->disk_num_bytes != 0 && ed->disk_bytenr >= c->offset && ed->disk_bytenr + ed->disk_num_bytes <= c->offset + c->chunk_item->length)
                                    used_minus_cache -= ed->disk_num_bytes;
                            }
                        }

                        le3 = le3->Flink;
                    }
                }

                if (used_minus_cache == 0) {
                    Status = drop_chunk(Vcb, c, batchlist, Irp);
                    if (!NT_SUCCESS(Status)) {
                        ERR("drop_chunk returned %08lx\n", Status);
                        release_chunk_lock(c, Vcb);
                        ExReleaseResourceLite(&Vcb->chunk_lock);
                        return Status;
                    }

                    // drop_chunk has released c's lock
                    le = le2;
                    continue;
                } else if (c->created) {
                    Status = create_chunk(Vcb, c, Irp);
                    if (!NT_SUCCESS(Status)) {
                        ERR("create_chunk returned %08lx\n", Status);
                        release_chunk_lock(c, Vcb);
                        ExReleaseResourceLite(&Vcb->chunk_lock);
                        return Status;
                    }
                }

                if (used_minus_cache > 0 || created)
                    release_chunk_lock(c, Vcb);
            } else
                release_chunk_lock(c, Vcb);
        }

        le = le2;
    }

    ExReleaseResourceLite(&Vcb->chunk_lock);

    return STATUS_SUCCESS;
}

static NTSTATUS delete_root_ref(device_extension* Vcb, uint64_t subvolid, uint64_t parsubvolid, uint64_t parinode, PANSI_STRING utf8, PIRP Irp) {
    struct btrfs_key searchkey;
    traverse_ptr tp;
    NTSTATUS Status;

    searchkey.objectid = parsubvolid;
    searchkey.type = BTRFS_ROOT_REF_KEY;
    searchkey.offset = subvolid;

    Status = find_item(Vcb, Vcb->root_root, &tp, &searchkey, false, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("error - find_item returned %08lx\n", Status);
        return Status;
    }

    if (!keycmp(searchkey, tp.item->key)) {
        if (tp.item->size < sizeof(struct btrfs_root_ref)) {
            ERR("(%I64x,%x,%I64x) was %u bytes, expected at least %Iu\n", tp.item->key.objectid, tp.item->key.type, tp.item->key.offset, tp.item->size, sizeof(struct btrfs_root_ref));
            return STATUS_INTERNAL_ERROR;
        } else {
            struct btrfs_root_ref* rr;
            ULONG len;

            rr = (struct btrfs_root_ref*)tp.item->data;
            len = tp.item->size;

            do {
                uint16_t itemlen;

                if (len < sizeof(struct btrfs_root_ref) || len < sizeof(struct btrfs_root_ref) + rr->name_len) {
                    ERR("(%I64x,%x,%I64x) was truncated\n", tp.item->key.objectid, tp.item->key.type, tp.item->key.offset);
                    break;
                }

                itemlen = (uint16_t)sizeof(struct btrfs_root_ref) + rr->name_len;

                if (rr->dirid == parinode && rr->name_len == utf8->Length && RtlCompareMemory(&rr[1], utf8->Buffer, rr->name_len) == rr->name_len) {
                    uint16_t newlen = tp.item->size - itemlen;

                    Status = delete_tree_item(Vcb, &tp);
                    if (!NT_SUCCESS(Status)) {
                        ERR("delete_tree_item returned %08lx\n", Status);
                        return Status;
                    }

                    if (newlen == 0) {
                        TRACE("deleting (%I64x,%x,%I64x)\n", tp.item->key.objectid, tp.item->key.type, tp.item->key.offset);
                    } else {
                        uint8_t *newrr = alloc_patiently(PagedPool, newlen), *rroff;

                        if (!newrr) {
                            ERR("out of memory\n");
                            return STATUS_INSUFFICIENT_RESOURCES;
                        }

                        TRACE("modifying (%I64x,%x,%I64x)\n", tp.item->key.objectid, tp.item->key.type, tp.item->key.offset);

                        if ((uint8_t*)rr > tp.item->data) {
                            RtlCopyMemory(newrr, tp.item->data, (uint8_t*)rr - tp.item->data);
                            rroff = newrr + ((uint8_t*)rr - tp.item->data);
                        } else {
                            rroff = newrr;
                        }

                        if ((uint8_t*)&rr[1] + rr->name_len < tp.item->data + tp.item->size)
                            RtlCopyMemory(rroff, (uint8_t*)&rr[1] + rr->name_len, tp.item->size - (((uint8_t*)&rr[1] + rr->name_len) - tp.item->data));

                        Status = insert_tree_item(Vcb, Vcb->root_root, tp.item->key.objectid, tp.item->key.type, tp.item->key.offset, newrr, newlen, NULL, Irp);
                        if (!NT_SUCCESS(Status)) {
                            ERR("insert_tree_item returned %08lx\n", Status);
                            ExFreePool(newrr);
                            return Status;
                        }
                    }

                    break;
                }

                if (len > itemlen) {
                    len -= itemlen;
                    rr = (struct btrfs_root_ref*)((uint8_t*)&rr[1] + rr->name_len);
                } else
                    break;
            } while (len > 0);
        }
    } else {
        WARN("could not find ROOT_REF entry for subvol %I64x in %I64x\n", searchkey.offset, searchkey.objectid);
        return STATUS_NOT_FOUND;
    }

    return STATUS_SUCCESS;
}

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(suppress: 28194)
#endif
static NTSTATUS add_root_ref(_In_ device_extension* Vcb, _In_ uint64_t subvolid, _In_ uint64_t parsubvolid, _In_ __drv_aliasesMem struct btrfs_root_ref* rr, _In_opt_ PIRP Irp) {
    struct btrfs_key searchkey;
    traverse_ptr tp;
    NTSTATUS Status;

    searchkey.objectid = parsubvolid;
    searchkey.type = BTRFS_ROOT_REF_KEY;
    searchkey.offset = subvolid;

    Status = find_item(Vcb, Vcb->root_root, &tp, &searchkey, false, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("error - find_item returned %08lx\n", Status);
        return Status;
    }

    if (!keycmp(searchkey, tp.item->key)) {
        uint16_t rrsize = tp.item->size + (uint16_t)sizeof(struct btrfs_root_ref) + rr->name_len;
        uint8_t* rr2;

        rr2 = alloc_patiently(PagedPool, rrsize);
        if (!rr2) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        if (tp.item->size > 0)
            RtlCopyMemory(rr2, tp.item->data, tp.item->size);

        RtlCopyMemory(rr2 + tp.item->size, rr, sizeof(struct btrfs_root_ref) + rr->name_len);
        ExFreePool(rr);

        Status = delete_tree_item(Vcb, &tp);
        if (!NT_SUCCESS(Status)) {
            ERR("delete_tree_item returned %08lx\n", Status);
            ExFreePool(rr2);
            return Status;
        }

        Status = insert_tree_item(Vcb, Vcb->root_root, searchkey.objectid, searchkey.type, searchkey.offset, rr2, rrsize, NULL, Irp);
        if (!NT_SUCCESS(Status)) {
            ERR("insert_tree_item returned %08lx\n", Status);
            ExFreePool(rr2);
            return Status;
        }
    } else {
        Status = insert_tree_item(Vcb, Vcb->root_root, searchkey.objectid, searchkey.type, searchkey.offset, rr, (uint16_t)sizeof(struct btrfs_root_ref) + rr->name_len, NULL, Irp);
        if (!NT_SUCCESS(Status)) {
            ERR("insert_tree_item returned %08lx\n", Status);
            ExFreePool(rr);
            return Status;
        }
    }

    return STATUS_SUCCESS;
}
#ifdef _MSC_VER
#pragma warning(pop)
#endif

static NTSTATUS update_root_backref(device_extension* Vcb, uint64_t subvolid, uint64_t parsubvolid, PIRP Irp) {
    struct btrfs_key searchkey;
    traverse_ptr tp;
    uint8_t* data;
    uint16_t datalen;
    NTSTATUS Status;

    searchkey.objectid = parsubvolid;
    searchkey.type = BTRFS_ROOT_REF_KEY;
    searchkey.offset = subvolid;

    Status = find_item(Vcb, Vcb->root_root, &tp, &searchkey, false, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("error - find_item returned %08lx\n", Status);
        return Status;
    }

    if (!keycmp(tp.item->key, searchkey) && tp.item->size > 0) {
        datalen = tp.item->size;

        data = alloc_patiently(PagedPool, datalen);
        if (!data) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        RtlCopyMemory(data, tp.item->data, datalen);
    } else {
        datalen = 0;
        data = NULL;
    }

    searchkey.objectid = subvolid;
    searchkey.type = BTRFS_ROOT_BACKREF_KEY;
    searchkey.offset = parsubvolid;

    Status = find_item(Vcb, Vcb->root_root, &tp, &searchkey, false, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("error - find_item returned %08lx\n", Status);

        if (datalen > 0)
            ExFreePool(data);

        return Status;
    }

    if (!keycmp(tp.item->key, searchkey)) {
        Status = delete_tree_item(Vcb, &tp);
        if (!NT_SUCCESS(Status)) {
            ERR("delete_tree_item returned %08lx\n", Status);

            if (datalen > 0)
                ExFreePool(data);

            return Status;
        }
    }

    if (datalen > 0) {
        Status = insert_tree_item(Vcb, Vcb->root_root, subvolid, BTRFS_ROOT_BACKREF_KEY, parsubvolid, data, datalen, NULL, Irp);
        if (!NT_SUCCESS(Status)) {
            ERR("insert_tree_item returned %08lx\n", Status);
            ExFreePool(data);
            return Status;
        }
    }

    return STATUS_SUCCESS;
}

static NTSTATUS add_root_item_to_cache(device_extension* Vcb, uint64_t root, PIRP Irp) {
    struct btrfs_key searchkey;
    traverse_ptr tp;
    NTSTATUS Status;

    searchkey.objectid = root;
    searchkey.type = BTRFS_ROOT_ITEM_KEY;
    searchkey.offset = 0xffffffffffffffff;

    Status = find_item(Vcb, Vcb->root_root, &tp, &searchkey, false, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("error - find_item returned %08lx\n", Status);
        return Status;
    }

    if (tp.item->key.objectid != searchkey.objectid || tp.item->key.type != searchkey.type) {
        ERR("could not find ROOT_ITEM for tree %I64x\n", searchkey.objectid);
        return STATUS_INTERNAL_ERROR;
    }

    if (tp.item->size < sizeof(struct btrfs_root_item)) { // if not full length, create new entry with new bits zeroed
        struct btrfs_root_item* ri = alloc_patiently(PagedPool, sizeof(struct btrfs_root_item));
        if (!ri) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        if (tp.item->size > 0)
            RtlCopyMemory(ri, tp.item->data, tp.item->size);

        RtlZeroMemory(((uint8_t*)ri) + tp.item->size, sizeof(struct btrfs_root_item) - tp.item->size);

        Status = delete_tree_item(Vcb, &tp);
        if (!NT_SUCCESS(Status)) {
            ERR("delete_tree_item returned %08lx\n", Status);
            ExFreePool(ri);
            return Status;
        }

        Status = insert_tree_item(Vcb, Vcb->root_root, searchkey.objectid, searchkey.type, tp.item->key.offset, ri, sizeof(struct btrfs_root_item), NULL, Irp);
        if (!NT_SUCCESS(Status)) {
            ERR("insert_tree_item returned %08lx\n", Status);
            ExFreePool(ri);
            return Status;
        }
    } else {
        set_tree_dirty(tp.tree);
    }

    return STATUS_SUCCESS;
}

static NTSTATUS flush_fileref(file_ref* fileref, LIST_ENTRY* batchlist, PIRP Irp) {
    NTSTATUS Status;

    // if fileref created and then immediately deleted, do nothing
    if (fileref->created && fileref->deleted) {
        fileref->dirty = false;
        return STATUS_SUCCESS;
    }

    if (fileref->fcb->ads || (fileref->parent && fileref->parent->fcb->subvol->dropped)) {
        fileref->dirty = false;
        return STATUS_SUCCESS;
    }

    if (fileref->created) {
        uint16_t disize;
        struct btrfs_dir_item *di, *di2;
        uint32_t crc32;

        crc32 = calc_crc32c(0xfffffffe, (uint8_t*)fileref->dc->utf8.Buffer, fileref->dc->utf8.Length);

        disize = (uint16_t)(sizeof(struct btrfs_dir_item) + fileref->dc->utf8.Length);
        di = alloc_patiently(PagedPool, disize);
        if (!di) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        if (fileref->parent->fcb->subvol == fileref->fcb->subvol) {
            di->location.objectid = fileref->fcb->inode;
            di->location.type = BTRFS_INODE_ITEM_KEY;
            di->location.offset = 0;
        } else { // subvolume
            di->location.objectid = fileref->fcb->subvol->id;
            di->location.type = BTRFS_ROOT_ITEM_KEY;
            di->location.offset = 0xffffffffffffffff;
        }

        di->transid = fileref->fcb->Vcb->superblock.generation;
        di->data_len = 0;
        di->name_len = (uint16_t)fileref->dc->utf8.Length;
        di->type = fileref->fcb->type;
        RtlCopyMemory(&di[1], fileref->dc->utf8.Buffer, fileref->dc->utf8.Length);

        di2 = alloc_patiently(PagedPool, disize);
        if (!di2) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        RtlCopyMemory(di2, di, disize);

        Status = insert_tree_item_batch(batchlist, fileref->fcb->Vcb, fileref->parent->fcb->subvol, fileref->parent->fcb->inode, BTRFS_DIR_INDEX_KEY,
                                        fileref->dc->index, di, disize, Batch_Insert);
        if (!NT_SUCCESS(Status)) {
            ERR("insert_tree_item_batch returned %08lx\n", Status);
            return Status;
        }

        Status = insert_tree_item_batch(batchlist, fileref->fcb->Vcb, fileref->parent->fcb->subvol, fileref->parent->fcb->inode, BTRFS_DIR_ITEM_KEY, crc32,
                                        di2, disize, Batch_DirItem);
        if (!NT_SUCCESS(Status)) {
            ERR("insert_tree_item_batch returned %08lx\n", Status);
            return Status;
        }

        if (fileref->parent->fcb->subvol == fileref->fcb->subvol) {
            struct btrfs_inode_ref* ir;

            ir = alloc_patiently(PagedPool, sizeof(struct btrfs_inode_ref) + fileref->dc->utf8.Length);
            if (!ir) {
                ERR("out of memory\n");
                return STATUS_INSUFFICIENT_RESOURCES;
            }

            ir->index = fileref->dc->index;
            ir->name_len = fileref->dc->utf8.Length;
            RtlCopyMemory(&ir[1], fileref->dc->utf8.Buffer, ir->name_len);

            Status = insert_tree_item_batch(batchlist, fileref->fcb->Vcb, fileref->fcb->subvol, fileref->fcb->inode, BTRFS_INODE_REF_KEY, fileref->parent->fcb->inode,
                                            ir, sizeof(struct btrfs_inode_ref) + ir->name_len, Batch_InodeRef);
            if (!NT_SUCCESS(Status)) {
                ERR("insert_tree_item_batch returned %08lx\n", Status);
                return Status;
            }
        } else if (fileref->fcb != fileref->fcb->Vcb->dummy_fcb) {
            ULONG rrlen;
            struct btrfs_root_ref* rr;

            rrlen = sizeof(struct btrfs_root_ref) + fileref->dc->utf8.Length;

            rr = alloc_patiently(PagedPool, rrlen);
            if (!rr) {
                ERR("out of memory\n");
                return STATUS_INSUFFICIENT_RESOURCES;
            }

            rr->dirid = fileref->parent->fcb->inode;
            rr->sequence = fileref->dc->index;
            rr->name_len = fileref->dc->utf8.Length;
            RtlCopyMemory(&rr[1], fileref->dc->utf8.Buffer, fileref->dc->utf8.Length);

            Status = add_root_ref(fileref->fcb->Vcb, fileref->fcb->subvol->id, fileref->parent->fcb->subvol->id, rr, Irp);
            if (!NT_SUCCESS(Status)) {
                ERR("add_root_ref returned %08lx\n", Status);
                return Status;
            }

            Status = update_root_backref(fileref->fcb->Vcb, fileref->fcb->subvol->id, fileref->parent->fcb->subvol->id, Irp);
            if (!NT_SUCCESS(Status)) {
                ERR("update_root_backref returned %08lx\n", Status);
                return Status;
            }
        }

        fileref->created = false;
    } else if (fileref->deleted) {
        uint32_t crc32;
        ANSI_STRING* name;
        struct btrfs_dir_item* di;

        name = &fileref->oldutf8;

        crc32 = calc_crc32c(0xfffffffe, (uint8_t*)name->Buffer, name->Length);

        di = alloc_patiently(PagedPool, sizeof(struct btrfs_dir_item) + name->Length);
        if (!di) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        di->data_len = 0;
        di->name_len = name->Length;
        RtlCopyMemory(&di[1], name->Buffer, name->Length);

        // delete DIR_ITEM (0x54)

        Status = insert_tree_item_batch(batchlist, fileref->fcb->Vcb, fileref->parent->fcb->subvol, fileref->parent->fcb->inode, BTRFS_DIR_ITEM_KEY,
                                        crc32, di, sizeof(struct btrfs_dir_item) + name->Length, Batch_DeleteDirItem);
        if (!NT_SUCCESS(Status)) {
            ERR("insert_tree_item_batch returned %08lx\n", Status);
            return Status;
        }

        if (fileref->parent->fcb->subvol == fileref->fcb->subvol) {
            struct btrfs_inode_ref* ir;

            // delete INODE_REF (0xc)

            ir = alloc_patiently(PagedPool, sizeof(struct btrfs_inode_ref) + name->Length);
            if (!ir) {
                ERR("out of memory\n");
                return STATUS_INSUFFICIENT_RESOURCES;
            }

            ir->index = fileref->oldindex;
            ir->name_len = name->Length;
            RtlCopyMemory(&ir[1], name->Buffer, name->Length);

            Status = insert_tree_item_batch(batchlist, fileref->fcb->Vcb, fileref->parent->fcb->subvol, fileref->fcb->inode, BTRFS_INODE_REF_KEY,
                                            fileref->parent->fcb->inode, ir, sizeof(struct btrfs_inode_ref) + name->Length, Batch_DeleteInodeRef);
            if (!NT_SUCCESS(Status)) {
                ERR("insert_tree_item_batch returned %08lx\n", Status);
                return Status;
            }
        } else if (fileref->fcb != fileref->fcb->Vcb->dummy_fcb) { // subvolume
            Status = delete_root_ref(fileref->fcb->Vcb, fileref->fcb->subvol->id, fileref->parent->fcb->subvol->id, fileref->parent->fcb->inode, name, Irp);
            if (!NT_SUCCESS(Status)) {
                ERR("delete_root_ref returned %08lx\n", Status);
                return Status;
            }

            Status = update_root_backref(fileref->fcb->Vcb, fileref->fcb->subvol->id, fileref->parent->fcb->subvol->id, Irp);
            if (!NT_SUCCESS(Status)) {
                ERR("update_root_backref returned %08lx\n", Status);
                return Status;
            }
        }

        // delete DIR_INDEX (0x60)

        Status = insert_tree_item_batch(batchlist, fileref->fcb->Vcb, fileref->parent->fcb->subvol, fileref->parent->fcb->inode, BTRFS_DIR_INDEX_KEY,
                                        fileref->oldindex, NULL, 0, Batch_Delete);
        if (!NT_SUCCESS(Status)) {
            ERR("insert_tree_item_batch returned %08lx\n", Status);
            return Status;
        }

        if (fileref->oldutf8.Buffer) {
            ExFreePool(fileref->oldutf8.Buffer);
            fileref->oldutf8.Buffer = NULL;
        }
    } else { // rename or change type
        PANSI_STRING oldutf8 = fileref->oldutf8.Buffer ? &fileref->oldutf8 : &fileref->dc->utf8;
        uint32_t crc32, oldcrc32;
        uint16_t disize;
        struct btrfs_dir_item *olddi, *di, *di2;

        crc32 = calc_crc32c(0xfffffffe, (uint8_t*)fileref->dc->utf8.Buffer, fileref->dc->utf8.Length);

        if (!fileref->oldutf8.Buffer)
            oldcrc32 = crc32;
        else
            oldcrc32 = calc_crc32c(0xfffffffe, (uint8_t*)fileref->oldutf8.Buffer, fileref->oldutf8.Length);

        olddi = alloc_patiently(PagedPool, sizeof(struct btrfs_dir_item) + oldutf8->Length);
        if (!olddi) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        olddi->data_len = 0;
        olddi->name_len = (uint16_t)oldutf8->Length;
        RtlCopyMemory(&olddi[1], oldutf8->Buffer, oldutf8->Length);

        // delete DIR_ITEM (0x54)

        Status = insert_tree_item_batch(batchlist, fileref->fcb->Vcb, fileref->parent->fcb->subvol, fileref->parent->fcb->inode, BTRFS_DIR_ITEM_KEY,
                                        oldcrc32, olddi, sizeof(struct btrfs_dir_item) + oldutf8->Length, Batch_DeleteDirItem);
        if (!NT_SUCCESS(Status)) {
            ERR("insert_tree_item_batch returned %08lx\n", Status);
            ExFreePool(olddi);
            return Status;
        }

        // add DIR_ITEM (0x54)

        disize = (uint16_t)(sizeof(struct btrfs_dir_item) + fileref->dc->utf8.Length);
        di = alloc_patiently(PagedPool, disize);
        if (!di) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        di2 = alloc_patiently(PagedPool, disize);
        if (!di2) {
            ERR("out of memory\n");
            ExFreePool(di);
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        if (fileref->dc)
            di->location = fileref->dc->key;
        else if (fileref->parent->fcb->subvol == fileref->fcb->subvol) {
            di->location.objectid = fileref->fcb->inode;
            di->location.type = BTRFS_INODE_ITEM_KEY;
            di->location.offset = 0;
        } else { // subvolume
            di->location.objectid = fileref->fcb->subvol->id;
            di->location.type = BTRFS_ROOT_ITEM_KEY;
            di->location.offset = 0xffffffffffffffff;
        }

        di->transid = fileref->fcb->Vcb->superblock.generation;
        di->data_len = 0;
        di->name_len = (uint16_t)fileref->dc->utf8.Length;
        di->type = fileref->fcb->type;
        RtlCopyMemory(&di[1], fileref->dc->utf8.Buffer, fileref->dc->utf8.Length);

        RtlCopyMemory(di2, di, disize);

        Status = insert_tree_item_batch(batchlist, fileref->fcb->Vcb, fileref->parent->fcb->subvol, fileref->parent->fcb->inode, BTRFS_DIR_ITEM_KEY, crc32,
                                        di, disize, Batch_DirItem);
        if (!NT_SUCCESS(Status)) {
            ERR("insert_tree_item_batch returned %08lx\n", Status);
            ExFreePool(di2);
            ExFreePool(di);
            return Status;
        }

        if (fileref->parent->fcb->subvol == fileref->fcb->subvol) {
            struct btrfs_inode_ref *ir, *ir2;

            // delete INODE_REF (0xc)

            ir = alloc_patiently(PagedPool, sizeof(struct btrfs_inode_ref) + oldutf8->Length);
            if (!ir) {
                ERR("out of memory\n");
                ExFreePool(di2);
                return STATUS_INSUFFICIENT_RESOURCES;
            }

            ir->index = fileref->dc->index;
            ir->name_len = oldutf8->Length;
            RtlCopyMemory(&ir[1], oldutf8->Buffer, ir->name_len);

            Status = insert_tree_item_batch(batchlist, fileref->fcb->Vcb, fileref->fcb->subvol, fileref->fcb->inode, BTRFS_INODE_REF_KEY, fileref->parent->fcb->inode,
                                            ir, sizeof(struct btrfs_inode_ref) + ir->name_len, Batch_DeleteInodeRef);
            if (!NT_SUCCESS(Status)) {
                ERR("insert_tree_item_batch returned %08lx\n", Status);
                ExFreePool(ir);
                ExFreePool(di2);
                return Status;
            }

            // add INODE_REF (0xc)

            ir2 = alloc_patiently(PagedPool, sizeof(struct btrfs_inode_ref) + fileref->dc->utf8.Length);
            if (!ir2) {
                ERR("out of memory\n");
                ExFreePool(di2);
                return STATUS_INSUFFICIENT_RESOURCES;
            }

            ir2->index = fileref->dc->index;
            ir2->name_len = fileref->dc->utf8.Length;
            RtlCopyMemory(&ir2[1], fileref->dc->utf8.Buffer, ir2->name_len);

            Status = insert_tree_item_batch(batchlist, fileref->fcb->Vcb, fileref->fcb->subvol, fileref->fcb->inode, BTRFS_INODE_REF_KEY, fileref->parent->fcb->inode,
                                            ir2, sizeof(struct btrfs_inode_ref) + ir2->name_len, Batch_InodeRef);
            if (!NT_SUCCESS(Status)) {
                ERR("insert_tree_item_batch returned %08lx\n", Status);
                ExFreePool(ir2);
                ExFreePool(di2);
                return Status;
            }
        } else if (fileref->fcb != fileref->fcb->Vcb->dummy_fcb) { // subvolume
            ULONG rrlen;
            struct btrfs_root_ref* rr;

            Status = delete_root_ref(fileref->fcb->Vcb, fileref->fcb->subvol->id, fileref->parent->fcb->subvol->id, fileref->parent->fcb->inode, oldutf8, Irp);
            if (!NT_SUCCESS(Status)) {
                ERR("delete_root_ref returned %08lx\n", Status);
                ExFreePool(di2);
                return Status;
            }

            rrlen = sizeof(struct btrfs_root_ref) + fileref->dc->utf8.Length;

            rr = alloc_patiently(PagedPool, rrlen);
            if (!rr) {
                ERR("out of memory\n");
                ExFreePool(di2);
                return STATUS_INSUFFICIENT_RESOURCES;
            }

            rr->dirid = fileref->parent->fcb->inode;
            rr->sequence = fileref->dc->index;
            rr->name_len = fileref->dc->utf8.Length;
            RtlCopyMemory(&rr[1], fileref->dc->utf8.Buffer, fileref->dc->utf8.Length);

            Status = add_root_ref(fileref->fcb->Vcb, fileref->fcb->subvol->id, fileref->parent->fcb->subvol->id, rr, Irp);
            if (!NT_SUCCESS(Status)) {
                ERR("add_root_ref returned %08lx\n", Status);
                ExFreePool(di2);
                return Status;
            }

            Status = update_root_backref(fileref->fcb->Vcb, fileref->fcb->subvol->id, fileref->parent->fcb->subvol->id, Irp);
            if (!NT_SUCCESS(Status)) {
                ERR("update_root_backref returned %08lx\n", Status);
                ExFreePool(di2);
                return Status;
            }
        }

        // delete DIR_INDEX (0x60)

        Status = insert_tree_item_batch(batchlist, fileref->fcb->Vcb, fileref->parent->fcb->subvol, fileref->parent->fcb->inode, BTRFS_DIR_INDEX_KEY,
                                        fileref->dc->index, NULL, 0, Batch_Delete);
        if (!NT_SUCCESS(Status)) {
            ERR("insert_tree_item_batch returned %08lx\n", Status);
            ExFreePool(di2);
            return Status;
        }

        // add DIR_INDEX (0x60)

       Status = insert_tree_item_batch(batchlist, fileref->fcb->Vcb, fileref->parent->fcb->subvol, fileref->parent->fcb->inode, BTRFS_DIR_INDEX_KEY,
                                       fileref->dc->index, di2, disize, Batch_Insert);
       if (!NT_SUCCESS(Status)) {
            ERR("insert_tree_item_batch returned %08lx\n", Status);
            ExFreePool(di2);
            return Status;
        }

        if (fileref->oldutf8.Buffer) {
            ExFreePool(fileref->oldutf8.Buffer);
            fileref->oldutf8.Buffer = NULL;
        }
    }

    fileref->dirty = false;

    return STATUS_SUCCESS;
}

static NTSTATUS flush_disk_caches(device_extension* Vcb, bool log) {
    NTSTATUS Status;
    LIST_ENTRY* le;
    flush_context context;
    ULONG num;

    context.left = 0;

    le = Vcb->devices.Flink;

    while (le != &Vcb->devices) {
        device* dev = CONTAINING_RECORD(le, device, list_entry);

        if (dev->devobj && !dev->readonly)
            context.left++;

        le = le->Flink;
    }

    if (context.left == 0)
        return STATUS_SUCCESS;

    num = 0;

    KeInitializeEvent(&context.Event, NotificationEvent, false);

    context.stripes = alloc_patiently(NonPagedPool, sizeof(flush_context_stripe) * context.left);
    if (!context.stripes) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(context.stripes, sizeof(flush_context_stripe) * context.left);

    le = Vcb->devices.Flink;

    while (le != &Vcb->devices) {
        device* dev = CONTAINING_RECORD(le, device, list_entry);

        if (dev->devobj && !dev->readonly) {
            flush_context_stripe* stripe = &context.stripes[num];

            stripe->dev = dev;
            stripe->Irp = build_flush_irp_patiently(dev->devobj, &stripe->iosb);
            if (!stripe->Irp) {
                for (unsigned int i = 0; i < num; i++) {
                    if (context.stripes[i].Irp)
                        IoFreeIrp(context.stripes[i].Irp);
                }

                ExFreePool(context.stripes);

                return STATUS_INSUFFICIENT_RESOURCES;
            }

            IoSetCompletionRoutine(stripe->Irp, flush_completion, &context, true, true, true);

            num++;
        }

        le = le->Flink;
    }

    for (unsigned int i = 0; i < num; i++) {
        call_device(context.stripes[i].dev, context.stripes[i].Irp);
    }

    KeWaitForSingleObject(&context.Event, Executive, KernelMode, false, NULL);

    Status = STATUS_SUCCESS;

    for (unsigned int i = 0; i < num; i++) {
        NTSTATUS Status2 = context.stripes[i].Irp->IoStatus.Status;

        Status2 = repeat_if_no_memory(context.stripes[i].dev, context.stripes[i].Irp, IRP_MJ_FLUSH_BUFFERS, 0, 0, 0, Status2);

        if (!NT_SUCCESS(Status2) && Status2 != STATUS_INVALID_DEVICE_REQUEST && Status2 != STATUS_NOT_SUPPORTED &&
            !can_do_without(Vcb, context.stripes[i].dev, BTRFS_DEV_STAT_FLUSH_ERRS, log))
            Status = Status2;

        IoFreeIrp(context.stripes[i].Irp);
    }

    ExFreePool(context.stripes);

    return Status;
}

// This commit isn't going to be on devices that are missing. Record that as a write error, so that when they're
// back, files without checksums get read from the others. See choose_copy.
static void note_missing_devices(device_extension* Vcb) {
    LIST_ENTRY* le;

    le = Vcb->devices.Flink;
    while (le != &Vcb->devices) {
        device* dev = CONTAINING_RECORD(le, device, list_entry);

        if (!dev->devobj && dev->stats[BTRFS_DEV_STAT_WRITE_ERRS] == 0)
            log_device_error(Vcb, dev, BTRFS_DEV_STAT_WRITE_ERRS);

        le = le->Flink;
    }
}

static NTSTATUS flush_changed_dev_stats(device_extension* Vcb, device* dev, PIRP Irp) {
    NTSTATUS Status;
    struct btrfs_key searchkey;
    traverse_ptr tp;
    uint16_t statslen;
    uint64_t* stats;

    searchkey.objectid = 0;
    searchkey.type = BTRFS_PERSISTENT_ITEM_KEY;
    searchkey.offset = dev->devitem.devid;

    Status = find_item(Vcb, Vcb->dev_root, &tp, &searchkey, false, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("find_item returned %08lx\n", Status);
        return Status;
    }

    if (!keycmp(tp.item->key, searchkey)) {
        Status = delete_tree_item(Vcb, &tp);
        if (!NT_SUCCESS(Status)) {
            ERR("delete_tree_item returned %08lx\n", Status);
            return Status;
        }
    }

    statslen = sizeof(uint64_t) * 5;
    stats = alloc_patiently(PagedPool, statslen);
    if (!stats) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlCopyMemory(stats, dev->stats, statslen);

    Status = insert_tree_item(Vcb, Vcb->dev_root, 0, BTRFS_PERSISTENT_ITEM_KEY, dev->devitem.devid, stats, statslen, NULL, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("insert_tree_item returned %08lx\n", Status);
        ExFreePool(stats);
        return Status;
    }

    return STATUS_SUCCESS;
}

static NTSTATUS flush_subvol(device_extension* Vcb, root* r, PIRP Irp) {
    NTSTATUS Status;

    if (r != Vcb->root_root && r != Vcb->chunk_root) {
        struct btrfs_key searchkey;
        traverse_ptr tp;
        struct btrfs_root_item* ri;

        searchkey.objectid = r->id;
        searchkey.type = BTRFS_ROOT_ITEM_KEY;
        searchkey.offset = 0xffffffffffffffff;

        Status = find_item(Vcb, Vcb->root_root, &tp, &searchkey, false, Irp);
        if (!NT_SUCCESS(Status)) {
            ERR("error - find_item returned %08lx\n", Status);
            return Status;
        }

        if (tp.item->key.objectid != searchkey.objectid || tp.item->key.type != searchkey.type) {
            ERR("could not find ROOT_ITEM for tree %I64x\n", searchkey.objectid);
            return STATUS_INTERNAL_ERROR;
        }

        ri = alloc_patiently(PagedPool, sizeof(struct btrfs_root_item));
        if (!ri) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        RtlCopyMemory(ri, &r->root_item, sizeof(struct btrfs_root_item));

        Status = delete_tree_item(Vcb, &tp);
        if (!NT_SUCCESS(Status)) {
            ERR("delete_tree_item returned %08lx\n", Status);
            return Status;
        }

        Status = insert_tree_item(Vcb, Vcb->root_root, tp.item->key.objectid, tp.item->key.type, tp.item->key.offset, ri, sizeof(struct btrfs_root_item), NULL, Irp);
        if (!NT_SUCCESS(Status)) {
            ERR("insert_tree_item returned %08lx\n", Status);
            return Status;
        }
    }

    if (r->received) {
        struct btrfs_key searchkey;
        traverse_ptr tp;

        if (!Vcb->uuid_root) {
            root* uuid_root;

            TRACE("uuid root doesn't exist, creating it\n");

            Status = create_root(Vcb, BTRFS_UUID_TREE_OBJECTID, &uuid_root, false, 0, Irp);

            if (!NT_SUCCESS(Status)) {
                ERR("create_root returned %08lx\n", Status);
                return Status;
            }

            Vcb->uuid_root = uuid_root;
        }

        RtlCopyMemory(&searchkey.objectid, r->root_item.received_uuid, sizeof(uint64_t));
        searchkey.type = BTRFS_UUID_KEY_RECEIVED_SUBVOL;
        RtlCopyMemory(&searchkey.offset, &r->root_item.received_uuid[sizeof(uint64_t)],
                      sizeof(uint64_t));

        Status = find_item(Vcb, Vcb->uuid_root, &tp, &searchkey, false, Irp);
        if (!NT_SUCCESS(Status)) {
            ERR("find_item returned %08lx\n", Status);
            return Status;
        }

        if (!keycmp(tp.item->key, searchkey)) {
            if (tp.item->size + sizeof(uint64_t) <= Vcb->superblock.nodesize - sizeof(struct btrfs_header) - sizeof(struct btrfs_item)) {
                uint64_t* ids;

                ids = alloc_patiently(PagedPool, tp.item->size + sizeof(uint64_t));
                if (!ids) {
                    ERR("out of memory\n");
                    return STATUS_INSUFFICIENT_RESOURCES;
                }

                RtlCopyMemory(ids, tp.item->data, tp.item->size);
                RtlCopyMemory((uint8_t*)ids + tp.item->size, &r->id, sizeof(uint64_t));

                Status = delete_tree_item(Vcb, &tp);
                if (!NT_SUCCESS(Status)) {
                    ERR("delete_tree_item returned %08lx\n", Status);
                    ExFreePool(ids);
                    return Status;
                }

                Status = insert_tree_item(Vcb, Vcb->uuid_root, searchkey.objectid, searchkey.type, searchkey.offset, ids, tp.item->size + sizeof(uint64_t), NULL, Irp);
                if (!NT_SUCCESS(Status)) {
                    ERR("insert_tree_item returned %08lx\n", Status);
                    ExFreePool(ids);
                    return Status;
                }
            }
        } else {
            uint64_t* root_num;

            root_num = alloc_patiently(PagedPool, sizeof(uint64_t));
            if (!root_num) {
                ERR("out of memory\n");
                return STATUS_INSUFFICIENT_RESOURCES;
            }

            *root_num = r->id;

            Status = insert_tree_item(Vcb, Vcb->uuid_root, searchkey.objectid, searchkey.type, searchkey.offset, root_num, sizeof(uint64_t), NULL, Irp);
            if (!NT_SUCCESS(Status)) {
                ERR("insert_tree_item returned %08lx\n", Status);
                ExFreePool(root_num);
                return Status;
            }
        }

        r->received = false;
    }

    r->dirty = false;

    return STATUS_SUCCESS;
}

// The log only changes fields in the first 512 bytes of a superblock, which can't be torn. But if the volume
// is encrypted with larger sectors than this, a changed byte can change everything after it on the disk. In
// that case the copies also have to refer to the log. There's no need to flush them, as this happens before
// the main superblock gets written again.
static NTSTATUS update_superblock_copies(device_extension* Vcb) {
    LIST_ENTRY* le;

    le = Vcb->devices.Flink;
    while (le != &Vcb->devices) {
        device* dev = CONTAINING_RECORD(le, device, list_entry);

        // 0 means that it's unknown
        if (has_superblock_copy(dev) && dev->devobj->SectorSize != 512)
            return send_superblocks2(Vcb, &Vcb->log.superblock, true, true);

        le = le->Flink;
    }

    return STATUS_SUCCESS;
}

// Everything written so far has to be on disk before the superblock is, and that before we return.
NTSTATUS write_log_superblocks(device_extension* Vcb, uint64_t log_root, uint8_t level) {
    NTSTATUS Status;

    if (!Vcb->options.no_barrier) {
        Status = flush_disk_caches(Vcb, true);
        if (!NT_SUCCESS(Status))
            return Status;
    }

    Vcb->log.superblock.log_root = log_root;
    Vcb->log.superblock.log_root_level = level;

    // the log might have the first compressed data of the volume
    Vcb->log.superblock.incompat_flags |= Vcb->superblock.incompat_flags &
                                          (BTRFS_FEATURE_INCOMPAT_COMPRESS_LZO | BTRFS_FEATURE_INCOMPAT_COMPRESS_ZSTD);

    Status = send_superblocks(Vcb, &Vcb->log.superblock, true);
    if (!NT_SUCCESS(Status))
        return Status;

    if (!Vcb->options.no_barrier) {
        Status = flush_disk_caches(Vcb, true);
        if (!NT_SUCCESS(Status))
            return Status;
    }

    return update_superblock_copies(Vcb);
}

// Reads a superblock of the volume that we're mounting. Returns false if it isn't intact.
static bool read_own_superblock(device_extension* Vcb, device* dev, unsigned int num, struct btrfs_super_block* sb, ULONG size) {
    return NT_SUCCESS(sync_read_phys(dev->devobj, dev->fileobj, superblock_addrs[num], size, (PUCHAR)sb, true)) &&
           sb->magic == BTRFS_MAGIC && check_superblock_checksum(sb) &&
           RtlCompareMemory(&sb->fsid, &Vcb->superblock.fsid, BTRFS_UUID_SIZE) == BTRFS_UUID_SIZE;
}

// If the power failed while a commit wrote the superblocks, the copies can be new while the first one is torn
// or old, and we have mounted the volume with a copy. Linux only looks at the first superblock. It couldn't
// mount the volume, or would use trees whose space we're about to reuse. So restore it before anything else
// gets written. We leave out devices whose copy isn't current either, as those have been missing for a while.
void repair_superblocks(device_extension* Vcb) {
    const ULONG size = (ULONG)sector_align(sizeof(struct btrfs_super_block), Vcb->superblock.sectorsize);
    const uint64_t generation = Vcb->superblock.generation - 1; // we've already increased it for the next commit
    struct btrfs_super_block* sb;
    bool repaired = false;
    LIST_ENTRY* le;

    sb = alloc_patiently(NonPagedPool, size);
    if (!sb)
        return;

    le = Vcb->devices.Flink;
    while (le != &Vcb->devices) {
        device* dev = CONTAINING_RECORD(le, device, list_entry);

        if (has_superblock_copy(dev) &&
            (!read_own_superblock(Vcb, dev, 0, sb, size) || sb->generation < generation) &&
            read_own_superblock(Vcb, dev, 1, sb, size) && sb->generation == generation) {
            NTSTATUS Status;

            WARN("device %I64x: replacing first superblock by its copy\n", dev->devitem.devid);

            sb->bytenr = superblock_addrs[0];
            calc_superblock_checksum(sb);

            if (dev->removable) { // see write_superblock
                RtlCopyMemory(dev->sb_csum[0], sb->csum, sizeof(sb->csum));
                dev->sb_known = true;
            }

            Status = write_data_phys(dev->devobj, dev->fileobj, superblock_addrs[0], sb, size);

            if (!NT_SUCCESS(Status))
                ERR("write_data_phys returned %08lx\n", Status);

            repaired = true;
        }

        le = le->Flink;
    }

    ExFreePool(sb);

    if (repaired)
        flush_disk_caches(Vcb, false);
}

// Keep a copy of the last commit's superblock for the log, as from now on Vcb->superblock belongs to the next
// one.
static void keep_superblock(device_extension* Vcb) {
    LIST_ENTRY* le;

    Vcb->log.superblock = Vcb->superblock;
    Vcb->log.possible = Vcb->root_root->treeholder.tree != NULL;

    if (Vcb->log.possible)
        RtlCopyMemory(Vcb->log.chunk_tree_uuid, Vcb->root_root->treeholder.tree->header.chunk_tree_uuid, BTRFS_UUID_SIZE);

    le = Vcb->devices.Flink;
    while (le != &Vcb->devices) {
        device* dev = CONTAINING_RECORD(le, device, list_entry);

        dev->committed_devitem = dev->devitem;
        dev->committed = dev->devobj && !dev->readonly;

        le = le->Flink;
    }
}

static NTSTATUS test_not_full(device_extension* Vcb) {
    uint64_t reserve, could_alloc, free_space;
    LIST_ENTRY* le;

    // This function ensures we drop into readonly mode if we're about to leave very little
    // space for metadata - this is similar to the "global reserve" of the Linux driver.
    // Otherwise we might completely fill our space, at which point due to COW we can't
    // delete anything in order to fix this.

    reserve = Vcb->extent_root->root_item.bytes_used;
    reserve += Vcb->root_root->root_item.bytes_used;
    if (Vcb->checksum_root) reserve += Vcb->checksum_root->root_item.bytes_used;

    reserve = max(reserve, 0x1000000); // 16 M
    reserve = min(reserve, 0x20000000); // 512 M

    // Find out how much space would be available for new metadata chunks

    could_alloc = 0;

    if (Vcb->metadata_flags & BTRFS_BLOCK_GROUP_RAID5) {
        uint64_t s1 = 0, s2 = 0, s3 = 0;

        le = Vcb->devices.Flink;
        while (le != &Vcb->devices) {
            device* dev = CONTAINING_RECORD(le, device, list_entry);

            if (!dev->readonly) {
                uint64_t space = dev->devitem.total_bytes - dev->devitem.bytes_used;

                if (space >= s1) {
                    s3 = s2;
                    s2 = s1;
                    s1 = space;
                } else if (space >= s2) {
                    s3 = s2;
                    s2 = space;
                } else if (space >= s3)
                    s3 = space;
            }

            le = le->Flink;
        }

        could_alloc = s3 * 2;
    } else if (Vcb->metadata_flags & (BTRFS_BLOCK_GROUP_RAID10 | BTRFS_BLOCK_GROUP_RAID6)) {
        uint64_t s1 = 0, s2 = 0, s3 = 0, s4 = 0;

        le = Vcb->devices.Flink;
        while (le != &Vcb->devices) {
            device* dev = CONTAINING_RECORD(le, device, list_entry);

            if (!dev->readonly) {
                uint64_t space = dev->devitem.total_bytes - dev->devitem.bytes_used;

                if (space >= s1) {
                    s4 = s3;
                    s3 = s2;
                    s2 = s1;
                    s1 = space;
                } else if (space >= s2) {
                    s4 = s3;
                    s3 = s2;
                    s2 = space;
                } else if (space >= s3) {
                    s4 = s3;
                    s3 = space;
                } else if (space >= s4)
                    s4 = space;
            }

            le = le->Flink;
        }

        could_alloc = s4 * 2;
    } else if (Vcb->metadata_flags & (BTRFS_BLOCK_GROUP_RAID0 | BTRFS_BLOCK_GROUP_RAID1)) {
        uint64_t s1 = 0, s2 = 0;

        le = Vcb->devices.Flink;
        while (le != &Vcb->devices) {
            device* dev = CONTAINING_RECORD(le, device, list_entry);

            if (!dev->readonly) {
                uint64_t space = dev->devitem.total_bytes - dev->devitem.bytes_used;

                if (space >= s1) {
                    s2 = s1;
                    s1 = space;
                } else if (space >= s2)
                    s2 = space;
            }

            le = le->Flink;
        }

        if (Vcb->metadata_flags & BTRFS_BLOCK_GROUP_RAID1)
            could_alloc = s2;
        else // RAID0
            could_alloc = s2 * 2;
    } else if (Vcb->metadata_flags & BTRFS_BLOCK_GROUP_DUP) {
        le = Vcb->devices.Flink;
        while (le != &Vcb->devices) {
            device* dev = CONTAINING_RECORD(le, device, list_entry);

            if (!dev->readonly) {
                uint64_t space = (dev->devitem.total_bytes - dev->devitem.bytes_used) / 2;

                could_alloc = max(could_alloc, space);
            }

            le = le->Flink;
        }
    } else if (Vcb->metadata_flags & BTRFS_BLOCK_GROUP_RAID1C3) {
        uint64_t s1 = 0, s2 = 0, s3 = 0;

        le = Vcb->devices.Flink;
        while (le != &Vcb->devices) {
            device* dev = CONTAINING_RECORD(le, device, list_entry);

            if (!dev->readonly) {
                uint64_t space = dev->devitem.total_bytes - dev->devitem.bytes_used;

                if (space >= s1) {
                    s3 = s2;
                    s2 = s1;
                    s1 = space;
                } else if (space >= s2) {
                    s3 = s2;
                    s2 = space;
                } else if (space >= s3)
                    s3 = space;
            }

            le = le->Flink;
        }

        could_alloc = s3;
    } else if (Vcb->metadata_flags & BTRFS_BLOCK_GROUP_RAID1C4) {
        uint64_t s1 = 0, s2 = 0, s3 = 0, s4 = 0;

        le = Vcb->devices.Flink;
        while (le != &Vcb->devices) {
            device* dev = CONTAINING_RECORD(le, device, list_entry);

            if (!dev->readonly) {
                uint64_t space = dev->devitem.total_bytes - dev->devitem.bytes_used;

                if (space >= s1) {
                    s4 = s3;
                    s3 = s2;
                    s2 = s1;
                    s1 = space;
                } else if (space >= s2) {
                    s4 = s3;
                    s3 = s2;
                    s2 = space;
                } else if (space >= s3) {
                    s4 = s3;
                    s3 = space;
                } else if (space >= s4)
                    s4 = space;
            }

            le = le->Flink;
        }

        could_alloc = s4;
    } else { // SINGLE
        le = Vcb->devices.Flink;
        while (le != &Vcb->devices) {
            device* dev = CONTAINING_RECORD(le, device, list_entry);

            if (!dev->readonly) {
                uint64_t space = dev->devitem.total_bytes - dev->devitem.bytes_used;

                could_alloc = max(could_alloc, space);
            }

            le = le->Flink;
        }
    }

    if (could_alloc >= reserve)
        return STATUS_SUCCESS;

    free_space = 0;

    le = Vcb->chunks.Flink;
    while (le != &Vcb->chunks) {
        chunk* c = CONTAINING_RECORD(le, chunk, list_entry);

        if (!c->reloc && !c->readonly && c->chunk_item->type & BTRFS_BLOCK_GROUP_METADATA) {
            free_space += c->chunk_item->length - c->used;

            if (free_space + could_alloc >= reserve)
                return STATUS_SUCCESS;
        }

        le = le->Flink;
    }

    return STATUS_DISK_FULL;
}

static NTSTATUS check_for_orphans_root(device_extension* Vcb, root* r, PIRP Irp) {
    NTSTATUS Status;
    struct btrfs_key searchkey;
    traverse_ptr tp;

    TRACE("(%p, %p)\n", Vcb, r);

    searchkey.objectid = BTRFS_ORPHAN_OBJECTID;
    searchkey.type = BTRFS_ORPHAN_ITEM_KEY;
    searchkey.offset = 0;

    Status = find_item(Vcb, r, &tp, &searchkey, false, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("find_item returned %08lx\n", Status);
        return Status;
    }

    do {
        traverse_ptr next_tp;

        if (tp.item->key.objectid > searchkey.objectid || (tp.item->key.objectid == searchkey.objectid && tp.item->key.type > searchkey.type))
            break;

        if (tp.item->key.objectid == searchkey.objectid && tp.item->key.type == searchkey.type) {
            fcb* fcb;

            TRACE("removing orphaned inode %I64x\n", tp.item->key.offset);

            Status = open_fcb(Vcb, r, tp.item->key.offset, 0, NULL, false, NULL, &fcb, PagedPool, Irp);
            if (!NT_SUCCESS(Status))
                ERR("open_fcb returned %08lx\n", Status);
            else {
                if (fcb->inode_item.nlink == 0) {
                    uint64_t end;

                    if (fcb->type != BTRFS_FT_DIR && (end = fcb_extents_end(fcb)) > 0) {
                        Status = excise_extents(Vcb, fcb, 0, end, Irp, NULL);
                        if (!NT_SUCCESS(Status)) {
                            ERR("excise_extents returned %08lx\n", Status);
                            return Status;
                        }
                    }

                    fcb->deleted = true;

                    mark_fcb_dirty(fcb);
                }

                free_fcb(fcb);

                Status = delete_tree_item(Vcb, &tp);
                if (!NT_SUCCESS(Status)) {
                    ERR("delete_tree_item returned %08lx\n", Status);
                    return Status;
                }
            }
        }

        if (find_next_item(Vcb, &tp, &next_tp, false, Irp))
            tp = next_tp;
        else
            break;
    } while (true);

    return STATUS_SUCCESS;
}

static NTSTATUS check_for_orphans(device_extension* Vcb, PIRP Irp) {
    NTSTATUS Status;
    LIST_ENTRY* le;

    if (IsListEmpty(&Vcb->dirty_filerefs))
        return STATUS_SUCCESS;

    le = Vcb->dirty_filerefs.Flink;
    while (le != &Vcb->dirty_filerefs) {
        file_ref* fr = CONTAINING_RECORD(le, file_ref, list_entry_dirty);

        if (!fr->fcb->subvol->checked_for_orphans) {
            Status = check_for_orphans_root(Vcb, fr->fcb->subvol, Irp);
            if (!NT_SUCCESS(Status)) {
                ERR("check_for_orphans_root returned %08lx\n", Status);
                return Status;
            }

            fr->fcb->subvol->checked_for_orphans = true;
        }

        le = le->Flink;
    }

    return STATUS_SUCCESS;
}

// The superblock has been written, so these are the roots to return to if a later commit fails.
static void note_committed_roots(device_extension* Vcb) {
    LIST_ENTRY* le;

    le = Vcb->roots.Flink;
    while (le != &Vcb->roots) {
        root* r = CONTAINING_RECORD(le, root, list_entry);

        r->committed_address = r->treeholder.address;
        r->committed_generation = r->treeholder.generation;

        le = le->Flink;
    }
}

// Only empty subvolumes can be deleted, so drop_root doesn't look for data. But files that were deleted while
// open or mapped still have theirs, so free it now. Those left from before a crash have already been dealt
// with by check_for_orphans.
static NTSTATUS free_dropped_orphans(device_extension* Vcb, PIRP Irp) {
    LIST_ENTRY* le;

    le = Vcb->drop_roots.Flink;
    while (le != &Vcb->drop_roots) {
        root* r = CONTAINING_RECORD(le, root, list_entry);
        LIST_ENTRY* le2;

        le2 = r->fcbs.Flink;
        while (le2 != &r->fcbs) {
            fcb* fcb = CONTAINING_RECORD(le2, struct _fcb, list_entry);
            NTSTATUS Status = STATUS_SUCCESS;
            uint64_t end;

            if (fcb->ads || fcb->deleted || fcb->type == BTRFS_FT_DIR) {
                le2 = le2->Flink;
                continue;
            }

            ExAcquireResourceExclusiveLite(fcb->Header.Resource, true);

            end = fcb_extents_end(fcb);
            if (end > 0)
                Status = excise_extents(Vcb, fcb, 0, end, Irp, NULL);

            if (NT_SUCCESS(Status)) {
                fcb->deleted = true;
                mark_fcb_dirty(fcb);
            }

            ExReleaseResourceLite(fcb->Header.Resource);

            if (!NT_SUCCESS(Status)) {
                ERR("excise_extents returned %08lx\n", Status);
                return Status;
            }

            le2 = le2->Flink;
        }

        le = le->Flink;
    }

    return STATUS_SUCCESS;
}

static NTSTATUS do_write2(device_extension* Vcb, PIRP Irp) {
    NTSTATUS Status;
    LIST_ENTRY *le, batchlist;
    bool cache_changed = false;
    volume_device_extension* vde;
    bool no_cache = false;
#ifdef DEBUG_FLUSH_TIMES
    uint64_t filerefs = 0, fcbs = 0;
    LARGE_INTEGER freq, time1, time2;
#endif
#ifdef DEBUG_WRITE_LOOPS
    UINT loops = 0;
#endif

    TRACE("(%p)\n", Vcb);

    InitializeListHead(&batchlist);

    // find_next_item returns false both at the end of a tree and if the next block can't be read, for
    // instance because we're out of memory. Similarly, a reference count of 0 can mean that the lookup
    // failed. The commit would then get things wrong when updating the free space tree, dropping chunks or
    // freeing extents. Nobody else reads the trees in the meantime, as we hold tree_lock exclusively, so if
    // any block can't be read from here on, fail the commit before writing the superblock.
    Vcb->tree_load_failed = false;

    Status = end_log(Vcb);
    if (!NT_SUCCESS(Status)) {
        ERR("end_log returned %08lx\n", Status);
        return Status;
    }

#ifdef DEBUG_FLUSH_TIMES
    time1 = KeQueryPerformanceCounter(&freq);
#endif

    Status = check_for_orphans(Vcb, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("check_for_orphans returned %08lx\n", Status);
        return Status;
    }

    Status = free_dropped_orphans(Vcb, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("free_dropped_orphans returned %08lx\n", Status);
        return Status;
    }

    ExAcquireResourceExclusiveLite(&Vcb->dirty_filerefs_lock, true);

    while (!IsListEmpty(&Vcb->dirty_filerefs)) {
        file_ref* fr = CONTAINING_RECORD(RemoveHeadList(&Vcb->dirty_filerefs), file_ref, list_entry_dirty);

        Status = flush_fileref(fr, &batchlist, Irp);

        free_fileref(fr);

        if (!NT_SUCCESS(Status)) {
            ExReleaseResourceLite(&Vcb->dirty_filerefs_lock);
            ERR("flush_fileref returned %08lx\n", Status);
            return Status;
        }

#ifdef DEBUG_FLUSH_TIMES
        filerefs++;
#endif
    }

    ExReleaseResourceLite(&Vcb->dirty_filerefs_lock);

    Status = commit_batch_list(Vcb, &batchlist, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("commit_batch_list returned %08lx\n", Status);
        return Status;
    }

#ifdef DEBUG_FLUSH_TIMES
    time2 = KeQueryPerformanceCounter(NULL);

    ERR("flushed %I64u filerefs in %I64u (freq = %I64u)\n", filerefs, time2.QuadPart - time1.QuadPart, freq.QuadPart);

    time1 = KeQueryPerformanceCounter(&freq);
#endif

    // We process deleted streams first, so we don't run over our xattr
    // limit unless we absolutely have to.
    // We also process deleted normal files, to avoid any problems
    // caused by inode collisions.

    ExAcquireResourceExclusiveLite(&Vcb->dirty_fcbs_lock, true);

    le = Vcb->dirty_fcbs.Flink;
    while (le != &Vcb->dirty_fcbs) {
        fcb* fcb = CONTAINING_RECORD(le, struct _fcb, list_entry_dirty);
        LIST_ENTRY* le2 = le->Flink;

        if (fcb->deleted) {
            ExAcquireResourceExclusiveLite(fcb->Header.Resource, true);
            Status = flush_fcb(fcb, false, &batchlist, Irp);
            ExReleaseResourceLite(fcb->Header.Resource);

            free_fcb(fcb);

            if (!NT_SUCCESS(Status)) {
                ERR("flush_fcb returned %08lx\n", Status);
                clear_batch_list(Vcb, &batchlist);
                ExReleaseResourceLite(&Vcb->dirty_fcbs_lock);
                return Status;
            }

#ifdef DEBUG_FLUSH_TIMES
            fcbs++;
#endif
        }

        le = le2;
    }

    Status = commit_batch_list(Vcb, &batchlist, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("commit_batch_list returned %08lx\n", Status);
        ExReleaseResourceLite(&Vcb->dirty_fcbs_lock);
        return Status;
    }

    le = Vcb->dirty_fcbs.Flink;
    while (le != &Vcb->dirty_fcbs) {
        fcb* fcb = CONTAINING_RECORD(le, struct _fcb, list_entry_dirty);
        LIST_ENTRY* le2 = le->Flink;

        if (fcb->subvol != Vcb->root_root) {
            ExAcquireResourceExclusiveLite(fcb->Header.Resource, true);
            Status = flush_fcb(fcb, false, &batchlist, Irp);
            ExReleaseResourceLite(fcb->Header.Resource);
            free_fcb(fcb);

            if (!NT_SUCCESS(Status)) {
                ERR("flush_fcb returned %08lx\n", Status);
                ExReleaseResourceLite(&Vcb->dirty_fcbs_lock);
                return Status;
            }

#ifdef DEBUG_FLUSH_TIMES
            fcbs++;
#endif
        }

        le = le2;
    }

    ExReleaseResourceLite(&Vcb->dirty_fcbs_lock);

    Status = commit_batch_list(Vcb, &batchlist, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("commit_batch_list returned %08lx\n", Status);
        return Status;
    }

#ifdef DEBUG_FLUSH_TIMES
    time2 = KeQueryPerformanceCounter(NULL);

    ERR("flushed %I64u fcbs in %I64u (freq = %I64u)\n", filerefs, time2.QuadPart - time1.QuadPart, freq.QuadPart);
#endif

    // no need to get dirty_subvols_lock here, as we have tree_lock exclusively
    while (!IsListEmpty(&Vcb->dirty_subvols)) {
        root* r = CONTAINING_RECORD(RemoveHeadList(&Vcb->dirty_subvols), root, list_entry_dirty);

        Status = flush_subvol(Vcb, r, Irp);
        if (!NT_SUCCESS(Status)) {
            ERR("flush_subvol returned %08lx\n", Status);
            return Status;
        }
    }

    if (!IsListEmpty(&Vcb->drop_roots)) {
        Status = drop_roots(Vcb, Irp);

        if (!NT_SUCCESS(Status)) {
            ERR("drop_roots returned %08lx\n", Status);
            return Status;
        }
    }

    Status = update_chunks(Vcb, &batchlist, Irp);

    if (!NT_SUCCESS(Status)) {
        ERR("update_chunks returned %08lx\n", Status);
        return Status;
    }

    Status = commit_batch_list(Vcb, &batchlist, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("commit_batch_list returned %08lx\n", Status);
        return Status;
    }

    // If only changing superblock, e.g. changing label, we still need to rewrite
    // the root tree so the generations match, otherwise you won't be able to mount on Linux.
    if (!Vcb->root_root->treeholder.tree || !Vcb->root_root->treeholder.tree->write) {
        struct btrfs_key searchkey;

        traverse_ptr tp;

        searchkey.objectid = 0;
        searchkey.type = 0;
        searchkey.offset = 0;

        Status = find_item(Vcb, Vcb->root_root, &tp, &searchkey, false, Irp);
        if (!NT_SUCCESS(Status)) {
            ERR("error - find_item returned %08lx\n", Status);
            return Status;
        }

        set_tree_dirty(Vcb->root_root->treeholder.tree);
    }

    // make sure we always update the extent tree
    Status = add_root_item_to_cache(Vcb, BTRFS_EXTENT_TREE_OBJECTID, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("add_root_item_to_cache returned %08lx\n", Status);
        return Status;
    }

    note_missing_devices(Vcb);

    if (Vcb->stats_changed) {
        le = Vcb->devices.Flink;
        while (le != &Vcb->devices) {
            device* dev = CONTAINING_RECORD(le, device, list_entry);

            if (dev->stats_changed) {
                Status = flush_changed_dev_stats(Vcb, dev, Irp);
                if (!NT_SUCCESS(Status)) {
                    ERR("flush_changed_dev_stats returned %08lx\n", Status);
                    return Status;
                }
                dev->stats_changed = false;
            }

            le = le->Flink;
        }

        Vcb->stats_changed = false;
    }

    do {
        Status = add_parents(Vcb, Irp);
        if (!NT_SUCCESS(Status)) {
            ERR("add_parents returned %08lx\n", Status);
            goto end;
        }

        Status = allocate_tree_extents(Vcb, Irp);
        if (!NT_SUCCESS(Status)) {
            ERR("allocate_tree_extents returned %08lx\n", Status);
            goto end;
        }

        Status = do_splits(Vcb, Irp);
        if (!NT_SUCCESS(Status)) {
            ERR("do_splits returned %08lx\n", Status);
            goto end;
        }

        Status = update_chunk_usage(Vcb, Irp);
        if (!NT_SUCCESS(Status)) {
            ERR("update_chunk_usage returned %08lx\n", Status);
            goto end;
        }

        if (!(Vcb->superblock.compat_ro_flags & BTRFS_FEATURE_COMPAT_RO_FREE_SPACE_TREE)) {
            if (!no_cache) {
                Status = allocate_cache(Vcb, &cache_changed, Irp);
                if (!NT_SUCCESS(Status)) {
                    WARN("allocate_cache returned %08lx\n", Status);
                    no_cache = true;
                    cache_changed = false;
                }
            }
        } else {
            Status = update_chunk_caches_tree(Vcb, Irp);
            if (!NT_SUCCESS(Status)) {
                ERR("update_chunk_caches_tree returned %08lx\n", Status);
                goto end;
            }
        }

#ifdef DEBUG_WRITE_LOOPS
        loops++;

        if (cache_changed)
            ERR("cache has changed, looping again\n");
#endif
    } while (cache_changed || !trees_consistent(Vcb));

#ifdef DEBUG_WRITE_LOOPS
    ERR("%u loops\n", loops);
#endif

    TRACE("trees consistent\n");

    Status = update_root_root(Vcb, no_cache, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("update_root_root returned %08lx\n", Status);
        goto end;
    }

    Status = write_trees(Vcb, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("write_trees returned %08lx\n", Status);
        goto end;
    }

    Status = test_not_full(Vcb);
    if (!NT_SUCCESS(Status)) {
        ERR("test_not_full returned %08lx\n", Status);
        goto end;
    }

#ifdef DEBUG_PARANOID
    le = Vcb->trees.Flink;
    while (le != &Vcb->trees) {
        tree* t = CONTAINING_RECORD(le, tree, list_entry);
        struct btrfs_key searchkey;
        traverse_ptr tp;

        searchkey.objectid = t->header.bytenr;
        searchkey.type = BTRFS_METADATA_ITEM_KEY;
        searchkey.offset = 0xffffffffffffffff;

        Status = find_item(Vcb, Vcb->extent_root, &tp, &searchkey, false, Irp);
        if (!NT_SUCCESS(Status)) {
            ERR("error - find_item returned %08lx\n", Status);
            goto end;
        }

        if (tp.item->key.objectid != searchkey.objectid || tp.item->key.type != searchkey.type) {
            searchkey.objectid = t->header.bytenr;
            searchkey.type = BTRFS_EXTENT_ITEM_KEY;
            searchkey.offset = 0xffffffffffffffff;

            Status = find_item(Vcb, Vcb->extent_root, &tp, &searchkey, false, Irp);
            if (!NT_SUCCESS(Status)) {
                ERR("error - find_item returned %08lx\n", Status);
                goto end;
            }

            if (tp.item->key.objectid != searchkey.objectid || tp.item->key.type != searchkey.type) {
                ERR("error - could not find entry in extent tree for tree at %I64x\n", t->header.bytenr);
                Status = STATUS_INTERNAL_ERROR;
                goto end;
            }
        }

        le = le->Flink;
    }
#endif

    if (!no_cache)
        Vcb->superblock.cache_generation = Vcb->superblock.generation;

    if (!Vcb->options.no_barrier) {
        Status = flush_disk_caches(Vcb, false);
        if (!NT_SUCCESS(Status)) {
            ERR("flush_disk_caches returned %08lx\n", Status);
            goto end;
        }
    }

    if (Vcb->tree_load_failed) {
        ERR("could not read tree during commit, not writing superblock\n");
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto end;
    }

    Status = write_superblocks(Vcb, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("write_superblocks returned %08lx\n", Status);
        goto end;
    }

    note_committed_roots(Vcb);
    keep_superblock(Vcb);

    vde = Vcb->vde;

    if (vde) {
        pdo_device_extension* pdode = vde->pdode;

        // Don't wait for this, as somebody removing a disk holds it while waiting for tree_lock, which we
        // hold. The next commit will do this instead.
        if (ExAcquireResourceSharedLite(&pdode->child_lock, false)) {
            le = pdode->children.Flink;

            while (le != &pdode->children) {
                volume_child* vc = CONTAINING_RECORD(le, volume_child, list_entry);

                vc->generation = Vcb->superblock.generation;
                le = le->Flink;
            }

            ExReleaseResourceLite(&pdode->child_lock);
        }
    }

    if (!Vcb->options.no_barrier) {
        Status = flush_disk_caches(Vcb, false);
        if (!NT_SUCCESS(Status)) {
            ERR("flush_disk_caches returned %08lx\n", Status);
            goto end;
        }
    }

    release_dropped_chunks(Vcb);

    // If there was no space for one chunk's cache, no caches were written. The next commit with enough space
    // makes all of the caches valid, so it has to write these too, even for chunks it doesn't change.
    for (le = Vcb->chunks.Flink; le != &Vcb->chunks; le = le->Flink) {
        chunk* c = CONTAINING_RECORD(le, chunk, list_entry);

        c->cache_outdated = no_cache && (c->cache_outdated || c->space_changed);
    }

    Status = clean_space_cache(Vcb);
    if (!NT_SUCCESS(Status))
        goto end;

    le = Vcb->chunks.Flink;
    while (le != &Vcb->chunks) {
        chunk* c = CONTAINING_RECORD(le, chunk, list_entry);

        c->changed = false;
        c->space_changed = false;

        le = le->Flink;
    }

    le = Vcb->devices.Flink;
    while (le != &Vcb->devices) {
        CONTAINING_RECORD(le, device, list_entry)->missed_writes = false;

        le = le->Flink;
    }

    Vcb->superblock.generation++;

    Status = STATUS_SUCCESS;

    // Keep the nodes in memory as if we'd just read them. See trim_memory.
    while (!IsListEmpty(&Vcb->dirty_trees)) {
        tree* t = CONTAINING_RECORD(RemoveHeadList(&Vcb->dirty_trees), tree, list_entry_dirty);

        t->write = false;
        t->has_new_address = false;
        t->updated_extents = false;
        drop_ignored_items(t);
    }

    Vcb->need_write = false;

    while (!IsListEmpty(&Vcb->drop_roots)) {
        root* r = CONTAINING_RECORD(RemoveHeadList(&Vcb->drop_roots), root, list_entry);

        if (IsListEmpty(&r->fcbs)) {
            ExDeleteResourceLite(&r->nonpaged->load_tree_lock);
            ExFreePool(r->nonpaged);
            free_fcb_hash(r);
            ExFreePool(r);
        } else
            r->dropped = true;
    }

end:
    TRACE("do_write returning %08lx\n", Status);

    return Status;
}

void roll_back_roots(LIST_ENTRY* roots) {
    LIST_ENTRY* le;

    le = roots->Flink;
    while (le != roots) {
        root* r = CONTAINING_RECORD(le, root, list_entry);

        r->treeholder.address = r->committed_address;
        r->treeholder.generation = r->committed_generation;
        r->treeholder.tree = NULL;

        le = le->Flink;
    }
}

// After a failed commit the volume is readonly, and the disk still has the previous commit, none of which has
// been overwritten. But the roots might point to blocks which were never written, and the trees in memory are
// a mix of old and new. So from here on, read everything from the previous commit's trees. Later changes can
// still be read for as long as the fcb is in memory.
static void roll_back(device_extension* Vcb) {
    free_loaded_trees(Vcb);

    roll_back_roots(&Vcb->roots);
    roll_back_roots(&Vcb->drop_roots);

    restore_dropped_chunks(Vcb);

    Vcb->rolled_back = true;
}

NTSTATUS do_write(device_extension* Vcb, PIRP Irp) {
    NTSTATUS Status;

    if (Vcb->readonly)
        return STATUS_MEDIA_WRITE_PROTECTED;

    Status = do_write2(Vcb, Irp);

    if (NT_SUCCESS(Status))
        note_commit(Vcb);

    if (!NT_SUCCESS(Status)) {
        ERR("do_write2 returned %08lx, dropping into readonly mode\n", Status);
        Vcb->readonly = true;
        roll_back(Vcb);
        FsRtlNotifyVolumeEvent(Vcb->root_file, FSRTL_VOLUME_FORCED_CLOSED);
    }

    return Status;
}

static void do_flush(device_extension* Vcb) {
    NTSTATUS Status;
    fcb* cached[MAX_CACHED_ORPHANS];
    unsigned int num_cached = 0;

    ExAcquireResourceExclusiveLite(&Vcb->tree_lock, true);

    if (Vcb->need_write && !Vcb->readonly)
        Status = do_write(Vcb, NULL);
    else
        Status = STATUS_SUCCESS;

    trim_memory(Vcb);

    if (!NT_SUCCESS(Status))
        ERR("do_write returned %08lx\n", Status);

    if (!Vcb->readonly) {
        trim_freed_space(Vcb);
        num_cached = free_mapped_orphans(Vcb, cached);
    }

    ExReleaseResourceLite(&Vcb->tree_lock);

    purge_mapped_orphans(cached, num_cached);
    free_copy_buffers(Vcb);
}

// Files that were deleted while mapped get freed by the flush thread once they've been unmapped. Do this now
// before the volume goes away, as otherwise the space would be missing until the next mount. The same applies
// to trimming freed space. Called without tree_lock while the volume is still writable.
void finish_volume(device_extension* Vcb) {
    fcb* cached[MAX_CACHED_ORPHANS];
    unsigned int num_cached;
    unsigned int i;

    if (!Vcb->mapped_orphans && Vcb->num_untrimmed == 0)
        return;

    // on the first pass, cached data might still be holding references to them
    for (i = 0; i < 4; i++) {
        num_cached = 0;

        ExAcquireResourceExclusiveLite(&Vcb->tree_lock, true);

        if (!Vcb->readonly && !Vcb->removing)
            num_cached = free_mapped_orphans(Vcb, cached);

        ExReleaseResourceLite(&Vcb->tree_lock);

        if (num_cached == 0)
            break;

        purge_mapped_orphans(cached, num_cached);
    }

    ExAcquireResourceExclusiveLite(&Vcb->tree_lock, true);

    if (Vcb->need_write && !Vcb->readonly && !Vcb->removing) {
        NTSTATUS Status = do_write(Vcb, NULL);

        if (!NT_SUCCESS(Status))
            ERR("do_write returned %08lx\n", Status);

        free_trees(Vcb);
    }

    if (!Vcb->readonly && !Vcb->removing)
        trim_freed_space(Vcb);

    ExReleaseResourceLite(&Vcb->tree_lock);
}

#define COMMIT_SOON_TIME -1000000 // 100 ms
#define COMMIT_OPEN_TIME -10000000 // 1 second

// A disk with Windows' "quick removal" policy, the default for USB disks, can be pulled out at any time
// without "Safely remove". So we commit changes shortly after they are made, rather than waiting for
// flush_interval. This is 100 ms after a handle is closed, when users think that a program has finished, with
// files copied in a row sharing a commit. For handles staying open it's a second after the change, as there
// can be many in a row. This isn't called for other disks. The caller has a file object open, so the volume
// can't be torn down in the meantime.
void commit_soon(device_extension* Vcb, bool closed) {
    LONG when = closed ? COMMIT_IN_A_MOMENT : COMMIT_IN_A_SECOND, old;
    LARGE_INTEGER time;

    do {
        old = Vcb->commit_soon;

        if (old >= when)
            return;
    } while (InterlockedCompareExchange(&Vcb->commit_soon, when, old) != old);

    time.QuadPart = closed ? COMMIT_SOON_TIME : COMMIT_OPEN_TIME;
    KeSetTimer(&Vcb->flush_thread_timer, time, NULL);
}

_Function_class_(KSTART_ROUTINE)
void __stdcall flush_thread(void* context) {
    DEVICE_OBJECT* devobj = context;
    device_extension* Vcb = devobj->DeviceExtension;
    LARGE_INTEGER due_time;

    ObReferenceObject(devobj);

    // The timer was initialized by mount_vol, which also uses it to wake us if the mount fails later on.

    due_time.QuadPart = (uint64_t)Vcb->options.flush_interval * -10000000;

    KeSetTimer(&Vcb->flush_thread_timer, due_time, NULL);

    while (true) {
        KeWaitForSingleObject(&Vcb->flush_thread_timer, Executive, KernelMode, false, NULL);

        if (!(devobj->Vpb->Flags & VPB_MOUNTED) || Vcb->removing)
            break;

        InterlockedExchange(&Vcb->commit_soon, 0);

        if (Vcb->quick_removal && !Vcb->locked && !Vcb->readonly)
            write_unwritten(Vcb);

        if (!Vcb->locked)
            do_flush(Vcb);

        KeSetTimer(&Vcb->flush_thread_timer, due_time, NULL);

        // commit_soon or uninit might have set it during the flush
        if (Vcb->commit_soon || Vcb->removing) {
            LARGE_INTEGER soon;

            soon.QuadPart = Vcb->commit_soon == COMMIT_IN_A_SECOND && !Vcb->removing ? COMMIT_OPEN_TIME : COMMIT_SOON_TIME;
            KeSetTimer(&Vcb->flush_thread_timer, soon, NULL);
        }
    }

    ObDereferenceObject(devobj);
    KeCancelTimer(&Vcb->flush_thread_timer);

    KeSetEvent(&Vcb->flush_thread_finished, 0, false);

    PsTerminateSystemThread(STATUS_SUCCESS);
}
