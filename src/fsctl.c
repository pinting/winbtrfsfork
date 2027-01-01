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
#include "btrfsioctl.h"
#include "crc32c.h"
#include <ntddstor.h>
#include <ntdddisk.h>
#include <sys/stat.h>

#ifndef FSCTL_CSV_CONTROL
#define FSCTL_CSV_CONTROL CTL_CODE(FILE_DEVICE_FILE_SYSTEM, 181, METHOD_BUFFERED, FILE_ANY_ACCESS)
#endif

#ifndef FSCTL_QUERY_VOLUME_CONTAINER_STATE
#define FSCTL_QUERY_VOLUME_CONTAINER_STATE CTL_CODE(FILE_DEVICE_FILE_SYSTEM, 228, METHOD_BUFFERED, FILE_ANY_ACCESS)
#endif

#define DOTDOT ".."

#define SEF_AVOID_PRIVILEGE_CHECK 0x08 // on MSDN but not in any header files(?)

#define SEF_DACL_AUTO_INHERIT 0x01
#define SEF_SACL_AUTO_INHERIT 0x02

extern PDRIVER_OBJECT drvobj;
extern tFsRtlCheckLockForOplockRequest fFsRtlCheckLockForOplockRequest;
extern tFsRtlAreThereCurrentOrInProgressFileLocks fFsRtlAreThereCurrentOrInProgressFileLocks;

static void mark_subvol_dirty(device_extension* Vcb, root* r);

// Whether a handle passed to us belongs to the same volume as another. The device alone isn't enough, as there
// can still be open handles from before the volume was dismounted, even ones of another filesystem.
bool same_mount(PFILE_OBJECT fo1, PFILE_OBJECT fo2) {
    return fo1->DeviceObject == fo2->DeviceObject && fo1->Vpb == fo2->Vpb;
}

static NTSTATUS get_file_ids(PFILE_OBJECT FileObject, void* data, ULONG length) {
    btrfs_get_file_ids* bgfi;
    fcb* fcb;

    if (length < sizeof(btrfs_get_file_ids))
        return STATUS_BUFFER_OVERFLOW;

    if (!FileObject)
        return STATUS_INVALID_PARAMETER;

    fcb = FileObject->FsContext;

    if (!fcb || fcb == fcb->Vcb->volume_fcb)
        return STATUS_INVALID_PARAMETER;

    bgfi = data;

    bgfi->subvol = fcb->subvol->id;
    bgfi->inode = fcb->inode;
    bgfi->top = fcb->Vcb->root_fileref->fcb == fcb ? true : false;

    return STATUS_SUCCESS;
}

static void get_uuid(uint8_t* uuid) {
    LARGE_INTEGER seed;
    uint8_t i;

    seed = KeQueryPerformanceCounter(NULL);

    for (i = 0; i < 16; i+=2) {
        ULONG rand = RtlRandomEx(&seed.LowPart);

        uuid[i] = (rand & 0xff00) >> 8;
        uuid[i + 1] = rand & 0xff;
    }
}

static NTSTATUS snapshot_tree_copy(device_extension* Vcb, uint64_t addr, uint64_t generation, root* subvol,
                                   uint64_t* newaddr, PIRP Irp) {
    uint8_t* buf;
    NTSTATUS Status;
    write_data_context wtc;
    LIST_ENTRY* le;
    tree t;
    struct btrfs_header* th;
    chunk* c;

    buf = ExAllocatePoolWithTag(NonPagedPool, Vcb->superblock.nodesize, ALLOC_TAG);
    if (!buf) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    wtc.parity1 = wtc.parity2 = wtc.scratch = NULL;
    wtc.mdl = wtc.parity1_mdl = wtc.parity2_mdl = NULL;

    Status = read_data(Vcb, addr, Vcb->superblock.nodesize, NULL, true, buf, NULL, NULL, Irp, generation, false, NormalPagePriority);
    if (!NT_SUCCESS(Status)) {
        ERR("read_data returned %08lx\n", Status);
        goto end;
    }

    th = (struct btrfs_header*)buf;

    RtlZeroMemory(&t, sizeof(tree));
    t.root = subvol;
    t.header.level = th->level;
    t.header.owner = t.root->id;

    Status = get_tree_new_address(Vcb, &t, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("get_tree_new_address returned %08lx\n", Status);
        goto end;
    }

    if (!t.has_new_address) {
        ERR("tree new address not set\n");
        Status = STATUS_INTERNAL_ERROR;
        goto end;
    }

    c = get_chunk_from_address(Vcb, t.new_address);

    if (c)
        c->used += Vcb->superblock.nodesize;
    else {
        ERR("could not find chunk for address %I64x\n", t.new_address);
        Status = STATUS_INTERNAL_ERROR;
        goto end;
    }

    th->bytenr = t.new_address;
    th->owner = subvol->id;
    th->generation = Vcb->superblock.generation;
    memcpy(th->fsid, Vcb->superblock.metadata_uuid, BTRFS_UUID_SIZE);

    if (th->level == 0) {
        uint32_t i;
        struct btrfs_item* ln = (struct btrfs_item*)&th[1];

        for (i = 0; i < th->nritems; i++) {
            if (ln[i].key.type == BTRFS_EXTENT_DATA_KEY && ln[i].size >= offsetof(struct btrfs_file_extent_item, disk_bytenr) && ln[i].offset + ln[i].size <= Vcb->superblock.nodesize - sizeof(struct btrfs_header)) {
                struct btrfs_file_extent_item* ed = (struct btrfs_file_extent_item*)(((uint8_t*)&th[1]) + ln[i].offset);

                if ((ed->type == BTRFS_FILE_EXTENT_REG || ed->type == BTRFS_FILE_EXTENT_PREALLOC) && ln[i].size >= sizeof(struct btrfs_file_extent_item)) {
                    if (ed->disk_num_bytes != 0) { // not sparse
                        Status = increase_extent_refcount_data(Vcb, ed->disk_bytenr, ed->disk_num_bytes, subvol->id, ln[i].key.objectid, ln[i].key.offset - ed->offset, 1, Irp);

                        if (!NT_SUCCESS(Status)) {
                            ERR("increase_extent_refcount_data returned %08lx\n", Status);
                            goto end;
                        }
                    }
                }
            }
        }
    } else {
        uint32_t i;
        struct btrfs_key_ptr* in = (struct btrfs_key_ptr*)&th[1];

        for (i = 0; i < th->nritems; i++) {
            Status = increase_extent_refcount_tree(Vcb, in[i].blockptr, subvol->id,
                                                   NULL, th->level - 1, Irp);
            if (!NT_SUCCESS(Status)) {
                ERR("increase_extent_refcount_tree returned %08lx\n", Status);
                goto end;
            }
        }
    }

    calc_tree_checksum(Vcb, th);

    KeInitializeEvent(&wtc.Event, NotificationEvent, false);
    InitializeListHead(&wtc.stripes);
    wtc.stripes_left = 0;
    wtc.when_done = NULL;
    wtc.parity1 = wtc.parity2 = wtc.scratch = NULL; // free_write_data_stripes frees these if they're not NULL
    wtc.mdl = wtc.parity1_mdl = wtc.parity2_mdl = NULL;

    Status = write_data(Vcb, t.new_address, buf, Vcb->superblock.nodesize, &wtc, NULL, NULL, false, 0, NormalPagePriority);
    if (!NT_SUCCESS(Status)) {
        ERR("write_data returned %08lx\n", Status);
        goto end;
    }

    if (wtc.stripes.Flink != &wtc.stripes) {
        bool need_wait = false;

        // launch writes and wait
        le = wtc.stripes.Flink;
        while (le != &wtc.stripes) {
            write_data_stripe* stripe = CONTAINING_RECORD(le, write_data_stripe, list_entry);

            if (stripe->status != WriteDataStatus_Ignore) {
                need_wait = true;
                call_device(stripe->device, stripe->Irp);
            }

            le = le->Flink;
        }

        if (need_wait)
            KeWaitForSingleObject(&wtc.Event, Executive, KernelMode, false, NULL);

        Status = check_write(Vcb, c, &wtc);

        free_write_data_stripes(&wtc);
        buf = NULL;
    }

    if (NT_SUCCESS(Status))
        *newaddr = t.new_address;

end:

    if (buf)
        ExFreePool(buf);

    return Status;
}

// Writes the cached data of all files in the subvolume. Returns the first error.
NTSTATUS flush_subvol_fcbs(root* subvol) {
    NTSTATUS Status = STATUS_SUCCESS;
    LIST_ENTRY* le = subvol->fcbs.Flink;

    while (le != &subvol->fcbs) {
        struct _fcb* fcb = CONTAINING_RECORD(le, struct _fcb, list_entry);

        if (fcb->type != BTRFS_FT_DIR && !fcb->deleted) {
            NTSTATUS Status2 = flush_cached_data(fcb, 0, 0);

            if (!NT_SUCCESS(Status2) && NT_SUCCESS(Status))
                Status = Status2;
        }

        le = le->Flink;
    }

    return Status;
}

static NTSTATUS do_create_snapshot(device_extension* Vcb, PFILE_OBJECT parent, fcb* subvol_fcb, PANSI_STRING utf8, PUNICODE_STRING name, bool readonly, PIRP Irp) {
    uint64_t id;
    NTSTATUS Status;
    root *r, *subvol = subvol_fcb->subvol;
    struct btrfs_key searchkey;
    traverse_ptr tp;
    uint64_t address, *root_num;
    LARGE_INTEGER time;
    struct btrfs_timespec now;
    fcb* fcb = parent->FsContext;
    ccb* ccb = parent->FsContext2;
    LIST_ENTRY* le;
    file_ref *fileref, *fr;
    dir_child* dc = NULL;

    if (!ccb) {
        ERR("error - ccb was NULL\n");
        return STATUS_INTERNAL_ERROR;
    }

    if (!(ccb->access & FILE_ADD_SUBDIRECTORY)) {
        WARN("insufficient privileges\n");
        return STATUS_ACCESS_DENIED;
    }

    fileref = ccb->fileref;

    if (fileref->fcb == Vcb->dummy_fcb)
        return STATUS_ACCESS_DENIED;

    // flush metadata

    if (Vcb->need_write)
        Status = do_write(Vcb, Irp);
    else
        Status = STATUS_SUCCESS;

    free_trees(Vcb);

    if (!NT_SUCCESS(Status)) {
        ERR("do_write returned %08lx\n", Status);
        return Status;
    }

    if (subvol->dropped || fcb->subvol->dropped) // handles to subvolumes deleted by this commit
        return STATUS_FILE_DELETED;

    // create new root

    id = InterlockedIncrement64(&Vcb->root_root->lastinode);
    Status = create_root(Vcb, id, &r, true, Vcb->superblock.generation, Irp);

    if (!NT_SUCCESS(Status)) {
        ERR("create_root returned %08lx\n", Status);
        return Status;
    }

    r->lastinode = subvol->lastinode;
    r->lastinode_unknown = subvol->lastinode_unknown;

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

    root_num = ExAllocatePoolWithTag(PagedPool, sizeof(uint64_t), ALLOC_TAG);
    if (!root_num) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    tp.tree = NULL;

    do {
        get_uuid(r->root_item.uuid);

        RtlCopyMemory(&searchkey.objectid, &r->root_item.uuid[0], sizeof(uint64_t));
        searchkey.type = BTRFS_UUID_KEY_SUBVOL;
        RtlCopyMemory(&searchkey.offset, &r->root_item.uuid[sizeof(uint64_t)],
                      sizeof(uint64_t));

        Status = find_item(Vcb, Vcb->uuid_root, &tp, &searchkey, false, Irp);
    } while (NT_SUCCESS(Status) && !keycmp(searchkey, tp.item->key));

    *root_num = r->id;

    Status = insert_tree_item(Vcb, Vcb->uuid_root, searchkey.objectid, searchkey.type, searchkey.offset, root_num, sizeof(uint64_t), NULL, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("insert_tree_item returned %08lx\n", Status);
        ExFreePool(root_num);
        return Status;
    }

    searchkey.objectid = r->id;
    searchkey.type = BTRFS_ROOT_ITEM_KEY;
    searchkey.offset = 0xffffffffffffffff;

    Status = find_item(Vcb, Vcb->root_root, &tp, &searchkey, false, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("error - find_item returned %08lx\n", Status);
        return Status;
    }

    Status = snapshot_tree_copy(Vcb, subvol->root_item.bytenr, subvol->root_item.generation, r, &address, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("snapshot_tree_copy returned %08lx\n", Status);
        return Status;
    }

    KeQuerySystemTime(&time);
    win_time_to_unix(time, &now);

    r->root_item.inode.generation = 1;
    r->root_item.inode.size = 3;
    r->root_item.inode.nbytes = subvol->root_item.inode.nbytes;
    r->root_item.inode.nlink = 1;
    r->root_item.inode.mode = __S_IFDIR | S_IRUSR | S_IWUSR | S_IXUSR | S_IRGRP | S_IXGRP | S_IROTH | S_IXOTH; // 40755
    r->root_item.inode.flags = BTRFS_INODE_ROOT_ITEM_INIT;
    r->root_item.generation = Vcb->superblock.generation;
    r->root_item.root_dirid = subvol->root_item.root_dirid;
    r->root_item.bytenr = address;
    r->root_item.bytes_used = subvol->root_item.bytes_used;
    r->root_item.last_snapshot = Vcb->superblock.generation;
    r->root_item.level = subvol->root_item.level;
    r->root_item.generation_v2 = Vcb->superblock.generation;
    memcpy(r->root_item.parent_uuid, subvol->root_item.uuid, BTRFS_UUID_SIZE);
    r->root_item.ctransid = subvol->root_item.ctransid;
    r->root_item.otransid = Vcb->superblock.generation;
    r->root_item.ctime = subvol->root_item.ctime;
    r->root_item.otime = now;

    if (readonly)
        r->root_item.flags |= BTRFS_ROOT_SUBVOL_RDONLY;

    r->treeholder.address = address;

    // FIXME - do we need to copy over the send and receive fields too?

    if (tp.item->key.objectid != searchkey.objectid || tp.item->key.type != searchkey.type) {
        ERR("error - could not find ROOT_ITEM for subvol %I64x\n", r->id);
        return STATUS_INTERNAL_ERROR;
    }

    RtlCopyMemory(tp.item->data, &r->root_item, sizeof(struct btrfs_root_item));

    // update ROOT_ITEM of original subvol

    subvol->root_item.last_snapshot = Vcb->superblock.generation;

    mark_subvol_dirty(Vcb, subvol);

    // create fileref for entry in other subvolume

    fr = create_fileref(Vcb);
    if (!fr) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    Status = open_fcb(Vcb, r, r->root_item.root_dirid, BTRFS_FT_DIR, utf8, false, fcb, &fr->fcb, PagedPool, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("open_fcb returned %08lx\n", Status);
        free_fileref(fr);
        return Status;
    }

    Status = add_dir_child(fileref->fcb, r->id, true, utf8, name, BTRFS_FT_DIR,
                           &dc, NULL);
    if (!NT_SUCCESS(Status)) {
        ERR("add_dir_child returned %08lx\n", Status);
        free_fileref(fr);
        return Status;
    }

    fr->parent = fileref;

    fr->dc = dc;
    dc->fileref = fr;

    ExAcquireResourceExclusiveLite(&fileref->fcb->nonpaged->dir_children_lock, true);
    InsertTailList(&fileref->children, &fr->list_entry);
    ExReleaseResourceLite(&fileref->fcb->nonpaged->dir_children_lock);

    increase_fileref_refcount(fileref);

    fr->created = true;
    mark_fileref_dirty(fr);

    if (fr->fcb->type == BTRFS_FT_DIR)
        fr->fcb->fileref = fr;

    fr->fcb->subvol->parent = fileref->fcb->subvol->id;

    free_fileref(fr);

    // change fcb's INODE_ITEM

    fcb->inode_item.transid = Vcb->superblock.generation;
    fcb->inode_item.sequence++;
    fcb->inode_item.size += utf8->Length * 2;

    if (!ccb->user_set_change_time)
        fcb->inode_item.ctime = now;

    if (!ccb->user_set_write_time)
        fcb->inode_item.mtime = now;

    fcb->inode_item_changed = true;
    mark_fcb_dirty(fcb);

    fcb->subvol->root_item.ctime = now;
    fcb->subvol->root_item.ctransid = Vcb->superblock.generation;

    send_notification_fileref(fr, FILE_NOTIFY_CHANGE_DIR_NAME, FILE_ACTION_ADDED, NULL);
    send_notification_fileref(fr->parent, FILE_NOTIFY_CHANGE_LAST_WRITE, FILE_ACTION_MODIFIED, NULL);

    le = subvol->fcbs.Flink;
    while (le != &subvol->fcbs) {
        struct _fcb* fcb2 = CONTAINING_RECORD(le, struct _fcb, list_entry);
        LIST_ENTRY* le2 = fcb2->extents.Flink;

        while (le2 != &fcb2->extents) {
            extent* ext = CONTAINING_RECORD(le2, extent, list_entry);

            if (!ext->ignore)
                ext->unique = false;

            le2 = le2->Flink;
        }

        le = le->Flink;
    }

    Status = do_write(Vcb, Irp);

    free_trees(Vcb);

    if (!NT_SUCCESS(Status))
        ERR("do_write returned %08lx\n", Status);

    return Status;
}

static NTSTATUS create_snapshot(device_extension* Vcb, PFILE_OBJECT FileObject, void* data, ULONG length, PIRP Irp) {
    PFILE_OBJECT subvol_obj;
    NTSTATUS Status;
    btrfs_create_snapshot* bcs = data;
    fcb* subvol_fcb;
    HANDLE subvolh;
    bool readonly, posix;
    ANSI_STRING utf8;
    UNICODE_STRING nameus;
    ULONG len;
    fcb* fcb;
    ccb* ccb;
    file_ref *fileref, *fr2;

#if defined(_WIN64)
    if (IoIs32bitProcess(Irp)) {
        btrfs_create_snapshot32* bcs32 = data;

        if (length < offsetof(btrfs_create_snapshot32, name))
            return STATUS_INVALID_PARAMETER;

        if (length < offsetof(btrfs_create_snapshot32, name) + bcs32->namelen)
            return STATUS_INVALID_PARAMETER;

        subvolh = Handle32ToHandle(bcs32->subvol);

        nameus.Buffer = bcs32->name;
        nameus.Length = nameus.MaximumLength = bcs32->namelen;

        readonly = bcs32->readonly;
        posix = bcs32->posix;
    } else {
#endif
        if (length < offsetof(btrfs_create_snapshot, name))
            return STATUS_INVALID_PARAMETER;

        if (length < offsetof(btrfs_create_snapshot, name) + bcs->namelen)
            return STATUS_INVALID_PARAMETER;

        subvolh = bcs->subvol;

        nameus.Buffer = bcs->name;
        nameus.Length = nameus.MaximumLength = bcs->namelen;

        readonly = bcs->readonly;
        posix = bcs->posix;
#if defined(_WIN64)
    }
#endif

    if (!subvolh)
        return STATUS_INVALID_PARAMETER;

    if (!FileObject || !FileObject->FsContext)
        return STATUS_INVALID_PARAMETER;

    fcb = FileObject->FsContext;
    ccb = FileObject->FsContext2;

    if (!fcb || !ccb || fcb->type != BTRFS_FT_DIR)
        return STATUS_INVALID_PARAMETER;

    fileref = ccb->fileref;

    if (!fileref) {
        ERR("fileref was NULL\n");
        return STATUS_INVALID_PARAMETER;
    }

    if (!(ccb->access & FILE_ADD_SUBDIRECTORY)) {
        WARN("insufficient privileges\n");
        return STATUS_ACCESS_DENIED;
    }

    if (Vcb->readonly)
        return STATUS_MEDIA_WRITE_PROTECTED;

    if (is_subvol_readonly(fcb->subvol, Irp))
        return STATUS_ACCESS_DENIED;

    Status = check_file_name_valid(&nameus, posix, false);
    if (!NT_SUCCESS(Status))
        return Status;

    utf8.Buffer = NULL;

    Status = utf16_to_utf8(NULL, 0, &len, nameus.Buffer, nameus.Length);
    if (!NT_SUCCESS(Status)) {
        ERR("utf16_to_utf8 failed with error %08lx\n", Status);
        return Status;
    }

    if (len == 0) {
        ERR("utf16_to_utf8 returned a length of 0\n");
        return STATUS_INTERNAL_ERROR;
    }

    if (len > 0xffff) {
        ERR("len was too long\n");
        return STATUS_INVALID_PARAMETER;
    }

    utf8.MaximumLength = utf8.Length = (USHORT)len;
    utf8.Buffer = ExAllocatePoolWithTag(PagedPool, utf8.Length, ALLOC_TAG);

    if (!utf8.Buffer) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    Status = utf16_to_utf8(utf8.Buffer, len, &len, nameus.Buffer, nameus.Length);
    if (!NT_SUCCESS(Status)) {
        ERR("utf16_to_utf8 failed with error %08lx\n", Status);
        goto end2;
    }

    ExAcquireResourceExclusiveLite(&Vcb->tree_lock, true);

    if (fileref->deleted || fcb->deleted || fcb->subvol->dropped) {
        Status = STATUS_FILE_DELETED;
        goto end3;
    }

    // no need for fcb_lock as we have tree_lock exclusively
    Status = open_fileref(fcb->Vcb, &fr2, &nameus, fileref, false, NULL, NULL, PagedPool, ccb->case_sensitive || posix, Irp);

    if (NT_SUCCESS(Status)) {
        if (!fr2->deleted) {
            WARN("file already exists\n");
            free_fileref(fr2);
            Status = STATUS_OBJECT_NAME_COLLISION;
            goto end3;
        } else
            free_fileref(fr2);
    } else if (!NT_SUCCESS(Status) && Status != STATUS_OBJECT_NAME_NOT_FOUND) {
        ERR("open_fileref returned %08lx\n", Status);
        goto end3;
    }

    if (!has_room_for_name(fcb, &utf8)) {
        Status = STATUS_FILE_SYSTEM_LIMITATION;
        goto end3;
    }

    Status = ObReferenceObjectByHandle(subvolh, 0, file_object_type, Irp->RequestorMode, (void**)&subvol_obj, NULL);
    if (!NT_SUCCESS(Status)) {
        ERR("ObReferenceObjectByHandle returned %08lx\n", Status);
        goto end3;
    }

    if (!same_mount(subvol_obj, FileObject)) {
        Status = STATUS_INVALID_PARAMETER;
        goto end;
    }

    subvol_fcb = subvol_obj->FsContext;
    if (!subvol_fcb || subvol_fcb == Vcb->volume_fcb) { // the volume itself has no subvol
        Status = STATUS_INVALID_PARAMETER;
        goto end;
    }

    if (subvol_fcb->inode != subvol_fcb->subvol->root_item.root_dirid) {
        WARN("handle inode was %I64x, expected %I64x\n", subvol_fcb->inode, subvol_fcb->subvol->root_item.root_dirid);
        Status = STATUS_INVALID_PARAMETER;
        goto end;
    }

    ccb = subvol_obj->FsContext2;

    if (!ccb) {
        Status = STATUS_INVALID_PARAMETER;
        goto end;
    }

    if (!(ccb->access & FILE_TRAVERSE)) {
        WARN("insufficient privileges\n");
        Status = STATUS_ACCESS_DENIED;
        goto end;
    }

    if (fcb == Vcb->dummy_fcb) {
        Status = STATUS_ACCESS_DENIED;
        goto end;
    }

    // clear unique flag on extents of open files in subvol
    if (!IsListEmpty(&subvol_fcb->subvol->fcbs)) {
        LIST_ENTRY* le = subvol_fcb->subvol->fcbs.Flink;

        while (le != &subvol_fcb->subvol->fcbs) {
            struct _fcb* openfcb = CONTAINING_RECORD(le, struct _fcb, list_entry);
            LIST_ENTRY* le2;

            le2 = openfcb->extents.Flink;

            while (le2 != &openfcb->extents) {
                extent* ext = CONTAINING_RECORD(le2, extent, list_entry);

                ext->unique = false;

                le2 = le2->Flink;
            }

            le = le->Flink;
        }
    }

    // Flush open files on this subvol. If this fails the snapshot would have old data in these files, but
    // nothing has been changed yet, so the volume can stay writable.

    Status = flush_subvol_fcbs(subvol_fcb->subvol);
    if (!NT_SUCCESS(Status)) {
        ERR("flush_subvol_fcbs returned %08lx\n", Status);
        goto end;
    }

    Status = do_create_snapshot(Vcb, FileObject, subvol_fcb, &utf8, &nameus, readonly, Irp);

    if (NT_SUCCESS(Status)) {
        file_ref* fr;

        Status = open_fileref(Vcb, &fr, &nameus, fileref, false, NULL, NULL, PagedPool, false, Irp);

        if (!NT_SUCCESS(Status)) {
            ERR("open_fileref returned %08lx\n", Status);
            Status = STATUS_SUCCESS;
        } else {
            send_notification_fileref(fr, FILE_NOTIFY_CHANGE_DIR_NAME, FILE_ACTION_ADDED, NULL);
            free_fileref(fr);
        }
    } else if (Status != STATUS_FILE_DELETED) { // nothing has been changed yet in this case
        ERR("do_create_snapshot returned %08lx, dropping into readonly mode\n",
            Status);
        Vcb->readonly = true;
        FsRtlNotifyVolumeEvent(Vcb->root_file, FSRTL_VOLUME_FORCED_CLOSED);
    }

end:
    ObDereferenceObject(subvol_obj);

end3:
    ExReleaseResourceLite(&Vcb->tree_lock);

end2:
    ExFreePool(utf8.Buffer);

    return Status;
}

static NTSTATUS create_subvol(device_extension* Vcb, PFILE_OBJECT FileObject, void* data, ULONG datalen, PIRP Irp) {
    btrfs_create_subvol* bcs;
    fcb *fcb, *rootfcb = NULL;
    ccb* ccb;
    file_ref* fileref;
    NTSTATUS Status;
    uint64_t id;
    root* r = NULL;
    LARGE_INTEGER time;
    struct btrfs_timespec now;
    ULONG len;
    uint16_t irsize;
    UNICODE_STRING nameus;
    ANSI_STRING utf8;
    struct btrfs_inode_ref* ir;
    struct btrfs_key searchkey;
    traverse_ptr tp;
    SECURITY_SUBJECT_CONTEXT subjcont;
    PSID owner;
    BOOLEAN defaulted;
    uint64_t* root_num;
    file_ref *fr = NULL, *fr2;
    dir_child* dc = NULL;

    fcb = FileObject->FsContext;
    if (!fcb) {
        ERR("error - fcb was NULL\n");
        return STATUS_INTERNAL_ERROR;
    }

    ccb = FileObject->FsContext2;
    if (!ccb) {
        ERR("error - ccb was NULL\n");
        return STATUS_INTERNAL_ERROR;
    }

    fileref = ccb->fileref;

    if (fcb->type != BTRFS_FT_DIR) {
        ERR("parent FCB was not a directory\n");
        return STATUS_NOT_A_DIRECTORY;
    }

    if (!fileref) {
        ERR("fileref was NULL\n");
        return STATUS_INVALID_PARAMETER;
    }

    if (fileref->deleted || fcb->deleted) {
        ERR("parent has been deleted\n");
        return STATUS_FILE_DELETED;
    }

    if (!(ccb->access & FILE_ADD_SUBDIRECTORY)) {
        WARN("insufficient privileges\n");
        return STATUS_ACCESS_DENIED;
    }

    if (Vcb->readonly)
        return STATUS_MEDIA_WRITE_PROTECTED;

    if (is_subvol_readonly(fcb->subvol, Irp))
        return STATUS_ACCESS_DENIED;

    if (fcb == Vcb->dummy_fcb)
        return STATUS_ACCESS_DENIED;

    if (!data || datalen < sizeof(btrfs_create_subvol))
        return STATUS_INVALID_PARAMETER;

    bcs = (btrfs_create_subvol*)data;

    if (offsetof(btrfs_create_subvol, name[0]) + bcs->namelen > datalen)
        return STATUS_INVALID_PARAMETER;

    nameus.Length = nameus.MaximumLength = bcs->namelen;
    nameus.Buffer = bcs->name;

    Status = check_file_name_valid(&nameus, bcs->posix, false);
    if (!NT_SUCCESS(Status))
        return Status;

    Status = utf16_to_utf8(NULL, 0, &len, nameus.Buffer, nameus.Length);
    if (!NT_SUCCESS(Status)) {
        ERR("utf16_to_utf8 failed with error %08lx\n", Status);
        return Status;
    }

    if (len == 0) {
        ERR("utf16_to_utf8 returned a length of 0\n");
        return STATUS_INTERNAL_ERROR;
    }

    if (len > 0xffff) {
        ERR("len was too long\n");
        return STATUS_INVALID_PARAMETER;
    }

    utf8.MaximumLength = utf8.Length = (USHORT)len;
    utf8.Buffer = ExAllocatePoolWithTag(PagedPool, utf8.Length, ALLOC_TAG);

    if (!utf8.Buffer) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    Status = utf16_to_utf8(utf8.Buffer, len, &len, nameus.Buffer, nameus.Length);
    if (!NT_SUCCESS(Status)) {
        ERR("utf16_to_utf8 failed with error %08lx\n", Status);
        goto end2;
    }

    ExAcquireResourceExclusiveLite(&Vcb->tree_lock, true);

    // it existed above, but it could have been deleted until now
    if (fileref->deleted || fcb->deleted || fcb->subvol->dropped) {
        ExReleaseResourceLite(&Vcb->tree_lock);
        Status = STATUS_FILE_DELETED;
        goto end2;
    }

    KeQuerySystemTime(&time);
    win_time_to_unix(time, &now);

    // no need for fcb_lock as we have tree_lock exclusively
    Status = open_fileref(fcb->Vcb, &fr2, &nameus, fileref, false, NULL, NULL, PagedPool, ccb->case_sensitive || bcs->posix, Irp);

    if (NT_SUCCESS(Status)) {
        if (!fr2->deleted) {
            WARN("file already exists\n");
            free_fileref(fr2);
            Status = STATUS_OBJECT_NAME_COLLISION;
            ExReleaseResourceLite(&Vcb->tree_lock);
            goto end2;
        } else
            free_fileref(fr2);
    } else if (!NT_SUCCESS(Status) && Status != STATUS_OBJECT_NAME_NOT_FOUND) {
        ERR("open_fileref returned %08lx\n", Status);
        ExReleaseResourceLite(&Vcb->tree_lock);
        goto end2;
    }

    if (!has_room_for_name(fcb, &utf8)) {
        Status = STATUS_FILE_SYSTEM_LIMITATION;
        ExReleaseResourceLite(&Vcb->tree_lock);
        goto end2;
    }

    id = InterlockedIncrement64(&Vcb->root_root->lastinode);
    Status = create_root(Vcb, id, &r, false, 0, Irp);

    if (!NT_SUCCESS(Status)) {
        ERR("create_root returned %08lx\n", Status);
        goto end;
    }

    TRACE("created root %I64x\n", id);

    if (!Vcb->uuid_root) {
        root* uuid_root;

        TRACE("uuid root doesn't exist, creating it\n");

        Status = create_root(Vcb, BTRFS_UUID_TREE_OBJECTID, &uuid_root, false, 0, Irp);

        if (!NT_SUCCESS(Status)) {
            ERR("create_root returned %08lx\n", Status);
            goto end;
        }

        Vcb->uuid_root = uuid_root;
    }

    root_num = ExAllocatePoolWithTag(PagedPool, sizeof(uint64_t), ALLOC_TAG);
    if (!root_num) {
        ERR("out of memory\n");
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto end;
    }

    tp.tree = NULL;

    do {
        get_uuid(r->root_item.uuid);

        RtlCopyMemory(&searchkey.objectid, &r->root_item.uuid[0], sizeof(uint64_t));
        searchkey.type = BTRFS_UUID_KEY_SUBVOL;
        RtlCopyMemory(&searchkey.offset, &r->root_item.uuid[sizeof(uint64_t)],
                      sizeof(uint64_t));

        Status = find_item(Vcb, Vcb->uuid_root, &tp, &searchkey, false, Irp);
    } while (NT_SUCCESS(Status) && !keycmp(searchkey, tp.item->key));

    *root_num = r->id;

    Status = insert_tree_item(Vcb, Vcb->uuid_root, searchkey.objectid, searchkey.type, searchkey.offset, root_num, sizeof(uint64_t), NULL, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("insert_tree_item returned %08lx\n", Status);
        ExFreePool(root_num);
        goto end;
    }

    r->root_item.inode.generation = 1;
    r->root_item.inode.size = 3;
    r->root_item.inode.nbytes = Vcb->superblock.nodesize;
    r->root_item.inode.nlink = 1;
    r->root_item.inode.mode = __S_IFDIR | S_IRUSR | S_IWUSR | S_IXUSR | S_IRGRP | S_IXGRP | S_IROTH | S_IXOTH; // 40755
    r->root_item.inode.flags = BTRFS_INODE_ROOT_ITEM_INIT;

    if (bcs->readonly)
        r->root_item.flags |= BTRFS_ROOT_SUBVOL_RDONLY;

    r->root_item.root_dirid = BTRFS_FIRST_FREE_OBJECTID;
    r->root_item.bytes_used = Vcb->superblock.nodesize;
    r->root_item.ctransid = Vcb->superblock.generation;
    r->root_item.otransid = Vcb->superblock.generation;
    r->root_item.ctime = now;
    r->root_item.otime = now;

    // add .. inode to new subvol

    rootfcb = create_fcb(Vcb, PagedPool);
    if (!rootfcb) {
        ERR("out of memory\n");
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto end;
    }

    rootfcb->Vcb = Vcb;

    rootfcb->subvol = r;
    rootfcb->type = BTRFS_FT_DIR;
    rootfcb->inode = BTRFS_FIRST_FREE_OBJECTID;
    rootfcb->hash = calc_crc32c(0xffffffff, (uint8_t*)&rootfcb->inode, sizeof(uint64_t)); // FIXME - we can hardcode this

    rootfcb->inode_item.generation = Vcb->superblock.generation;
    rootfcb->inode_item.transid = Vcb->superblock.generation;
    rootfcb->inode_item.nlink = 1;
    rootfcb->inode_item.mode = __S_IFDIR | new_mode(fileref->fcb, true);
    rootfcb->inode_item.atime = rootfcb->inode_item.ctime = rootfcb->inode_item.mtime = rootfcb->inode_item.otime = now;
    rootfcb->inode_item.gid = GID_NOBODY;

    rootfcb->atts = get_file_attributes(Vcb, rootfcb->subvol, rootfcb->inode, rootfcb->type, false, true, Irp);

    if (r->root_item.flags & BTRFS_ROOT_SUBVOL_RDONLY)
        rootfcb->atts |= FILE_ATTRIBUTE_READONLY;

    SeCaptureSubjectContext(&subjcont);

    ExAcquireResourceSharedLite(fcb->Header.Resource, true);

    Status = SeAssignSecurityEx(fcb->sd, NULL, (void**)&rootfcb->sd, NULL, true, SEF_DACL_AUTO_INHERIT, &subjcont,
                                IoGetFileObjectGenericMapping(), PagedPool);

    ExReleaseResourceLite(fcb->Header.Resource);

    if (!NT_SUCCESS(Status)) {
        ERR("SeAssignSecurity returned %08lx\n", Status);
        SeReleaseSubjectContext(&subjcont);
        reap_fcb(rootfcb); // not on any lists yet
        goto end;
    }

    if (!rootfcb->sd) {
        ERR("SeAssignSecurity returned NULL security descriptor\n");
        Status = STATUS_INTERNAL_ERROR;
        SeReleaseSubjectContext(&subjcont);
        reap_fcb(rootfcb); // not on any lists yet
        goto end;
    }

    Status = RtlGetOwnerSecurityDescriptor(rootfcb->sd, &owner, &defaulted);
    if (!NT_SUCCESS(Status)) {
        ERR("RtlGetOwnerSecurityDescriptor returned %08lx\n", Status);
        rootfcb->inode_item.uid = UID_NOBODY;
        rootfcb->sd_dirty = true;
    } else {
        rootfcb->inode_item.uid = sid_to_uid(owner);
        rootfcb->sd_dirty = rootfcb->inode_item.uid == UID_NOBODY;
    }

    find_gid(rootfcb, fileref->fcb, &subjcont);

    SeReleaseSubjectContext(&subjcont);

    rootfcb->inode_item_changed = true;

    acquire_fcb_lock_exclusive(Vcb);
    add_fcb_to_subvol(rootfcb);
    InsertTailList(&Vcb->all_fcbs, &rootfcb->list_entry_all);
    r->fcbs_version++;
    release_fcb_lock(Vcb);

    rootfcb->Header.IsFastIoPossible = fast_io_possible(rootfcb);
    rootfcb->Header.AllocationSize.QuadPart = 0;
    rootfcb->Header.FileSize.QuadPart = 0;
    rootfcb->Header.ValidDataLength.QuadPart = 0;

    rootfcb->created = true;

    if (fileref->fcb->inode_item.flags & BTRFS_INODE_COMPRESS)
        rootfcb->inode_item.flags |= BTRFS_INODE_COMPRESS;

    rootfcb->prop_compression = fileref->fcb->prop_compression;
    rootfcb->prop_compression_changed = rootfcb->prop_compression != PropCompression_None;

    r->lastinode = rootfcb->inode;

    // add INODE_REF

    irsize = (uint16_t)(sizeof(struct btrfs_inode_ref) + sizeof(DOTDOT) - 1);
    ir = ExAllocatePoolWithTag(PagedPool, irsize, ALLOC_TAG);
    if (!ir) {
        ERR("out of memory\n");
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto end;
    }

    ir->index = 0;
    ir->name_len = sizeof(DOTDOT) - 1;
    RtlCopyMemory(&ir[1], DOTDOT, ir->name_len);

    Status = insert_tree_item(Vcb, r, r->root_item.root_dirid, BTRFS_INODE_REF_KEY, r->root_item.root_dirid, ir, irsize, NULL, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("insert_tree_item returned %08lx\n", Status);
        ExFreePool(ir);
        goto end;
    }

    // create fileref for entry in other subvolume

    fr = create_fileref(Vcb);
    if (!fr) {
        ERR("out of memory\n");

        reap_fcb(rootfcb);

        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto end;
    }

    fr->fcb = rootfcb;

    mark_fcb_dirty(rootfcb);

    Status = add_dir_hash(rootfcb);
    if (!NT_SUCCESS(Status))
        goto end;

    Status = add_dir_child(fileref->fcb, r->id, true, &utf8, &nameus, BTRFS_FT_DIR,
                           &dc, NULL);
    if (!NT_SUCCESS(Status)) {
        ERR("add_dir_child returned %08lx\n", Status);
        free_fileref(fr);
        fr = NULL;
        goto end;
    }

    fr->parent = fileref;

    fr->dc = dc;
    dc->fileref = fr;

    ExAcquireResourceExclusiveLite(&fileref->fcb->nonpaged->dir_children_lock, true);
    InsertTailList(&fileref->children, &fr->list_entry);
    ExReleaseResourceLite(&fileref->fcb->nonpaged->dir_children_lock);

    increase_fileref_refcount(fileref);

    if (fr->fcb->type == BTRFS_FT_DIR)
        fr->fcb->fileref = fr;

    fr->created = true;
    mark_fileref_dirty(fr);

    // change fcb->subvol's ROOT_ITEM

    fcb->subvol->root_item.ctransid = Vcb->superblock.generation;
    fcb->subvol->root_item.ctime = now;

    // change fcb's INODE_ITEM

    fcb->inode_item.transid = Vcb->superblock.generation;
    fcb->inode_item.size += utf8.Length * 2;
    fcb->inode_item.sequence++;

    if (!ccb->user_set_change_time)
        fcb->inode_item.ctime = now;

    if (!ccb->user_set_write_time)
        fcb->inode_item.mtime = now;

    fcb->inode_item_changed = true;
    mark_fcb_dirty(fcb);

    fr->fcb->subvol->parent = fcb->subvol->id;

    Status = STATUS_SUCCESS;

end:
    if (!NT_SUCCESS(Status)) {
        ERR("create_subvo returned %08lx, dropping into readonly mode\n",
            Status);
        Vcb->readonly = true;
        FsRtlNotifyVolumeEvent(Vcb->root_file, FSRTL_VOLUME_FORCED_CLOSED);
    }

    ExReleaseResourceLite(&Vcb->tree_lock);

    if (NT_SUCCESS(Status)) {
        send_notification_fileref(fr, FILE_NOTIFY_CHANGE_DIR_NAME, FILE_ACTION_ADDED, NULL);
        send_notification_fileref(fr->parent, FILE_NOTIFY_CHANGE_LAST_WRITE, FILE_ACTION_MODIFIED, NULL);
    }

end2:
    if (fr)
        free_fileref(fr);

    ExFreePool(utf8.Buffer);

    return Status;
}

static NTSTATUS get_inode_info(PFILE_OBJECT FileObject, void* data, ULONG length) {
    btrfs_inode_info* bii = data;
    fcb* fcb;
    ccb* ccb;
    bool old_style;

    if (length < offsetof(btrfs_inode_info, disk_size_zstd))
        return STATUS_BUFFER_OVERFLOW;

    if (!FileObject)
        return STATUS_INVALID_PARAMETER;

    fcb = FileObject->FsContext;

    if (!fcb || fcb == fcb->Vcb->volume_fcb)
        return STATUS_INVALID_PARAMETER;

    ccb = FileObject->FsContext2;

    if (!ccb)
        return STATUS_INVALID_PARAMETER;

    if (!(ccb->access & FILE_READ_ATTRIBUTES)) {
        WARN("insufficient privileges\n");
        return STATUS_ACCESS_DENIED;
    }

    if (fcb->ads)
        fcb = ccb->fileref->parent->fcb;

    old_style = length < offsetof(btrfs_inode_info, sparse_size) + sizeof(((btrfs_inode_info*)NULL)->sparse_size);

    ExAcquireResourceSharedLite(fcb->Header.Resource, true);

    bii->subvol = fcb->subvol->id;
    bii->inode = fcb->inode;
    bii->top = fcb->Vcb->root_fileref->fcb == fcb ? true : false;
    bii->type = fcb->type;
    bii->uid = fcb->inode_item.uid;
    bii->gid = fcb->inode_item.gid;
    bii->mode = fcb->inode_item.mode;

    if (fcb->inode_item.rdev == 0)
        bii->rdev = 0;
    else
        bii->rdev = makedev((fcb->inode_item.rdev & 0xFFFFFFFFFFF) >> 20, fcb->inode_item.rdev & 0xFFFFF);

    bii->flags = fcb->inode_item.flags;

    bii->inline_length = 0;
    bii->disk_size_uncompressed = 0;
    bii->disk_size_zlib = 0;
    bii->disk_size_lzo = 0;

    if (!old_style) {
        bii->disk_size_zstd = 0;
        bii->sparse_size = 0;
    }

    if (fcb->type != BTRFS_FT_DIR) {
        uint64_t last_end = 0;
        LIST_ENTRY* le;
        bool extents_inline = false;

        le = fcb->extents.Flink;
        while (le != &fcb->extents) {
            extent* ext = CONTAINING_RECORD(le, extent, list_entry);

            if (!ext->ignore) {
                if (!old_style && ext->offset > last_end)
                    bii->sparse_size += ext->offset - last_end;

                if (ext->extent_data.type == BTRFS_FILE_EXTENT_INLINE) {
                    bii->inline_length += ext->datalen - (uint16_t)offsetof(struct btrfs_file_extent_item, disk_bytenr);
                    last_end = ext->offset + ext->extent_data.ram_bytes;
                    extents_inline = true;
                } else {
                    // FIXME - compressed extents with a hole in them are counted more than once
                    if (ext->extent_data.disk_num_bytes != 0) {
                        switch (ext->extent_data.compression) {
                            case BTRFS_COMPRESS_NONE:
                                bii->disk_size_uncompressed += ext->extent_data.num_bytes;
                                break;

                            case BTRFS_COMPRESS_ZLIB:
                                bii->disk_size_zlib += ext->extent_data.disk_num_bytes;
                                break;

                            case BTRFS_COMPRESS_LZO:
                                bii->disk_size_lzo += ext->extent_data.disk_num_bytes;
                                break;

                            case BTRFS_COMPRESS_ZSTD:
                                if (!old_style)
                                    bii->disk_size_zstd += ext->extent_data.disk_num_bytes;
                                break;
                        }
                    }

                    last_end = ext->offset + ext->extent_data.num_bytes;
                }
            }

            le = le->Flink;
        }

        if (!extents_inline && !old_style && sector_align(fcb->inode_item.size, fcb->Vcb->superblock.sectorsize) > last_end)
            bii->sparse_size += sector_align(fcb->inode_item.size, fcb->Vcb->superblock.sectorsize) - last_end;

        if (length >= offsetof(btrfs_inode_info, num_extents) + sizeof(((btrfs_inode_info*)NULL)->num_extents)) {
            struct btrfs_file_extent_item* last_ed2 = NULL;

            le = fcb->extents.Flink;

            bii->num_extents = 0;

            while (le != &fcb->extents) {
                extent* ext = CONTAINING_RECORD(le, extent, list_entry);

                if (!ext->ignore && ext->extent_data.type != BTRFS_FILE_EXTENT_INLINE) {
                    if (ext->extent_data.disk_num_bytes != 0) {
                        if (!last_ed2 || ext->extent_data.offset != last_ed2->offset + last_ed2->num_bytes)
                            bii->num_extents++;

                        last_ed2 = &ext->extent_data;
                    } else
                        last_ed2 = NULL;
                }

                le = le->Flink;
            }
        }
    }

    switch (fcb->prop_compression) {
        case PropCompression_Zlib:
            bii->compression_type = BTRFS_COMPRESS_ZLIB;
            break;

        case PropCompression_LZO:
            bii->compression_type = BTRFS_COMPRESS_LZO;
            break;

        case PropCompression_ZSTD:
            bii->compression_type = BTRFS_COMPRESS_ZSTD;
            break;

        default:
            bii->compression_type = BTRFS_COMPRESS_ANY;
            break;
    }

    ExReleaseResourceLite(fcb->Header.Resource);

    return STATUS_SUCCESS;
}

static NTSTATUS set_inode_info(PFILE_OBJECT FileObject, void* data, ULONG length, PIRP Irp) {
    btrfs_set_inode_info* bsii = data;
    NTSTATUS Status;
    fcb* fcb;
    ccb* ccb;

    if (length < sizeof(btrfs_set_inode_info))
        return STATUS_INVALID_PARAMETER;

    if (!FileObject)
        return STATUS_INVALID_PARAMETER;

    fcb = FileObject->FsContext;

    if (!fcb || fcb == fcb->Vcb->volume_fcb)
        return STATUS_INVALID_PARAMETER;

    ccb = FileObject->FsContext2;

    if (!ccb)
        return STATUS_INVALID_PARAMETER;

    if ((bsii->flags_changed || bsii->compression_type_changed) && !(ccb->access & FILE_WRITE_ATTRIBUTES)) {
        WARN("insufficient privileges\n");
        return STATUS_ACCESS_DENIED;
    }

    if ((bsii->mode_changed || bsii->uid_changed || bsii->gid_changed) && !(ccb->access & WRITE_DAC)) {
        WARN("insufficient privileges\n");
        return STATUS_ACCESS_DENIED;
    }

    if (bsii->compression_type_changed && bsii->compression_type > BTRFS_COMPRESS_ZSTD)
        return STATUS_INVALID_PARAMETER;

    if (fcb->ads)
        fcb = ccb->fileref->parent->fcb;

    if (fcb->Vcb->readonly)
        return STATUS_MEDIA_WRITE_PROTECTED;

    if (is_subvol_readonly(fcb->subvol, Irp)) {
        WARN("trying to change inode on readonly subvolume\n");
        return STATUS_ACCESS_DENIED;
    }

    // nocow and compression are mutually exclusive
    if (bsii->flags_changed && bsii->flags & BTRFS_INODE_NODATACOW && bsii->flags & BTRFS_INODE_COMPRESS)
        return STATUS_INVALID_PARAMETER;

    // so that no commit happens in between, which could take the file for unchanged afterwards
    ExAcquireResourceSharedLite(&fcb->Vcb->tree_lock, true);
    ExAcquireResourceExclusiveLite(fcb->Header.Resource, true);

    if (bsii->flags_changed) {
        uint64_t nodatasum = fcb->inode_item.flags & BTRFS_INODE_NODATASUM;

        if (fcb->type != BTRFS_FT_DIR && fcb->inode_item.size > 0 &&
            (bsii->flags & BTRFS_INODE_NODATACOW) != (fcb->inode_item.flags & BTRFS_INODE_NODATACOW)) {
            WARN("trying to change nocow flag on non-empty file\n");
            Status = STATUS_INVALID_PARAMETER;
            goto end;
        }

        // Only accept flags that we know. Linux refuses the whole leaf if an inode has any others. The ones
        // in the upper half (fs-verity) also depend on the file having certain items, and Explorer passes on
        // the source's flags when copying.
        fcb->inode_item.flags = (fcb->inode_item.flags & ~(uint64_t)BTRFS_INODE_SETTABLE) | (bsii->flags & BTRFS_INODE_SETTABLE);

        if (fcb->type != BTRFS_FT_DIR && fcb->inode_item.size > 0) // this determines whether the existing data has checksums
            fcb->inode_item.flags = (fcb->inode_item.flags & ~(uint64_t)BTRFS_INODE_NODATASUM) | nodatasum;
        else if (fcb->inode_item.flags & BTRFS_INODE_NODATACOW)
            fcb->inode_item.flags |= BTRFS_INODE_NODATASUM;
        else
            fcb->inode_item.flags &= ~(uint64_t)BTRFS_INODE_NODATASUM;
    }

    if (bsii->mode_changed) {
        uint32_t allowed = S_IRUSR | S_IWUSR | S_IXUSR | S_IRGRP | S_IWGRP | S_IXGRP | S_IROTH | S_IWOTH | S_IXOTH |
                         S_ISGID | S_ISVTX;

        if (ccb->access & WRITE_OWNER)
            allowed |= S_ISUID;

        fcb->inode_item.mode &= ~allowed;
        fcb->inode_item.mode |= bsii->mode & allowed;
    }

    if (bsii->uid_changed && fcb->inode_item.uid != bsii->uid) {
        fcb->inode_item.uid = bsii->uid;

        fcb->sd_dirty = true;
        fcb->sd_deleted = false;
    }

    if (bsii->gid_changed)
        fcb->inode_item.gid = bsii->gid;

    if (bsii->compression_type_changed) {
        switch (bsii->compression_type) {
            case BTRFS_COMPRESS_ANY:
                fcb->prop_compression = PropCompression_None;
            break;

            case BTRFS_COMPRESS_ZLIB:
                fcb->prop_compression = PropCompression_Zlib;
            break;

            case BTRFS_COMPRESS_LZO:
                fcb->prop_compression = PropCompression_LZO;
            break;

            case BTRFS_COMPRESS_ZSTD:
                fcb->prop_compression = PropCompression_ZSTD;
            break;
        }

        // asking for compression clears the NOCOMPRESS flag, which gets set if the start of the file was
        // incompressible
        if (fcb->prop_compression != PropCompression_None && fcb->inode_item.flags & BTRFS_INODE_NOCOMPRESS) {
            fcb->inode_item.flags &= ~BTRFS_INODE_NOCOMPRESS;
            fcb->inode_item_changed = true;
        }

        fcb->prop_compression_changed = true;
    }

    if (bsii->flags_changed || bsii->mode_changed || bsii->uid_changed || bsii->gid_changed || bsii->compression_type_changed) {
        fcb->inode_item_changed = true;
        mark_fcb_dirty(fcb);
    }

    Status = STATUS_SUCCESS;

end:
    ExReleaseResourceLite(fcb->Header.Resource);
    ExReleaseResourceLite(&fcb->Vcb->tree_lock);

    return Status;
}

static NTSTATUS get_devices(device_extension* Vcb, void* data, ULONG length) {
    btrfs_device* dev = NULL;
    ULONG entry_len = 0; // size of dev
    NTSTATUS Status = STATUS_SUCCESS;
    LIST_ENTRY* le;

    ExAcquireResourceSharedLite(&Vcb->tree_lock, true);

    le = Vcb->devices.Flink;
    while (le != &Vcb->devices) {
        device* dev2 = CONTAINING_RECORD(le, device, list_entry);
        ULONG structlen;
        bool missing = !dev2->devobj;

        if (length < sizeof(btrfs_device)) {
            Status = STATUS_BUFFER_OVERFLOW;
            goto end;
        }

        if (!dev)
            dev = data;
        else {
            dev->next_entry = entry_len;
            dev = (btrfs_device*)((uint8_t*)dev + entry_len);
        }

        structlen = length - offsetof(btrfs_device, namelen);

        // It can take a moment until we're told that a disk has been pulled out. It's missing already, but that
        // shouldn't stop us from listing the others.

        if (!missing) {
            Status = dev_ioctl(dev2->devobj, IOCTL_MOUNTDEV_QUERY_DEVICE_NAME, NULL, 0, &dev->namelen, structlen, true, NULL);

            if (is_disk_gone(Status))
                missing = true;
            else if (!NT_SUCCESS(Status))
                goto end;
        }

        if (!missing) {
            GET_LENGTH_INFORMATION gli;

            Status = dev_ioctl(dev2->devobj, IOCTL_DISK_GET_LENGTH_INFO, NULL, 0, &gli, sizeof(gli), true, NULL);

            if (is_disk_gone(Status))
                missing = true;
            else if (!NT_SUCCESS(Status))
                goto end;
            else
                dev->max_size = gli.Length.QuadPart;
        }

        if (!missing) {
            // this buffer is mapped from user mode, so read the value only once before checking it
            entry_len = sizeof(btrfs_device) - sizeof(WCHAR) + *(volatile USHORT*)&dev->namelen;

            if (entry_len > length) {
                Status = STATUS_BUFFER_OVERFLOW;
                goto end;
            }
        } else {
            dev->namelen = 0;
            dev->max_size = dev2->devitem.total_bytes;
            entry_len = sizeof(btrfs_device) - sizeof(WCHAR);
            Status = STATUS_SUCCESS;
        }

        dev->missing = missing;
        dev->next_entry = 0;
        dev->dev_id = dev2->devitem.devid;
        dev->readonly = (Vcb->readonly || dev2->readonly) ? true : false;
        dev->device_number = dev2->disk_num;
        dev->partition_number = dev2->part_num;
        dev->size = dev2->devitem.total_bytes;

        RtlCopyMemory(dev->stats, dev2->stats, sizeof(uint64_t) * 5);

        length -= entry_len;

        le = le->Flink;
    }

end:
    ExReleaseResourceLite(&Vcb->tree_lock);

    return Status;
}

static NTSTATUS get_usage(device_extension* Vcb, void* data, ULONG length, PIRP Irp) {
    btrfs_usage* usage = (btrfs_usage*)data;
    btrfs_usage* lastbue = NULL;
    uint64_t num_devices = 0; // of lastbue. The buffer is mapped from user mode, so never read this back from it.
    NTSTATUS Status;
    LIST_ENTRY* le;

    if (length < sizeof(btrfs_usage))
        return STATUS_BUFFER_OVERFLOW;

    if (!Vcb->chunk_usage_found) {
        ExAcquireResourceExclusiveLite(&Vcb->tree_lock, true);

        if (!Vcb->chunk_usage_found)
            Status = find_chunk_usage(Vcb, Irp);
        else
            Status = STATUS_SUCCESS;

        ExReleaseResourceLite(&Vcb->tree_lock);

        if (!NT_SUCCESS(Status)) {
            ERR("find_chunk_usage returned %08lx\n", Status);
            return Status;
        }
    }

    length -= offsetof(btrfs_usage, devices);

    ExAcquireResourceSharedLite(&Vcb->chunk_lock, true);

    le = Vcb->chunks.Flink;
    while (le != &Vcb->chunks) {
        bool addnew = true;
        chunk* c = CONTAINING_RECORD(le, chunk, list_entry);
        LIST_ENTRY* le3 = Vcb->chunks.Flink;

        // every type gets one entry, when we come to its first chunk
        while (le3 != le) {
            chunk* c3 = CONTAINING_RECORD(le3, chunk, list_entry);

            if (c3->chunk_item->type == c->chunk_item->type) {
                addnew = false;
                break;
            }

            le3 = le3->Flink;
        }

        if (addnew) {
            btrfs_usage* bue;
            LIST_ENTRY* le2;
            uint64_t factor;
            ULONG entry_len;

            if (!lastbue) {
                bue = usage;
            } else {
                if (length < offsetof(btrfs_usage, devices)) {
                    Status = STATUS_BUFFER_OVERFLOW;
                    goto end;
                }

                length -= offsetof(btrfs_usage, devices);

                entry_len = offsetof(btrfs_usage, devices) + (ULONG)(num_devices * sizeof(btrfs_usage_device));

                lastbue->next_entry = entry_len;

                bue = (btrfs_usage*)((uint8_t*)lastbue + entry_len);
            }

            bue->next_entry = 0;
            bue->type = c->chunk_item->type;
            bue->size = 0;
            bue->used = 0;
            num_devices = 0;

            le2 = le;
            while (le2 != &Vcb->chunks) {
                chunk* c2 = CONTAINING_RECORD(le2, chunk, list_entry);

                if (c2->chunk_item->type == c->chunk_item->type) {
                    uint16_t i;
                    uint64_t stripesize;

                    bue->size += c2->chunk_item->length;
                    bue->used += c2->used;

                    // chunks of the same type can have different numbers of stripes, if a disk was added in
                    // between
                    if (c2->chunk_item->type & BTRFS_BLOCK_GROUP_RAID0)
                        factor = c2->chunk_item->num_stripes;
                    else if (c2->chunk_item->type & BTRFS_BLOCK_GROUP_RAID10)
                        factor = c2->chunk_item->num_stripes / c2->chunk_item->sub_stripes;
                    else if (c2->chunk_item->type & BTRFS_BLOCK_GROUP_RAID5)
                        factor = c2->chunk_item->num_stripes - 1;
                    else if (c2->chunk_item->type & BTRFS_BLOCK_GROUP_RAID6)
                        factor = c2->chunk_item->num_stripes - 2;
                    else
                        factor = 1;

                    stripesize = c2->chunk_item->length / factor;

                    for (i = 0; i < c2->chunk_item->num_stripes; i++) {
                        uint64_t j;
                        bool found = false;

                        for (j = 0; j < num_devices; j++) {
                            if (bue->devices[j].dev_id == c2->chunk_item->stripe[i].devid) {
                                bue->devices[j].alloc += stripesize;
                                found = true;
                                break;
                            }
                        }

                        if (!found) {
                            if (length < sizeof(btrfs_usage_device)) {
                                Status = STATUS_BUFFER_OVERFLOW;
                                goto end;
                            }

                            length -= sizeof(btrfs_usage_device);

                            bue->devices[num_devices].dev_id = c2->chunk_item->stripe[i].devid;
                            bue->devices[num_devices].alloc = stripesize;
                            num_devices++;
                        }
                    }
                }

                le2 = le2->Flink;
            }

            bue->num_devices = num_devices;
            lastbue = bue;
        }

        le = le->Flink;
    }

    Status = STATUS_SUCCESS;

end:
    ExReleaseResourceLite(&Vcb->chunk_lock);

    return Status;
}

static NTSTATUS is_volume_mounted(device_extension* Vcb, PIRP Irp) {
    NTSTATUS Status;
    ULONG cc;
    IO_STATUS_BLOCK iosb;
    bool verify = false;
    LIST_ENTRY* le;

    ExAcquireResourceSharedLite(&Vcb->tree_lock, true);

    le = Vcb->devices.Flink;
    while (le != &Vcb->devices) {
        device* dev = CONTAINING_RECORD(le, device, list_entry);

        if (dev->devobj && dev->removable) {
            Status = dev_ioctl(dev->devobj, IOCTL_STORAGE_CHECK_VERIFY, NULL, 0, &cc, sizeof(ULONG), false, &iosb);

            if (iosb.Information != sizeof(ULONG))
                cc = 0;

            if (Status == STATUS_VERIFY_REQUIRED || (NT_SUCCESS(Status) && cc != dev->change_count)) {
                dev->devobj->Flags |= DO_VERIFY_VOLUME;
                verify = true;
            }

            if (NT_SUCCESS(Status) && iosb.Information == sizeof(ULONG))
                dev->change_count = cc;

            if (!NT_SUCCESS(Status) || verify) {
                IoSetHardErrorOrVerifyDevice(Irp, dev->devobj);
                ExReleaseResourceLite(&Vcb->tree_lock);

                return verify ? STATUS_VERIFY_REQUIRED : Status;
            }
        }

        le = le->Flink;
    }

    ExReleaseResourceLite(&Vcb->tree_lock);

    return STATUS_SUCCESS;
}

static NTSTATUS fs_get_statistics(device_extension* Vcb, void* buffer, DWORD buflen, ULONG_PTR* retlen) {
    FILESYSTEM_STATISTICS* fss;

    // This is a single structure with totals for the volume. Windows' own filesystems return one per
    // processor, which the caller adds up. We don't return any NTFS-specific statistics after it.

    if (buflen < sizeof(FILESYSTEM_STATISTICS))
        return STATUS_BUFFER_TOO_SMALL;

    fss = buffer;
    RtlZeroMemory(fss, sizeof(FILESYSTEM_STATISTICS));

    if (Vcb && Vcb->type == VCB_TYPE_FS) {
        fss->UserFileReads = Vcb->stats.UserFileReads;
        fss->UserFileReadBytes = Vcb->stats.UserFileReadBytes;
        fss->UserDiskReads = Vcb->stats.UserDiskReads;
        fss->UserFileWrites = Vcb->stats.UserFileWrites;
        fss->UserFileWriteBytes = Vcb->stats.UserFileWriteBytes;
        fss->UserDiskWrites = Vcb->stats.UserDiskWrites;
        fss->MetaDataWrites = Vcb->stats.MetaDataWrites;
        fss->MetaDataWriteBytes = Vcb->stats.MetaDataWriteBytes;
        fss->MetaDataDiskWrites = Vcb->stats.MetaDataDiskWrites;
    }

    fss->Version = 1;
    fss->FileSystemType = FILESYSTEM_STATISTICS_TYPE_NTFS;
    fss->SizeOfCompleteStructure = sizeof(FILESYSTEM_STATISTICS);

    *retlen = sizeof(FILESYSTEM_STATISTICS);

    return STATUS_SUCCESS;
}

static NTSTATUS set_sparse(device_extension* Vcb, PFILE_OBJECT FileObject, void* data, ULONG length, PIRP Irp) {
    FILE_SET_SPARSE_BUFFER* fssb = data;
    NTSTATUS Status;
    bool set;
    fcb* fcb;
    ccb* ccb = FileObject->FsContext2;
    file_ref* fileref = ccb ? ccb->fileref : NULL;

    if (data && length < sizeof(FILE_SET_SPARSE_BUFFER))
        return STATUS_INVALID_PARAMETER;

    if (!FileObject) {
        ERR("FileObject was NULL\n");
        return STATUS_INVALID_PARAMETER;
    }

    fcb = FileObject->FsContext;

    if (!fcb) {
        ERR("FCB was NULL\n");
        return STATUS_INVALID_PARAMETER;
    }

    if (!ccb) {
        ERR("CCB was NULL\n");
        return STATUS_INVALID_PARAMETER;
    }

    if (Irp->RequestorMode == UserMode && !(ccb->access & (FILE_WRITE_ATTRIBUTES | FILE_WRITE_DATA))) {
        WARN("insufficient privileges\n");
        return STATUS_ACCESS_DENIED;
    }

    if (!fileref) {
        ERR("no fileref\n");
        return STATUS_INVALID_PARAMETER;
    }

    if (fcb->ads) {
        fileref = fileref->parent;
        fcb = fileref->fcb;
    }

    ExAcquireResourceSharedLite(&Vcb->tree_lock, true);
    ExAcquireResourceExclusiveLite(fcb->Header.Resource, true);

    Status = check_writable(fcb, Irp);
    if (!NT_SUCCESS(Status))
        goto end;

    if (fcb->type != BTRFS_FT_REG_FILE) {
        WARN("FileObject did not point to a file\n");
        Status = STATUS_INVALID_PARAMETER;
        goto end;
    }

    if (fssb)
        set = fssb->SetSparse;
    else
        set = true;

    if (set) {
        fcb->atts |= FILE_ATTRIBUTE_SPARSE_FILE;
        fcb->atts_changed = true;
    } else {
        ULONG defda;

        fcb->atts &= ~FILE_ATTRIBUTE_SPARSE_FILE;
        fcb->atts_changed = true;

        defda = get_file_attributes(Vcb, fcb->subvol, fcb->inode, fcb->type,
                                    fileref && fileref->dc && fileref->dc->name.Length >= sizeof(WCHAR) && fileref->dc->name.Buffer[0] == '.', true, Irp);

        fcb->atts_deleted = defda == fcb->atts;
    }

    mark_fcb_dirty(fcb);
    queue_notification_fcb(fileref, FILE_NOTIFY_CHANGE_ATTRIBUTES, FILE_ACTION_MODIFIED, NULL);

    Status = STATUS_SUCCESS;

end:
    ExReleaseResourceLite(fcb->Header.Resource);
    ExReleaseResourceLite(&Vcb->tree_lock);

    return Status;
}

static NTSTATUS zero_data(device_extension* Vcb, fcb* fcb, uint64_t start, uint64_t length, PIRP Irp, LIST_ENTRY* rollback) {
    NTSTATUS Status;
    bool make_inline, compress;
    uint64_t start_data, end_data;
    ULONG buf_head;
    uint8_t* data;

    make_inline = may_be_inline(fcb, fcb->inode_item.size);

    if (!make_inline)
        compress = write_fcb_compressed(fcb);

    if (make_inline) {
        start_data = 0;
        end_data = fcb->inode_item.size;
        buf_head = (ULONG)offsetof(struct btrfs_file_extent_item, disk_bytenr);
    } else if (compress) {
        start_data = start & ~(uint64_t)(COMPRESSED_EXTENT_SIZE - 1);
        end_data = min(sector_align(start + length, COMPRESSED_EXTENT_SIZE),
                       sector_align(fcb->inode_item.size, Vcb->superblock.sectorsize));
        buf_head = 0;
    } else {
        start_data = start & ~(uint64_t)(Vcb->superblock.sectorsize - 1);
        end_data = sector_align(start + length, Vcb->superblock.sectorsize);
        buf_head = 0;
    }

    data = ExAllocatePoolWithTag(PagedPool, (ULONG)(buf_head + end_data - start_data), ALLOC_TAG);
    if (!data) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(data + buf_head, (ULONG)(end_data - start_data));

    if (start > start_data || start + length < end_data) {
        Status = read_file(fcb, data + buf_head, start_data, end_data - start_data, NULL, Irp);

        if (!NT_SUCCESS(Status)) {
            ERR("read_file returned %08lx\n", Status);
            ExFreePool(data);
            return Status;
        }
    }

    RtlZeroMemory(data + buf_head + start - start_data, (ULONG)length);

    if (make_inline) {
        uint8_t compress_type;
        unsigned int inline_len;
        struct btrfs_file_extent_item* ed = (struct btrfs_file_extent_item*)data;

        Status = excise_extents(Vcb, fcb, 0, sector_align(end_data, Vcb->superblock.sectorsize), Irp, rollback);
        if (!NT_SUCCESS(Status)) {
            ERR("excise_extents returned %08lx\n", Status);
            ExFreePool(data);
            return Status;
        }

        if (write_fcb_compressed(fcb)) {
            Status = compress_inline(fcb, data + offsetof(struct btrfs_file_extent_item, disk_bytenr),
                                     end_data, &compress_type, &inline_len);
            if (!NT_SUCCESS(Status)) {
                ERR("compress_inline returned %08lx\n", Status);
                ExFreePool(data);
                return Status;
            }
        } else {
            compress_type = BTRFS_COMPRESS_NONE;
            inline_len = end_data;
        }

        ed->generation = Vcb->superblock.generation;
        ed->ram_bytes = end_data;
        ed->compression = compress_type;
        ed->encryption = 0;
        ed->other_encoding = 0;
        ed->type = BTRFS_FILE_EXTENT_INLINE;

        Status = add_extent_to_fcb(fcb, 0, ed,
                                   offsetof(struct btrfs_file_extent_item, disk_bytenr) + inline_len,
                                   false, NULL, rollback);
        if (!NT_SUCCESS(Status)) {
            ERR("add_extent_to_fcb returned %08lx\n", Status);
            ExFreePool(data);
            return Status;
        }

        ExFreePool(data);

        fcb->inode_item.nbytes += end_data;
    } else if (compress) {
        Status = write_compressed(fcb, start_data, end_data, data, Irp, rollback);

        ExFreePool(data);

        if (!NT_SUCCESS(Status)) {
            ERR("write_compressed returned %08lx\n", Status);
            return Status;
        }
    } else {
        Status = do_write_file(fcb, start_data, end_data, data, Irp, false, 0, rollback);

        ExFreePool(data);

        if (!NT_SUCCESS(Status)) {
            ERR("do_write_file returned %08lx\n", Status);
            return Status;
        }
    }

    return STATUS_SUCCESS;
}

// METHOD_NEITHER control codes give us the caller's pointers without any checks, so always use these two
// functions to access them.
static NTSTATUS copy_from_user(PIRP Irp, void* dest, const void* user, ULONG length) {
    try {
        if (Irp->RequestorMode != KernelMode)
            ProbeForRead((void*)user, length, 1);

        RtlCopyMemory(dest, user, length);
    } except (EXCEPTION_EXECUTE_HANDLER) {
        return GetExceptionCode();
    }

    return STATUS_SUCCESS;
}

static NTSTATUS copy_to_user(PIRP Irp, void* user, const void* src, ULONG length) {
    try {
        if (Irp->RequestorMode != KernelMode)
            ProbeForWrite(user, length, 1);

        RtlCopyMemory(user, src, length);
    } except (EXCEPTION_EXECUTE_HANDLER) {
        return GetExceptionCode();
    }

    return STATUS_SUCCESS;
}

// Flushes the file's cached data, so that the extents are up to date. Called with the file's lock held
// exclusively, everybody else has to use flush_cached_data.
static NTSTATUS flush_file_data(fcb* fcb) {
    IO_STATUS_BLOCK iosb;

    if (!fcb->nonpaged->segment_object.DataSectionObject)
        return STATUS_SUCCESS;

    iosb.Status = STATUS_SUCCESS;
    CcFlushCache(&fcb->nonpaged->segment_object, NULL, 0, &iosb);

    if (!NT_SUCCESS(iosb.Status))
        ERR("CcFlushCache returned %08lx\n", iosb.Status);

    return iosb.Status;
}

// Purges [start, end) of the file from the cache, which has to have been flushed. The length can exceed 32
// bits. This fails if the file is mapped, as the view would still show the old data.
static NTSTATUS purge_file_data(fcb* fcb, uint64_t start, uint64_t end) {
    if (!fcb->nonpaged->segment_object.DataSectionObject)
        return STATUS_SUCCESS;

    while (start < end) {
        ULONG length = (ULONG)min(end - start, 0x40000000);
        LARGE_INTEGER off;

        off.QuadPart = start;

        if (!CcPurgeCacheSection(&fcb->nonpaged->segment_object, &off, length, false))
            return STATUS_USER_MAPPED_FILE;

        start += length;
    }

    return STATUS_SUCCESS;
}

static NTSTATUS set_zero_data(device_extension* Vcb, PFILE_OBJECT FileObject, void* data, ULONG length, PIRP Irp) {
    FILE_ZERO_DATA_INFORMATION* fzdi = data;
    NTSTATUS Status;
    fcb* fcb;
    ccb* ccb;
    file_ref* fileref;
    LIST_ENTRY rollback, *le;
    LARGE_INTEGER time, range;
    struct btrfs_timespec now;
    uint64_t start, end, beyond;
    extent* ext;

    if (!data || length < sizeof(FILE_ZERO_DATA_INFORMATION))
        return STATUS_INVALID_PARAMETER;

    if (!FileObject) {
        ERR("FileObject was NULL\n");
        return STATUS_INVALID_PARAMETER;
    }

    if (fzdi->BeyondFinalZero.QuadPart <= fzdi->FileOffset.QuadPart) {
        WARN("BeyondFinalZero was less than or equal to FileOffset (%I64x <= %I64x)\n", fzdi->BeyondFinalZero.QuadPart, fzdi->FileOffset.QuadPart);
        return STATUS_INVALID_PARAMETER;
    }

    fcb = FileObject->FsContext;

    if (!fcb) {
        ERR("FCB was NULL\n");
        return STATUS_INVALID_PARAMETER;
    }

    ccb = FileObject->FsContext2;

    if (!ccb) {
        ERR("ccb was NULL\n");
        return STATUS_INVALID_PARAMETER;
    }

    if (Irp->RequestorMode == UserMode && !(ccb->access & FILE_WRITE_DATA)) {
        WARN("insufficient privileges\n");
        return STATUS_ACCESS_DENIED;
    }

    fileref = ccb->fileref;

    if (!fileref) {
        ERR("fileref was NULL\n");
        return STATUS_INVALID_PARAMETER;
    }

    InitializeListHead(&rollback);

    ExAcquireResourceSharedLite(&Vcb->tree_lock, true);
    ExAcquireResourceExclusiveLite(fcb->Header.Resource, true);

    Status = check_writable(fcb, Irp);
    if (!NT_SUCCESS(Status))
        goto end;

    if (!fcb->ads && fcb->type != BTRFS_FT_REG_FILE) {
        WARN("FileObject did not point to a file\n");
        Status = STATUS_INVALID_PARAMETER;
        goto end;
    }

    if (fzdi->FileOffset.QuadPart < 0) {
        Status = STATUS_INVALID_PARAMETER;
        goto end;
    }

    if (fzdi->FileOffset.QuadPart >= fcb->Header.FileSize.QuadPart) {
        Status = STATUS_SUCCESS;
        goto end;
    }

    // there's nothing to zero past the end of the file
    beyond = min(fzdi->BeyondFinalZero.QuadPart, fcb->Header.FileSize.QuadPart);

    range.QuadPart = beyond - fzdi->FileOffset.QuadPart;

    if (!FsRtlFastCheckLockForWrite(&fcb->lock, &fzdi->FileOffset, &range, 0, FileObject, PsGetCurrentProcess())) {
        Status = STATUS_FILE_LOCK_CONFLICT;
        goto end;
    }

    Status = flush_file_data(fcb);
    if (!NT_SUCCESS(Status))
        goto end;

    // do this before changing anything, as it fails if there's a mapped view
    Status = purge_file_data(fcb, fzdi->FileOffset.QuadPart, beyond);
    if (!NT_SUCCESS(Status))
        goto end;

    if (fcb->ads) {
        start = fzdi->FileOffset.QuadPart;
        end = min(beyond, fcb->adsdata.Length);

        if (start < end)
            RtlZeroMemory(&fcb->adsdata.Buffer[start], (ULONG)(end - start));

        mark_fcb_dirty(fcb);
        mark_fileref_dirty(fileref);
        note_write_time(fcb, ccb);

        if (fileref->parent) {
            mark_fcb_dirty(fileref->parent->fcb);
            queue_notification_fcb(fileref->parent, FILE_NOTIFY_CHANGE_STREAM_WRITE, FILE_ACTION_MODIFIED_STREAM,
                                   fileref->dc ? &fileref->dc->name : NULL);
        }

        Status = STATUS_SUCCESS;
        goto end;
    }

    ext = NULL;
    le = fcb->extents.Flink;
    while (le != &fcb->extents) {
        extent* ext2 = CONTAINING_RECORD(le, extent, list_entry);

        if (!ext2->ignore) {
            ext = ext2;
            break;
        }

        le = le->Flink;
    }

    if (!ext) {
        Status = STATUS_SUCCESS;
        goto end;
    }

    if (ext->extent_data.type == BTRFS_FILE_EXTENT_INLINE && !may_be_inline(fcb, fcb->inode_item.size)) {
        Status = give_proper_extents(fcb, Irp, &rollback);
        if (!NT_SUCCESS(Status)) {
            ERR("give_proper_extents returned %08lx\n", Status);
            goto end;
        }
    }

    if (fcb_is_inline(fcb)) {
        Status = zero_data(Vcb, fcb, fzdi->FileOffset.QuadPart, beyond - fzdi->FileOffset.QuadPart, Irp, &rollback);
        if (!NT_SUCCESS(Status)) {
            ERR("zero_data returned %08lx\n", Status);
            goto end;
        }
    } else {
        start = sector_align(fzdi->FileOffset.QuadPart, Vcb->superblock.sectorsize);

        if (beyond >= fcb->inode_item.size)
            end = sector_align(fcb->inode_item.size, Vcb->superblock.sectorsize);
        else
            end = (beyond >> Vcb->sector_shift) << Vcb->sector_shift;

        if (end <= start) {
            Status = zero_data(Vcb, fcb, fzdi->FileOffset.QuadPart, beyond - fzdi->FileOffset.QuadPart, Irp, &rollback);
            if (!NT_SUCCESS(Status)) {
                ERR("zero_data returned %08lx\n", Status);
                goto end;
            }
        } else {
            if (start > (uint64_t)fzdi->FileOffset.QuadPart) {
                Status = zero_data(Vcb, fcb, fzdi->FileOffset.QuadPart, start - fzdi->FileOffset.QuadPart, Irp, &rollback);
                if (!NT_SUCCESS(Status)) {
                    ERR("zero_data returned %08lx\n", Status);
                    goto end;
                }
            }

            if (end < beyond) {
                Status = zero_data(Vcb, fcb, end, beyond - end, Irp, &rollback);
                if (!NT_SUCCESS(Status)) {
                    ERR("zero_data returned %08lx\n", Status);
                    goto end;
                }
            }

            if (end > start) {
                Status = excise_extents(Vcb, fcb, start, end, Irp, &rollback);
                if (!NT_SUCCESS(Status)) {
                    ERR("excise_extents returned %08lx\n", Status);
                    goto end;
                }
            }
        }
    }

    purge_file_data(fcb, fzdi->FileOffset.QuadPart, beyond);

    KeQuerySystemTime(&time);
    win_time_to_unix(time, &now);

    fcb->inode_item.transid = Vcb->superblock.generation;
    fcb->inode_item.sequence++;

    if (!ccb->user_set_change_time)
        fcb->inode_item.ctime = now;

    if (!ccb->user_set_write_time)
        fcb->inode_item.mtime = now;

    fcb->extents_changed = true;
    fcb->inode_item_changed = true;
    mark_fcb_dirty(fcb);

    queue_notification_fcb(fileref, FILE_NOTIFY_CHANGE_LAST_WRITE, FILE_ACTION_MODIFIED, NULL);

    fcb->subvol->root_item.ctransid = Vcb->superblock.generation;
    fcb->subvol->root_item.ctime = now;

    Status = STATUS_SUCCESS;

end:
    if (!NT_SUCCESS(Status))
        do_rollback(Vcb, &rollback);
    else
        clear_rollback(&rollback);

    ExReleaseResourceLite(fcb->Header.Resource);
    ExReleaseResourceLite(&Vcb->tree_lock);

    return Status;
}

// Adds [start, end) to the ranges found so far, clipped to what was asked for.
static NTSTATUS add_range(FILE_ALLOCATED_RANGE_BUFFER* ranges, ULONG* num, ULONG max, uint64_t start, uint64_t end,
                          uint64_t from, uint64_t to) {
    start = max(start, from);
    end = min(end, to);

    if (start >= end)
        return STATUS_SUCCESS;

    if (*num > 0 && (uint64_t)(ranges[*num - 1].FileOffset.QuadPart + ranges[*num - 1].Length.QuadPart) == start) {
        ranges[*num - 1].Length.QuadPart += end - start;
        return STATUS_SUCCESS;
    }

    if (*num == max) // the caller will ask again starting from the end of the last one
        return STATUS_BUFFER_OVERFLOW;

    ranges[*num].FileOffset.QuadPart = start;
    ranges[*num].Length.QuadPart = end - start;
    (*num)++;

    return STATUS_SUCCESS;
}

static NTSTATUS query_ranges(PFILE_OBJECT FileObject, void* user_in, ULONG inbuflen, void* user_out, ULONG outbuflen,
                             ULONG_PTR* retlen, PIRP Irp) {
    NTSTATUS Status, Status2;
    fcb* fcb;
    FILE_ALLOCATED_RANGE_BUFFER query, *ranges;
    ULONG num = 0, max;
    uint64_t from, to;

    TRACE("FSCTL_QUERY_ALLOCATED_RANGES\n");

    if (!FileObject) {
        ERR("FileObject was NULL\n");
        return STATUS_INVALID_PARAMETER;
    }

    if (!user_in || inbuflen < sizeof(FILE_ALLOCATED_RANGE_BUFFER) || !user_out)
        return STATUS_INVALID_PARAMETER;

    fcb = FileObject->FsContext;

    if (!fcb) {
        ERR("FCB was NULL\n");
        return STATUS_INVALID_PARAMETER;
    }

    Status = copy_from_user(Irp, &query, user_in, sizeof(query));
    if (!NT_SUCCESS(Status))
        return Status;

    if (query.FileOffset.QuadPart < 0 || query.Length.QuadPart < 0 || query.FileOffset.QuadPart > INT64_MAX - query.Length.QuadPart)
        return STATUS_INVALID_PARAMETER;

    max = min(outbuflen, 0x100000) / sizeof(FILE_ALLOCATED_RANGE_BUFFER);
    if (max == 0)
        return STATUS_BUFFER_TOO_SMALL;

    ranges = ExAllocatePoolWithTag(PagedPool, max * sizeof(FILE_ALLOCATED_RANGE_BUFFER), ALLOC_TAG);
    if (!ranges) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    // Flush first, as data that's still in the cache has no extents yet, and would be missed by anybody
    // copying only these ranges.
    if (!fcb->ads && fcb->atts & FILE_ATTRIBUTE_SPARSE_FILE) {
        Status = flush_cached_data(fcb, 0, 0);
        if (!NT_SUCCESS(Status)) {
            ExFreePool(ranges);
            return Status;
        }
    }

    ExAcquireResourceSharedLite(fcb->Header.Resource, true);

    from = query.FileOffset.QuadPart;
    to = min(from + (uint64_t)query.Length.QuadPart, (uint64_t)fcb->Header.FileSize.QuadPart);

    // If file is not marked as sparse, claim the whole thing as an allocated range

    if (fcb->ads || !(fcb->atts & FILE_ATTRIBUTE_SPARSE_FILE))
        Status = add_range(ranges, &num, max, 0, to, from, to);
    else {
        LIST_ENTRY* le = fcb->extents.Flink;

        Status = STATUS_SUCCESS;

        while (le != &fcb->extents && Status == STATUS_SUCCESS) {
            extent* ext = CONTAINING_RECORD(le, extent, list_entry);

            if (!ext->ignore) {
                if (ext->extent_data.type == BTRFS_FILE_EXTENT_INLINE)
                    Status = add_range(ranges, &num, max, ext->offset, ext->offset + ext->extent_data.ram_bytes, from, to);
                else if (ext->extent_data.disk_num_bytes != 0) // otherwise it's an explicit hole
                    Status = add_range(ranges, &num, max, ext->offset, ext->offset + ext->extent_data.num_bytes, from, to);
            }

            le = le->Flink;
        }
    }

    ExReleaseResourceLite(fcb->Header.Resource);

    Status2 = copy_to_user(Irp, user_out, ranges, num * sizeof(FILE_ALLOCATED_RANGE_BUFFER));
    if (NT_SUCCESS(Status2))
        *retlen = num * sizeof(FILE_ALLOCATED_RANGE_BUFFER);
    else
        Status = Status2;

    ExFreePool(ranges);

    return Status;
}

static NTSTATUS get_object_id(PFILE_OBJECT FileObject, FILE_OBJECTID_BUFFER* buf, ULONG buflen, ULONG_PTR* retlen) {
    fcb* fcb;

    TRACE("(%p, %p, %lx, %p)\n", FileObject, buf, buflen, retlen);

    if (!FileObject) {
        ERR("FileObject was NULL\n");
        return STATUS_INVALID_PARAMETER;
    }

    if (!buf || buflen < sizeof(FILE_OBJECTID_BUFFER))
        return STATUS_INVALID_PARAMETER;

    fcb = FileObject->FsContext;

    if (!fcb) {
        ERR("FCB was NULL\n");
        return STATUS_INVALID_PARAMETER;
    }

    if (fcb == fcb->Vcb->volume_fcb)
        return STATUS_INVALID_PARAMETER;

    ExAcquireResourceSharedLite(fcb->Header.Resource, true);

    RtlCopyMemory(&buf->ObjectId[0], &fcb->inode, sizeof(uint64_t));
    RtlCopyMemory(&buf->ObjectId[sizeof(uint64_t)], &fcb->subvol->id, sizeof(uint64_t));

    ExReleaseResourceLite(fcb->Header.Resource);

    RtlZeroMemory(&buf->ExtendedInfo, sizeof(buf->ExtendedInfo));

    *retlen = sizeof(FILE_OBJECTID_BUFFER);

    return STATUS_SUCCESS;
}

// Flushes the cached data of all files, and returns the first error.
//
// If the disk doesn't accept anything any more, the pages stay dirty and this fails every time. The volume
// then could never be locked, formatted or removed. So with tell_once, a file's error is only returned the
// first time, unless somebody has written to the file since.
NTSTATUS flush_fcb_caches(device_extension* Vcb, bool tell_once) {
    NTSTATUS Status = STATUS_SUCCESS;
    LIST_ENTRY* le;

    le = Vcb->all_fcbs.Flink;
    while (le != &Vcb->all_fcbs) {
        struct _fcb* fcb = CONTAINING_RECORD(le, struct _fcb, list_entry_all);

        if (fcb->type != BTRFS_FT_DIR && !fcb->deleted) {
            NTSTATUS Status2 = flush_cached_data(fcb, 0, 0);

            if (!NT_SUCCESS(Status2)) {
                ERR("inode %I64x: flush_cached_data returned %08lx\n", fcb->inode, Status2);

                if (NT_SUCCESS(Status) && !(tell_once && fcb->loss_told))
                    Status = Status2;

                if (tell_once)
                    fcb->loss_told = true;
            } else
                fcb->loss_told = false;
        }

        le = le->Flink;
    }

    return Status;
}

// For disks with the quick removal policy, flushes everything written to files since the last time (see
// write_promptly). Called by the flush thread before it commits.
void write_unwritten(device_extension* Vcb) {
    LIST_ENTRY* le;
    ULONG count, num;
    struct _fcb** fcbs;

    do {
        ULONG i;

        count = num = 0;
        fcbs = NULL;

        ExAcquireResourceSharedLite(&Vcb->tree_lock, true);
        acquire_fcb_lock_shared(Vcb);

        for (le = Vcb->all_fcbs.Flink; le != &Vcb->all_fcbs; le = le->Flink) {
            if (CONTAINING_RECORD(le, struct _fcb, list_entry_all)->unwritten.length != 0)
                count++;
        }

        if (count > 0) {
            count = min(count, 1024);
            fcbs = ExAllocatePoolWithTag(NonPagedPool, count * sizeof(struct _fcb*), ALLOC_TAG);

            if (!fcbs)
                ERR("out of memory\n"); // do it next time
        }

        if (fcbs) {
            for (le = Vcb->all_fcbs.Flink; le != &Vcb->all_fcbs && num < count; le = le->Flink) {
                struct _fcb* fcb = CONTAINING_RECORD(le, struct _fcb, list_entry_all);

                if (fcb->unwritten.length != 0) {
                    InterlockedIncrement(&fcb->refcount);
                    fcbs[num] = fcb;
                    num++;
                }
            }
        }

        release_fcb_lock(Vcb);
        ExReleaseResourceLite(&Vcb->tree_lock);

        for (i = 0; i < num; i++) {
            NTSTATUS Status = STATUS_SUCCESS;

            ExAcquireFastMutex(fcbs[i]->Header.FastMutex);
            fcbs[i]->unwritten.length = 0;
            ExReleaseFastMutex(fcbs[i]->Header.FastMutex);

            if (!fcbs[i]->deleted)
                Status = flush_cached_data(fcbs[i], 0, 0);

            // the data is still in the cache, and anybody flushing the file will get the error
            if (!NT_SUCCESS(Status))
                WARN("inode %I64x: flush_cached_data returned %08lx\n", fcbs[i]->inode, Status);

            free_fcb(fcbs[i]);
        }

        if (fcbs)
            ExFreePool(fcbs);
    } while (num == 1024);
}

// The cache manager still counts pages as dirty after CcPurgeCacheSection has discarded them, and keeps the file
// object until the lazy writer has gone through every file. With thousands of files this can take minutes. So flush
// the pages first, without writing anything to the disk. For files that nobody has open and whose data is no longer
// needed. Called with the file's lock held exclusively.
static void forget_cached_data(fcb* fcb) {
    IO_STATUS_BLOCK iosb;

    fcb->discard_writes = true;

    CcFlushCache(&fcb->nonpaged->segment_object, NULL, 0, &iosb);

    if (!NT_SUCCESS(iosb.Status))
        WARN("inode %I64x: CcFlushCache returned %08lx\n", fcb->inode, iosb.Status);
}

// Closes all files of a volume that's going away. When the last handle to a file is closed, the memory
// manager keeps its data section for as long as it wants, along with the file object that the cache was set
// up with. This keeps the volume, its device and the device it was mounted on alive, so that for instance a
// WinLUKS volume could never be closed. So do what other filesystems do when dismounting, and purge every
// file's cache and close its sections. Files that are mapped have to stay. The volume has to be marked as
// removing or locked, and the caller has to hold a reference to it, so that a close from here can't free it.
void purge_fcb_caches(device_extension* Vcb) {
    LIST_ENTRY* le;
    ULONG count = 0, i;
    struct _fcb** fcbs;

    ExAcquireResourceSharedLite(&Vcb->tree_lock, true);
    acquire_fcb_lock_shared(Vcb);

    for (le = Vcb->all_fcbs.Flink; le != &Vcb->all_fcbs; le = le->Flink) {
        struct _fcb* fcb = CONTAINING_RECORD(le, struct _fcb, list_entry_all);

        if (fcb->nonpaged->segment_object.DataSectionObject || fcb->nonpaged->segment_object.ImageSectionObject)
            count++;
    }

    fcbs = count > 0 ? ExAllocatePoolWithTag(NonPagedPool, count * sizeof(struct _fcb*), ALLOC_TAG) : NULL;

    if (count > 0 && !fcbs)
        ERR("out of memory\n");

    i = 0;

    if (fcbs) {
        for (le = Vcb->all_fcbs.Flink; le != &Vcb->all_fcbs && i < count; le = le->Flink) {
            struct _fcb* fcb = CONTAINING_RECORD(le, struct _fcb, list_entry_all);

            if (fcb->nonpaged->segment_object.DataSectionObject || fcb->nonpaged->segment_object.ImageSectionObject) {
                InterlockedIncrement(&fcb->refcount);
                fcbs[i] = fcb;
                i++;
            }
        }
    }

    release_fcb_lock(Vcb);
    ExReleaseResourceLite(&Vcb->tree_lock);

    count = i;

    // Hold each file exclusively as if writing to it, as readers such as FsRtlCopyRead use the cache maps
    // we're tearing down. This also excludes paging writes, as the lazy writer and the modified page writer
    // take the same resource. Any close this causes doesn't take the file's locks.
    //
    // Take tree_lock first, in the same order as the lazy writer. Setting a file's size calls CcSetFileSizes
    // while holding only tree_lock, and the page that this zeroes is read in under the file's resource.
    // Without tree_lock the purge could wait for that view while its read waited for the purge, so that a
    // dismount and a SetEndOfFile deadlocked.
    for (i = 0; i < count; i++) {
        ExAcquireResourceExclusiveLite(&Vcb->tree_lock, true);
        ExAcquireResourceExclusiveLite(fcbs[i]->Header.Resource, true);

        if (fcbs[i]->open_count == 0 && (fcbs[i]->deleted || Vcb->removing))
            forget_cached_data(fcbs[i]);

        CcPurgeCacheSection(&fcbs[i]->nonpaged->segment_object, NULL, 0, true);
        MmForceSectionClosed(&fcbs[i]->nonpaged->segment_object, true);
        ExReleaseResourceLite(fcbs[i]->Header.Resource);
        ExReleaseResourceLite(&Vcb->tree_lock);

        free_fcb(fcbs[i]);
    }

    if (fcbs)
        ExFreePool(fcbs);
}

// Writes everything to the disk before the volume is locked, or before its disk is removed. This also fails if
// any data couldn't be written. The programs have already been told that it was, and Windows drops it after the
// first attempt. So this is the last chance to tell somebody, for instance whoever wants to remove the disk. They
// can then try again. Called with tree_lock held exclusively.
NTSTATUS write_before_removal(device_extension* Vcb, PIRP Irp) {
    NTSTATUS Status, flush_status;

    flush_status = flush_fcb_caches(Vcb, true);

    if (Vcb->need_write && !Vcb->readonly)
        Status = do_write(Vcb, Irp);
    else
        Status = STATUS_SUCCESS;

    free_trees(Vcb);

    return NT_SUCCESS(Status) ? flush_status : Status;
}

static NTSTATUS lock_volume(device_extension* Vcb, PIRP Irp) {
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS Status;
    KIRQL irql;

    TRACE("FSCTL_LOCK_VOLUME\n");

    if (Vcb->scrub.thread) {
        WARN("cannot lock while scrub running\n");
        return STATUS_DEVICE_NOT_READY;
    }

    if (Vcb->balance.thread) {
        WARN("cannot lock while balance running\n");
        return STATUS_DEVICE_NOT_READY;
    }

    if (Vcb->locked) // only one at a time
        return Vcb->locked_fileobj == IrpSp->FileObject ? STATUS_SUCCESS : STATUS_ACCESS_DENIED;

    TRACE("locking volume\n");

    FsRtlNotifyVolumeEvent(IrpSp->FileObject, FSRTL_VOLUME_LOCK);

    // an open holds tree_lock from checking Vcb->locked until it's counted
    ExAcquireResourceExclusiveLite(&Vcb->tree_lock, true);

    ExAcquireResourceExclusiveLite(&Vcb->fileref_lock, true);

    if (has_open_files(Vcb) || Vcb->volume_fcb->open_count > 1) {
        ExReleaseResourceLite(&Vcb->fileref_lock);
        Status = STATUS_ACCESS_DENIED;
        goto end;
    }

    ExReleaseResourceLite(&Vcb->fileref_lock);

    IoAcquireVpbSpinLock(&irql);

    if (Vcb->Vpb->Flags & VPB_LOCKED) {
        IoReleaseVpbSpinLock(irql);
        Status = STATUS_ACCESS_DENIED;
        goto end;
    }

    Vcb->Vpb->Flags |= VPB_LOCKED;
    Vcb->locked = true;
    Vcb->locked_fileobj = IrpSp->FileObject;
    Vcb->lock_paused_balance = false;

    IoReleaseVpbSpinLock(irql);

    if (Vcb->balance.thread && KeReadStateEvent(&Vcb->balance.event)) { // might have been started in the meantime
        KeClearEvent(&Vcb->balance.event);
        Vcb->lock_paused_balance = true;
    }

    Status = write_before_removal(Vcb, Irp);

    if (!NT_SUCCESS(Status)) {
        ERR("write_before_removal returned %08lx\n", Status);
        do_unlock_volume(Vcb);
    }

end:
    ExReleaseResourceLite(&Vcb->tree_lock);

    if (!NT_SUCCESS(Status))
        FsRtlNotifyVolumeEvent(IrpSp->FileObject, FSRTL_VOLUME_LOCK_FAILED);
    else {
        purge_fcb_caches(Vcb); // whoever has locked the volume might write to it directly, so don't keep any older data cached
        finish_volume(Vcb);
    }

    return Status;
}

void do_unlock_volume(device_extension* Vcb) {
    KIRQL irql;

    IoAcquireVpbSpinLock(&irql);

    Vcb->locked = false;
    Vcb->Vpb->Flags &= ~VPB_LOCKED;
    Vcb->locked_fileobj = NULL;

    IoReleaseVpbSpinLock(irql);

    if (Vcb->lock_paused_balance)
        KeSetEvent(&Vcb->balance.event, 0, false);
}

static NTSTATUS unlock_volume(device_extension* Vcb, PIRP Irp) {
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);

    TRACE("FSCTL_UNLOCK_VOLUME\n");

    if (!Vcb->locked || IrpSp->FileObject != Vcb->locked_fileobj)
        return STATUS_NOT_LOCKED;

    TRACE("unlocking volume\n");

    do_unlock_volume(Vcb);

    FsRtlNotifyVolumeEvent(IrpSp->FileObject, FSRTL_VOLUME_UNLOCK);

    return STATUS_SUCCESS;
}

static void lock_tree_for_dismount(device_extension* Vcb);

static NTSTATUS invalidate_volumes(PIRP Irp) {
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    LUID TcbPrivilege = {SE_TCB_PRIVILEGE, 0};
    NTSTATUS Status;
    HANDLE h;
    PFILE_OBJECT fileobj;
    PDEVICE_OBJECT devobj;
    device_extension* Vcb;

    TRACE("FSCTL_INVALIDATE_VOLUMES\n");

    if (!SeSinglePrivilegeCheck(TcbPrivilege, Irp->RequestorMode))
        return STATUS_PRIVILEGE_NOT_HELD;

#if defined(_WIN64)
    if (IoIs32bitProcess(Irp)) {
        if (IrpSp->Parameters.FileSystemControl.InputBufferLength != sizeof(uint32_t))
            return STATUS_INVALID_PARAMETER;

        h = (HANDLE)LongToHandle((*(uint32_t*)Irp->AssociatedIrp.SystemBuffer));
    } else {
#endif
        if (IrpSp->Parameters.FileSystemControl.InputBufferLength != sizeof(HANDLE))
            return STATUS_INVALID_PARAMETER;

        h = *(PHANDLE)Irp->AssociatedIrp.SystemBuffer;
#if defined(_WIN64)
    }
#endif

    Status = ObReferenceObjectByHandle(h, 0, file_object_type, Irp->RequestorMode, (void**)&fileobj, NULL);

    if (!NT_SUCCESS(Status)) {
        ERR("ObReferenceObjectByHandle returned %08lx\n", Status);
        return Status;
    }

    devobj = fileobj->DeviceObject;

    Vcb = next_volume(NULL);

    while (Vcb && Vcb->Vpb->RealDevice != devobj) {
        Vcb = next_volume(Vcb);
    }

    if (Vcb && Vcb->Vpb == devobj->Vpb) { // otherwise its device already has another VPB
        KIRQL irql;
        PVPB newvpb;
        bool free_newvpb = false;

        newvpb = ExAllocatePoolWithTag(NonPagedPool, sizeof(VPB), ALLOC_TAG);
        if (!newvpb) {
            ERR("out of memory\n");
            Status = STATUS_INSUFFICIENT_RESOURCES;
            goto end;
        }

        RtlZeroMemory(newvpb, sizeof(VPB));

        finish_volume(Vcb);
        lock_tree_for_dismount(Vcb);

        Vcb->removing = true;

        ExReleaseResourceLite(&Vcb->tree_lock);

        CcWaitForCurrentLazyWriterActivity();

        ExAcquireResourceExclusiveLite(&Vcb->tree_lock, true);

        flush_fcb_caches(Vcb, false);

        if (Vcb->need_write && !Vcb->readonly)
            Status = do_write(Vcb, Irp);
        else
            Status = STATUS_SUCCESS;

        free_trees(Vcb);

        if (!NT_SUCCESS(Status)) {
            ERR("do_write returned %08lx\n", Status);
            leave_volume_device(Vcb);
            ExReleaseResourceLite(&Vcb->tree_lock);
            ExFreePool(newvpb);
            goto end;
        }

        flush_fcb_caches(Vcb, false);

        leave_volume_device(Vcb);
        ExReleaseResourceLite(&Vcb->tree_lock);

        IoAcquireVpbSpinLock(&irql);

        if (devobj->Vpb->Flags & VPB_MOUNTED) {
            newvpb->Type = IO_TYPE_VPB;
            newvpb->Size = sizeof(VPB);
            newvpb->RealDevice = devobj;
            newvpb->Flags = devobj->Vpb->Flags & VPB_REMOVE_PENDING;

            devobj->Vpb = newvpb;
        } else
            free_newvpb = true;

        IoReleaseVpbSpinLock(irql);

        if (free_newvpb)
            ExFreePool(newvpb);

        purge_fcb_caches(Vcb); // see dismount_volume
    }

    Status = STATUS_SUCCESS;

end:
    if (Vcb)
        release_volume(Vcb); // frees the volume unless there are open files

    ObDereferenceObject(fileobj); // this has kept devobj alive until now

    return Status;
}

static NTSTATUS is_volume_dirty(device_extension* Vcb, PIRP Irp) {
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    ULONG* volstate;

    if (Irp->AssociatedIrp.SystemBuffer) {
        volstate = Irp->AssociatedIrp.SystemBuffer;
    } else if (Irp->MdlAddress != NULL) {
        volstate = MmGetSystemAddressForMdlSafe(Irp->MdlAddress, LowPagePriority);

        if (!volstate)
            return STATUS_INSUFFICIENT_RESOURCES;
    } else
        return STATUS_INVALID_USER_BUFFER;

    if (IrpSp->Parameters.FileSystemControl.OutputBufferLength < sizeof(ULONG))
        return STATUS_INVALID_PARAMETER;

    *volstate = 0;

    if (IrpSp->FileObject->FsContext != Vcb->volume_fcb)
        return STATUS_INVALID_PARAMETER;

    Irp->IoStatus.Information = sizeof(ULONG);

    return STATUS_SUCCESS;
}

static NTSTATUS get_compression(PIRP Irp) {
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    USHORT* compression;

    TRACE("FSCTL_GET_COMPRESSION\n");

    if (Irp->AssociatedIrp.SystemBuffer) {
        compression = Irp->AssociatedIrp.SystemBuffer;
    } else if (Irp->MdlAddress != NULL) {
        compression = MmGetSystemAddressForMdlSafe(Irp->MdlAddress, LowPagePriority);

        if (!compression)
            return STATUS_INSUFFICIENT_RESOURCES;
    } else
        return STATUS_INVALID_USER_BUFFER;

    if (IrpSp->Parameters.FileSystemControl.OutputBufferLength < sizeof(USHORT))
        return STATUS_INVALID_PARAMETER;

    *compression = COMPRESSION_FORMAT_NONE;

    Irp->IoStatus.Information = sizeof(USHORT);

    return STATUS_SUCCESS;
}

static NTSTATUS set_compression(PIRP Irp) {
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    USHORT* compression;

    TRACE("FSCTL_SET_COMPRESSION\n");

    if (IrpSp->Parameters.FileSystemControl.InputBufferLength < sizeof(USHORT))
        return STATUS_INVALID_PARAMETER;

    compression = Irp->AssociatedIrp.SystemBuffer;

    if (*compression != COMPRESSION_FORMAT_NONE)
        return STATUS_INVALID_PARAMETER;

    return STATUS_SUCCESS;
}

_Requires_exclusive_lock_held_(Vcb->tree_lock)
static void update_volumes(device_extension* Vcb) {
    LIST_ENTRY* le;
    volume_device_extension* vde = Vcb->vde;
    pdo_device_extension* pdode = vde->pdode;

    // don't wait for this, see hold_mounted_volume
    if (!ExAcquireResourceExclusiveLite(&pdode->child_lock, false))
        return;

    le = pdode->children.Flink;
    while (le != &pdode->children) {
        volume_child* vc = CONTAINING_RECORD(le, volume_child, list_entry);

        vc->generation = Vcb->superblock.generation - 1;

        le = le->Flink;
    }

    ExReleaseResourceLite(&pdode->child_lock);
}

// Acquires tree_lock exclusively with no balance, scrub or send running. These would otherwise carry on for
// as long as somebody has a file open. After a dismount the device can be mounted again or formatted, so a
// balance or scrub would write to a volume that isn't ours, and a send would read the wrong data. The caller
// has to set Vcb->removing before releasing the lock, so that none of these can be started again.
_Acquires_exclusive_lock_(Vcb->tree_lock)
static void lock_tree_for_dismount(device_extension* Vcb) {
    while (true) {
        ExAcquireResourceExclusiveLite(&Vcb->tree_lock, true);

        if (!Vcb->balance.thread && !Vcb->scrub.thread && Vcb->running_sends == 0)
            return;

        ExReleaseResourceLite(&Vcb->tree_lock);

        stop_balance_and_scrub(Vcb);
        cancel_sends(Vcb);
    }
}

// Finishes a dismount. Called with tree_lock held exclusively, and releases it. The volume detaches from its
// device, and is freed when its last file is closed.
static void let_go_of_volume(device_extension* Vcb, bool shutdown) {
    bool open_files;

    free_trees(Vcb);

    open_files = Vcb->open_files > 0;

    // hold a reference so that a close can't free the volume before we're finished
    InterlockedIncrement(&Vcb->open_files);

    Vcb->removing = true;

    if (Vcb->vde) {
        update_volumes(Vcb);
        leave_volume_device(Vcb);
    }

    ExReleaseResourceLite(&Vcb->tree_lock);

    // If there are still open files this volume stays until they're closed, but it no longer accepts
    // requests. Give the device a new VPB, as invalidate_volumes does, so that the next open mounts the
    // volume again. Otherwise the volume would be inaccessible for as long as anybody such as Explorer or a
    // virus scanner had a file open. The old VPB gets freed by uninit.
    if (open_files && !shutdown) {
        PDEVICE_OBJECT devobj = Vcb->Vpb->RealDevice;
        PVPB newvpb = ExAllocatePoolWithTag(NonPagedPool, sizeof(VPB), ALLOC_TAG);
        KIRQL irql;

        if (!newvpb)
            ERR("out of memory\n");
        else {
            bool swapped = false;

            RtlZeroMemory(newvpb, sizeof(VPB));

            IoAcquireVpbSpinLock(&irql);

            if (devobj->Vpb == Vcb->Vpb && devobj->Vpb->Flags & VPB_MOUNTED) {
                newvpb->Type = IO_TYPE_VPB;
                newvpb->Size = sizeof(VPB);
                newvpb->RealDevice = devobj;
                newvpb->Flags = devobj->Vpb->Flags & VPB_REMOVE_PENDING;

                devobj->Vpb = newvpb;
                swapped = true;
            }

            IoReleaseVpbSpinLock(irql);

            if (!swapped)
                ExFreePool(newvpb);
        }
    }

    if (!shutdown)
        purge_fcb_caches(Vcb);

    release_volume(Vcb);
}

NTSTATUS dismount_volume(device_extension* Vcb, bool shutdown, PIRP Irp) {
    NTSTATUS Status;

    TRACE("FSCTL_DISMOUNT_VOLUME\n");

    if (!(Vcb->Vpb->Flags & VPB_MOUNTED))
        return STATUS_SUCCESS;

    if (!shutdown) {
        if (Vcb->disallow_dismount || Vcb->page_file_count != 0) {
            WARN("attempting to dismount boot volume or one containing a pagefile\n");
            return STATUS_ACCESS_DENIED;
        }

        Status = FsRtlNotifyVolumeEvent(Vcb->root_file, FSRTL_VOLUME_DISMOUNT);
        if (!NT_SUCCESS(Status)) {
            WARN("FsRtlNotifyVolumeEvent returned %08lx\n", Status);
        }
    }

    if (shutdown) // the volume won't be mounted again, and the balance will resume on the next boot
        ExAcquireResourceExclusiveLite(&Vcb->tree_lock, true);
    else {
        if (!Vcb->locked)
            finish_volume(Vcb);

        lock_tree_for_dismount(Vcb);
    }

    // If the volume is already being removed, it has either been flushed by a dismount or lost its disk. So
    // there's nothing to write, and maybe nowhere to write it to, for instance at shutdown.
    if (!Vcb->locked && !Vcb->removing) {
        flush_fcb_caches(Vcb, false);

        if (Vcb->need_write && !Vcb->readonly) {
            Status = do_write(Vcb, Irp);

            if (!NT_SUCCESS(Status))
                ERR("do_write returned %08lx\n", Status);
        }
    }

    let_go_of_volume(Vcb, shutdown);

    return STATUS_SUCCESS;
}

// Called when the volume's only disk is gone for good, i.e. the device no longer exists, rather than its
// medium having been removed. Cleans up as a dismount would, without trying to write. The disk's driver can't
// dismount us any more, as opening the volume to do so fails. Without this the volume stayed mounted on a
// deleted device until a restart, which kept the device and its driver loaded.
void volume_lost(device_extension* Vcb) {
    if (!(Vcb->Vpb->Flags & VPB_MOUNTED))
        return;

    ExAcquireResourceExclusiveLite(&Vcb->tree_lock, true);

    if (Vcb->removing) {
        ExReleaseResourceLite(&Vcb->tree_lock);
        return;
    }

    let_go_of_volume(Vcb, false);
}

static NTSTATUS is_device_part_of_mounted_btrfs_raid(PDEVICE_OBJECT devobj, PFILE_OBJECT fileobj) {
    NTSTATUS Status;
    ULONG to_read;
    struct btrfs_super_block* sb;
    uint8_t fsuuid[BTRFS_UUID_SIZE], devuuid[BTRFS_UUID_SIZE];
    device_extension* Vcb;

    to_read = devobj->SectorSize == 0 ? sizeof(struct btrfs_super_block) : (ULONG)sector_align(sizeof(struct btrfs_super_block), devobj->SectorSize);

    sb = ExAllocatePoolWithTag(PagedPool, to_read, ALLOC_TAG);
    if (!sb) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    Status = sync_read_phys(devobj, fileobj, superblock_addrs[0], to_read, (uint8_t*)sb, true);
    if (!NT_SUCCESS(Status)) {
        ERR("sync_read_phys returned %08lx\n", Status);
        ExFreePool(sb);
        return Status;
    }

    if (sb->magic != BTRFS_MAGIC) {
        TRACE("device is not Btrfs\n");
        ExFreePool(sb);
        return STATUS_SUCCESS;
    }

    if (!check_superblock_checksum(sb)) {
        TRACE("device has Btrfs magic, but invalid superblock checksum\n");
        ExFreePool(sb);
        return STATUS_SUCCESS;
    }

    memcpy(fsuuid, sb->fsid, BTRFS_UUID_SIZE);
    memcpy(devuuid, sb->dev_item.uuid, BTRFS_UUID_SIZE);

    ExFreePool(sb);

    Status = STATUS_SUCCESS;

    for (Vcb = next_volume(NULL); Vcb; Vcb = next_volume(Vcb)) {
        if (!Vcb->removing && RtlCompareMemory(&Vcb->superblock.fsid, &fsuuid, BTRFS_UUID_SIZE) == BTRFS_UUID_SIZE) {
            ExAcquireResourceSharedLite(&Vcb->tree_lock, true);

            if (Vcb->superblock.num_devices > 1) {
                LIST_ENTRY* le;

                le = Vcb->devices.Flink;
                while (le != &Vcb->devices) {
                    device* dev = CONTAINING_RECORD(le, device, list_entry);

                    if (RtlCompareMemory(&dev->devitem.uuid, &devuuid, BTRFS_UUID_SIZE) == BTRFS_UUID_SIZE) {
                        Status = STATUS_DEVICE_NOT_READY;
                        break;
                    }

                    le = le->Flink;
                }
            }

            ExReleaseResourceLite(&Vcb->tree_lock);
            release_volume(Vcb);
            break;
        }
    }

    return Status;
}

void trim_whole_device(device* dev) {
    DEVICE_MANAGE_DATA_SET_ATTRIBUTES dmdsa;
    NTSTATUS Status;

    // FIXME - avoid "bootloader area"??

    dmdsa.Size = sizeof(DEVICE_MANAGE_DATA_SET_ATTRIBUTES);
    dmdsa.Action = DeviceDsmAction_Trim;
    dmdsa.Flags = DEVICE_DSM_FLAG_ENTIRE_DATA_SET_RANGE | DEVICE_DSM_FLAG_TRIM_NOT_FS_ALLOCATED;
    dmdsa.ParameterBlockOffset = 0;
    dmdsa.ParameterBlockLength = 0;
    dmdsa.DataSetRangesOffset = 0;
    dmdsa.DataSetRangesLength = 0;

    Status = dev_ioctl(dev->devobj, IOCTL_STORAGE_MANAGE_DATA_SET_ATTRIBUTES, &dmdsa, sizeof(DEVICE_MANAGE_DATA_SET_ATTRIBUTES), NULL, 0, true, NULL);
    if (!NT_SUCCESS(Status))
        WARN("IOCTL_STORAGE_MANAGE_DATA_SET_ATTRIBUTES returned %08lx\n", Status);
}

static NTSTATUS add_device(device_extension* Vcb, PIRP Irp, KPROCESSOR_MODE processor_mode) {
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS Status;
    PFILE_OBJECT fileobj, mountmgrfo;
    PDEVICE_OBJECT DeviceObject;
    HANDLE h;
    LIST_ENTRY* le;
    device* dev = NULL;
    struct btrfs_dev_item* di;
    uint64_t dev_id, size;
    uint8_t* mb;
    uint64_t* stats;
    UNICODE_STRING mmdevpath, pnp_name, pnp_name2;
    volume_child* vc;
    PDEVICE_OBJECT mountmgr;
    struct btrfs_key searchkey;
    traverse_ptr tp;
    STORAGE_DEVICE_NUMBER sdn;
    volume_device_extension* vde;
    pdo_device_extension* pdode = NULL;
    const GUID* pnp_guid;
    GET_LENGTH_INFORMATION gli;

    pnp_name.Buffer = NULL;

    if (!SeSinglePrivilegeCheck(RtlConvertLongToLuid(SE_MANAGE_VOLUME_PRIVILEGE), processor_mode))
        return STATUS_PRIVILEGE_NOT_HELD;

    if (Vcb->direct_mount || !Vcb->vde) {
        WARN("not allowing second device to be added to direct-mount device\n");
        return STATUS_NOT_SUPPORTED;
    }

    if (Vcb->readonly) // FIXME - handle adding R/W device to seeding device
        return STATUS_MEDIA_WRITE_PROTECTED;

#if defined(_WIN64)
    if (IoIs32bitProcess(Irp)) {
        if (IrpSp->Parameters.FileSystemControl.InputBufferLength != sizeof(uint32_t))
            return STATUS_INVALID_PARAMETER;

        h = (HANDLE)LongToHandle((*(uint32_t*)Irp->AssociatedIrp.SystemBuffer));
    } else {
#endif
        if (IrpSp->Parameters.FileSystemControl.InputBufferLength != sizeof(HANDLE))
            return STATUS_INVALID_PARAMETER;

        h = *(PHANDLE)Irp->AssociatedIrp.SystemBuffer;
#if defined(_WIN64)
    }
#endif

    Status = ObReferenceObjectByHandle(h, 0, file_object_type, Irp->RequestorMode, (void**)&fileobj, NULL);

    if (!NT_SUCCESS(Status)) {
        ERR("ObReferenceObjectByHandle returned %08lx\n", Status);
        return Status;
    }

    DeviceObject = fileobj->DeviceObject;

    Status = get_device_pnp_name(DeviceObject, &pnp_name, &pnp_guid);
    if (!NT_SUCCESS(Status)) {
        ERR("get_device_pnp_name returned %08lx\n", Status);
        goto end2;
    }

    // If this is a disk, we have been handed the PDO, so need to go up to find something we can use
    if (RtlCompareMemory(pnp_guid, &GUID_DEVINTERFACE_DISK, sizeof(GUID)) == sizeof(GUID) && DeviceObject->AttachedDevice)
        DeviceObject = DeviceObject->AttachedDevice;

    Status = dev_ioctl(DeviceObject, IOCTL_DISK_IS_WRITABLE, NULL, 0, NULL, 0, true, NULL);
    if (!NT_SUCCESS(Status)) {
        ERR("IOCTL_DISK_IS_WRITABLE returned %08lx\n", Status);
        goto end2;
    }

    Status = is_device_part_of_mounted_btrfs_raid(DeviceObject, fileobj);
    if (!NT_SUCCESS(Status)) {
        ERR("is_device_part_of_mounted_btrfs_raid returned %08lx\n", Status);
        goto end2;
    }

    // if disk, check it has no partitions
    if (RtlCompareMemory(pnp_guid, &GUID_DEVINTERFACE_DISK, sizeof(GUID)) == sizeof(GUID)) {
        ULONG dlisize;
        DRIVE_LAYOUT_INFORMATION_EX* dli = NULL;

        dlisize = 0;

        do {
            dlisize += 1024;

            if (dli)
                ExFreePool(dli);

            dli = ExAllocatePoolWithTag(PagedPool, dlisize, ALLOC_TAG);
            if (!dli) {
                ERR("out of memory\n");
                Status = STATUS_INSUFFICIENT_RESOURCES;
                goto end2;
            }

            Status = dev_ioctl(DeviceObject, IOCTL_DISK_GET_DRIVE_LAYOUT_EX, NULL, 0, dli, dlisize, true, NULL);
        } while (Status == STATUS_BUFFER_TOO_SMALL);

        if (NT_SUCCESS(Status) && dli->PartitionCount > 0) {
            ExFreePool(dli);
            ERR("not adding disk which has partitions\n");
            Status = STATUS_DEVICE_NOT_READY;
            goto end2;
        }

        ExFreePool(dli);
    }

    Status = dev_ioctl(DeviceObject, IOCTL_STORAGE_GET_DEVICE_NUMBER, NULL, 0,
                       &sdn, sizeof(STORAGE_DEVICE_NUMBER), true, NULL);
    if (NT_SUCCESS(Status)) {
        if (sdn.DeviceType != FILE_DEVICE_DISK) { // FIXME - accept floppies and CDs?
            WARN("device was not disk\n");
            Status = STATUS_INVALID_PARAMETER;
            goto end2;
        }
    } else {
        sdn.DeviceNumber = 0xffffffff;
        sdn.PartitionNumber = 0xffffffff;
    }

    Status = dev_ioctl(DeviceObject, IOCTL_DISK_GET_LENGTH_INFO, NULL, 0,
                        &gli, sizeof(gli), true, NULL);
    if (!NT_SUCCESS(Status)) {
        ERR("error reading length information: %08lx\n", Status);
        goto end2;
    }

    size = gli.Length.QuadPart & ~(uint64_t)(Vcb->superblock.sectorsize - 1); // as Linux does

    if (size < 0x100000) {
        ERR("device was not large enough to hold FS (%I64x bytes, need at least 1 MB)\n", size);
        Status = STATUS_INTERNAL_ERROR;
        goto end2;
    }

    volume_removal(&pnp_name);

    ExAcquireResourceExclusiveLite(&Vcb->tree_lock, true);

    // Don't wait for child_lock with tree_lock held, as somebody removing a disk takes them in the opposite
    // order.
    while ((vde = Vcb->vde) && !ExAcquireResourceExclusiveLite(&vde->pdode->child_lock, false)) {
        LARGE_INTEGER delay;

        ExReleaseResourceLite(&Vcb->tree_lock);

        delay.QuadPart = -100000; // 10 ms
        KeDelayExecutionThread(KernelMode, false, &delay);

        ExAcquireResourceExclusiveLite(&Vcb->tree_lock, true);
    }

    if (!vde || Vcb->removing || Vcb->readonly) { // this changed in the meantime
        if (vde)
            ExReleaseResourceLite(&vde->pdode->child_lock);

        Status = Vcb->readonly ? STATUS_MEDIA_WRITE_PROTECTED : STATUS_NO_SUCH_DEVICE;
        goto end;
    }

    pdode = vde->pdode;

    if (Vcb->need_write)
        Status = do_write(Vcb, Irp);
    else
        Status = STATUS_SUCCESS;

    free_trees(Vcb);

    if (!NT_SUCCESS(Status)) {
        ERR("do_write returned %08lx\n", Status);
        goto end;
    }

    dev = new_device();
    if (!dev) {
        ERR("out of memory\n");
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto end;
    }

    dev->devobj = DeviceObject;
    dev->fileobj = fileobj;
    dev->seeding = false;
    init_device(Vcb, dev, true);

    if (size > 0x100000) { // add disk hole - the first MB is marked as used
        Status = space_list_add2(&dev->space, 0x100000, size - 0x100000, NULL, NULL);
        if (!NT_SUCCESS(Status)) {
            ERR("space_list_add2 returned %08lx\n", Status);
            goto end;
        }
    }

    dev_id = 0;

    le = Vcb->devices.Flink;
    while (le != &Vcb->devices) {
        device* dev2 = CONTAINING_RECORD(le, device, list_entry);

        if (dev2->devitem.devid > dev_id)
            dev_id = dev2->devitem.devid;

        le = le->Flink;
    }

    dev_id++;

    dev->devitem.devid = dev_id;
    dev->devitem.total_bytes = size;
    dev->devitem.bytes_used = 0;
    dev->devitem.io_align = Vcb->superblock.sectorsize;
    dev->devitem.io_width = Vcb->superblock.sectorsize;
    dev->devitem.sector_size = Vcb->superblock.sectorsize;
    dev->devitem.type = 0;
    dev->devitem.generation = 0;
    dev->devitem.start_offset = 0;
    dev->devitem.dev_group = 0;
    dev->devitem.seek_speed = 0;
    dev->devitem.bandwidth = 0;
    get_uuid(dev->devitem.uuid);
    memcpy(dev->devitem.fsid, Vcb->superblock.fsid, BTRFS_UUID_SIZE);

    di = ExAllocatePoolWithTag(PagedPool, sizeof(struct btrfs_dev_item), ALLOC_TAG);
    if (!di) {
        ERR("out of memory\n");
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto end;
    }

    RtlCopyMemory(di, &dev->devitem, sizeof(struct btrfs_dev_item));

    Status = insert_tree_item(Vcb, Vcb->chunk_root, 1, BTRFS_DEV_ITEM_KEY, di->devid, di, sizeof(struct btrfs_dev_item), NULL, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("insert_tree_item returned %08lx\n", Status);
        ExFreePool(di);
        goto end;
    }

    // add stats entry to dev tree
    stats = ExAllocatePoolWithTag(PagedPool, sizeof(uint64_t) * 5, ALLOC_TAG);
    if (!stats) {
        ERR("out of memory\n");
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto end;
    }

    RtlZeroMemory(stats, sizeof(uint64_t) * 5);

    searchkey.objectid = 0;
    searchkey.type = BTRFS_PERSISTENT_ITEM_KEY;
    searchkey.offset = di->devid;

    Status = find_item(Vcb, Vcb->dev_root, &tp, &searchkey, false, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("error - find_item returned %08lx\n", Status);
        ExFreePool(stats);
        goto end;
    }

    if (!keycmp(tp.item->key, searchkey)) {
        Status = delete_tree_item(Vcb, &tp);
        if (!NT_SUCCESS(Status)) {
            ERR("delete_tree_item returned %08lx\n", Status);
            ExFreePool(stats);
            goto end;
        }
    }

    Status = insert_tree_item(Vcb, Vcb->dev_root, 0, BTRFS_PERSISTENT_ITEM_KEY, di->devid, stats, sizeof(uint64_t) * 5, NULL, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("insert_tree_item returned %08lx\n", Status);
        ExFreePool(stats);
        goto end;
    }

    if (dev->trim && !dev->readonly && !Vcb->options.no_trim)
        trim_whole_device(dev);

    // We clear the first megabyte of the device, so Windows doesn't identify it as another FS
    mb = ExAllocatePoolWithTag(PagedPool, 0x100000, ALLOC_TAG);
    if (!mb) {
        ERR("out of memory\n");
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto end;
    }

    RtlZeroMemory(mb, 0x100000);

    Status = write_data_phys(DeviceObject, fileobj, 0, mb, 0x100000);
    if (!NT_SUCCESS(Status)) {
        ERR("write_data_phys returned %08lx\n", Status);
        ExFreePool(mb);
        goto end;
    }

    ExFreePool(mb);

    vc = ExAllocatePoolWithTag(NonPagedPool, sizeof(volume_child), ALLOC_TAG);
    if (!vc) {
        ERR("out of memory\n");
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto end;
    }

    memcpy(vc->uuid, dev->devitem.uuid, BTRFS_UUID_SIZE);
    vc->devid = dev_id;
    vc->generation = Vcb->superblock.generation;
    vc->devobj = DeviceObject;
    vc->fileobj = fileobj;
    vc->notification_entry = NULL;
    vc->notify_fileobj = fileobj;
    vc->removal_pending = false;
    vc->locked_for_removal = false;
    vc->boot_volume = false;

    pnp_name2 = pnp_name;

    if (pnp_name.Length > 4 * sizeof(WCHAR) && pnp_name.Buffer[0] == '\\' && (pnp_name.Buffer[1] == '\\' || pnp_name.Buffer[1] == '?') &&
        pnp_name.Buffer[2] == '?' && pnp_name.Buffer[3] == '\\') {
        pnp_name2.Buffer = &pnp_name2.Buffer[3];
        pnp_name2.Length -= 3 * sizeof(WCHAR);
        pnp_name2.MaximumLength -= 3 * sizeof(WCHAR);
    }

    vc->pnp_name.Length = vc->pnp_name.MaximumLength = pnp_name2.Length;

    if (pnp_name2.Length == 0)
        vc->pnp_name.Buffer = NULL;
    else {
        vc->pnp_name.Buffer = ExAllocatePoolWithTag(PagedPool, pnp_name2.Length, ALLOC_TAG);
        if (!vc->pnp_name.Buffer) {
            ERR("out of memory\n");
            ExFreePool(vc);
            Status = STATUS_INSUFFICIENT_RESOURCES;
            goto end;
        }

        RtlCopyMemory(vc->pnp_name.Buffer, pnp_name2.Buffer, pnp_name2.Length);
    }

    vc->size = size;
    vc->seeding = false;
    vc->disk_num = sdn.DeviceNumber;
    vc->part_num = sdn.PartitionNumber;
    vc->had_drive_letter = false;

    Status = IoRegisterPlugPlayNotification(EventCategoryTargetDeviceChange, 0, fileobj,
                                            drvobj, pnp_removal, pdode, &vc->notification_entry);
    if (!NT_SUCCESS(Status))
        WARN("IoRegisterPlugPlayNotification returned %08lx\n", Status);

    InsertTailList(&pdode->children, &vc->list_entry);
    pdode->num_children++;
    pdode->children_loaded++;
    ExReleaseResourceLite(&pdode->child_lock); // the mount manager might ask for the volume's disks
    pdode = NULL;

    RtlInitUnicodeString(&mmdevpath, MOUNTMGR_DEVICE_NAME);
    Status = IoGetDeviceObjectPointer(&mmdevpath, FILE_READ_ATTRIBUTES, &mountmgrfo, &mountmgr);
    if (!NT_SUCCESS(Status))
        ERR("IoGetDeviceObjectPointer returned %08lx\n", Status);
    else {
        Status = remove_drive_letter(mountmgr, &pnp_name);
        if (!NT_SUCCESS(Status) && Status != STATUS_NOT_FOUND)
            WARN("remove_drive_letter returned %08lx\n", Status);

        vc->had_drive_letter = NT_SUCCESS(Status);

        ObDereferenceObject(mountmgrfo);
    }

    Vcb->superblock.num_devices++;
    Vcb->superblock.total_bytes += size;
    Vcb->devices_loaded++;
    InsertTailList(&Vcb->devices, &dev->list_entry);
    dev = NULL;

    // FIXME - send notification that volume size has increased

    ObReferenceObject(DeviceObject); // for Vcb

    Status = do_write(Vcb, Irp);
    if (!NT_SUCCESS(Status))
        ERR("do_write returned %08lx\n", Status);

    ObReferenceObject(fileobj);

end:
    free_trees(Vcb);

    if (pdode)
        ExReleaseResourceLite(&pdode->child_lock);

    if (dev) { // wasn't added
        clear_space_list(&dev->space);

        ExFreePool(dev);
    }

    ExReleaseResourceLite(&Vcb->tree_lock);

end2:
    ObDereferenceObject(fileobj);

    if (pnp_name.Buffer)
        ExFreePool(pnp_name.Buffer);

    if (NT_SUCCESS(Status))
        FsRtlNotifyVolumeEvent(Vcb->root_file, FSRTL_VOLUME_CHANGE_SIZE);

    return Status;
}

static NTSTATUS allow_extended_dasd_io(device_extension* Vcb, PFILE_OBJECT FileObject) {
    fcb* fcb;
    ccb* ccb;

    TRACE("FSCTL_ALLOW_EXTENDED_DASD_IO\n");

    if (!FileObject)
        return STATUS_INVALID_PARAMETER;

    fcb = FileObject->FsContext;
    ccb = FileObject->FsContext2;

    if (!fcb)
        return STATUS_INVALID_PARAMETER;

    if (fcb != Vcb->volume_fcb)
        return STATUS_INVALID_PARAMETER;

    if (!ccb)
        return STATUS_INVALID_PARAMETER;

    ccb->allow_extended_dasd_io = true;

    return STATUS_SUCCESS;
}

static NTSTATUS query_uuid(device_extension* Vcb, void* data, ULONG length) {
    if (length < BTRFS_UUID_SIZE)
        return STATUS_BUFFER_OVERFLOW;

    RtlCopyMemory(data, &Vcb->superblock.fsid, BTRFS_UUID_SIZE);

    return STATUS_SUCCESS;
}

static NTSTATUS reset_stats(device_extension* Vcb, void* data, ULONG length, KPROCESSOR_MODE processor_mode) {
    uint64_t devid;
    NTSTATUS Status;
    LIST_ENTRY* le;

    if (length < sizeof(uint64_t))
        return STATUS_INVALID_PARAMETER;

    if (Vcb->readonly)
        return STATUS_MEDIA_WRITE_PROTECTED;

    if (!SeSinglePrivilegeCheck(RtlConvertLongToLuid(SE_MANAGE_VOLUME_PRIVILEGE), processor_mode))
        return STATUS_PRIVILEGE_NOT_HELD;

    devid = *((uint64_t*)data);

    ExAcquireResourceSharedLite(&Vcb->tree_lock, true);

    le = Vcb->devices.Flink;

    while (le != &Vcb->devices) {
        device* dev = CONTAINING_RECORD(le, device, list_entry);

        if (dev->devitem.devid == devid) {
            RtlZeroMemory(dev->stats, sizeof(uint64_t) * 5);
            dev->stats_changed = true;
            Vcb->stats_changed = true;
            Vcb->need_write = true;
            Status = STATUS_SUCCESS;
            goto end;
        }

        le = le->Flink;
    }

    WARN("device %I64x not found\n", devid);
    Status = STATUS_INVALID_PARAMETER;

end:
    ExReleaseResourceLite(&Vcb->tree_lock);

    return Status;
}

static NTSTATUS get_integrity_information(device_extension* Vcb, PFILE_OBJECT FileObject, void* data, ULONG datalen) {
    FSCTL_GET_INTEGRITY_INFORMATION_BUFFER* fgiib = (FSCTL_GET_INTEGRITY_INFORMATION_BUFFER*)data;

    TRACE("FSCTL_GET_INTEGRITY_INFORMATION\n");

    // STUB

    if (!FileObject)
        return STATUS_INVALID_PARAMETER;

    if (!data || datalen < sizeof(FSCTL_GET_INTEGRITY_INFORMATION_BUFFER))
        return STATUS_INVALID_PARAMETER;

    fgiib->ChecksumAlgorithm = 0;
    fgiib->Reserved = 0;
    fgiib->Flags = 0;
    fgiib->ChecksumChunkSizeInBytes = Vcb->superblock.sectorsize;
    fgiib->ClusterSizeInBytes = Vcb->superblock.sectorsize;

    return STATUS_SUCCESS;
}

static NTSTATUS set_integrity_information(PFILE_OBJECT FileObject, void* data, ULONG datalen) {
    TRACE("FSCTL_SET_INTEGRITY_INFORMATION\n");

    // STUB

    if (!FileObject)
        return STATUS_INVALID_PARAMETER;

    if (!data || datalen < sizeof(FSCTL_SET_INTEGRITY_INFORMATION_BUFFER))
        return STATUS_INVALID_PARAMETER;

    return STATUS_SUCCESS;
}

bool fcb_is_inline(fcb* fcb) {
    LIST_ENTRY* le;

    le = fcb->extents.Flink;
    while (le != &fcb->extents) {
        extent* ext = CONTAINING_RECORD(le, extent, list_entry);

        if (!ext->ignore)
            return ext->extent_data.type == BTRFS_FILE_EXTENT_INLINE;

        le = le->Flink;
    }

    return false;
}

#define MAX_COPIED_CLONE 0x20000 // more than the maximum size of a stream or inline extent, rounded up to a sector

static NTSTATUS duplicate_extents(device_extension* Vcb, PFILE_OBJECT FileObject, void* data, ULONG datalen, PIRP Irp) {
    DUPLICATE_EXTENTS_DATA* ded = (DUPLICATE_EXTENTS_DATA*)data;
    fcb *fcb = FileObject ? FileObject->FsContext : NULL, *sourcefcb;
    ccb *ccb = FileObject ? FileObject->FsContext2 : NULL, *sourceccb;
    NTSTATUS Status;
    PFILE_OBJECT sourcefo;
    uint64_t sourcelen, targetlen, nbytes = 0;
    LIST_ENTRY rollback, *le, newexts;
    LARGE_INTEGER time;
    struct btrfs_timespec now;
    bool make_inline;
    HANDLE file_handle;
    uint8_t* last_sector = NULL;

    if (!ded || datalen < sizeof(DUPLICATE_EXTENTS_DATA))
        return STATUS_BUFFER_TOO_SMALL;

    if (Vcb->readonly)
        return STATUS_MEDIA_WRITE_PROTECTED;

    if (ded->SourceFileOffset.QuadPart < 0 || ded->TargetFileOffset.QuadPart < 0 || ded->ByteCount.QuadPart < 0)
        return STATUS_INVALID_PARAMETER;

    if (ded->ByteCount.QuadPart == 0)
        return STATUS_SUCCESS;

    if (!fcb || !ccb || fcb == Vcb->volume_fcb)
        return STATUS_INVALID_PARAMETER;

    if (is_subvol_readonly(fcb->subvol, Irp))
        return STATUS_ACCESS_DENIED;

    if (Irp->RequestorMode == UserMode && !(ccb->access & FILE_WRITE_DATA)) {
        WARN("insufficient privileges\n");
        return STATUS_ACCESS_DENIED;
    }

    // refuse this for a symlink, as its data is the target. See symlink_to_file.
    if (!fcb->ads && fcb->type != BTRFS_FT_REG_FILE)
        return STATUS_INVALID_PARAMETER;

    // The VFS doesn't translate the HANDLE for us. Called from 32-bit userspace,
    // we're given a 32-bit HANDLE followed by 32 bits of padding.
#ifdef _WIN64
    if (IoIs32bitProcess(Irp))
        file_handle = LongToHandle(((DUPLICATE_EXTENTS_DATA32*)data)->FileHandle);
    else
#endif
        file_handle = ded->FileHandle;

    Status = ObReferenceObjectByHandle(file_handle, 0, file_object_type, Irp->RequestorMode, (void**)&sourcefo, NULL);
    if (!NT_SUCCESS(Status)) {
        ERR("ObReferenceObjectByHandle returned %08lx\n", Status);
        return Status;
    }

    if (!same_mount(sourcefo, FileObject)) {
        WARN("source and destination are on different volumes\n");
        ObDereferenceObject(sourcefo);
        return STATUS_INVALID_PARAMETER;
    }

    sourcefcb = sourcefo->FsContext;
    sourceccb = sourcefo->FsContext2;

    if (!sourcefcb || !sourceccb || sourcefcb == Vcb->volume_fcb) {
        ObDereferenceObject(sourcefo);
        return STATUS_INVALID_PARAMETER;
    }

    if (!sourcefcb->ads && !fcb->ads) {
        if ((ded->SourceFileOffset.QuadPart & (Vcb->superblock.sectorsize - 1)) || (ded->TargetFileOffset.QuadPart & (Vcb->superblock.sectorsize - 1))) {
            ObDereferenceObject(sourcefo);
            return STATUS_INVALID_PARAMETER;
        }

        if (ded->ByteCount.QuadPart & (Vcb->superblock.sectorsize - 1)) {
            ObDereferenceObject(sourcefo);
            return STATUS_INVALID_PARAMETER;
        }
    }

    if (Irp->RequestorMode == UserMode && (!(sourceccb->access & FILE_READ_DATA) || !(sourceccb->access & FILE_READ_ATTRIBUTES))) {
        WARN("insufficient privileges\n");
        ObDereferenceObject(sourcefo);
        return STATUS_ACCESS_DENIED;
    }

    if (!sourcefcb->ads && sourcefcb->type != BTRFS_FT_REG_FILE && sourcefcb->type != BTRFS_FT_SYMLINK) {
        ObDereferenceObject(sourcefo);
        return STATUS_INVALID_PARAMETER;
    }

    if (fcb == sourcefcb &&
        ((ded->SourceFileOffset.QuadPart >= ded->TargetFileOffset.QuadPart && ded->SourceFileOffset.QuadPart < ded->TargetFileOffset.QuadPart + ded->ByteCount.QuadPart) ||
        (ded->TargetFileOffset.QuadPart >= ded->SourceFileOffset.QuadPart && ded->TargetFileOffset.QuadPart < ded->SourceFileOffset.QuadPart + ded->ByteCount.QuadPart))) {
        WARN("source and destination are the same, and the ranges overlap\n");
        ObDereferenceObject(sourcefo);
        return STATUS_INVALID_PARAMETER;
    }

    InitializeListHead(&rollback);
    InitializeListHead(&newexts);

    ExAcquireResourceSharedLite(&Vcb->tree_lock, true);

    // Lock both exclusively, as this is needed to flush them. The order can't depend on which is the source,
    // as otherwise two threads cloning between the same files could deadlock.
    if (fcb < sourcefcb)
        ExAcquireResourceExclusiveLite(fcb->Header.Resource, true);

    ExAcquireResourceExclusiveLite(sourcefcb->Header.Resource, true);

    if (fcb > sourcefcb)
        ExAcquireResourceExclusiveLite(fcb->Header.Resource, true);

    // Fail if nocsum flag set on one file but not the other. The flag can change until we have the locks.
    if (!fcb->ads && !sourcefcb->ads && (fcb->inode_item.flags & BTRFS_INODE_NODATASUM) != (sourcefcb->inode_item.flags & BTRFS_INODE_NODATASUM)) {
        Status = STATUS_INVALID_PARAMETER;
        goto end;
    }

    sourcelen = sourcefcb->ads ? sourcefcb->adsdata.Length : sourcefcb->inode_item.size;

    if (sector_align(sourcelen, Vcb->superblock.sectorsize) < (uint64_t)ded->SourceFileOffset.QuadPart + (uint64_t)ded->ByteCount.QuadPart) {
        Status = STATUS_NOT_SUPPORTED;
        goto end;
    }

    // Don't extend the target, the caller has to set its size beforehand. Anything we put past its end would
    // show up instead of zeroes once it's extended.
    targetlen = fcb->ads ? fcb->adsdata.Length : fcb->inode_item.size;

    if (sector_align(targetlen, Vcb->superblock.sectorsize) < (uint64_t)ded->TargetFileOffset.QuadPart + (uint64_t)ded->ByteCount.QuadPart) {
        Status = STATUS_INVALID_PARAMETER;
        goto end;
    }

    // We're cloning extents, so the source's data can't only be in the cache. The target has to be flushed as
    // well, so that its cached data doesn't overwrite the clone later on.
    Status = flush_file_data(sourcefcb);
    if (!NT_SUCCESS(Status))
        goto end;

    if (fcb != sourcefcb) {
        Status = flush_file_data(fcb);
        if (!NT_SUCCESS(Status))
            goto end;
    }

    Status = purge_file_data(fcb, ded->TargetFileOffset.QuadPart,
                             (uint64_t)ded->TargetFileOffset.QuadPart + (uint64_t)ded->ByteCount.QuadPart);
    if (!NT_SUCCESS(Status))
        goto end;

    if (!FsRtlFastCheckLockForWrite(&fcb->lock, &ded->TargetFileOffset, &ded->ByteCount, 0, FileObject, PsGetCurrentProcess())) {
        Status = STATUS_FILE_LOCK_CONFLICT;
        goto end;
    }

    // the caller might have locked this range through its handle for the source
    if (!FsRtlFastCheckLockForRead(&sourcefcb->lock, &ded->SourceFileOffset, &ded->ByteCount, 0, sourcefo, PsGetCurrentProcess())) {
        Status = STATUS_FILE_LOCK_CONFLICT;
        goto end;
    }

    make_inline = fcb->ads ? false : may_be_inline(fcb, fcb->inode_item.size);

    if (!fcb->ads && !make_inline) {
        Status = give_proper_extents(fcb, Irp, &rollback);
        if (!NT_SUCCESS(Status)) {
            ERR("give_proper_extents returned %08lx\n", Status);
            goto end;
        }
    }

    if (fcb->ads || sourcefcb->ads || make_inline || fcb_is_inline(sourcefcb)) {
        uint8_t* data2;
        ULONG bytes_read, dataoff, datalen2, to_read;

        // This is read into memory, so only do it for small files. A larger file with an inline extent must
        // have been written by an earlier version of the driver, and has to be copied instead of cloned.
        if (ded->ByteCount.QuadPart > MAX_COPIED_CLONE) {
            Status = STATUS_NOT_SUPPORTED;
            goto end;
        }

        if (make_inline) {
            if ((uint64_t)ded->TargetFileOffset.QuadPart > (uint64_t)fcb->inode_item.size) {
                Status = STATUS_INVALID_PARAMETER;
                goto end;
            }

            dataoff = (ULONG)ded->TargetFileOffset.QuadPart;
            datalen2 = (ULONG)fcb->inode_item.size;
        } else if (fcb->ads) {
            dataoff = 0;
            datalen2 = (ULONG)ded->ByteCount.QuadPart;
        } else {
            dataoff = ded->TargetFileOffset.QuadPart & (Vcb->superblock.sectorsize - 1);
            datalen2 = (ULONG)sector_align(ded->ByteCount.QuadPart + dataoff, Vcb->superblock.sectorsize);
        }

        data2 = ExAllocatePoolWithTag(PagedPool, datalen2, ALLOC_TAG);
        if (!data2) {
            ERR("out of memory\n");
            Status = STATUS_INSUFFICIENT_RESOURCES;
            goto end;
        }

        to_read = (ULONG)min((uint64_t)ded->ByteCount.QuadPart, (uint64_t)(datalen2 - dataoff));

        // the target's existing data on either side of the range
        if (dataoff > 0 || to_read < datalen2) {
            RtlZeroMemory(data2, datalen2);

            Status = read_file(fcb, data2, make_inline ? 0 : ded->TargetFileOffset.QuadPart - dataoff, datalen2, NULL, Irp);

            if (!NT_SUCCESS(Status)) {
                ERR("read_file returned %08lx\n", Status);
                ExFreePool(data2);
                goto end;
            }
        }

        if (sourcefcb->ads) {
            Status = read_stream(sourcefcb, data2 + dataoff, ded->SourceFileOffset.QuadPart,
                                 to_read, &bytes_read);
            if (!NT_SUCCESS(Status)) {
                ERR("read_stream returned %08lx\n", Status);
                ExFreePool(data2);
                goto end;
            }
        } else {
            Status = read_file(sourcefcb, data2 + dataoff, ded->SourceFileOffset.QuadPart,
                               to_read, &bytes_read, Irp);
            if (!NT_SUCCESS(Status)) {
                ERR("read_file returned %08lx\n", Status);
                ExFreePool(data2);
                goto end;
            }
        }

        if (bytes_read < to_read)
            RtlZeroMemory(data2 + dataoff + bytes_read, to_read - bytes_read);

        if (fcb->ads) {
            if ((uint64_t)ded->TargetFileOffset.QuadPart < fcb->adsdata.Length) {
                RtlCopyMemory(&fcb->adsdata.Buffer[ded->TargetFileOffset.QuadPart], data2,
                              (USHORT)min((uint64_t)ded->ByteCount.QuadPart, (uint64_t)(fcb->adsdata.Length - ded->TargetFileOffset.QuadPart)));
            }
        } else if (make_inline) {
            uint8_t compress_type;
            unsigned int inline_len;
            struct btrfs_file_extent_item* ed;

            Status = excise_extents(Vcb, fcb, 0, sector_align(fcb->inode_item.size, Vcb->superblock.sectorsize), Irp, &rollback);
            if (!NT_SUCCESS(Status)) {
                ERR("excise_extents returned %08lx\n", Status);
                ExFreePool(data2);
                goto end;
            }

            ed = ExAllocatePoolWithTag(PagedPool, offsetof(struct btrfs_file_extent_item, disk_bytenr) + datalen2,
                                       ALLOC_TAG);
            if (!ed) {
                ERR("out of memory\n");
                ExFreePool(data2);
                Status = STATUS_INSUFFICIENT_RESOURCES;
                goto end;
            }

            RtlCopyMemory(&ed->disk_bytenr, data2, datalen2);

            if (write_fcb_compressed(fcb)) {
                Status = compress_inline(fcb, (uint8_t*)ed + offsetof(struct btrfs_file_extent_item, disk_bytenr),
                                         datalen2, &compress_type, &inline_len);
                if (!NT_SUCCESS(Status)) {
                    ERR("compress_inline returned %08lx\n", Status);
                    ExFreePool(ed);
                    ExFreePool(data2);
                    goto end;
                }
            } else {
                compress_type = BTRFS_COMPRESS_NONE;
                inline_len = datalen2;
            }

            ed->generation = Vcb->superblock.generation;
            ed->ram_bytes = fcb->inode_item.size;
            ed->compression = compress_type;
            ed->encryption = 0;
            ed->other_encoding = 0;
            ed->type = BTRFS_FILE_EXTENT_INLINE;

            Status = add_extent_to_fcb(fcb, 0, ed,
                                       offsetof(struct btrfs_file_extent_item, disk_bytenr) + inline_len,
                                       false, NULL, &rollback);
            if (!NT_SUCCESS(Status)) {
                ERR("add_extent_to_fcb returned %08lx\n", Status);
                ExFreePool(ed);
                ExFreePool(data2);
                goto end;
            }

            ExFreePool(ed);

            fcb->inode_item.nbytes += datalen2;
        } else {
            uint64_t start = ded->TargetFileOffset.QuadPart - (ded->TargetFileOffset.QuadPart & (Vcb->superblock.sectorsize - 1));

            // as with the last sector below
            if (start + datalen2 > targetlen)
                RtlZeroMemory(data2 + (targetlen - start), (ULONG)(start + datalen2 - targetlen));

            Status = do_write_file(fcb, start, start + datalen2, data2, Irp, false, 0, &rollback);
            if (!NT_SUCCESS(Status)) {
                ERR("do_write_file returned %08lx\n", Status);
                ExFreePool(data2);
                goto end;
            }
        }

        ExFreePool(data2);
    } else {
        LIST_ENTRY* lastextle;
        uint64_t count = ded->ByteCount.QuadPart, target_end = (uint64_t)ded->TargetFileOffset.QuadPart + count;

        // If the target ends within its last sector but the source goes on, we can't share this sector. The
        // source's data would show up instead of zeroes once the target is extended.
        if (target_end > targetlen && sourcelen > ded->SourceFileOffset.QuadPart + targetlen - ded->TargetFileOffset.QuadPart) {
            ULONG used = (ULONG)(targetlen & (Vcb->superblock.sectorsize - 1));

            count -= Vcb->superblock.sectorsize;

            last_sector = ExAllocatePoolWithTag(PagedPool, Vcb->superblock.sectorsize, ALLOC_TAG);
            if (!last_sector) {
                ERR("out of memory\n");
                Status = STATUS_INSUFFICIENT_RESOURCES;
                goto end;
            }

            RtlZeroMemory(last_sector, Vcb->superblock.sectorsize);

            Status = read_file(sourcefcb, last_sector, ded->SourceFileOffset.QuadPart + count, used, NULL, Irp);
            if (!NT_SUCCESS(Status)) {
                ERR("read_file returned %08lx\n", Status);
                goto end;
            }
        }

        le = sourcefcb->extents.Flink;
        while (count > 0 && le != &sourcefcb->extents) {
            extent* ext = CONTAINING_RECORD(le, extent, list_entry);

            if (!ext->ignore) {
                if (ext->offset >= (uint64_t)ded->SourceFileOffset.QuadPart + count)
                    break;

                if (ext->extent_data.type != BTRFS_FILE_EXTENT_INLINE) {
                    ULONG extlen = offsetof(extent, extent_data) + sizeof(struct btrfs_file_extent_item);
                    extent* ext2;
                    chunk* c;

                    if (ext->offset + ext->extent_data.num_bytes <= (uint64_t)ded->SourceFileOffset.QuadPart) {
                        le = le->Flink;
                        continue;
                    }

                    ext2 = ExAllocatePoolWithTag(PagedPool, extlen, ALLOC_TAG);
                    if (!ext2) {
                        ERR("out of memory\n");
                        Status = STATUS_INSUFFICIENT_RESOURCES;
                        goto end;
                    }

                    if (ext->offset < (uint64_t)ded->SourceFileOffset.QuadPart)
                        ext2->offset = ded->TargetFileOffset.QuadPart;
                    else
                        ext2->offset = ext->offset - ded->SourceFileOffset.QuadPart + ded->TargetFileOffset.QuadPart;

                    ext2->datalen = sizeof(struct btrfs_file_extent_item);
                    ext2->unique = false;
                    ext2->ignore = false;
                    ext2->inserted = true;

                    ext2->extent_data.generation = Vcb->superblock.generation;
                    ext2->extent_data.ram_bytes = ext->extent_data.ram_bytes;
                    ext2->extent_data.compression = ext->extent_data.compression;
                    ext2->extent_data.encryption = ext->extent_data.encryption;
                    ext2->extent_data.other_encoding = ext->extent_data.other_encoding;
                    ext2->extent_data.type = ext->extent_data.type;

                    ext2->extent_data.disk_bytenr = ext->extent_data.disk_bytenr;
                    ext2->extent_data.disk_num_bytes = ext->extent_data.disk_num_bytes;

                    if (ext->offset < (uint64_t)ded->SourceFileOffset.QuadPart) {
                        ext2->extent_data.offset = ext->extent_data.offset + ded->SourceFileOffset.QuadPart - ext->offset;
                        ext2->extent_data.num_bytes = min(count, ext->extent_data.num_bytes + ext->offset - ded->SourceFileOffset.QuadPart);
                    } else {
                        ext2->extent_data.offset = ext->extent_data.offset;
                        ext2->extent_data.num_bytes = min(ded->SourceFileOffset.QuadPart + count - ext->offset, ext->extent_data.num_bytes);
                    }

                    if (ext->csum) {
                        if (ext->extent_data.compression == BTRFS_COMPRESS_NONE) {
                            ext2->csum_owner = NULL;
                            ext2->csum = ExAllocatePoolWithTag(PagedPool, (ULONG)((ext2->extent_data.num_bytes * Vcb->csum_size) >> Vcb->sector_shift), ALLOC_TAG);
                            if (!ext2->csum) {
                                ERR("out of memory\n");
                                Status = STATUS_INSUFFICIENT_RESOURCES;
                                ExFreePool(ext2);
                                goto end;
                            }

                            RtlCopyMemory(ext2->csum, (uint8_t*)ext->csum + (((ext2->extent_data.offset - ext->extent_data.offset) * Vcb->csum_size) >> Vcb->sector_shift),
                                          (ULONG)((ext2->extent_data.num_bytes * Vcb->csum_size) >> Vcb->sector_shift));
                        } else {
                            ext2->csum_owner = NULL;
                            ext2->csum = ExAllocatePoolWithTag(PagedPool, (ULONG)((ext2->extent_data.disk_num_bytes * Vcb->csum_size) >> Vcb->sector_shift), ALLOC_TAG);
                            if (!ext2->csum) {
                                ERR("out of memory\n");
                                Status = STATUS_INSUFFICIENT_RESOURCES;
                                ExFreePool(ext2);
                                goto end;
                            }

                            RtlCopyMemory(ext2->csum, ext->csum, (ULONG)((ext->extent_data.disk_num_bytes * Vcb->csum_size) >> Vcb->sector_shift));
                        }
                    } else {
                        ext2->csum_owner = NULL;
                        ext2->csum = NULL;
                    }

                    InsertTailList(&newexts, &ext2->list_entry);

                    if (ext->extent_data.disk_num_bytes == 0) { // explicit hole
                        le = le->Flink;
                        continue;
                    }

                    c = get_chunk_from_address(Vcb, ext->extent_data.disk_bytenr);
                    if (!c) {
                        ERR("get_chunk_from_address(%I64x) failed\n", ext->extent_data.disk_bytenr);
                        Status = STATUS_INTERNAL_ERROR;
                        goto end;
                    }

                    Status = update_changed_extent_ref(Vcb, c, ext->extent_data.disk_bytenr,
                                                       ext->extent_data.disk_num_bytes,
                                                       fcb->subvol->id, fcb->inode,
                                                       ext2->offset - ext2->extent_data.offset,
                                                       1, fcb->inode_item.flags & BTRFS_INODE_NODATASUM,
                                                       false, Irp, &rollback);
                    if (!NT_SUCCESS(Status)) {
                        ERR("update_changed_extent_ref returned %08lx\n", Status);
                        goto end;
                    }

                    nbytes += ext2->extent_data.num_bytes;
                }
            }

            le = le->Flink;
        }

        Status = excise_extents(Vcb, fcb, ded->TargetFileOffset.QuadPart, target_end, Irp, &rollback);
        if (!NT_SUCCESS(Status)) {
            ERR("excise_extents returned %08lx\n", Status);
            goto end;
        }

        // before adding the new extents, as those aren't in the rollback list
        if (last_sector) {
            Status = do_write_file(fcb, target_end - Vcb->superblock.sectorsize, target_end, last_sector, Irp, false, 0, &rollback);
            if (!NT_SUCCESS(Status)) {
                ERR("do_write_file returned %08lx\n", Status);
                goto end;
            }
        }

        // clear unique flags in source fcb
        le = sourcefcb->extents.Flink;
        while (le != &sourcefcb->extents) {
            extent* ext = CONTAINING_RECORD(le, extent, list_entry);

            if (!ext->ignore && ext->unique && (ext->extent_data.type == BTRFS_FILE_EXTENT_REG || ext->extent_data.type == BTRFS_FILE_EXTENT_PREALLOC)) {
                LIST_ENTRY* le2;

                le2 = newexts.Flink;
                while (le2 != &newexts) {
                    extent* ext2 = CONTAINING_RECORD(le2, extent, list_entry);

                    if (ext2->extent_data.type == BTRFS_FILE_EXTENT_REG || ext2->extent_data.type == BTRFS_FILE_EXTENT_PREALLOC) {
                        if (ext2->extent_data.disk_bytenr == ext->extent_data.disk_bytenr && ext2->extent_data.disk_num_bytes == ext->extent_data.disk_num_bytes) {
                            ext->unique = false;
                            break;
                        }
                    }

                    le2 = le2->Flink;
                }
            }

            le = le->Flink;
        }

        lastextle = &fcb->extents;
        while (!IsListEmpty(&newexts)) {
            extent* ext = CONTAINING_RECORD(RemoveHeadList(&newexts), extent, list_entry);

            add_extent(fcb, lastextle, ext);
            lastextle = &ext->list_entry;
        }
    }

    KeQuerySystemTime(&time);
    win_time_to_unix(time, &now);

    if (fcb->ads) {
        ccb->fileref->parent->fcb->inode_item.sequence++;

        if (!ccb->user_set_change_time)
            ccb->fileref->parent->fcb->inode_item.ctime = now;

        ccb->fileref->parent->fcb->inode_item_changed = true;
        mark_fcb_dirty(ccb->fileref->parent->fcb);
    } else {
        fcb->inode_item.nbytes += nbytes;
        fcb->inode_item.sequence++;

        if (!ccb->user_set_change_time)
            fcb->inode_item.ctime = now;

        if (!ccb->user_set_write_time) {
            fcb->inode_item.mtime = now;
            queue_notification_fcb(ccb->fileref, FILE_NOTIFY_CHANGE_LAST_WRITE, FILE_ACTION_MODIFIED, NULL);
        }

        fcb->inode_item_changed = true;
        fcb->extents_changed = true;
    }

    mark_fcb_dirty(fcb);

    purge_file_data(fcb, ded->TargetFileOffset.QuadPart, (uint64_t)ded->TargetFileOffset.QuadPart + (uint64_t)ded->ByteCount.QuadPart);

    Status = STATUS_SUCCESS;

end:
    if (NT_SUCCESS(Status))
        clear_rollback(&rollback);
    else {
        do_rollback(Vcb, &rollback);

        while (!IsListEmpty(&newexts)) { // those that we didn't get to add to the file
            extent* ext = CONTAINING_RECORD(RemoveHeadList(&newexts), extent, list_entry);

            if (ext->csum)
                ExFreePool(ext->csum);

            ExFreePool(ext);
        }
    }

    if (last_sector)
        ExFreePool(last_sector);

    if (fcb != sourcefcb)
        ExReleaseResourceLite(sourcefcb->Header.Resource);

    ExReleaseResourceLite(fcb->Header.Resource);

    ExReleaseResourceLite(&Vcb->tree_lock);

    ObDereferenceObject(sourcefo); // might close the file, so not with its lock held

    return Status;
}

static NTSTATUS check_inode_used(_In_ _Requires_exclusive_lock_held_(_Curr_->tree_lock) device_extension* Vcb,
                                 _In_ root* subvol, _In_ uint64_t inode, _In_ uint32_t hash, _In_opt_ PIRP Irp) {
    struct btrfs_key searchkey;
    traverse_ptr tp;
    NTSTATUS Status;
    LIST_ENTRY* list;
                                     LIST_ENTRY* le;

    list = fcb_hash_list(subvol, hash);

    le = list->Flink;
    while (le != list) {
        if (CONTAINING_RECORD(le, struct _fcb, list_entry_hash)->inode == inode)
            return STATUS_SUCCESS;

        le = le->Flink;
    }

    searchkey.objectid = inode;
    searchkey.type = BTRFS_INODE_ITEM_KEY;
    searchkey.offset = 0xffffffffffffffff;

    Status = find_item(Vcb, subvol, &tp, &searchkey, false, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("find_item returned %08lx\n", Status);
        return Status;
    }

    if (tp.item->key.objectid == searchkey.objectid && tp.item->key.type == searchkey.type)
        return STATUS_SUCCESS;

    return STATUS_NOT_FOUND;
}

static NTSTATUS mknod(device_extension* Vcb, PFILE_OBJECT FileObject, void* data, ULONG datalen, PIRP Irp) {
    NTSTATUS Status;
    btrfs_mknod* bmn;
    fcb *parfcb, *fcb;
    ccb* parccb;
    file_ref *parfileref, *fileref;
    UNICODE_STRING name;
    root* subvol;
    uint64_t inode;
    dir_child* dc;
    LARGE_INTEGER time;
    struct btrfs_timespec now;
    ANSI_STRING utf8;
    ULONG len;
    SECURITY_SUBJECT_CONTEXT subjcont;
    PSID owner;
    BOOLEAN defaulted;

    TRACE("(%p, %p, %p, %lu)\n", Vcb, FileObject, data, datalen);

    if (!FileObject || !FileObject->FsContext || !FileObject->FsContext2 || FileObject->FsContext == Vcb->volume_fcb)
        return STATUS_INVALID_PARAMETER;

    if (Vcb->readonly)
        return STATUS_MEDIA_WRITE_PROTECTED;

    parfcb = FileObject->FsContext;

    if (parfcb->type != BTRFS_FT_DIR) {
        WARN("trying to create file in something other than a directory\n");
        return STATUS_INVALID_PARAMETER;
    }

    if (is_subvol_readonly(parfcb->subvol, Irp))
        return STATUS_ACCESS_DENIED;

    parccb = FileObject->FsContext2;
    parfileref = parccb->fileref;

    if (!parfileref)
        return STATUS_INVALID_PARAMETER;

    if (datalen < offsetof(btrfs_mknod, name)) // don't use sizeof, as its padding meant that names of one or two characters were rejected
        return STATUS_INVALID_PARAMETER;

    bmn = (btrfs_mknod*)data;

    if (datalen < offsetof(btrfs_mknod, name[0]) + bmn->namelen || bmn->namelen < sizeof(WCHAR))
        return STATUS_INVALID_PARAMETER;

    if (bmn->type == BTRFS_FT_UNKNOWN || bmn->type > BTRFS_FT_SYMLINK)
        return STATUS_INVALID_PARAMETER;

    if ((bmn->type == BTRFS_FT_DIR && !(parccb->access & FILE_ADD_SUBDIRECTORY)) ||
        (bmn->type != BTRFS_FT_DIR && !(parccb->access & FILE_ADD_FILE))) {
        WARN("insufficient privileges\n");
        return STATUS_ACCESS_DENIED;
    }

    if (bmn->inode != 0) {
        if (!SeSinglePrivilegeCheck(RtlConvertLongToLuid(SE_MANAGE_VOLUME_PRIVILEGE), Irp->RequestorMode))
            return STATUS_PRIVILEGE_NOT_HELD;

        // the first of these is the root directory of the subvolume
        if (bmn->inode <= BTRFS_FIRST_FREE_OBJECTID || bmn->inode > BTRFS_LAST_FREE_OBJECTID)
            return STATUS_INVALID_PARAMETER;
    }

    name.Length = name.MaximumLength = bmn->namelen;
    name.Buffer = bmn->name;

    Status = check_file_name_valid(&name, true, false);
    if (!NT_SUCCESS(Status))
        return Status;

    Status = utf16_to_utf8(NULL, 0, &len, bmn->name, bmn->namelen);
    if (!NT_SUCCESS(Status)) {
        ERR("utf16_to_utf8 returned %08lx\n", Status);
        return Status;
    }

    if (len == 0) {
        ERR("utf16_to_utf8 returned a length of 0\n");
        return STATUS_INTERNAL_ERROR;
    }

    if (len > 0xffff) {
        ERR("len was too long (%lx)\n", len);
        return STATUS_INVALID_PARAMETER;
    }

    utf8.MaximumLength = utf8.Length = (USHORT)len;
    utf8.Buffer = ExAllocatePoolWithTag(PagedPool, utf8.MaximumLength, ALLOC_TAG);

    if (!utf8.Buffer) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    Status = utf16_to_utf8(utf8.Buffer, len, &len, bmn->name, bmn->namelen);
    if (!NT_SUCCESS(Status)) {
        ERR("utf16_to_utf8 failed with error %08lx\n", Status);
        ExFreePool(utf8.Buffer);
        return Status;
    }

    // so that no commit happens in between
    ExAcquireResourceSharedLite(&Vcb->tree_lock, true);

    if (parfileref->deleted) {
        Status = STATUS_FILE_DELETED;
        goto end;
    }

    Status = find_file_in_dir(&name, parfcb, &subvol, &inode, &dc, true);
    if (!NT_SUCCESS(Status) && Status != STATUS_OBJECT_NAME_NOT_FOUND) {
        ERR("find_file_in_dir returned %08lx\n", Status);
        goto end;
    }

    if (NT_SUCCESS(Status)) {
        WARN("filename already exists\n");
        Status = STATUS_OBJECT_NAME_COLLISION;
        goto end;
    }

    KeQuerySystemTime(&time);
    win_time_to_unix(time, &now);

    fcb = create_fcb(Vcb, PagedPool);
    if (!fcb) {
        ERR("out of memory\n");
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto end;
    }

    fcb->Vcb = Vcb;
    fcb->type = bmn->type; // SeAssignSecurityEx needs to know whether this is a directory

    fcb->inode_item.generation = Vcb->superblock.generation;
    fcb->inode_item.transid = Vcb->superblock.generation;
    fcb->inode_item.size = 0;
    fcb->inode_item.nbytes = 0;
    fcb->inode_item.block_group = 0;
    fcb->inode_item.nlink = 1;
    fcb->inode_item.uid = UID_NOBODY;
    fcb->inode_item.gid = GID_NOBODY;
    fcb->inode_item.mode = inherit_mode(parfcb, bmn->type == BTRFS_FT_DIR);

    if (bmn->type == BTRFS_FT_BLKDEV || bmn->type == BTRFS_FT_CHRDEV)
        fcb->inode_item.rdev = (minor(bmn->rdev) & 0xFFFFF) | ((major(bmn->rdev) & 0xFFFFFFFFFFF) << 20);
    else
        fcb->inode_item.rdev = 0;

    fcb->inode_item.flags = 0;
    fcb->inode_item.sequence = 1;
    fcb->inode_item.atime = now;
    fcb->inode_item.ctime = now;
    fcb->inode_item.mtime = now;
    fcb->inode_item.otime = now;

    if (bmn->type == BTRFS_FT_DIR)
        fcb->inode_item.mode |= __S_IFDIR;
    else if (bmn->type == BTRFS_FT_CHRDEV)
        fcb->inode_item.mode |= __S_IFCHR;
    else if (bmn->type == BTRFS_FT_BLKDEV)
        fcb->inode_item.mode |= __S_IFBLK;
    else if (bmn->type == BTRFS_FT_FIFO)
        fcb->inode_item.mode |= __S_IFIFO;
    else if (bmn->type == BTRFS_FT_SOCK)
        fcb->inode_item.mode |= __S_IFSOCK;
    else if (bmn->type == BTRFS_FT_SYMLINK)
        fcb->inode_item.mode |= __S_IFLNK;
    else
        fcb->inode_item.mode |= __S_IFREG;

    if (bmn->type != BTRFS_FT_DIR)
        fcb->inode_item.mode &= ~(S_IXUSR | S_IXGRP | S_IXOTH); // remove executable bit if not directory

    // inherit nodatacow flag from parent directory
    if (parfcb->inode_item.flags & BTRFS_INODE_NODATACOW) {
        fcb->inode_item.flags |= BTRFS_INODE_NODATACOW;

        if (bmn->type != BTRFS_FT_DIR)
            fcb->inode_item.flags |= BTRFS_INODE_NODATASUM;
    }

    if (parfcb->inode_item.flags & BTRFS_INODE_COMPRESS)
        fcb->inode_item.flags |= BTRFS_INODE_COMPRESS;

    fcb->prop_compression = parfcb->prop_compression;
    fcb->prop_compression_changed = fcb->prop_compression != PropCompression_None;

    fcb->inode_item_changed = true;

    fcb->Header.IsFastIoPossible = fast_io_possible(fcb);
    fcb->Header.AllocationSize.QuadPart = 0;
    fcb->Header.FileSize.QuadPart = 0;
    fcb->Header.ValidDataLength.QuadPart = 0;

    fcb->atts = 0;

    if (bmn->name[0] == '.')
        fcb->atts |= FILE_ATTRIBUTE_HIDDEN;

    if (bmn->type == BTRFS_FT_DIR)
        fcb->atts |= FILE_ATTRIBUTE_DIRECTORY;

    fcb->atts_changed = false;

    fcb->subvol = parfcb->subvol;

    SeCaptureSubjectContext(&subjcont);

    ExAcquireResourceSharedLite(parfileref->fcb->Header.Resource, true);

    Status = SeAssignSecurityEx(parfileref->fcb->sd, NULL, (void**)&fcb->sd, NULL, fcb->type == BTRFS_FT_DIR,
                                SEF_DACL_AUTO_INHERIT | SEF_SACL_AUTO_INHERIT, &subjcont, IoGetFileObjectGenericMapping(), PagedPool);

    ExReleaseResourceLite(parfileref->fcb->Header.Resource);

    if (!NT_SUCCESS(Status)) {
        ERR("SeAssignSecurityEx returned %08lx\n", Status);
        SeReleaseSubjectContext(&subjcont);
        reap_fcb(fcb);
        goto end;
    }

    Status = RtlGetOwnerSecurityDescriptor(fcb->sd, &owner, &defaulted);
    if (!NT_SUCCESS(Status)) {
        WARN("RtlGetOwnerSecurityDescriptor returned %08lx\n", Status);
        fcb->sd_dirty = true;
    } else {
        fcb->inode_item.uid = sid_to_uid(owner);
        fcb->sd_dirty = fcb->inode_item.uid == UID_NOBODY;
    }

    find_gid(fcb, parfcb, &subjcont);

    SeReleaseSubjectContext(&subjcont);

    ExAcquireResourceExclusiveLite(&Vcb->fileref_lock, true);
    acquire_fcb_lock_exclusive(Vcb);

    if (bmn->inode == 0) {
        fcb->inode = InterlockedIncrement64(&parfcb->subvol->lastinode);
        fcb->hash = calc_crc32c(0xffffffff, (uint8_t*)&fcb->inode, sizeof(uint64_t));
    } else {
        if (bmn->inode > (uint64_t)parfcb->subvol->lastinode) {
            fcb->inode = parfcb->subvol->lastinode = bmn->inode;
            fcb->hash = calc_crc32c(0xffffffff, (uint8_t*)&fcb->inode, sizeof(uint64_t));
        } else {
            uint32_t hash = calc_crc32c(0xffffffff, (uint8_t*)&bmn->inode, sizeof(uint64_t));

            Status = check_inode_used(Vcb, parfcb->subvol, bmn->inode, hash, Irp);
            if (NT_SUCCESS(Status)) { // STATUS_SUCCESS means inode found
                release_fcb_lock(Vcb);
                ExReleaseResourceLite(&Vcb->fileref_lock);

                WARN("inode collision\n");
                reap_fcb(fcb);
                Status = STATUS_OBJECT_NAME_COLLISION;
                goto end;
            } else if (Status != STATUS_NOT_FOUND) {
                ERR("check_inode_used returned %08lx\n", Status);

                release_fcb_lock(Vcb);
                ExReleaseResourceLite(&Vcb->fileref_lock);
                reap_fcb(fcb);
                goto end;
            }

            fcb->inode = bmn->inode;
            fcb->hash = hash;
        }
    }

    if (fcb->type == BTRFS_FT_DIR) {
        Status = add_dir_hash(fcb);
        if (!NT_SUCCESS(Status)) {
            release_fcb_lock(Vcb);
            ExReleaseResourceLite(&Vcb->fileref_lock);
            reap_fcb(fcb);
            goto end;
        }
    }

    fileref = create_fileref(Vcb);
    if (!fileref) {
        release_fcb_lock(Vcb);
        ExReleaseResourceLite(&Vcb->fileref_lock);

        ERR("out of memory\n");
        reap_fcb(fcb);
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto end;
    }

    fileref->fcb = fcb;

    fcb->created = true;
    fileref->created = true;

    fcb->subvol->root_item.ctransid = Vcb->superblock.generation;
    fcb->subvol->root_item.ctime = now;

    // Check again, as somebody might have created a file with this name or deleted the directory since we
    // last looked. Deleting it takes fileref_lock, so neither can happen from here on.
    ExAcquireResourceExclusiveLite(&parfcb->nonpaged->dir_children_lock, true);

    if (parfileref->deleted)
        Status = STATUS_FILE_DELETED;
    else
        Status = find_file_in_dir(&name, parfcb, &subvol, &inode, &dc, true);

    if (Status != STATUS_OBJECT_NAME_NOT_FOUND) {
        ExReleaseResourceLite(&parfcb->nonpaged->dir_children_lock);

        if (NT_SUCCESS(Status))
            Status = STATUS_OBJECT_NAME_COLLISION;
        else if (Status != STATUS_FILE_DELETED)
            ERR("find_file_in_dir returned %08lx\n", Status);

        reap_fileref(Vcb, fileref);
        reap_fcb(fcb);
        release_fcb_lock(Vcb);
        ExReleaseResourceLite(&Vcb->fileref_lock);
        goto end;
    }

    // no rollback machinery, as this is the only thing that can fail
    Status = add_dir_child(parfileref->fcb, fcb->inode, false, &utf8, &name,
                           fcb->type, &dc, NULL);
    if (!NT_SUCCESS(Status)) {
        ExReleaseResourceLite(&parfcb->nonpaged->dir_children_lock);
        ERR("add_dir_child returned %08lx\n", Status);
        reap_fileref(Vcb, fileref);
        reap_fcb(fcb);
        release_fcb_lock(Vcb);
        ExReleaseResourceLite(&Vcb->fileref_lock);
        goto end;
    }

    fileref->parent = parfileref;

    mark_fcb_dirty(fcb);
    mark_fileref_dirty(fileref);

    fileref->dc = dc;
    dc->fileref = fileref;

    InsertTailList(&parfileref->children, &fileref->list_entry);
    ExReleaseResourceLite(&parfcb->nonpaged->dir_children_lock);

    increase_fileref_refcount(parfileref);

    add_fcb_to_subvol(fcb);
    InsertTailList(&Vcb->all_fcbs, &fcb->list_entry_all);

    if (bmn->type == BTRFS_FT_DIR)
        fileref->fcb->fileref = fileref;

    ExAcquireResourceExclusiveLite(parfcb->Header.Resource, true);
    parfcb->inode_item.size += utf8.Length * 2;
    parfcb->inode_item.transid = Vcb->superblock.generation;
    parfcb->inode_item.sequence++;

    if (!parccb->user_set_change_time)
        parfcb->inode_item.ctime = now;

    if (!parccb->user_set_write_time)
        parfcb->inode_item.mtime = now;

    parfcb->subvol->fcbs_version++;

    ExReleaseResourceLite(parfcb->Header.Resource);
    release_fcb_lock(Vcb);
    ExReleaseResourceLite(&Vcb->fileref_lock);

    parfcb->inode_item_changed = true;
    mark_fcb_dirty(parfcb);

    send_notification_fileref(fileref, bmn->type == BTRFS_FT_DIR ? FILE_NOTIFY_CHANGE_DIR_NAME : FILE_NOTIFY_CHANGE_FILE_NAME, FILE_ACTION_ADDED, NULL);

    if (!parccb->user_set_write_time)
        queue_notification_fcb(parfileref, FILE_NOTIFY_CHANGE_LAST_WRITE, FILE_ACTION_MODIFIED, NULL);

    free_fileref(fileref); // the commit still has a reference

    Status = STATUS_SUCCESS;

end:
    ExReleaseResourceLite(&Vcb->tree_lock);
    ExFreePool(utf8.Buffer);

    return Status;
}

static void mark_subvol_dirty(device_extension* Vcb, root* r) {
    if (!r->dirty) {
        ExAcquireResourceExclusiveLite(&Vcb->dirty_subvols_lock, true);

        if (!r->dirty) {
            r->dirty = true;
            InsertTailList(&Vcb->dirty_subvols, &r->list_entry_dirty);
        }

        ExReleaseResourceLite(&Vcb->dirty_subvols_lock);
    }

    Vcb->need_write = true;
}

static NTSTATUS recvd_subvol(device_extension* Vcb, PFILE_OBJECT FileObject, void* data, ULONG datalen, KPROCESSOR_MODE processor_mode) {
    btrfs_received_subvol* brs = (btrfs_received_subvol*)data;
    fcb* fcb;
    NTSTATUS Status;
    LARGE_INTEGER time;
    struct btrfs_timespec now;

    TRACE("(%p, %p, %p, %lu)\n", Vcb, FileObject, data, datalen);

    if (!data || datalen < sizeof(btrfs_received_subvol))
        return STATUS_INVALID_PARAMETER;

    if (!FileObject || !FileObject->FsContext || FileObject->FsContext == Vcb->volume_fcb)
        return STATUS_INVALID_PARAMETER;

    fcb = FileObject->FsContext;

    if (!fcb->subvol)
        return STATUS_INVALID_PARAMETER;

    if (!SeSinglePrivilegeCheck(RtlConvertLongToLuid(SE_MANAGE_VOLUME_PRIVILEGE), processor_mode))
        return STATUS_PRIVILEGE_NOT_HELD;

    ExAcquireResourceSharedLite(&Vcb->tree_lock, true);

    if (Vcb->readonly) {
        Status = STATUS_MEDIA_WRITE_PROTECTED;
        goto end;
    }

    if (fcb->subvol->dropped) {
        Status = STATUS_FILE_DELETED;
        goto end;
    }

    if (fcb->subvol->root_item.rtransid != 0) {
        WARN("subvol already has received information set\n");
        Status = STATUS_INVALID_PARAMETER;
        goto end;
    }

    KeQuerySystemTime(&time);
    win_time_to_unix(time, &now);

    RtlCopyMemory(&fcb->subvol->root_item.received_uuid, &brs->uuid, BTRFS_UUID_SIZE);
    fcb->subvol->root_item.stransid = brs->generation;
    fcb->subvol->root_item.rtransid = Vcb->superblock.generation;
    fcb->subvol->root_item.rtime = now;

    fcb->subvol->received = true;
    mark_subvol_dirty(Vcb, fcb->subvol);

    Status = STATUS_SUCCESS;

end:
    ExReleaseResourceLite(&Vcb->tree_lock);

    return Status;
}

static NTSTATUS fsctl_get_xattrs(device_extension* Vcb, PFILE_OBJECT FileObject, void* data, ULONG datalen, ULONG_PTR* retlen,
                                 KPROCESSOR_MODE processor_mode) {
    LIST_ENTRY* le;
    btrfs_set_xattr* bsxa;
    ULONG reqlen = (ULONG)offsetof(btrfs_set_xattr, data[0]);
    fcb* fcb;
    ccb* ccb;

    if (!data || datalen < reqlen)
        return STATUS_INVALID_PARAMETER;

    if (!FileObject || !FileObject->FsContext || !FileObject->FsContext2 || FileObject->FsContext == Vcb->volume_fcb)
        return STATUS_INVALID_PARAMETER;

    fcb = FileObject->FsContext;
    ccb = FileObject->FsContext2;

    if (fcb->ads) // these belong to the file
        fcb = ccb->fileref->parent->fcb;

    if (!(ccb->access & (FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES)) && processor_mode == UserMode) {
        WARN("insufficient privileges\n");
        return STATUS_ACCESS_DENIED;
    }

    ExAcquireResourceSharedLite(fcb->Header.Resource, true);

    le = fcb->xattrs.Flink;
    while (le != &fcb->xattrs) {
        xattr* xa = CONTAINING_RECORD(le, xattr, list_entry);

        if (xa->valuelen > 0)
            reqlen += (ULONG)offsetof(btrfs_set_xattr, data[0]) + xa->namelen + xa->valuelen;

        le = le->Flink;
    }

    if (datalen < reqlen) {
        ExReleaseResourceLite(fcb->Header.Resource);
        return STATUS_BUFFER_OVERFLOW;
    }

    bsxa = (btrfs_set_xattr*)data;

    if (reqlen > 0) {
        le = fcb->xattrs.Flink;
        while (le != &fcb->xattrs) {
            xattr* xa = CONTAINING_RECORD(le, xattr, list_entry);

            if (xa->valuelen > 0) {
                bsxa->namelen = xa->namelen;
                bsxa->valuelen = xa->valuelen;
                memcpy(bsxa->data, xa->data, xa->namelen + xa->valuelen);

                bsxa = (btrfs_set_xattr*)&bsxa->data[xa->namelen + xa->valuelen];
            }

            le = le->Flink;
        }
    }

    bsxa->namelen = 0;
    bsxa->valuelen = 0;

    *retlen = reqlen;

    ExReleaseResourceLite(fcb->Header.Resource);

    return STATUS_SUCCESS;
}

static NTSTATUS fsctl_set_xattr(device_extension* Vcb, PFILE_OBJECT FileObject, void* data, ULONG datalen, PIRP Irp) {
    NTSTATUS Status;
    btrfs_set_xattr* bsxa;
    xattr* xa;
    fcb* fcb;
    ccb* ccb;
    file_ref* fileref;
    LIST_ENTRY* le;
    PSECURITY_DESCRIPTOR old_sd;
    bool is_ntacl;

    static const char stream_pref[] = "user.";

    TRACE("(%p, %p, %p, %lu)\n", Vcb, FileObject, data, datalen);

    if (!data || datalen < sizeof(btrfs_set_xattr))
        return STATUS_INVALID_PARAMETER;

    bsxa = (btrfs_set_xattr*)data;

    if (datalen < offsetof(btrfs_set_xattr, data[0]) + bsxa->namelen + bsxa->valuelen)
        return STATUS_INVALID_PARAMETER;

    if (bsxa->namelen == 0 || bsxa->namelen > 255) // same limits as Linux and btrfs check
        return STATUS_OBJECT_NAME_INVALID;

    if (bsxa->namelen + bsxa->valuelen + sizeof(struct btrfs_header) + sizeof(struct btrfs_item) + sizeof(struct btrfs_dir_item) > Vcb->superblock.nodesize)
        return STATUS_INVALID_PARAMETER;

    if (!FileObject || !FileObject->FsContext || !FileObject->FsContext2 || FileObject->FsContext == Vcb->volume_fcb)
        return STATUS_INVALID_PARAMETER;

    if (Vcb->readonly)
        return STATUS_MEDIA_WRITE_PROTECTED;

    fcb = FileObject->FsContext;
    ccb = FileObject->FsContext2;
    fileref = ccb->fileref;

    if (fcb->ads) { // these belong to the file
        fileref = fileref->parent;
        fcb = fileref->fcb;
    }

    if (is_subvol_readonly(fcb->subvol, Irp))
        return STATUS_ACCESS_DENIED;

    if (!(ccb->access & FILE_WRITE_ATTRIBUTES) && Irp->RequestorMode == UserMode) {
        WARN("insufficient privileges\n");
        return STATUS_ACCESS_DENIED;
    }

    file_ref* parent = NULL;

    is_ntacl = bsxa->namelen == sizeof(EA_NTACL) - 1 &&
               RtlCompareMemory(bsxa->data, EA_NTACL, sizeof(EA_NTACL) - 1) == sizeof(EA_NTACL) - 1;

    ExAcquireResourceSharedLite(&Vcb->tree_lock, true);

    if (is_ntacl) {
        // Hold fileref_lock shared so fileref->parent can't change (rename) or race with
        // delete_fileref's opposite fcb -> parent lock order.
        ExAcquireResourceSharedLite(&Vcb->fileref_lock, true);
        parent = fileref->parent;
        if (parent)
            ExAcquireResourceSharedLite(parent->fcb->Header.Resource, true); // for SD
    }

    ExAcquireResourceExclusiveLite(fcb->Header.Resource, true);

    if (is_ntacl) {
        if ((!(ccb->access & WRITE_DAC) || !(ccb->access & WRITE_OWNER)) && Irp->RequestorMode == UserMode) {
            WARN("insufficient privileges\n");
            Status = STATUS_ACCESS_DENIED;
            goto end;
        }

        if (!SeSinglePrivilegeCheck(RtlConvertLongToLuid(SE_MANAGE_VOLUME_PRIVILEGE), Irp->RequestorMode)) {
            Status = STATUS_PRIVILEGE_NOT_HELD;
            goto end;
        }

        old_sd = fcb->sd;
        fcb->sd = NULL;

        if (bsxa->valuelen > 0 && RtlValidRelativeSecurityDescriptor(bsxa->data + bsxa->namelen, bsxa->valuelen, OWNER_SECURITY_INFORMATION)) {
            fcb->sd = ExAllocatePoolWithTag(PagedPool, bsxa->valuelen, ALLOC_TAG);

            if (fcb->sd) {
                RtlCopyMemory(fcb->sd, bsxa->data + bsxa->namelen, bsxa->valuelen);
                fcb->sd_deleted = false; // it might have been deleted since the last commit
                Status = STATUS_SUCCESS;
            } else
                Status = STATUS_INSUFFICIENT_RESOURCES;
        } else {
            Status = fcb_get_sd(fcb, fileref->parent ? fileref->parent->fcb : NULL, false, Irp);

            if (NT_SUCCESS(Status))
                fcb->sd_deleted = true;
        }

        if (!NT_SUCCESS(Status)) { // every file needs one, as the next open is checked against it
            ERR("couldn't replace the security descriptor: %08lx\n", Status);

            if (fcb->sd)
                ExFreePool(fcb->sd);

            fcb->sd = old_sd;
            goto end;
        }

        if (old_sd)
            ExFreePool(old_sd);

        fcb->sd_dirty = true;
        mark_fcb_dirty(fcb);

        Status = STATUS_SUCCESS;
        goto end;
    } else if (bsxa->namelen == sizeof(EA_DOSATTRIB) - 1 && RtlCompareMemory(bsxa->data, EA_DOSATTRIB, sizeof(EA_DOSATTRIB) - 1) == sizeof(EA_DOSATTRIB) - 1) {
        ULONG atts;

        if (bsxa->valuelen > 0 && get_file_attributes_from_xattr(bsxa->data + bsxa->namelen, bsxa->valuelen, &atts)) {
            fcb->atts = atts;

            if (fcb->type == BTRFS_FT_DIR)
                fcb->atts |= FILE_ATTRIBUTE_DIRECTORY;
            else if (fcb->type == BTRFS_FT_SYMLINK)
                fcb->atts |= FILE_ATTRIBUTE_REPARSE_POINT;

            if (fcb->inode == BTRFS_FIRST_FREE_OBJECTID) {
                if (fcb->subvol->root_item.flags & BTRFS_ROOT_SUBVOL_RDONLY)
                    fcb->atts |= FILE_ATTRIBUTE_READONLY;
                else
                    fcb->atts &= ~FILE_ATTRIBUTE_READONLY;
            }

            fcb->atts_deleted = false;
        } else {
            bool hidden = fileref && fileref->dc && fileref->dc->utf8.Buffer && fileref->dc->utf8.Buffer[0] == '.';

            fcb->atts = get_file_attributes(Vcb, fcb->subvol, fcb->inode, fcb->type, hidden, true, Irp);
            fcb->atts_deleted = true;
        }

        fcb->atts_changed = true;
        mark_fcb_dirty(fcb);

        Status = STATUS_SUCCESS;
        goto end;
    } else if (bsxa->namelen == sizeof(EA_REPARSE) - 1 && RtlCompareMemory(bsxa->data, EA_REPARSE, sizeof(EA_REPARSE) - 1) == sizeof(EA_REPARSE) - 1) {
        char* value = NULL;

        if (bsxa->valuelen > 0) { // before freeing the old one, in case there isn't enough memory
            value = ExAllocatePoolWithTag(PagedPool, bsxa->valuelen, ALLOC_TAG);
            if (!value) {
                ERR("out of memory\n");
                Status = STATUS_INSUFFICIENT_RESOURCES;
                goto end;
            }

            RtlCopyMemory(value, bsxa->data + bsxa->namelen, bsxa->valuelen);
        }

        if (fcb->reparse_xattr.Buffer)
            ExFreePool(fcb->reparse_xattr.Buffer);

        fcb->reparse_xattr.Buffer = value;
        fcb->reparse_xattr.Length = fcb->reparse_xattr.MaximumLength = bsxa->valuelen;

        fcb->reparse_xattr_changed = true;
        mark_fcb_dirty(fcb);

        Status = STATUS_SUCCESS;
        goto end;
    } else if (bsxa->namelen == sizeof(EA_EA) - 1 && RtlCompareMemory(bsxa->data, EA_EA, sizeof(EA_EA) - 1) == sizeof(EA_EA) - 1) {
        ULONG ealen = 0;
        char* value = NULL;

        if (!(ccb->access & FILE_WRITE_EA) && Irp->RequestorMode == UserMode) {
            WARN("insufficient privileges\n");
            Status = STATUS_ACCESS_DENIED;
            goto end;
        }

        if (bsxa->valuelen > 0) {
            ULONG offset;

            Status = IoCheckEaBufferValidity((FILE_FULL_EA_INFORMATION*)(bsxa->data + bsxa->namelen), bsxa->valuelen, &offset);

            if (!NT_SUCCESS(Status))
                WARN("IoCheckEaBufferValidity returned %08lx (error at offset %lu)\n", Status, offset);
            else {
                FILE_FULL_EA_INFORMATION* eainfo;

                // before freeing the old ones, in case there isn't enough memory
                value = ExAllocatePoolWithTag(PagedPool, bsxa->valuelen, ALLOC_TAG);
                if (!value) {
                    ERR("out of memory\n");
                    Status = STATUS_INSUFFICIENT_RESOURCES;
                    goto end;
                }

                RtlCopyMemory(value, bsxa->data + bsxa->namelen, bsxa->valuelen);

                // calculate ealen
                eainfo = (FILE_FULL_EA_INFORMATION*)(bsxa->data + bsxa->namelen);
                do {
                    ealen += ea_entry_size(eainfo->EaNameLength, eainfo->EaValueLength);

                    if (eainfo->NextEntryOffset == 0)
                        break;

                    eainfo = (FILE_FULL_EA_INFORMATION*)(((uint8_t*)eainfo) + eainfo->NextEntryOffset);
                } while (true);
            }
        }

        if (fcb->ea_xattr.Buffer)
            ExFreePool(fcb->ea_xattr.Buffer);

        fcb->ea_xattr.Buffer = value;
        fcb->ea_xattr.Length = fcb->ea_xattr.MaximumLength = value ? bsxa->valuelen : 0;
        fcb->ealen = ealen;
        fcb->ea_changed = true;
        mark_fcb_dirty(fcb);

        Status = STATUS_SUCCESS;
        goto end;
    } else if (bsxa->namelen == sizeof(EA_CASE_SENSITIVE) - 1 && RtlCompareMemory(bsxa->data, EA_CASE_SENSITIVE, sizeof(EA_CASE_SENSITIVE) - 1) == sizeof(EA_CASE_SENSITIVE) - 1) {
        fcb->case_sensitive = bsxa->valuelen > 0 && bsxa->data[bsxa->namelen] == '1';
        mark_fcb_dirty(fcb);

        Status = STATUS_SUCCESS;
        goto end;
    } else if (bsxa->namelen == sizeof(EA_PROP_COMPRESSION) - 1 && RtlCompareMemory(bsxa->data, EA_PROP_COMPRESSION, sizeof(EA_PROP_COMPRESSION) - 1) == sizeof(EA_PROP_COMPRESSION) - 1) {
        static const char lzo[] = "lzo";
        static const char zlib[] = "zlib";
        static const char zstd[] = "zstd";

        if (bsxa->valuelen == sizeof(zstd) - 1 && RtlCompareMemory(bsxa->data + bsxa->namelen, zstd, bsxa->valuelen) == bsxa->valuelen)
            fcb->prop_compression = PropCompression_ZSTD;
        else if (bsxa->valuelen == sizeof(lzo) - 1 && RtlCompareMemory(bsxa->data + bsxa->namelen, lzo, bsxa->valuelen) == bsxa->valuelen)
            fcb->prop_compression = PropCompression_LZO;
        else if (bsxa->valuelen == sizeof(zlib) - 1 && RtlCompareMemory(bsxa->data + bsxa->namelen, zlib, bsxa->valuelen) == bsxa->valuelen)
            fcb->prop_compression = PropCompression_Zlib;
        else
            fcb->prop_compression = PropCompression_None;

        if (fcb->prop_compression != PropCompression_None) {
            fcb->inode_item.flags |= BTRFS_INODE_COMPRESS;
            fcb->inode_item_changed = true;
        }

        fcb->prop_compression_changed = true;
        mark_fcb_dirty(fcb);

        Status = STATUS_SUCCESS;
        goto end;
    } else if (bsxa->namelen >= (sizeof(stream_pref) - 1) && RtlCompareMemory(bsxa->data, stream_pref, sizeof(stream_pref) - 1) == sizeof(stream_pref) - 1) {
        // don't allow xattrs beginning with user., as these appear as streams instead
        Status = STATUS_OBJECT_NAME_INVALID;
        goto end;
    }

    xa = ExAllocatePoolWithTag(PagedPool, offsetof(xattr, data[0]) + bsxa->namelen + bsxa->valuelen, ALLOC_TAG);
    if (!xa) {
        ERR("out of memory\n");
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto end;
    }

    le = fcb->xattrs.Flink;
    while (le != &fcb->xattrs) {
        xattr* xa2 = CONTAINING_RECORD(le, xattr, list_entry);

        if (xa2->namelen == bsxa->namelen && RtlCompareMemory(xa2->data, bsxa->data, xa2->namelen) == xa2->namelen) {
            RemoveEntryList(&xa2->list_entry);
            ExFreePool(xa2);
            break;
        }

        le = le->Flink;
    }

    xa->namelen = bsxa->namelen;
    xa->valuelen = bsxa->valuelen;
    xa->dirty = true;
    RtlCopyMemory(xa->data, bsxa->data, bsxa->namelen + bsxa->valuelen);

    InsertTailList(&fcb->xattrs, &xa->list_entry);

    fcb->xattrs_changed = true;
    mark_fcb_dirty(fcb);

    Status = STATUS_SUCCESS;

end:
    ExReleaseResourceLite(fcb->Header.Resource);

    if (is_ntacl) {
        if (parent)
            ExReleaseResourceLite(parent->fcb->Header.Resource);
        ExReleaseResourceLite(&Vcb->fileref_lock);
    }

    ExReleaseResourceLite(&Vcb->tree_lock);

    return Status;
}

static NTSTATUS reserve_subvol(device_extension* Vcb, PFILE_OBJECT FileObject, PIRP Irp) {
    fcb* fcb;
    ccb* ccb;

    TRACE("(%p, %p)\n", Vcb, FileObject);

    // "Reserving" a readonly subvol allows the calling process to write into it until the handle is closed.

    if (!SeSinglePrivilegeCheck(RtlConvertLongToLuid(SE_MANAGE_VOLUME_PRIVILEGE), Irp->RequestorMode))
        return STATUS_PRIVILEGE_NOT_HELD;

    if (!FileObject || !FileObject->FsContext || !FileObject->FsContext2 || FileObject->FsContext == Vcb->volume_fcb)
        return STATUS_INVALID_PARAMETER;

    fcb = FileObject->FsContext;
    ccb = FileObject->FsContext2;

    if (!(fcb->subvol->root_item.flags & BTRFS_ROOT_SUBVOL_RDONLY))
        return STATUS_INVALID_PARAMETER;

    // two programs could try this at the same time
    if (InterlockedCompareExchangePointer((void**)&fcb->subvol->reserved, PsGetCurrentProcess(), NULL))
        return STATUS_INVALID_PARAMETER;

    ccb->reserving = true;

    return STATUS_SUCCESS;
}

// Puts the path from the root of the volume into us, as far as it fits, and the subvolume containing r into
// parent.
static NTSTATUS get_subvol_path(device_extension* Vcb, root* r, UNICODE_STRING* us, uint64_t* parent, PIRP Irp) {
    NTSTATUS Status;
    file_ref* fr;

    us->Length = 0;

    ExAcquireResourceExclusiveLite(&Vcb->fileref_lock, true);

    Status = open_fileref_by_inode(Vcb, r, r->root_item.root_dirid, &fr, Irp);
    if (!NT_SUCCESS(Status)) {
        ExReleaseResourceLite(&Vcb->fileref_lock);
        WARN("open_fileref_by_inode returned %08lx\n", Status);
        return Status;
    }

    Status = fileref_get_filename(fr, us, NULL, NULL);
    if (!NT_SUCCESS(Status) && Status != STATUS_BUFFER_OVERFLOW)
        ERR("fileref_get_filename returned %08lx\n", Status);

    if (parent) // if a subvolume is mounted as the root, it has no parent in memory
        *parent = fr->parent ? fr->parent->fcb->subvol->id : r->parent;

    free_fileref(fr);

    ExReleaseResourceLite(&Vcb->fileref_lock);

    return Status;
}

static NTSTATUS find_subvol(device_extension* Vcb, void* in, ULONG inlen, void* out, ULONG outlen, ULONG_PTR* retlen, PIRP Irp) {
    btrfs_find_subvol* bfs;
    NTSTATUS Status = STATUS_NOT_FOUND;
    LIST_ENTRY* le;
    root* found = NULL;

    if (!in || inlen < sizeof(btrfs_find_subvol))
        return STATUS_INVALID_PARAMETER;

    if (!out || outlen < sizeof(WCHAR))
        return STATUS_INVALID_PARAMETER;

    if (!SeSinglePrivilegeCheck(RtlConvertLongToLuid(SE_MANAGE_VOLUME_PRIVILEGE), Irp->RequestorMode))
        return STATUS_PRIVILEGE_NOT_HELD;

    bfs = (btrfs_find_subvol*)in;

    ExAcquireResourceSharedLite(&Vcb->tree_lock, true);

    // Search the roots in memory, as the UUID tree and root tree on disk don't include anything changed since
    // the last commit, such as a subvolume received just before this one.
    le = Vcb->roots.Flink;
    while (le != &Vcb->roots) {
        root* r = CONTAINING_RECORD(le, root, list_entry);

        if (RtlCompareMemory(r->root_item.uuid, bfs->uuid, BTRFS_UUID_SIZE) == BTRFS_UUID_SIZE &&
            (bfs->ctransid == 0 || r->root_item.ctransid == bfs->ctransid)) {
            found = r;
            break;
        }

        // A received subvolume is identified by the transaction ID of the one that was sent, as its own
        // ctransid is different.
        if (!found && r->root_item.rtransid != 0 && RtlCompareMemory(r->root_item.received_uuid, bfs->uuid, BTRFS_UUID_SIZE) == BTRFS_UUID_SIZE &&
            (bfs->ctransid == 0 || r->root_item.stransid == bfs->ctransid))
            found = r;

        le = le->Flink;
    }

    if (found) {
        UNICODE_STRING us;

        TRACE("found subvol %I64x\n", found->id);

        us.Buffer = out;
        us.MaximumLength = (USHORT)min(0xffff, outlen) - sizeof(WCHAR);

        Status = get_subvol_path(Vcb, found, &us, NULL, Irp);

        if (NT_SUCCESS(Status) || Status == STATUS_BUFFER_OVERFLOW) {
            us.Buffer[us.Length / sizeof(WCHAR)] = 0;
            *retlen = us.Length + sizeof(WCHAR);
        }
    }

    ExReleaseResourceLite(&Vcb->tree_lock);

    return Status;
}

// Lists all subvolumes except for the top-level one, in no particular order. An empty list is a single entry
// with an ID of 0.
static NTSTATUS get_subvols(device_extension* Vcb, void* data, ULONG length, PIRP Irp) {
    NTSTATUS Status = STATUS_SUCCESS;
    uint8_t* pos = data;
    btrfs_subvol* last = NULL;
    UNICODE_STRING us;
    LIST_ENTRY* le;

    // this would reveal the paths of subvolumes in directories that the user can't open
    if (!SeSinglePrivilegeCheck(RtlConvertLongToLuid(SE_MANAGE_VOLUME_PRIVILEGE), Irp->RequestorMode))
        return STATUS_PRIVILEGE_NOT_HELD;

    if (!data)
        return STATUS_INVALID_PARAMETER;

    if (length < sizeof(btrfs_subvol))
        return STATUS_BUFFER_OVERFLOW;

    RtlZeroMemory(data, sizeof(btrfs_subvol));

    us.MaximumLength = 0xfffe;
    us.Buffer = ExAllocatePoolWithTag(PagedPool, us.MaximumLength, ALLOC_TAG);
    if (!us.Buffer) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    ExAcquireResourceSharedLite(&Vcb->tree_lock, true);

    le = Vcb->roots.Flink;
    while (le != &Vcb->roots) {
        root* r = CONTAINING_RECORD(le, root, list_entry);
        btrfs_subvol bs;
        ULONG entry_len;

        // no references means that Linux hasn't finished deleting it
        if (r->id < 0x100 || r->id >= 0x8000000000000000 || r->root_item.refs == 0) {
            le = le->Flink;
            continue;
        }

        RtlZeroMemory(&bs, sizeof(bs));

        bs.Status = get_subvol_path(Vcb, r, &us, &bs.parent, Irp);

        if (bs.Status == STATUS_OBJECT_NAME_NOT_FOUND) { // deleted
            le = le->Flink;
            continue;
        }

        if (bs.Status == STATUS_INSUFFICIENT_RESOURCES) {
            Status = bs.Status;
            break;
        }

        if (!NT_SUCCESS(bs.Status))
            us.Length = 0;

        entry_len = (ULONG)sector_align(offsetof(btrfs_subvol, name[0]) + us.Length, sizeof(uint64_t));

        if (length < max(entry_len, sizeof(btrfs_subvol))) {
            Status = STATUS_BUFFER_OVERFLOW;
            break;
        }

        bs.readonly = r->root_item.flags & BTRFS_ROOT_SUBVOL_RDONLY ? true : false;
        bs.id = r->id;
        bs.generation = r->root_item.generation;
        bs.otransid = r->root_item.otransid;
        bs.otime = unix_time_to_win(&r->root_item.otime);
        RtlCopyMemory(bs.uuid, r->root_item.uuid, BTRFS_UUID_SIZE);
        RtlCopyMemory(bs.parent_uuid, r->root_item.parent_uuid, BTRFS_UUID_SIZE);
        RtlCopyMemory(bs.received_uuid, r->root_item.received_uuid, BTRFS_UUID_SIZE);
        bs.namelen = us.Length;

        if (last)
            last->next_entry = (uint32_t)(pos - (uint8_t*)last);

        last = (btrfs_subvol*)pos;
        RtlCopyMemory(last, &bs, offsetof(btrfs_subvol, name[0]));
        RtlCopyMemory(last->name, us.Buffer, us.Length);

        pos += entry_len;
        length -= entry_len;

        le = le->Flink;
    }

    ExReleaseResourceLite(&Vcb->tree_lock);

    ExFreePool(us.Buffer);

    return Status;
}

static NTSTATUS resize_device(device_extension* Vcb, void* data, ULONG len, PIRP Irp) {
    btrfs_resize* br = (btrfs_resize*)data;
    NTSTATUS Status;
    LIST_ENTRY* le;
    device* dev = NULL;

    TRACE("(%p, %p, %lu)\n", Vcb, data, len);

    if (!data || len < sizeof(btrfs_resize) || (br->size & (Vcb->superblock.sectorsize - 1)) != 0)
        return STATUS_INVALID_PARAMETER;

    if (!SeSinglePrivilegeCheck(RtlConvertLongToLuid(SE_MANAGE_VOLUME_PRIVILEGE), Irp->RequestorMode))
        return STATUS_PRIVILEGE_NOT_HELD;

    if (Vcb->readonly)
        return STATUS_MEDIA_WRITE_PROTECTED;

    ExAcquireResourceExclusiveLite(&Vcb->tree_lock, true);

    le = Vcb->devices.Flink;
    while (le != &Vcb->devices) {
        device* dev2 = CONTAINING_RECORD(le, device, list_entry);

        if (dev2->devitem.devid == br->device) {
            dev = dev2;
            break;
        }

        le = le->Flink;
    }

    if (!dev) {
        ERR("could not find device %I64x\n", br->device);
        Status = STATUS_INVALID_PARAMETER;
        goto end;
    }

    if (!dev->devobj) {
        ERR("trying to resize missing device\n");
        Status = STATUS_INVALID_PARAMETER;
        goto end;
    }

    if (dev->readonly) {
        ERR("trying to resize readonly device\n");
        Status = STATUS_INVALID_PARAMETER;
        goto end;
    }

    if (br->size > 0 && br->size < 0x100000) { // same limit as in add_device
        ERR("%I64x bytes would be too small\n", br->size);
        Status = STATUS_INVALID_PARAMETER;
        goto end;
    }

    if (br->size > 0 && dev->devitem.total_bytes == br->size) {
        TRACE("size unchanged, returning STATUS_SUCCESS\n");
        Status = STATUS_SUCCESS;
        goto end;
    }

    if (br->size > 0 && dev->devitem.total_bytes > br->size) { // shrink device
        bool need_balance = true;
        uint64_t old_size, delta;

        le = dev->space.list.Flink;
        while (le != &dev->space.list) {
            space* s = CONTAINING_RECORD(le, space, list_entry);

            if (s->address <= br->size && s->address + s->size >= dev->devitem.total_bytes) {
                need_balance = false;
                break;
            }

            le = le->Flink;
        }

        delta = dev->devitem.total_bytes - br->size;

        if (need_balance) {
            int i;

            Status = can_start_balance(Vcb);
            if (!NT_SUCCESS(Status))
                goto end;

            RtlZeroMemory(Vcb->balance.opts, sizeof(btrfs_balance_opts) * 3);

            for (i = 0; i < 3; i++) {
                Vcb->balance.opts[i].flags = BTRFS_BALANCE_OPTS_ENABLED | BTRFS_BALANCE_OPTS_DEVID | BTRFS_BALANCE_OPTS_DRANGE;
                Vcb->balance.opts[i].devid = dev->devitem.devid;
                Vcb->balance.opts[i].drange_start = br->size;
                Vcb->balance.opts[i].drange_end = dev->devitem.total_bytes;
            }

            Vcb->balance.paused = false;
            Vcb->balance.removing = false; // might still be set from removing a device earlier
            Vcb->balance.shrinking = true;

            Status = space_list_subtract2(&dev->space, br->size, delta,
                                          NULL, NULL);
            if (!NT_SUCCESS(Status))
                goto end;

            Status = start_balance_thread(Vcb);
            if (!NT_SUCCESS(Status)) {
                NTSTATUS Status2 = regenerate_space_list(Vcb, dev);

                if (!NT_SUCCESS(Status2))
                    WARN("regenerate_space_list returned %08lx\n", Status2);

                goto end;
            }

            Status = STATUS_MORE_PROCESSING_REQUIRED;

            goto end;
        }

        // first, as when extending below
        Status = space_list_subtract2(&dev->space, br->size, delta,
                                      NULL, NULL);
        if (!NT_SUCCESS(Status))
            goto end;

        old_size = dev->devitem.total_bytes;
        dev->devitem.total_bytes = br->size;

        Status = update_dev_item(Vcb, dev, Irp);
        if (!NT_SUCCESS(Status)) {
            ERR("update_dev_item returned %08lx\n", Status);
            dev->devitem.total_bytes = old_size;
            space_list_add2(&dev->space, br->size, delta, NULL, NULL);
            goto end;
        }

        Vcb->superblock.total_bytes -= delta;
    } else { // extend device
        GET_LENGTH_INFORMATION gli;
        uint64_t old_size, delta;

        Status = dev_ioctl(dev->devobj, IOCTL_DISK_GET_LENGTH_INFO, NULL, 0,
                           &gli, sizeof(gli), true, NULL);
        if (!NT_SUCCESS(Status)) {
            ERR("IOCTL_DISK_GET_LENGTH_INFO returned %08lx\n", Status);
            goto end;
        }

        if (br->size == 0) {
            br->size = gli.Length.QuadPart & ~(uint64_t)(Vcb->superblock.sectorsize - 1);

            if (dev->devitem.total_bytes == br->size) {
                TRACE("size unchanged, returning STATUS_SUCCESS\n");
                Status = STATUS_SUCCESS;
                goto end;
            }

            if (br->size < dev->devitem.total_bytes) {
                ERR("device has shrunk to %I64x bytes, less than its size in the filesystem (%I64x)\n", br->size, dev->devitem.total_bytes);
                Status = STATUS_INTERNAL_ERROR;
                goto end;
            }
        } else if ((uint64_t)gli.Length.QuadPart < br->size) {
            ERR("device was %I64x bytes, trying to extend to %I64x\n", gli.Length.QuadPart, br->size);
            Status = STATUS_INVALID_PARAMETER;
            goto end;
        }

        delta = br->size - dev->devitem.total_bytes;

        old_size = dev->devitem.total_bytes;

        // first, as this needs memory, and there's no way to undo update_dev_item if that fails
        Status = space_list_add2(&dev->space, old_size, delta, NULL, NULL);
        if (!NT_SUCCESS(Status))
            goto end;

        dev->devitem.total_bytes = br->size;

        Status = update_dev_item(Vcb, dev, Irp);
        if (!NT_SUCCESS(Status)) {
            ERR("update_dev_item returned %08lx\n", Status);
            dev->devitem.total_bytes = old_size;
            space_list_subtract2(&dev->space, old_size, delta, NULL, NULL);
            goto end;
        }

        Vcb->superblock.total_bytes += delta;
    }

    Status = STATUS_SUCCESS;
    Vcb->need_write = true;

end:
    ExReleaseResourceLite(&Vcb->tree_lock);

    if (NT_SUCCESS(Status))
        FsRtlNotifyVolumeEvent(Vcb->root_file, FSRTL_VOLUME_CHANGE_SIZE);

    return Status;
}

static NTSTATUS fsctl_oplock(device_extension* Vcb, PIRP* Pirp) {
    NTSTATUS Status;
    PIRP Irp = *Pirp;
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    uint32_t fsctl = IrpSp->Parameters.FileSystemControl.FsControlCode;
    PFILE_OBJECT FileObject = IrpSp->FileObject;
    fcb* fcb = FileObject ? FileObject->FsContext : NULL;
    ccb* ccb = FileObject ? FileObject->FsContext2 : NULL;
    file_ref* fileref = ccb ? ccb->fileref : NULL;
    PREQUEST_OPLOCK_INPUT_BUFFER buf = NULL;
    bool oplock_request = false, oplock_ack = false;
    ULONG oplock_count = 0;

    if (!fcb) {
        ERR("fcb was NULL\n");
        return STATUS_INVALID_PARAMETER;
    }

    if (!fileref) {
        ERR("fileref was NULL\n");
        return STATUS_INVALID_PARAMETER;
    }

    if (fcb->type != BTRFS_FT_REG_FILE && fcb->type != BTRFS_FT_DIR)
        return STATUS_INVALID_PARAMETER;

    if (fsctl == FSCTL_REQUEST_OPLOCK) {
        if (IrpSp->Parameters.FileSystemControl.InputBufferLength < sizeof(REQUEST_OPLOCK_INPUT_BUFFER))
            return STATUS_BUFFER_TOO_SMALL;

        if (IrpSp->Parameters.FileSystemControl.OutputBufferLength < sizeof(REQUEST_OPLOCK_OUTPUT_BUFFER))
            return STATUS_BUFFER_TOO_SMALL;

        buf = Irp->AssociatedIrp.SystemBuffer;

        // flags are mutually exclusive
        if (buf->Flags & REQUEST_OPLOCK_INPUT_FLAG_REQUEST && buf->Flags & REQUEST_OPLOCK_INPUT_FLAG_ACK)
            return STATUS_INVALID_PARAMETER;

        oplock_request = buf->Flags & REQUEST_OPLOCK_INPUT_FLAG_REQUEST;
        oplock_ack = buf->Flags & REQUEST_OPLOCK_INPUT_FLAG_ACK;

        if (!oplock_request && !oplock_ack)
            return STATUS_INVALID_PARAMETER;
    }

    bool shared_request = (fsctl == FSCTL_REQUEST_OPLOCK_LEVEL_2) || (fsctl == FSCTL_REQUEST_OPLOCK && !(buf->RequestedOplockLevel & OPLOCK_LEVEL_CACHE_WRITE));

    // Nothing breaks a directory's oplock when a file in it is created, renamed or deleted, so anybody
    // caching a listing (SMB's directory leases) would never be told. So don't grant them, which is how it
    // was before Windows 8.
    if (fcb->type == BTRFS_FT_DIR) {
        TRACE("no oplocks on directories\n");
        return STATUS_INVALID_PARAMETER;
    }

    ExAcquireResourceSharedLite(&Vcb->tree_lock, true);

    ExAcquireResourceExclusiveLite(fcb->Header.Resource, true);

    if (fsctl == FSCTL_REQUEST_OPLOCK_LEVEL_1 || fsctl == FSCTL_REQUEST_BATCH_OPLOCK || fsctl == FSCTL_REQUEST_FILTER_OPLOCK ||
        fsctl == FSCTL_REQUEST_OPLOCK_LEVEL_2 || oplock_request) {
        if (shared_request) {
            if (fcb->type == BTRFS_FT_REG_FILE) {
                if (fFsRtlCheckLockForOplockRequest)
                    oplock_count = !fFsRtlCheckLockForOplockRequest(&fcb->lock, &fcb->Header.AllocationSize);
                else if (fFsRtlAreThereCurrentOrInProgressFileLocks)
                    oplock_count = fFsRtlAreThereCurrentOrInProgressFileLocks(&fcb->lock);
                else
                    oplock_count = FsRtlAreThereCurrentFileLocks(&fcb->lock);
            }
        } else
            oplock_count = fcb->open_count; // counts handles through any of the file's names, as the oplock belongs to the file
    }

    if ((fsctl == FSCTL_REQUEST_FILTER_OPLOCK || fsctl == FSCTL_REQUEST_BATCH_OPLOCK ||
        (fsctl == FSCTL_REQUEST_OPLOCK && buf->RequestedOplockLevel & OPLOCK_LEVEL_CACHE_HANDLE)) &&
        fileref->delete_on_close) {
        ExReleaseResourceLite(fcb->Header.Resource);
        ExReleaseResourceLite(&Vcb->tree_lock);
        return STATUS_DELETE_PENDING;
    }

    Status = FsRtlOplockFsctrl(fcb_oplock(fcb), Irp, oplock_count);

    *Pirp = NULL;

    fcb->Header.IsFastIoPossible = fast_io_possible(fcb);

    ExReleaseResourceLite(fcb->Header.Resource);
    ExReleaseResourceLite(&Vcb->tree_lock);

    return Status;
}

static NTSTATUS get_retrieval_pointers(device_extension* Vcb, PFILE_OBJECT FileObject, STARTING_VCN_INPUT_BUFFER* in,
                                       ULONG inlen, RETRIEVAL_POINTERS_BUFFER* out, ULONG outlen, ULONG_PTR* retlen) {
    NTSTATUS Status;
    fcb* fcb;

    TRACE("get_retrieval_pointers(%p, %p, %p, %lx, %p, %lx, %p)\n", Vcb, FileObject, in, inlen,
                                                                    out, outlen, retlen);

    if (!FileObject)
        return STATUS_INVALID_PARAMETER;

    fcb = FileObject->FsContext;

    if (!fcb)
        return STATUS_INVALID_PARAMETER;

    if (inlen < sizeof(STARTING_VCN_INPUT_BUFFER) || in->StartingVcn.QuadPart < 0)
        return STATUS_INVALID_PARAMETER;

    if (!out)
        return STATUS_INVALID_PARAMETER;

    if (outlen < offsetof(RETRIEVAL_POINTERS_BUFFER, Extents[0]))
        return STATUS_BUFFER_TOO_SMALL;

    ExAcquireResourceSharedLite(fcb->Header.Resource, true);

    try {
        LIST_ENTRY* le;
        ULONG max_entries = (ULONG)((outlen - offsetof(RETRIEVAL_POINTERS_BUFFER, Extents[0])) / sizeof(out->Extents[0]));
        ULONG count = 0;
        uint64_t want = (uint64_t)in->StartingVcn.QuadPart, pos = 0, end, last_start = 0;
        bool started = false, overflow = false;

        // Returns the file as runs of clusters. This covers [offset, offset + num_bytes) of each extent, and
        // the remainder up to the end of the file. Holes, gaps between extents and compressed data have no
        // LCN, as compressed data doesn't map cluster for cluster. Runs before the requested VCN are left
        // out, and contiguous runs are merged.
#define ADD_RUN(s, e, lcn) do { \
            uint64_t s_ = (s) >> Vcb->sector_shift, e_ = ((e) + Vcb->superblock.sectorsize - 1) >> Vcb->sector_shift; \
            int64_t lcn_ = (lcn); \
            if (e_ > want && e_ > s_ && !overflow) { \
                if (!started) { \
                    out->StartingVcn.QuadPart = s_; \
                    started = true; \
                } \
                if (count > 0 && ((lcn_ == -1 && out->Extents[count - 1].Lcn.QuadPart == -1) || \
                    (lcn_ != -1 && out->Extents[count - 1].Lcn.QuadPart != -1 && out->Extents[count - 1].NextVcn.QuadPart == (int64_t)s_ && \
                     out->Extents[count - 1].Lcn.QuadPart + (out->Extents[count - 1].NextVcn.QuadPart - (int64_t)last_start) == lcn_))) \
                    out->Extents[count - 1].NextVcn.QuadPart = e_; \
                else if (count < max_entries) { \
                    last_start = count > 0 ? (uint64_t)out->Extents[count - 1].NextVcn.QuadPart : out->StartingVcn.QuadPart; \
                    out->Extents[count].NextVcn.QuadPart = e_; \
                    out->Extents[count].Lcn.QuadPart = lcn_; \
                    count++; \
                } else \
                    overflow = true; \
            } \
        } while (false)

        le = fcb->extents.Flink;
        while (le != &fcb->extents) {
            extent* ext = CONTAINING_RECORD(le, extent, list_entry);

            if (!ext->ignore && ext->extent_data.type != BTRFS_FILE_EXTENT_INLINE) {
                struct btrfs_file_extent_item* ed = &ext->extent_data;
                int64_t lcn = -1;

                if (ext->offset > pos)
                    ADD_RUN(pos, ext->offset, -1);

                if (ed->compression == BTRFS_COMPRESS_NONE && ed->disk_bytenr != 0)
                    lcn = (int64_t)((ed->disk_bytenr + ed->offset) >> Vcb->sector_shift);

                ADD_RUN(ext->offset, ext->offset + ed->num_bytes, lcn);

                pos = max(pos, ext->offset + ed->num_bytes);
            }

            le = le->Flink;
        }

        end = sector_align(fcb->inode_item.size, Vcb->superblock.sectorsize);

        if (end > pos)
            ADD_RUN(pos, end, -1);

#undef ADD_RUN

        if (!started) {
            Status = STATUS_END_OF_FILE;
            leave;
        }

        out->ExtentCount = count;
        *retlen = offsetof(RETRIEVAL_POINTERS_BUFFER, Extents[0]) + (count * sizeof(out->Extents[0]));

        Status = overflow ? STATUS_BUFFER_OVERFLOW : STATUS_SUCCESS;
    } finally {
        ExReleaseResourceLite(fcb->Header.Resource);
    }

    return Status;
}

static NTSTATUS add_csum_sparse_extents(device_extension* Vcb, uint64_t sparse_extents, uint8_t** ptr, bool found, void* hash_ptr) {
    if (!found) {
        uint8_t* sector = ExAllocatePoolWithTag(PagedPool, Vcb->superblock.sectorsize, ALLOC_TAG);

        if (!sector) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        memset(sector, 0, Vcb->superblock.sectorsize);

        get_sector_csum(Vcb, sector, hash_ptr);

        ExFreePool(sector);
    }

    switch (Vcb->superblock.csum_type) {
        case BTRFS_CSUM_TYPE_CRC32: {
            uint32_t* csum = (uint32_t*)*ptr;
            uint32_t sparse_hash = *(uint32_t*)hash_ptr;

            for (uint64_t i = 0; i < sparse_extents; i++) {
                csum[i] = sparse_hash;
            }

            break;
        }

        case BTRFS_CSUM_TYPE_XXHASH: {
            uint64_t* csum = (uint64_t*)*ptr;
            uint64_t sparse_hash = *(uint64_t*)hash_ptr;

            for (uint64_t i = 0; i < sparse_extents; i++) {
                csum[i] = sparse_hash;
            }

            break;
        }

        case BTRFS_CSUM_TYPE_SHA256:
        case BTRFS_CSUM_TYPE_BLAKE2: {
            uint8_t* csum = (uint8_t*)*ptr;

            for (uint64_t i = 0; i < sparse_extents; i++) {
                memcpy(csum, hash_ptr, 32);
                csum += 32;
            }

            break;
        }

        default:
            ERR("unrecognized hash type %x\n", Vcb->superblock.csum_type);
            return STATUS_INTERNAL_ERROR;
    }

    *ptr += sparse_extents * Vcb->csum_size;

    return STATUS_SUCCESS;
}

static NTSTATUS get_csum_info(device_extension* Vcb, PFILE_OBJECT FileObject, btrfs_csum_info* buf, ULONG buflen,
                              ULONG_PTR* retlen, KPROCESSOR_MODE processor_mode) {
    NTSTATUS Status;
    fcb* fcb;
    ccb* ccb;

    TRACE("get_csum_info(%p, %p, %p, %lx, %p, %x)\n", Vcb, FileObject, buf, buflen, retlen, processor_mode);

    if (!FileObject)
        return STATUS_INVALID_PARAMETER;

    fcb = FileObject->FsContext;
    ccb = FileObject->FsContext2;

    if (!fcb || !ccb)
        return STATUS_INVALID_PARAMETER;

    if (!buf)
        return STATUS_INVALID_PARAMETER;

    if (buflen < offsetof(btrfs_csum_info, data[0]))
        return STATUS_BUFFER_TOO_SMALL;


    if (processor_mode == UserMode && !(ccb->access & (FILE_READ_DATA | FILE_WRITE_DATA))) {
        WARN("insufficient privileges\n");
        return STATUS_ACCESS_DENIED;
    }

    ExAcquireResourceSharedLite(fcb->Header.Resource, true);

    try {
        LIST_ENTRY* le;
        uint8_t* ptr;
        uint64_t done; // number of sectors with checksums in buf
        uint8_t sparse_hash[MAX_HASH_SIZE];
        bool sparse_hash_found = false;

        if (fcb->ads) {
            Status = STATUS_INVALID_DEVICE_REQUEST;
            leave;
        }

        if (fcb->type == BTRFS_FT_DIR) {
            Status = STATUS_FILE_IS_A_DIRECTORY;
            leave;
        }

        if (fcb->inode_item.flags & BTRFS_INODE_NODATASUM) {
            Status = STATUS_INVALID_DEVICE_REQUEST;
            leave;
        }

        buf->csum_type = Vcb->superblock.csum_type;
        buf->csum_length = Vcb->csum_size;

        le = fcb->extents.Flink;
        while (le != &fcb->extents) {
            extent* ext = CONTAINING_RECORD(le, extent, list_entry);

            if (ext->ignore) {
                le = le->Flink;
                continue;
            }

            if (ext->extent_data.type == BTRFS_FILE_EXTENT_INLINE) {
                buf->num_sectors = 0;
                *retlen = offsetof(btrfs_csum_info, data[0]);
                Status = STATUS_SUCCESS;
                leave;
            }

            le = le->Flink;
        }

        buf->num_sectors = (fcb->inode_item.size + Vcb->superblock.sectorsize - 1) >> Vcb->sector_shift;

        if (buflen < offsetof(btrfs_csum_info, data[0]) + (buf->csum_length * buf->num_sectors)) {
            Status = STATUS_BUFFER_OVERFLOW;
            *retlen = offsetof(btrfs_csum_info, data[0]);
            leave;
        }

        ptr = buf->data;
        done = 0;

        le = fcb->extents.Flink;
        while (le != &fcb->extents) {
            extent* ext = CONTAINING_RECORD(le, extent, list_entry);

            if (ext->ignore || ext->extent_data.type == BTRFS_FILE_EXTENT_INLINE) {
                le = le->Flink;
                continue;
            }

            uint64_t first = ext->offset >> Vcb->sector_shift;
            uint64_t end = (ext->offset + ext->extent_data.num_bytes) >> Vcb->sector_shift;

            // there might be space preallocated past the end of the file
            first = min(first, buf->num_sectors);
            end = min(end, buf->num_sectors);

            if (first > done) {
                Status = add_csum_sparse_extents(Vcb, first - done, &ptr, sparse_hash_found, sparse_hash);
                if (!NT_SUCCESS(Status))
                    leave;

                sparse_hash_found = true;
                done = first;
            }

            if (end > done) {
                ULONG len = (ULONG)((end - done) * Vcb->csum_size);

                // leave these as zero for compressed extents, as their checksums are of the data on disk
                if (ext->extent_data.compression == BTRFS_COMPRESS_NONE && ext->csum)
                    memcpy(ptr, ext->csum, len);
                else
                    memset(ptr, 0, len);

                ptr += len;
                done = end;
            }

            le = le->Flink;
        }

        if (buf->num_sectors > done) {
            Status = add_csum_sparse_extents(Vcb, buf->num_sectors - done, &ptr, sparse_hash_found, sparse_hash);
            if (!NT_SUCCESS(Status))
                leave;
        }

        *retlen = offsetof(btrfs_csum_info, data[0]) + (buf->csum_length * buf->num_sectors);
        Status = STATUS_SUCCESS;
    } finally {
        ExReleaseResourceLite(fcb->Header.Resource);
    }

    return Status;
}

static NTSTATUS fsctl_get_retrieval_pointers(device_extension* Vcb, PFILE_OBJECT FileObject, void* user_in, ULONG inlen,
                                             void* user_out, ULONG outlen, ULONG_PTR* retlen, PIRP Irp) {
    NTSTATUS Status, Status2;
    STARTING_VCN_INPUT_BUFFER in;
    RETRIEVAL_POINTERS_BUFFER* out;
    fcb* fcb = FileObject ? FileObject->FsContext : NULL;

    if (!fcb || !user_in || !user_out || inlen < sizeof(in))
        return STATUS_INVALID_PARAMETER;

    if (outlen < offsetof(RETRIEVAL_POINTERS_BUFFER, Extents[0]))
        return STATUS_BUFFER_TOO_SMALL;

    Status = copy_from_user(Irp, &in, user_in, sizeof(in));
    if (!NT_SUCCESS(Status))
        return Status;

    outlen = min(outlen, 0x100000); // the caller can ask again if there's more
    out = ExAllocatePoolWithTag(PagedPool, outlen, ALLOC_TAG);
    if (!out) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(out, outlen);

    if (!fcb->ads && fcb->type == BTRFS_FT_REG_FILE) {
        Status = flush_cached_data(fcb, 0, 0);
        if (!NT_SUCCESS(Status)) {
            ExFreePool(out);
            return Status;
        }
    }

    Status = get_retrieval_pointers(Vcb, FileObject, &in, sizeof(in), out, outlen, retlen);

    if (*retlen > 0) {
        Status2 = copy_to_user(Irp, user_out, out, (ULONG)min(*retlen, outlen));
        if (!NT_SUCCESS(Status2)) {
            *retlen = 0;
            Status = Status2;
        }
    }

    ExFreePool(out);

    return Status;
}

static bool is_for_oplocks(uint32_t type) {
    switch (type) {
        case FSCTL_REQUEST_OPLOCK_LEVEL_1:
        case FSCTL_REQUEST_OPLOCK_LEVEL_2:
        case FSCTL_REQUEST_BATCH_OPLOCK:
        case FSCTL_OPLOCK_BREAK_ACKNOWLEDGE:
        case FSCTL_OPBATCH_ACK_CLOSE_PENDING:
        case FSCTL_OPLOCK_BREAK_NOTIFY:
        case FSCTL_OPLOCK_BREAK_ACK_NO_2:
        case FSCTL_REQUEST_FILTER_OPLOCK:
        case FSCTL_REQUEST_OPLOCK:
            return true;

        default:
            return false;
    }
}

// Whether the function for this control code needs the handle of a file, directory or stream.
static bool is_for_files(uint32_t type) {
    switch (type) {
        case FSCTL_GET_RETRIEVAL_POINTERS:
        case FSCTL_GET_OBJECT_ID:
        case FSCTL_CREATE_OR_GET_OBJECT_ID:
        case FSCTL_SET_REPARSE_POINT:
        case FSCTL_GET_REPARSE_POINT:
        case FSCTL_DELETE_REPARSE_POINT:
        case FSCTL_SET_SPARSE:
        case FSCTL_SET_ZERO_DATA:
        case FSCTL_QUERY_ALLOCATED_RANGES:
        case FSCTL_DUPLICATE_EXTENTS_TO_FILE:
        case FSCTL_BTRFS_GET_FILE_IDS:
        case FSCTL_BTRFS_CREATE_SUBVOL:
        case FSCTL_BTRFS_CREATE_SNAPSHOT:
        case FSCTL_BTRFS_GET_INODE_INFO:
        case FSCTL_BTRFS_SET_INODE_INFO:
        case FSCTL_BTRFS_MKNOD:
        case FSCTL_BTRFS_RECEIVED_SUBVOL:
        case FSCTL_BTRFS_GET_XATTRS:
        case FSCTL_BTRFS_SET_XATTR:
        case FSCTL_BTRFS_SEND_SUBVOL:
        case FSCTL_BTRFS_READ_SEND_BUFFER:
        case FSCTL_BTRFS_GET_CSUM_INFO:
            return true;

        default:
            return is_for_oplocks(type);
    }
}

// Whether a handle can be used to lock and dismount the volume. It has to be a handle of the volume itself,
// from somebody who can read or write the device or who has the privilege to manage volumes. Every user can
// open a volume with FILE_EXECUTE, or some file on it.
static bool may_dismount(PFILE_OBJECT FileObject) {
    fcb* fcb = FileObject ? FileObject->FsContext : NULL;
    ccb* ccb = FileObject ? FileObject->FsContext2 : NULL;

    return fcb && ccb && fcb == fcb->Vcb->volume_fcb &&
           (ccb->access & (FILE_READ_DATA | FILE_WRITE_DATA) || ccb->may_access_device || ccb->manage_volume_privilege);
}

// If the handle is a write-through one, the change to the file has to be on disk when the call returns. Must not
// be called with any locks held.
static NTSTATUS commit_if_write_through(device_extension* Vcb, PFILE_OBJECT FileObject, PIRP Irp) {
    if (!(FileObject->Flags & FO_WRITE_THROUGH))
        return STATUS_SUCCESS;

    return commit_for_flush(Vcb, FileObject->FsContext, Flush_File, Irp);
}

NTSTATUS fsctl_request(PDEVICE_OBJECT DeviceObject, PIRP* Pirp, uint32_t type) {
    PIRP Irp = *Pirp;
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS Status;

    if (IrpSp->FileObject && IrpSp->FileObject->FsContext) {
        device_extension* Vcb = DeviceObject->DeviceExtension;

        if (Vcb->type == VCB_TYPE_FS) {
            Status = wait_for_oplock(IrpSp->FileObject->FsContext, Irp, false);
            if (!NT_SUCCESS(Status))
                return Status;
        }
    }

    Status = check_output_buffer(Irp, type, IrpSp->Parameters.FileSystemControl.OutputBufferLength);
    if (!NT_SUCCESS(Status)) {
        WARN("no output buffer for fsctl %x (%08lx)\n", type, Status);
        return Status;
    }

    if (is_for_files(type) && !file_of_handle(IrpSp->FileObject)) {
        WARN("fsctl %x isn't for the volume\n", type);
        return STATUS_INVALID_PARAMETER;
    }

    // see drv_write
    if (is_for_files(type) && !is_for_oplocks(type) && ((device_extension*)DeviceObject->DeviceExtension)->removing)
        return STATUS_VOLUME_DISMOUNTED;

    switch (type) {
        case FSCTL_REQUEST_OPLOCK_LEVEL_1:
        case FSCTL_REQUEST_OPLOCK_LEVEL_2:
        case FSCTL_REQUEST_BATCH_OPLOCK:
        case FSCTL_OPLOCK_BREAK_ACKNOWLEDGE:
        case FSCTL_OPBATCH_ACK_CLOSE_PENDING:
        case FSCTL_OPLOCK_BREAK_NOTIFY:
        case FSCTL_OPLOCK_BREAK_ACK_NO_2:
        case FSCTL_REQUEST_FILTER_OPLOCK:
        case FSCTL_REQUEST_OPLOCK:
            Status = fsctl_oplock(DeviceObject->DeviceExtension, Pirp);
            break;

        case FSCTL_LOCK_VOLUME:
            if (!may_dismount(IrpSp->FileObject)) {
                Status = STATUS_ACCESS_DENIED;
                break;
            }

            Status = lock_volume(DeviceObject->DeviceExtension, Irp);
            break;

        case FSCTL_UNLOCK_VOLUME:
            Status = unlock_volume(DeviceObject->DeviceExtension, Irp);
            break;

        case FSCTL_DISMOUNT_VOLUME:
            if (!may_dismount(IrpSp->FileObject)) {
                Status = STATUS_ACCESS_DENIED;
                break;
            }

            Status = dismount_volume(DeviceObject->DeviceExtension, false, Irp);
            break;

        case FSCTL_IS_VOLUME_MOUNTED:
            Status = is_volume_mounted(DeviceObject->DeviceExtension, Irp);
            break;

        case FSCTL_IS_PATHNAME_VALID:
            WARN("STUB: FSCTL_IS_PATHNAME_VALID\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_MARK_VOLUME_DIRTY:
            WARN("STUB: FSCTL_MARK_VOLUME_DIRTY\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_QUERY_RETRIEVAL_POINTERS:
            WARN("STUB: FSCTL_QUERY_RETRIEVAL_POINTERS\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_GET_COMPRESSION:
            Status = get_compression(Irp);
            break;

        case FSCTL_SET_COMPRESSION:
            Status = set_compression(Irp);
            break;

        case FSCTL_SET_BOOTLOADER_ACCESSED:
            WARN("STUB: FSCTL_SET_BOOTLOADER_ACCESSED\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_INVALIDATE_VOLUMES:
            Status = invalidate_volumes(Irp);
            break;

        case FSCTL_QUERY_FAT_BPB:
            WARN("STUB: FSCTL_QUERY_FAT_BPB\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_FILESYSTEM_GET_STATISTICS:
            Status = fs_get_statistics(DeviceObject->DeviceExtension, Irp->AssociatedIrp.SystemBuffer, IrpSp->Parameters.FileSystemControl.OutputBufferLength,
                                       &Irp->IoStatus.Information);
            break;

        case FSCTL_GET_NTFS_VOLUME_DATA:
            WARN("STUB: FSCTL_GET_NTFS_VOLUME_DATA\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_GET_NTFS_FILE_RECORD:
            WARN("STUB: FSCTL_GET_NTFS_FILE_RECORD\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_GET_VOLUME_BITMAP:
            WARN("STUB: FSCTL_GET_VOLUME_BITMAP\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_GET_RETRIEVAL_POINTERS:
            Status = fsctl_get_retrieval_pointers(DeviceObject->DeviceExtension, IrpSp->FileObject,
                                                  IrpSp->Parameters.FileSystemControl.Type3InputBuffer,
                                                  IrpSp->Parameters.FileSystemControl.InputBufferLength,
                                                  Irp->UserBuffer, IrpSp->Parameters.FileSystemControl.OutputBufferLength,
                                                  &Irp->IoStatus.Information, Irp);
            break;

        case FSCTL_MOVE_FILE:
            WARN("STUB: FSCTL_MOVE_FILE\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_IS_VOLUME_DIRTY:
            Status = is_volume_dirty(DeviceObject->DeviceExtension, Irp);
            break;

        case FSCTL_ALLOW_EXTENDED_DASD_IO:
            Status = allow_extended_dasd_io(DeviceObject->DeviceExtension, IrpSp->FileObject);
            break;

        case FSCTL_FIND_FILES_BY_SID:
            WARN("STUB: FSCTL_FIND_FILES_BY_SID\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_SET_OBJECT_ID:
            WARN("STUB: FSCTL_SET_OBJECT_ID\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_GET_OBJECT_ID:
            Status = get_object_id(IrpSp->FileObject, Irp->AssociatedIrp.SystemBuffer, IrpSp->Parameters.FileSystemControl.OutputBufferLength,
                                   &Irp->IoStatus.Information);
            break;

        case FSCTL_DELETE_OBJECT_ID:
            WARN("STUB: FSCTL_DELETE_OBJECT_ID\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_SET_REPARSE_POINT:
            Status = set_reparse_point(Irp);
            break;

        case FSCTL_GET_REPARSE_POINT:
            Status = get_reparse_point(IrpSp->FileObject, Irp->AssociatedIrp.SystemBuffer,
                                       IrpSp->Parameters.FileSystemControl.OutputBufferLength, &Irp->IoStatus.Information);
            break;

        case FSCTL_DELETE_REPARSE_POINT:
            Status = delete_reparse_point(Irp);
            break;

        case FSCTL_ENUM_USN_DATA:
            WARN("STUB: FSCTL_ENUM_USN_DATA\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_SECURITY_ID_CHECK:
            WARN("STUB: FSCTL_SECURITY_ID_CHECK\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_READ_USN_JOURNAL:
            WARN("STUB: FSCTL_READ_USN_JOURNAL\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_SET_OBJECT_ID_EXTENDED:
            WARN("STUB: FSCTL_SET_OBJECT_ID_EXTENDED\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_CREATE_OR_GET_OBJECT_ID:
            Status = get_object_id(IrpSp->FileObject, Irp->AssociatedIrp.SystemBuffer, IrpSp->Parameters.FileSystemControl.OutputBufferLength,
                                   &Irp->IoStatus.Information);
            break;

        case FSCTL_SET_SPARSE:
            Status = set_sparse(DeviceObject->DeviceExtension, IrpSp->FileObject, Irp->AssociatedIrp.SystemBuffer,
                                IrpSp->Parameters.FileSystemControl.InputBufferLength, Irp);
            break;

        case FSCTL_SET_ZERO_DATA:
            Status = set_zero_data(DeviceObject->DeviceExtension, IrpSp->FileObject, Irp->AssociatedIrp.SystemBuffer,
                                   IrpSp->Parameters.FileSystemControl.InputBufferLength, Irp);

            if (NT_SUCCESS(Status))
                Status = commit_if_write_through(DeviceObject->DeviceExtension, IrpSp->FileObject, Irp);
            break;

        case FSCTL_QUERY_ALLOCATED_RANGES:
            Status = query_ranges(IrpSp->FileObject, IrpSp->Parameters.FileSystemControl.Type3InputBuffer,
                                  IrpSp->Parameters.FileSystemControl.InputBufferLength, Irp->UserBuffer,
                                  IrpSp->Parameters.FileSystemControl.OutputBufferLength, &Irp->IoStatus.Information, Irp);
            break;

        case FSCTL_ENABLE_UPGRADE:
            WARN("STUB: FSCTL_ENABLE_UPGRADE\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_SET_ENCRYPTION:
            WARN("STUB: FSCTL_SET_ENCRYPTION\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_ENCRYPTION_FSCTL_IO:
            WARN("STUB: FSCTL_ENCRYPTION_FSCTL_IO\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_WRITE_RAW_ENCRYPTED:
            WARN("STUB: FSCTL_WRITE_RAW_ENCRYPTED\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_READ_RAW_ENCRYPTED:
            WARN("STUB: FSCTL_READ_RAW_ENCRYPTED\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_CREATE_USN_JOURNAL:
            WARN("STUB: FSCTL_CREATE_USN_JOURNAL\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_READ_FILE_USN_DATA:
            WARN("STUB: FSCTL_READ_FILE_USN_DATA\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_WRITE_USN_CLOSE_RECORD:
            WARN("STUB: FSCTL_WRITE_USN_CLOSE_RECORD\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_EXTEND_VOLUME:
            WARN("STUB: FSCTL_EXTEND_VOLUME\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_QUERY_USN_JOURNAL:
            WARN("STUB: FSCTL_QUERY_USN_JOURNAL\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_DELETE_USN_JOURNAL:
            WARN("STUB: FSCTL_DELETE_USN_JOURNAL\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_MARK_HANDLE:
            WARN("STUB: FSCTL_MARK_HANDLE\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_SIS_COPYFILE:
            WARN("STUB: FSCTL_SIS_COPYFILE\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_SIS_LINK_FILES:
            WARN("STUB: FSCTL_SIS_LINK_FILES\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_RECALL_FILE:
            WARN("STUB: FSCTL_RECALL_FILE\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_READ_FROM_PLEX:
            WARN("STUB: FSCTL_READ_FROM_PLEX\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_FILE_PREFETCH:
            WARN("STUB: FSCTL_FILE_PREFETCH\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

#if _WIN32_WINNT >= 0x0600
        case FSCTL_MAKE_MEDIA_COMPATIBLE:
            WARN("STUB: FSCTL_MAKE_MEDIA_COMPATIBLE\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_SET_DEFECT_MANAGEMENT:
            WARN("STUB: FSCTL_SET_DEFECT_MANAGEMENT\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_QUERY_SPARING_INFO:
            WARN("STUB: FSCTL_QUERY_SPARING_INFO\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_QUERY_ON_DISK_VOLUME_INFO:
            WARN("STUB: FSCTL_QUERY_ON_DISK_VOLUME_INFO\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_SET_VOLUME_COMPRESSION_STATE:
            WARN("STUB: FSCTL_SET_VOLUME_COMPRESSION_STATE\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_TXFS_MODIFY_RM:
            WARN("STUB: FSCTL_TXFS_MODIFY_RM\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_TXFS_QUERY_RM_INFORMATION:
            WARN("STUB: FSCTL_TXFS_QUERY_RM_INFORMATION\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_TXFS_ROLLFORWARD_REDO:
            WARN("STUB: FSCTL_TXFS_ROLLFORWARD_REDO\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_TXFS_ROLLFORWARD_UNDO:
            WARN("STUB: FSCTL_TXFS_ROLLFORWARD_UNDO\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_TXFS_START_RM:
            WARN("STUB: FSCTL_TXFS_START_RM\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_TXFS_SHUTDOWN_RM:
            WARN("STUB: FSCTL_TXFS_SHUTDOWN_RM\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_TXFS_READ_BACKUP_INFORMATION:
            WARN("STUB: FSCTL_TXFS_READ_BACKUP_INFORMATION\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_TXFS_WRITE_BACKUP_INFORMATION:
            WARN("STUB: FSCTL_TXFS_WRITE_BACKUP_INFORMATION\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_TXFS_CREATE_SECONDARY_RM:
            WARN("STUB: FSCTL_TXFS_CREATE_SECONDARY_RM\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_TXFS_GET_METADATA_INFO:
            WARN("STUB: FSCTL_TXFS_GET_METADATA_INFO\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_TXFS_GET_TRANSACTED_VERSION:
            WARN("STUB: FSCTL_TXFS_GET_TRANSACTED_VERSION\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_TXFS_SAVEPOINT_INFORMATION:
            WARN("STUB: FSCTL_TXFS_SAVEPOINT_INFORMATION\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_TXFS_CREATE_MINIVERSION:
            WARN("STUB: FSCTL_TXFS_CREATE_MINIVERSION\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_TXFS_TRANSACTION_ACTIVE:
            WARN("STUB: FSCTL_TXFS_TRANSACTION_ACTIVE\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_SET_ZERO_ON_DEALLOCATION:
            WARN("STUB: FSCTL_SET_ZERO_ON_DEALLOCATION\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_SET_REPAIR:
            WARN("STUB: FSCTL_SET_REPAIR\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_GET_REPAIR:
            WARN("STUB: FSCTL_GET_REPAIR\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_WAIT_FOR_REPAIR:
            WARN("STUB: FSCTL_WAIT_FOR_REPAIR\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_INITIATE_REPAIR:
            WARN("STUB: FSCTL_INITIATE_REPAIR\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_CSC_INTERNAL:
            WARN("STUB: FSCTL_CSC_INTERNAL\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_SHRINK_VOLUME:
            WARN("STUB: FSCTL_SHRINK_VOLUME\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_SET_SHORT_NAME_BEHAVIOR:
            WARN("STUB: FSCTL_SET_SHORT_NAME_BEHAVIOR\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_DFSR_SET_GHOST_HANDLE_STATE:
            WARN("STUB: FSCTL_DFSR_SET_GHOST_HANDLE_STATE\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_TXFS_LIST_TRANSACTION_LOCKED_FILES:
            WARN("STUB: FSCTL_TXFS_LIST_TRANSACTION_LOCKED_FILES\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_TXFS_LIST_TRANSACTIONS:
            WARN("STUB: FSCTL_TXFS_LIST_TRANSACTIONS\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_QUERY_PAGEFILE_ENCRYPTION:
            WARN("STUB: FSCTL_QUERY_PAGEFILE_ENCRYPTION\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_RESET_VOLUME_ALLOCATION_HINTS:
            WARN("STUB: FSCTL_RESET_VOLUME_ALLOCATION_HINTS\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_TXFS_READ_BACKUP_INFORMATION2:
            WARN("STUB: FSCTL_TXFS_READ_BACKUP_INFORMATION2\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_CSV_CONTROL:
            WARN("STUB: FSCTL_CSV_CONTROL\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;
#endif
        // TRACE rather than WARN because Windows 10 spams this undocumented fsctl
        case FSCTL_QUERY_VOLUME_CONTAINER_STATE:
            TRACE("STUB: FSCTL_QUERY_VOLUME_CONTAINER_STATE\n");
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;

        case FSCTL_GET_INTEGRITY_INFORMATION:
            Status = get_integrity_information(DeviceObject->DeviceExtension, IrpSp->FileObject, Irp->AssociatedIrp.SystemBuffer,
                                               IrpSp->Parameters.FileSystemControl.OutputBufferLength);

            if (NT_SUCCESS(Status))
                Irp->IoStatus.Information = sizeof(FSCTL_GET_INTEGRITY_INFORMATION_BUFFER);
            break;

        case FSCTL_SET_INTEGRITY_INFORMATION:
            Status = set_integrity_information(IrpSp->FileObject, Irp->AssociatedIrp.SystemBuffer, IrpSp->Parameters.FileSystemControl.InputBufferLength);
            break;

        case FSCTL_DUPLICATE_EXTENTS_TO_FILE:
            Status = duplicate_extents(DeviceObject->DeviceExtension, IrpSp->FileObject, Irp->AssociatedIrp.SystemBuffer,
                                       IrpSp->Parameters.FileSystemControl.InputBufferLength, Irp);

            if (NT_SUCCESS(Status))
                Status = commit_if_write_through(DeviceObject->DeviceExtension, IrpSp->FileObject, Irp);
            break;

        case FSCTL_BTRFS_GET_FILE_IDS:
            Status = get_file_ids(IrpSp->FileObject, map_user_buffer(Irp, NormalPagePriority), IrpSp->Parameters.FileSystemControl.OutputBufferLength);
            break;

        case FSCTL_BTRFS_CREATE_SUBVOL:
            Status = create_subvol(DeviceObject->DeviceExtension, IrpSp->FileObject, Irp->AssociatedIrp.SystemBuffer, IrpSp->Parameters.FileSystemControl.InputBufferLength, Irp);
            break;

        case FSCTL_BTRFS_CREATE_SNAPSHOT:
            Status = create_snapshot(DeviceObject->DeviceExtension, IrpSp->FileObject, Irp->AssociatedIrp.SystemBuffer, IrpSp->Parameters.FileSystemControl.InputBufferLength, Irp);
            break;

        case FSCTL_BTRFS_GET_INODE_INFO:
            Status = get_inode_info(IrpSp->FileObject, map_user_buffer(Irp, NormalPagePriority), IrpSp->Parameters.FileSystemControl.OutputBufferLength);
            break;

        case FSCTL_BTRFS_SET_INODE_INFO:
            Status = set_inode_info(IrpSp->FileObject, Irp->AssociatedIrp.SystemBuffer, IrpSp->Parameters.FileSystemControl.InputBufferLength, Irp);
            break;

        case FSCTL_BTRFS_GET_DEVICES:
            Status = get_devices(DeviceObject->DeviceExtension, map_user_buffer(Irp, NormalPagePriority), IrpSp->Parameters.FileSystemControl.OutputBufferLength);
            break;

        case FSCTL_BTRFS_GET_SUBVOLS:
            Status = get_subvols(DeviceObject->DeviceExtension, map_user_buffer(Irp, NormalPagePriority), IrpSp->Parameters.FileSystemControl.OutputBufferLength, Irp);
            break;

        case FSCTL_BTRFS_GET_USAGE:
            Status = get_usage(DeviceObject->DeviceExtension, map_user_buffer(Irp, NormalPagePriority), IrpSp->Parameters.FileSystemControl.OutputBufferLength, Irp);
            break;

        case FSCTL_BTRFS_START_BALANCE:
            Status = start_balance(DeviceObject->DeviceExtension, Irp->AssociatedIrp.SystemBuffer, IrpSp->Parameters.FileSystemControl.InputBufferLength, Irp->RequestorMode);
            break;

        case FSCTL_BTRFS_QUERY_BALANCE:
            Status = query_balance(DeviceObject->DeviceExtension, map_user_buffer(Irp, NormalPagePriority), IrpSp->Parameters.FileSystemControl.OutputBufferLength);
            break;

        case FSCTL_BTRFS_PAUSE_BALANCE:
            Status = pause_balance(DeviceObject->DeviceExtension, Irp->RequestorMode);
            break;

        case FSCTL_BTRFS_RESUME_BALANCE:
            Status = resume_balance(DeviceObject->DeviceExtension, Irp->RequestorMode);
            break;

        case FSCTL_BTRFS_STOP_BALANCE:
            Status = stop_balance(DeviceObject->DeviceExtension, Irp->RequestorMode);
            break;

        case FSCTL_BTRFS_ADD_DEVICE:
            Status = add_device(DeviceObject->DeviceExtension, Irp, Irp->RequestorMode);
            break;

        case FSCTL_BTRFS_REMOVE_DEVICE:
            Status = remove_device(DeviceObject->DeviceExtension, Irp->AssociatedIrp.SystemBuffer, IrpSp->Parameters.FileSystemControl.InputBufferLength, Irp->RequestorMode);
            break;

        case FSCTL_BTRFS_GET_UUID:
            Status = query_uuid(DeviceObject->DeviceExtension, map_user_buffer(Irp, NormalPagePriority), IrpSp->Parameters.FileSystemControl.OutputBufferLength);
            break;

        case FSCTL_BTRFS_START_SCRUB:
            Status = start_scrub(DeviceObject->DeviceExtension, Irp->RequestorMode);
            break;

        case FSCTL_BTRFS_QUERY_SCRUB:
            Status = query_scrub(DeviceObject->DeviceExtension, Irp->RequestorMode, map_user_buffer(Irp, NormalPagePriority), IrpSp->Parameters.FileSystemControl.OutputBufferLength);
            break;

        case FSCTL_BTRFS_PAUSE_SCRUB:
            Status = pause_scrub(DeviceObject->DeviceExtension, Irp->RequestorMode);
            break;

        case FSCTL_BTRFS_RESUME_SCRUB:
            Status = resume_scrub(DeviceObject->DeviceExtension, Irp->RequestorMode);
            break;

        case FSCTL_BTRFS_STOP_SCRUB:
            Status = stop_scrub(DeviceObject->DeviceExtension, Irp->RequestorMode);
            break;

        case FSCTL_BTRFS_RESET_STATS:
            Status = reset_stats(DeviceObject->DeviceExtension, Irp->AssociatedIrp.SystemBuffer, IrpSp->Parameters.FileSystemControl.InputBufferLength, Irp->RequestorMode);
            break;

        case FSCTL_BTRFS_MKNOD:
            Status = mknod(DeviceObject->DeviceExtension, IrpSp->FileObject, Irp->AssociatedIrp.SystemBuffer, IrpSp->Parameters.FileSystemControl.InputBufferLength, Irp);
            break;

        case FSCTL_BTRFS_RECEIVED_SUBVOL:
            Status = recvd_subvol(DeviceObject->DeviceExtension, IrpSp->FileObject, Irp->AssociatedIrp.SystemBuffer,
                                  IrpSp->Parameters.FileSystemControl.InputBufferLength, Irp->RequestorMode);
            break;

        case FSCTL_BTRFS_GET_XATTRS:
            Status = fsctl_get_xattrs(DeviceObject->DeviceExtension, IrpSp->FileObject, Irp->AssociatedIrp.SystemBuffer,
                                      IrpSp->Parameters.FileSystemControl.OutputBufferLength, &Irp->IoStatus.Information, Irp->RequestorMode);
            break;

        case FSCTL_BTRFS_SET_XATTR:
            Status = fsctl_set_xattr(DeviceObject->DeviceExtension, IrpSp->FileObject, Irp->AssociatedIrp.SystemBuffer,
                                     IrpSp->Parameters.FileSystemControl.InputBufferLength, Irp);
            break;

        case FSCTL_BTRFS_RESERVE_SUBVOL:
            Status = reserve_subvol(DeviceObject->DeviceExtension, IrpSp->FileObject, Irp);
            break;

        case FSCTL_BTRFS_FIND_SUBVOL:
            Status = find_subvol(DeviceObject->DeviceExtension, Irp->AssociatedIrp.SystemBuffer, IrpSp->Parameters.FileSystemControl.InputBufferLength,
                                 Irp->AssociatedIrp.SystemBuffer, IrpSp->Parameters.FileSystemControl.OutputBufferLength,
                                 &Irp->IoStatus.Information, Irp);
            break;

        case FSCTL_BTRFS_SEND_SUBVOL:
            Status = send_subvol(DeviceObject->DeviceExtension, Irp->AssociatedIrp.SystemBuffer, IrpSp->Parameters.FileSystemControl.InputBufferLength,
                                 IrpSp->FileObject, Irp);
            break;

        case FSCTL_BTRFS_READ_SEND_BUFFER:
            Status = read_send_buffer(DeviceObject->DeviceExtension, IrpSp->FileObject, map_user_buffer(Irp, NormalPagePriority), IrpSp->Parameters.FileSystemControl.OutputBufferLength,
                                      &Irp->IoStatus.Information, Irp->RequestorMode);
            break;

        case FSCTL_BTRFS_RESIZE:
            Status = resize_device(DeviceObject->DeviceExtension, Irp->AssociatedIrp.SystemBuffer,
                                   IrpSp->Parameters.FileSystemControl.InputBufferLength, Irp);
            break;

        case FSCTL_BTRFS_GET_CSUM_INFO:
            Status = get_csum_info(DeviceObject->DeviceExtension, IrpSp->FileObject, Irp->AssociatedIrp.SystemBuffer,
                                   IrpSp->Parameters.FileSystemControl.OutputBufferLength, &Irp->IoStatus.Information,
                                   Irp->RequestorMode);
            break;

        default:
            WARN("unknown control code %lx (DeviceType = %lx, Access = %lx, Function = %lx, Method = %lx)\n",
                          IrpSp->Parameters.FileSystemControl.FsControlCode, (IrpSp->Parameters.FileSystemControl.FsControlCode & 0xff0000) >> 16,
                          (IrpSp->Parameters.FileSystemControl.FsControlCode & 0xc000) >> 14, (IrpSp->Parameters.FileSystemControl.FsControlCode & 0x3ffc) >> 2,
                          IrpSp->Parameters.FileSystemControl.FsControlCode & 0x3);
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;
    }

    return Status;
}
