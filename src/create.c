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

#include <sys/stat.h>
#include "btrfs_drv.h"
#include "crc32c.h"
#include "checkitem.h"
#include <ntddstor.h>

extern PDEVICE_OBJECT master_devobj;
extern tFsRtlGetEcpListFromIrp fFsRtlGetEcpListFromIrp;
extern tFsRtlGetNextExtraCreateParameter fFsRtlGetNextExtraCreateParameter;
extern tFsRtlValidateReparsePointBuffer fFsRtlValidateReparsePointBuffer;
extern tFsRtlCurrentOplockH fFsRtlCurrentOplockH;
extern tFsRtlOplockBreakH fFsRtlOplockBreakH;
extern tFsRtlCancellableWaitForSingleObject fFsRtlCancellableWaitForSingleObject;

static const WCHAR datastring[] = L"::$DATA";

// Whether a stream's name ends in :$DATA, ignoring case.
bool ends_with_data_suffix(const UNICODE_STRING* name) {
    static const WCHAR suf[] = L":$DATA";
    ULONG len = (sizeof(suf) / sizeof(WCHAR)) - 1;
    const WCHAR* end;
    ULONG i;

    if (name->Length < len * sizeof(WCHAR))
        return false;

    end = &name->Buffer[(name->Length / sizeof(WCHAR)) - len];

    for (i = 0; i < len; i++) {
        if ((end[i] >= 'a' && end[i] <= 'z' ? end[i] - 'a' + 'A' : end[i]) != suf[i])
            return false;
    }

    return true;
}

static const char root_dir[] = "$Root";
static const WCHAR root_dir_utf16[] = L"$Root";

// Windows 10
#define ATOMIC_CREATE_ECP_IN_FLAG_REPARSE_POINT_SPECIFIED   0x0002
#define ATOMIC_CREATE_ECP_IN_FLAG_OP_FLAGS_SPECIFIED        0x0080
#define ATOMIC_CREATE_ECP_IN_FLAG_BEST_EFFORT               0x0100

#define ATOMIC_CREATE_ECP_OUT_FLAG_REPARSE_POINT_SET        0x0002
#define ATOMIC_CREATE_ECP_OUT_FLAG_OP_FLAGS_HONORED         0x0080

#define ATOMIC_CREATE_ECP_IN_OP_FLAG_CASE_SENSITIVE_FLAGS_SPECIFIED       1
#define ATOMIC_CREATE_ECP_OUT_OP_FLAG_CASE_SENSITIVE_FLAGS_SET            1

#ifndef SL_IGNORE_READONLY_ATTRIBUTE
#define SL_IGNORE_READONLY_ATTRIBUTE 0x40 // introduced in Windows 10, not in mingw
#endif

typedef struct _FILE_TIMESTAMPS {
    LARGE_INTEGER CreationTime;
    LARGE_INTEGER LastAccessTime;
    LARGE_INTEGER LastWriteTime;
    LARGE_INTEGER ChangeTime;
} FILE_TIMESTAMPS, *PFILE_TIMESTAMPS;

typedef struct _ATOMIC_CREATE_ECP_CONTEXT {
    USHORT Size;
    USHORT InFlags;
    USHORT OutFlags;
    USHORT ReparseBufferLength;
    PREPARSE_DATA_BUFFER ReparseBuffer;
    LONGLONG FileSize;
    LONGLONG ValidDataLength;
    PFILE_TIMESTAMPS FileTimestamps;
    ULONG FileAttributes;
    ULONG UsnSourceInfo;
    USN Usn;
    ULONG SuppressFileAttributeInheritanceMask;
    ULONG InOpFlags;
    ULONG OutOpFlags;
    ULONG InGenFlags;
    ULONG OutGenFlags;
    ULONG CaseSensitiveFlagsMask;
    ULONG InCaseSensitiveFlags;
    ULONG OutCaseSensitiveFlags;
} ATOMIC_CREATE_ECP_CONTEXT, *PATOMIC_CREATE_ECP_CONTEXT;

static const GUID GUID_ECP_ATOMIC_CREATE = { 0x4720bd83, 0x52ac, 0x4104, { 0xa1, 0x30, 0xd1, 0xec, 0x6a, 0x8c, 0xc8, 0xe5 } };
static const GUID GUID_ECP_QUERY_ON_CREATE = { 0x1aca62e9, 0xabb4, 0x4ff2, { 0xbb, 0x5c, 0x1c, 0x79, 0x02, 0x5e, 0x41, 0x7f } };
static const GUID GUID_ECP_CREATE_REDIRECTION = { 0x188d6bd6, 0xa126, 0x4fa8, { 0xbd, 0xf2, 0x1c, 0xcd, 0xf8, 0x96, 0xf3, 0xe0 } };

// an open that is waiting for an oplock break, or that failed while being the last user of the file
typedef struct {
    file_ref* fileref;      // if STATUS_PENDING the file we're waiting for, otherwise the file to delete
    NTSTATUS Status;
    KEVENT event;
} open_context;

fcb* create_fcb(device_extension* Vcb, POOL_TYPE pool_type) {
    fcb* fcb;

    if (pool_type == NonPagedPool) {
        fcb = ExAllocatePoolWithTag(pool_type, sizeof(struct _fcb), ALLOC_TAG);
        if (!fcb) {
            ERR("out of memory\n");
            return NULL;
        }
    } else {
        fcb = ExAllocateFromPagedLookasideList(&Vcb->fcb_lookaside);
        if (!fcb) {
            ERR("out of memory\n");
            return NULL;
        }
    }

#ifdef DEBUG_FCB_REFCOUNTS
    WARN("allocating fcb %p\n", fcb);
#endif
    RtlZeroMemory(fcb, sizeof(struct _fcb));
    fcb->Vcb = Vcb;
    fcb->pool_type = pool_type;
    init_space_list(&fcb->reserved);
    fcb->grown_from = UINT64_MAX;
    fcb->stale_from = UINT64_MAX;

    fcb->Header.NodeTypeCode = BTRFS_NODE_TYPE_FCB;
    fcb->Header.NodeByteSize = sizeof(struct _fcb);

    fcb->nonpaged = ExAllocateFromNPagedLookasideList(&Vcb->fcb_np_lookaside);
    if (!fcb->nonpaged) {
        ERR("out of memory\n");

        if (pool_type == NonPagedPool)
            ExFreePool(fcb);
        else
            ExFreeToPagedLookasideList(&Vcb->fcb_lookaside, fcb);

        return NULL;
    }
    RtlZeroMemory(fcb->nonpaged, sizeof(struct _fcb_nonpaged));
    InterlockedIncrement(&Vcb->num_fcbs);

    ExInitializeResourceLite(&fcb->nonpaged->paging_resource);
    fcb->Header.PagingIoResource = &fcb->nonpaged->paging_resource;

    ExInitializeFastMutex(&fcb->nonpaged->HeaderMutex);
    FsRtlSetupAdvancedHeader(&fcb->Header, &fcb->nonpaged->HeaderMutex);

    fcb->refcount = 1;
#ifdef DEBUG_FCB_REFCOUNTS
    WARN("fcb %p: refcount now %i\n", fcb, fcb->refcount);
#endif

    ExInitializeResourceLite(&fcb->nonpaged->resource);
    fcb->Header.Resource = &fcb->nonpaged->resource;

    ExInitializeResourceLite(&fcb->nonpaged->dir_children_lock);

    FsRtlInitializeFileLock(&fcb->lock, NULL, NULL);
    FsRtlInitializeOplock(fcb_oplock(fcb));

    InitializeListHead(&fcb->extents);
    InitializeListHead(&fcb->hardlinks);
    InitializeListHead(&fcb->xattrs);

    InitializeListHead(&fcb->dir_children_index);

    return fcb;
}

file_ref* create_fileref(device_extension* Vcb) {
    file_ref* fr;

    fr = ExAllocateFromPagedLookasideList(&Vcb->fileref_lookaside);
    if (!fr) {
        ERR("out of memory\n");
        return NULL;
    }

    RtlZeroMemory(fr, sizeof(file_ref));

    fr->refcount = 1;

#ifdef DEBUG_FCB_REFCOUNTS
    WARN("fileref %p: refcount now 1\n", fr);
#endif

    InitializeListHead(&fr->children);

    return fr;
}

NTSTATUS find_file_in_dir(PUNICODE_STRING filename, fcb* fcb, root** subvol, uint64_t* inode, dir_child** pdc, bool case_sensitive) {
    NTSTATUS Status;
    UNICODE_STRING fnus;
    uint32_t hash;
    dir_child* dc;
    bool locked = false;

    if (fcb->type != BTRFS_FT_DIR) // only directories have the lists we search here
        return STATUS_OBJECT_PATH_NOT_FOUND;

    if (!case_sensitive) {
        Status = RtlUpcaseUnicodeString(&fnus, filename, true);

        if (!NT_SUCCESS(Status)) {
            ERR("RtlUpcaseUnicodeString returned %08lx\n", Status);
            return Status;
        }
    } else
        fnus = *filename;

    hash = calc_crc32c(0xffffffff, (uint8_t*)fnus.Buffer, fnus.Length);

    if (!ExIsResourceAcquiredSharedLite(&fcb->nonpaged->dir_children_lock)) {
        ExAcquireResourceSharedLite(&fcb->nonpaged->dir_children_lock, true);
        locked = true;
    }

    dc = find_dir_child(fcb, &fnus, hash, case_sensitive);

    if (dc) {
        if (dc->key.type == BTRFS_ROOT_ITEM_KEY) {
            LIST_ENTRY* le;

            *subvol = NULL;

            le = fcb->Vcb->roots.Flink;
            while (le != &fcb->Vcb->roots) {
                root* r2 = CONTAINING_RECORD(le, root, list_entry);

                if (r2->id == dc->key.objectid) {
                    *subvol = r2;
                    break;
                }

                le = le->Flink;
            }

            *inode = BTRFS_FIRST_FREE_OBJECTID;
        } else {
            *subvol = fcb->subvol;
            *inode = dc->key.objectid;
        }

        *pdc = dc;

        Status = STATUS_SUCCESS;
        goto end;
    }

    // Don't check this any earlier. Linux can create files with names that Windows doesn't allow, and these
    // can still be opened by ID.
    Status = check_file_name_valid(filename, false, false);

    if (NT_SUCCESS(Status))
        Status = STATUS_OBJECT_NAME_NOT_FOUND;

end:
    if (locked)
        ExReleaseResourceLite(&fcb->nonpaged->dir_children_lock);

    if (!case_sensitive)
        ExFreePool(fnus.Buffer);

    return Status;
}

static NTSTATUS split_path(device_extension* Vcb, PUNICODE_STRING path, LIST_ENTRY* parts, bool* stream) {
    ULONG len, i;
    bool has_stream;
    WCHAR* buf;
    name_bit* nb;
    NTSTATUS Status;

    len = path->Length / sizeof(WCHAR);
    if (len > 0 && (path->Buffer[len - 1] == '/' || path->Buffer[len - 1] == '\\'))
        len--;

    if (len == 0 || (path->Buffer[len - 1] == '/' || path->Buffer[len - 1] == '\\')) {
        WARN("zero-length filename part\n");
        return STATUS_OBJECT_NAME_INVALID;
    }

    has_stream = false;
    for (i = 0; i < len; i++) {
        if (path->Buffer[i] == '/' || path->Buffer[i] == '\\') {
            has_stream = false;
        } else if (path->Buffer[i] == ':') {
            has_stream = true;
        }
    }

    buf = path->Buffer;

    for (i = 0; i < len; i++) {
        if (path->Buffer[i] == '/' || path->Buffer[i] == '\\') {
            if (buf[0] == '/' || buf[0] == '\\') {
                WARN("zero-length filename part\n");
                Status = STATUS_OBJECT_NAME_INVALID;
                goto cleanup;
            }

            nb = ExAllocateFromPagedLookasideList(&Vcb->name_bit_lookaside);
            if (!nb) {
                ERR("out of memory\n");
                Status = STATUS_INSUFFICIENT_RESOURCES;
                goto cleanup;
            }

            nb->us.Buffer = buf;
            nb->us.Length = nb->us.MaximumLength = (USHORT)(&path->Buffer[i] - buf) * sizeof(WCHAR);
            InsertTailList(parts, &nb->list_entry);

            buf = &path->Buffer[i+1];
        }
    }

    nb = ExAllocateFromPagedLookasideList(&Vcb->name_bit_lookaside);
    if (!nb) {
        ERR("out of memory\n");
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto cleanup;
    }

    nb->us.Buffer = buf;
    nb->us.Length = nb->us.MaximumLength = (USHORT)(&path->Buffer[i] - buf) * sizeof(WCHAR);
    InsertTailList(parts, &nb->list_entry);

    if (has_stream) {
        for (i = 0; i < nb->us.Length / sizeof(WCHAR); i++) {
            if (nb->us.Buffer[i] == ':') {
                name_bit* nb2;

                if (i + 1 == nb->us.Length / sizeof(WCHAR)) {
                    WARN("zero-length stream name\n");
                    Status = STATUS_OBJECT_NAME_INVALID;
                    goto cleanup;
                }

                nb2 = ExAllocateFromPagedLookasideList(&Vcb->name_bit_lookaside);
                if (!nb2) {
                    ERR("out of memory\n");
                    Status = STATUS_INSUFFICIENT_RESOURCES;
                    goto cleanup;
                }

                nb2->us.Buffer = &nb->us.Buffer[i+1];
                nb2->us.Length = nb2->us.MaximumLength = (uint16_t)(nb->us.Length - (i * sizeof(WCHAR)) - sizeof(WCHAR));
                InsertTailList(parts, &nb2->list_entry);

                nb->us.Length = (uint16_t)i * sizeof(WCHAR);
                nb->us.MaximumLength = nb->us.Length;

                nb = nb2;

                break;
            }
        }

        // remove :$DATA suffix
        if (ends_with_data_suffix(&nb->us))
            nb->us.Length -= sizeof(L":$DATA") - sizeof(WCHAR);

        if (nb->us.Length == 0) {
            RemoveTailList(parts);
            ExFreeToPagedLookasideList(&Vcb->name_bit_lookaside, nb);

            has_stream = false;
        }
    }

    // if path is just stream name, remove first empty item
    if (has_stream && path->Length >= sizeof(WCHAR) && path->Buffer[0] == ':') {
        name_bit *nb1 = CONTAINING_RECORD(RemoveHeadList(parts), name_bit, list_entry);

        ExFreeToPagedLookasideList(&Vcb->name_bit_lookaside, nb1);
    }

    *stream = has_stream;

    return STATUS_SUCCESS;

cleanup:
    while (!IsListEmpty(parts)) {
        nb = CONTAINING_RECORD(RemoveHeadList(parts), name_bit, list_entry);

        ExFreeToPagedLookasideList(&Vcb->name_bit_lookaside, nb);
    }

    return Status;
}

NTSTATUS load_csum(_Requires_lock_held_(_Curr_->tree_lock) device_extension* Vcb, void* csum, uint64_t start, uint64_t length, PIRP Irp) {
    NTSTATUS Status;
    struct btrfs_key searchkey;
    traverse_ptr tp, next_tp;
    uint64_t i, j;
    bool b;
    void* ptr = csum;

    searchkey.objectid = BTRFS_EXTENT_CSUM_OBJECTID;
    searchkey.type = BTRFS_EXTENT_CSUM_KEY;
    searchkey.offset = start;

    Status = find_item(Vcb, Vcb->checksum_root, &tp, &searchkey, false, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("error - find_item returned %08lx\n", Status);
        return Status;
    }

    i = 0;
    do {
        if (tp.item->key.objectid == searchkey.objectid && tp.item->key.type == searchkey.type) {
            ULONG readlen;

            if (start < tp.item->key.offset)
                j = 0;
            else
                j = ((start - tp.item->key.offset) >> Vcb->sector_shift) + i;

            if (j * Vcb->csum_size > tp.item->size || tp.item->key.offset > start + (i << Vcb->sector_shift)) {
                ERR("checksum not found for %I64x\n", start + (i << Vcb->sector_shift));
                return STATUS_INTERNAL_ERROR;
            }

            readlen = (ULONG)min((tp.item->size / Vcb->csum_size) - j, length - i);
            RtlCopyMemory(ptr, tp.item->data + (j * Vcb->csum_size), readlen * Vcb->csum_size);

            ptr = (uint8_t*)ptr + (readlen * Vcb->csum_size);
            i += readlen;

            if (i == length)
                break;
        }

        b = find_next_item(Vcb, &tp, &next_tp, false, Irp);

        if (b)
            tp = next_tp;
    } while (b);

    if (i < length) {
        ERR("could not read checksums: offset %I64x, length %I64x sectors\n", start, length);
        return STATUS_INTERNAL_ERROR;
    }

    return STATUS_SUCCESS;
}

NTSTATUS load_dir_children(_Requires_lock_held_(_Curr_->tree_lock) device_extension* Vcb, fcb* fcb, bool ignore_size, PIRP Irp) {
    struct btrfs_key searchkey;
    traverse_ptr tp;
    NTSTATUS Status;
    uint64_t max_index = 2;
    bool end;

    Status = add_dir_hash(fcb);
    if (!NT_SUCCESS(Status))
        return Status;

    if (!ignore_size && fcb->inode_item.size == 0)
        return STATUS_SUCCESS;

    searchkey.objectid = fcb->inode;
    searchkey.type = BTRFS_DIR_INDEX_KEY;
    searchkey.offset = 2;

    Status = find_item(Vcb, fcb->subvol, &tp, &searchkey, false, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("find_item returned %08lx\n", Status);
        return Status;
    }

    if (keycmp(tp.item->key, searchkey) == -1) {
        Status = advance_item(Vcb, &tp, &end, Irp);
        if (!NT_SUCCESS(Status))
            return Status;

        if (!end) {
            TRACE("moving on to %I64x,%x,%I64x\n", tp.item->key.objectid, tp.item->key.type, tp.item->key.offset);
        }
    }

    while (tp.item->key.objectid == searchkey.objectid && tp.item->key.type == searchkey.type) {
        struct btrfs_dir_item* di = (struct btrfs_dir_item*)tp.item->data;
        dir_child* dc;
        ULONG utf16len;

        if (tp.item->size < sizeof(struct btrfs_dir_item)) {
            WARN("(%I64x,%x,%I64x) was %u bytes, expected at least %Iu\n", tp.item->key.objectid, tp.item->key.type, tp.item->key.offset, tp.item->size, sizeof(struct btrfs_dir_item));
            goto cont;
        }

        if (di->name_len == 0) {
            WARN("(%I64x,%x,%I64x): DIR_ITEM name length is zero\n", tp.item->key.objectid, tp.item->key.type, tp.item->key.offset);
            goto cont;
        }

        Status = utf8_to_utf16(NULL, 0, &utf16len, (char*)&di[1], di->name_len);
        if (!NT_SUCCESS(Status)) {
            ERR("utf8_to_utf16 1 returned %08lx\n", Status);
            goto cont;
        }

        dc = ExAllocatePoolWithTag(PagedPool, sizeof(dir_child), ALLOC_TAG);
        if (!dc) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        dc->key = di->location;
        dc->index = tp.item->key.offset;
        dc->type = di->type;
        dc->fileref = NULL;
        dc->root_dir = false;

        max_index = dc->index;

        dc->utf8.MaximumLength = dc->utf8.Length = di->name_len;
        dc->utf8.Buffer = ExAllocatePoolWithTag(PagedPool, di->name_len, ALLOC_TAG);
        if (!dc->utf8.Buffer) {
            ERR("out of memory\n");
            ExFreePool(dc);
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        RtlCopyMemory(dc->utf8.Buffer, &di[1], di->name_len);

        dc->name.MaximumLength = dc->name.Length = (uint16_t)utf16len;
        dc->name.Buffer = ExAllocatePoolWithTag(PagedPool, dc->name.MaximumLength, ALLOC_TAG);
        if (!dc->name.Buffer) {
            ERR("out of memory\n");
            ExFreePool(dc->utf8.Buffer);
            ExFreePool(dc);
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        Status = utf8_to_utf16(dc->name.Buffer, utf16len, &utf16len, (char*)&di[1], di->name_len);
        if (!NT_SUCCESS(Status)) {
            ERR("utf8_to_utf16 2 returned %08lx\n", Status);
            ExFreePool(dc->utf8.Buffer);
            ExFreePool(dc->name.Buffer);
            ExFreePool(dc);
            goto cont;
        }

        Status = RtlUpcaseUnicodeString(&dc->name_uc, &dc->name, true);
        if (!NT_SUCCESS(Status)) { // out of memory, so again don't leave the name out
            ERR("RtlUpcaseUnicodeString returned %08lx\n", Status);
            ExFreePool(dc->utf8.Buffer);
            ExFreePool(dc->name.Buffer);
            ExFreePool(dc);
            return Status;
        }

        dc->hash = calc_crc32c(0xffffffff, (uint8_t*)dc->name.Buffer, dc->name.Length);
        dc->hash_uc = calc_crc32c(0xffffffff, (uint8_t*)dc->name_uc.Buffer, dc->name_uc.Length);

        InsertTailList(&fcb->dir_children_index, &dc->list_entry_index);

        insert_dir_child_into_hash_lists(fcb, dc);

cont:
        Status = advance_item(Vcb, &tp, &end, Irp);
        if (!NT_SUCCESS(Status)) // some names are missing, so don't let anybody think the directory is complete
            return Status;

        if (end)
            break;
    }

    if (!Vcb->options.no_root_dir && fcb->inode == BTRFS_FIRST_FREE_OBJECTID) {
        root* top_subvol;

        if (Vcb->root_fileref && Vcb->root_fileref->fcb)
            top_subvol = Vcb->root_fileref->fcb->subvol;
        else
            top_subvol = find_default_subvol(Vcb, NULL);

        if (fcb->subvol == top_subvol && top_subvol->id != BTRFS_FS_TREE_OBJECTID) {
            dir_child* dc = ExAllocatePoolWithTag(PagedPool, sizeof(dir_child), ALLOC_TAG);
            if (!dc) {
                ERR("out of memory\n");
                return STATUS_INSUFFICIENT_RESOURCES;
            }

            dc->key.objectid = BTRFS_FS_TREE_OBJECTID;
            dc->key.type = BTRFS_ROOT_ITEM_KEY;
            dc->key.offset = 0;
            dc->index = max_index + 1;
            dc->type = BTRFS_FT_DIR;
            dc->fileref = NULL;
            dc->root_dir = true;

            dc->utf8.MaximumLength = dc->utf8.Length = sizeof(root_dir) - sizeof(char);
            dc->utf8.Buffer = ExAllocatePoolWithTag(PagedPool, sizeof(root_dir) - sizeof(char), ALLOC_TAG);
            if (!dc->utf8.Buffer) {
                ERR("out of memory\n");
                ExFreePool(dc);
                return STATUS_INSUFFICIENT_RESOURCES;
            }

            RtlCopyMemory(dc->utf8.Buffer, root_dir, sizeof(root_dir) - sizeof(char));

            dc->name.MaximumLength = dc->name.Length = sizeof(root_dir_utf16) - sizeof(WCHAR);
            dc->name.Buffer = ExAllocatePoolWithTag(PagedPool, sizeof(root_dir_utf16) - sizeof(WCHAR), ALLOC_TAG);
            if (!dc->name.Buffer) {
                ERR("out of memory\n");
                ExFreePool(dc->utf8.Buffer);
                ExFreePool(dc);
                return STATUS_INSUFFICIENT_RESOURCES;
            }

            RtlCopyMemory(dc->name.Buffer, root_dir_utf16, sizeof(root_dir_utf16) - sizeof(WCHAR));

            Status = RtlUpcaseUnicodeString(&dc->name_uc, &dc->name, true);
            if (!NT_SUCCESS(Status)) {
                ERR("RtlUpcaseUnicodeString returned %08lx\n", Status);
                ExFreePool(dc->utf8.Buffer);
                ExFreePool(dc->name.Buffer);
                ExFreePool(dc);
                return Status;
            }

            dc->hash = calc_crc32c(0xffffffff, (uint8_t*)dc->name.Buffer, dc->name.Length);
            dc->hash_uc = calc_crc32c(0xffffffff, (uint8_t*)dc->name_uc.Buffer, dc->name_uc.Length);

            InsertTailList(&fcb->dir_children_index, &dc->list_entry_index);

            insert_dir_child_into_hash_lists(fcb, dc);
        }
    }

    return STATUS_SUCCESS;
}

static void free_hardlink(hardlink* hl) {
    if (hl->utf8.Buffer)
        ExFreePool(hl->utf8.Buffer);

    if (hl->name.Buffer)
        ExFreePool(hl->name.Buffer);

    ExFreePool(hl);
}

// reads one of a file's names from disk and adds it to its list
static NTSTATUS load_hardlink(fcb* fcb, POOL_TYPE pooltype, uint64_t parent, uint64_t index, char* name, uint16_t len) {
    NTSTATUS Status;
    ULONG stringlen;
    hardlink* hl = ExAllocatePoolWithTag(pooltype, sizeof(hardlink), ALLOC_TAG);

    if (!hl) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(hl, sizeof(hardlink));
    hl->parent = parent;
    hl->index = index;

    if (len > 0) {
        hl->utf8.Buffer = ExAllocatePoolWithTag(pooltype, len, ALLOC_TAG);
        if (!hl->utf8.Buffer) {
            ERR("out of memory\n");
            free_hardlink(hl);
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        hl->utf8.Length = hl->utf8.MaximumLength = len;
        RtlCopyMemory(hl->utf8.Buffer, name, len);
    }

    Status = utf8_to_utf16(NULL, 0, &stringlen, name, len);
    if (!NT_SUCCESS(Status)) {
        ERR("utf8_to_utf16 1 returned %08lx\n", Status);
        free_hardlink(hl);
        return Status;
    }

    if (stringlen > 0) {
        hl->name.Buffer = ExAllocatePoolWithTag(pooltype, stringlen, ALLOC_TAG);
        if (!hl->name.Buffer) {
            ERR("out of memory\n");
            free_hardlink(hl);
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        hl->name.Length = hl->name.MaximumLength = (uint16_t)stringlen;

        Status = utf8_to_utf16(hl->name.Buffer, stringlen, &stringlen, name, len);
        if (!NT_SUCCESS(Status)) {
            ERR("utf8_to_utf16 2 returned %08lx\n", Status);
            free_hardlink(hl);
            return Status;
        }
    }

    InsertTailList(&fcb->hardlinks, &hl->list_entry);

    return STATUS_SUCCESS;
}

// Returns the inode's fcb if there is one. Only returns a deleted one if there's no other. Called with
// fcb_lock held.
static fcb* find_open_fcb(root* subvol, uint64_t inode, uint32_t hash) {
    LIST_ENTRY* list = fcb_hash_list(subvol, hash);
    fcb* deleted_fcb = NULL;
    LIST_ENTRY* le;

    le = list->Flink;
    while (le != list) {
        fcb* fcb = CONTAINING_RECORD(le, struct _fcb, list_entry_hash);

        if (fcb->inode != inode || fcb->ads) {
            le = le->Flink;
            continue;
        }

        if (!fcb->deleted)
            return fcb;

        deleted_fcb = fcb;

        le = le->Flink;
    }

    return deleted_fcb;
}

NTSTATUS open_fcb(_Requires_lock_held_(_Curr_->tree_lock) _Requires_exclusive_lock_held_(_Curr_->fcb_lock) device_extension* Vcb,
                  root* subvol, uint64_t inode, uint8_t type, PANSI_STRING utf8, bool always_add_hl, fcb* parent, fcb** pfcb, POOL_TYPE pooltype, PIRP Irp) {
    struct btrfs_key searchkey;
    traverse_ptr tp;
    NTSTATUS Status;
    fcb* fcb;
    bool atts_set = false, sd_set = false, no_data;
    struct btrfs_file_extent_item* ed = NULL;
    const check_params params = { Vcb->superblock.nodesize, Vcb->superblock.sectorsize, Vcb->csum_size };
    uint64_t fcbs_version, extents_end = 0;
    uint32_t hash;

    hash = calc_crc32c(0xffffffff, (uint8_t*)&inode, sizeof(uint64_t));

    acquire_fcb_lock_shared(Vcb);

    fcb = find_open_fcb(subvol, inode, hash);

    if (fcb) {
        InterlockedIncrement(&fcb->refcount);
        release_fcb_lock(Vcb);
        *pfcb = fcb;

        return STATUS_SUCCESS;
    }

    fcbs_version = subvol->fcbs_version;

    release_fcb_lock(Vcb);

    fcb = create_fcb(Vcb, pooltype);
    if (!fcb) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    fcb->Vcb = Vcb;

    fcb->subvol = subvol;
    fcb->inode = inode;
    fcb->hash = hash;
    fcb->type = type;

    searchkey.objectid = inode;
    searchkey.type = BTRFS_INODE_ITEM_KEY;
    searchkey.offset = 0xffffffffffffffff;

    Status = find_item(Vcb, subvol, &tp, &searchkey, false, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("error - find_item returned %08lx\n", Status);
        reap_fcb(fcb);
        return Status;
    }

    if (tp.item->key.objectid != searchkey.objectid || tp.item->key.type != searchkey.type) {
        WARN("couldn't find INODE_ITEM for inode %I64x in subvol %I64x\n", inode, subvol->id);
        reap_fcb(fcb);
        return Vcb->rolled_back ? STATUS_FILE_INVALID : STATUS_INVALID_PARAMETER; // see roll_back
    }

    if (tp.item->size > 0)
        RtlCopyMemory(&fcb->inode_item, tp.item->data, min(sizeof(struct btrfs_inode_item), tp.item->size));

    // The inode determines the type. The type in the directory entry can be wrong, and there isn't one when
    // opening by ID.
    switch (fcb->inode_item.mode & __S_IFMT) { // a number rather than flags, as the types share bits
        case __S_IFREG:
            fcb->type = BTRFS_FT_REG_FILE;
            break;
        case __S_IFDIR:
            fcb->type = BTRFS_FT_DIR;
            break;
        case __S_IFCHR:
            fcb->type = BTRFS_FT_CHRDEV;
            break;
        case __S_IFBLK:
            fcb->type = BTRFS_FT_BLKDEV;
            break;
        case __S_IFIFO:
            fcb->type = BTRFS_FT_FIFO;
            break;
        case __S_IFLNK:
            fcb->type = BTRFS_FT_SYMLINK;
            break;
        case __S_IFSOCK:
            fcb->type = BTRFS_FT_SOCK;
            break;
        default:
            if (fcb->type == 0)
                fcb->type = BTRFS_FT_REG_FILE;
    }

    // an empty file can still have extents, if space was allocated past its end
    no_data = fcb->type != BTRFS_FT_REG_FILE && fcb->type != BTRFS_FT_SYMLINK;

    if (!no_data && fcb->inode_item.size > MAX_FILE_SIZE) {
        ERR("inode %I64x in subvol %I64x is too large, %I64x bytes\n", inode, subvol->id, fcb->inode_item.size);
        reap_fcb(fcb);
        return STATUS_FILE_TOO_LARGE;
    }

    while (true) {
        bool end;

        Status = advance_item(Vcb, &tp, &end, Irp);
        if (!NT_SUCCESS(Status)) { // any missing extents would be read as zeroes
            reap_fcb(fcb);
            return Status;
        }

        if (end)
            break;

        if (tp.item->key.objectid > inode)
            break;

        if ((no_data && tp.item->key.type > BTRFS_XATTR_ITEM_KEY) || tp.item->key.type > BTRFS_EXTENT_DATA_KEY)
            break;

        if ((always_add_hl || fcb->inode_item.nlink > 1) && tp.item->key.type == BTRFS_INODE_REF_KEY) {
            ULONG len = tp.item->size;
            struct btrfs_inode_ref* ir = (struct btrfs_inode_ref*)tp.item->data;

            while (len >= sizeof(struct btrfs_inode_ref)) {
                Status = load_hardlink(fcb, pooltype, tp.item->key.offset, ir->index, (char*)&ir[1], ir->name_len);
                if (!NT_SUCCESS(Status)) {
                    reap_fcb(fcb);
                    return Status;
                }

                len -= sizeof(struct btrfs_inode_ref) + ir->name_len;
                ir = (struct btrfs_inode_ref*)((uint8_t*)&ir[1] + ir->name_len);
            }
        } else if ((always_add_hl || fcb->inode_item.nlink > 1) && tp.item->key.type == BTRFS_INODE_EXTREF_KEY) {
            ULONG len = tp.item->size;
            struct btrfs_inode_extref* ier = (struct btrfs_inode_extref*)tp.item->data;

            while (len >= offsetof(struct btrfs_inode_extref, name)) {
                Status = load_hardlink(fcb, pooltype, ier->parent_objectid, ier->index, ier->name, ier->name_len);
                if (!NT_SUCCESS(Status)) {
                    reap_fcb(fcb);
                    return Status;
                }

                len -= offsetof(struct btrfs_inode_extref, name) + ier->name_len;
                ier = (struct btrfs_inode_extref*)&ier->name[ier->name_len];
            }
        } else if (tp.item->key.type == BTRFS_XATTR_ITEM_KEY) {
            ULONG len;
            struct btrfs_dir_item* di;

            static const char xapref[] = "user.";

            if (tp.item->size < sizeof(struct btrfs_dir_item)) {
                ERR("(%I64x,%x,%I64x) was %u bytes, expected at least %Iu\n", tp.item->key.objectid, tp.item->key.type, tp.item->key.offset, tp.item->size, sizeof(struct btrfs_dir_item));
                continue;
            }

            len = tp.item->size;
            di = (struct btrfs_dir_item*)tp.item->data;

            do {
                if (len < sizeof(struct btrfs_dir_item) + di->data_len + di->name_len)
                    break;

                if (tp.item->key.offset == EA_REPARSE_HASH && di->name_len == sizeof(EA_REPARSE) - 1 && RtlCompareMemory(EA_REPARSE, &di[1], di->name_len) == di->name_len) {
                    if (di->data_len > 0) {
                        fcb->reparse_xattr.Buffer = ExAllocatePoolWithTag(PagedPool, di->data_len, ALLOC_TAG);
                        if (!fcb->reparse_xattr.Buffer) {
                            ERR("out of memory\n");
                            reap_fcb(fcb);
                            return STATUS_INSUFFICIENT_RESOURCES;
                        }

                        RtlCopyMemory(fcb->reparse_xattr.Buffer, (uint8_t*)&di[1] + di->name_len, di->data_len);
                    } else
                        fcb->reparse_xattr.Buffer = NULL;

                    fcb->reparse_xattr.Length = fcb->reparse_xattr.MaximumLength = di->data_len;
                } else if (tp.item->key.offset == EA_EA_HASH && di->name_len == sizeof(EA_EA) - 1 && RtlCompareMemory(EA_EA, &di[1], di->name_len) == di->name_len) {
                    if (di->data_len > 0) {
                        ULONG offset;

                        Status = IoCheckEaBufferValidity((FILE_FULL_EA_INFORMATION*)((uint8_t*)&di[1] + di->name_len), di->data_len, &offset);

                        if (!NT_SUCCESS(Status))
                            WARN("IoCheckEaBufferValidity returned %08lx (error at offset %lu)\n", Status, offset);
                        else {
                            FILE_FULL_EA_INFORMATION* eainfo;

                            fcb->ea_xattr.Buffer = ExAllocatePoolWithTag(PagedPool, di->data_len, ALLOC_TAG);
                            if (!fcb->ea_xattr.Buffer) {
                                ERR("out of memory\n");
                                reap_fcb(fcb);
                                return STATUS_INSUFFICIENT_RESOURCES;
                            }

                            RtlCopyMemory(fcb->ea_xattr.Buffer, (uint8_t*)&di[1] + di->name_len, di->data_len);

                            fcb->ea_xattr.Length = fcb->ea_xattr.MaximumLength = di->data_len;

                            fcb->ealen = 0;

                            // calculate ealen
                            eainfo = (FILE_FULL_EA_INFORMATION*)((uint8_t*)&di[1] + di->name_len);
                            do {
                                fcb->ealen += ea_entry_size(eainfo->EaNameLength, eainfo->EaValueLength);

                                if (eainfo->NextEntryOffset == 0)
                                    break;

                                eainfo = (FILE_FULL_EA_INFORMATION*)(((uint8_t*)eainfo) + eainfo->NextEntryOffset);
                            } while (true);
                        }
                    }
                } else if (tp.item->key.offset == EA_DOSATTRIB_HASH && di->name_len == sizeof(EA_DOSATTRIB) - 1 && RtlCompareMemory(EA_DOSATTRIB, &di[1], di->name_len) == di->name_len) {
                    if (di->data_len > 0) {
                        if (get_file_attributes_from_xattr((char*)&di[1] + di->name_len, di->data_len, &fcb->atts)) {
                            atts_set = true;

                            if (fcb->type == BTRFS_FT_DIR)
                                fcb->atts |= FILE_ATTRIBUTE_DIRECTORY;
                            else if (fcb->type == BTRFS_FT_SYMLINK)
                                fcb->atts |= FILE_ATTRIBUTE_REPARSE_POINT;

                            if (fcb->type != BTRFS_FT_DIR)
                                fcb->atts &= ~FILE_ATTRIBUTE_DIRECTORY;

                            if (inode == BTRFS_FIRST_FREE_OBJECTID) {
                                if (subvol->root_item.flags & BTRFS_ROOT_SUBVOL_RDONLY)
                                    fcb->atts |= FILE_ATTRIBUTE_READONLY;
                                else
                                    fcb->atts &= ~FILE_ATTRIBUTE_READONLY;
                            }
                        }
                    }
                } else if (tp.item->key.offset == EA_NTACL_HASH && di->name_len == sizeof(EA_NTACL) - 1 && RtlCompareMemory(EA_NTACL, &di[1], di->name_len) == di->name_len) {
                    if (di->data_len > 0) {
                        fcb->sd = ExAllocatePoolWithTag(PagedPool, di->data_len, ALLOC_TAG);
                        if (!fcb->sd) {
                            ERR("out of memory\n");
                            reap_fcb(fcb);
                            return STATUS_INSUFFICIENT_RESOURCES;
                        }

                        RtlCopyMemory(fcb->sd, (uint8_t*)&di[1] + di->name_len, di->data_len);

                        // We have to test against our copy rather than the source, as RtlValidRelativeSecurityDescriptor
                        // will fail if the ACLs aren't 32-bit aligned.
                        if (!RtlValidRelativeSecurityDescriptor(fcb->sd, di->data_len, OWNER_SECURITY_INFORMATION)) {
                            ExFreePool(fcb->sd);
                            fcb->sd = NULL;
                            sd_set = false;
                        } else
                            sd_set = true;
                    }
                } else if (tp.item->key.offset == EA_PROP_COMPRESSION_HASH && di->name_len == sizeof(EA_PROP_COMPRESSION) - 1 && RtlCompareMemory(EA_PROP_COMPRESSION, &di[1], di->name_len) == di->name_len) {
                    if (di->data_len > 0) {
                        static const char lzo[] = "lzo";
                        static const char zlib[] = "zlib";
                        static const char zstd[] = "zstd";

                        if (di->data_len == sizeof(lzo) - 1 && RtlCompareMemory((uint8_t*)&di[1] + di->name_len, lzo, di->data_len) == di->data_len)
                            fcb->prop_compression = PropCompression_LZO;
                        else if (di->data_len == sizeof(zlib) - 1 && RtlCompareMemory((uint8_t*)&di[1] + di->name_len, zlib, di->data_len) == di->data_len)
                            fcb->prop_compression = PropCompression_Zlib;
                        else if (di->data_len == sizeof(zstd) - 1 && RtlCompareMemory((uint8_t*)&di[1] + di->name_len, zstd, di->data_len) == di->data_len)
                            fcb->prop_compression = PropCompression_ZSTD;
                        else
                            fcb->prop_compression = PropCompression_None;
                    }
                } else if (tp.item->key.offset == EA_CASE_SENSITIVE_HASH && di->name_len == sizeof(EA_CASE_SENSITIVE) - 1 && RtlCompareMemory(EA_CASE_SENSITIVE, &di[1], di->name_len) == di->name_len) {
                    if (di->data_len > 0) {
                        fcb->case_sensitive = di->data_len == 1 && *((char*)&di[1] + di->name_len) == '1';
                        fcb->case_sensitive_set = true;
                    }
                } else if (di->name_len > sizeof(xapref) - 1 && RtlCompareMemory(xapref, &di[1], sizeof(xapref) - 1) == sizeof(xapref) - 1) {
                    dir_child* dc;
                    ULONG utf16len;

                    Status = utf8_to_utf16(NULL, 0, &utf16len, (char*)&di[1] + sizeof(xapref) - 1, di->name_len + 1 - sizeof(xapref));
                    if (!NT_SUCCESS(Status)) {
                        ERR("utf8_to_utf16 1 returned %08lx\n", Status);
                        reap_fcb(fcb);
                        return Status;
                    }

                    dc = ExAllocatePoolWithTag(PagedPool, sizeof(dir_child), ALLOC_TAG);
                    if (!dc) {
                        ERR("out of memory\n");
                        reap_fcb(fcb);
                        return STATUS_INSUFFICIENT_RESOURCES;
                    }

                    RtlZeroMemory(dc, sizeof(dir_child));

                    dc->utf8.MaximumLength = dc->utf8.Length = di->name_len + 1 - sizeof(xapref);
                    dc->utf8.Buffer = ExAllocatePoolWithTag(PagedPool, dc->utf8.MaximumLength, ALLOC_TAG);
                    if (!dc->utf8.Buffer) {
                        ERR("out of memory\n");
                        ExFreePool(dc);
                        reap_fcb(fcb);
                        return STATUS_INSUFFICIENT_RESOURCES;
                    }

                    RtlCopyMemory(dc->utf8.Buffer, (char*)&di[1] + sizeof(xapref) - 1, dc->utf8.Length);

                    dc->name.MaximumLength = dc->name.Length = (uint16_t)utf16len;
                    dc->name.Buffer = ExAllocatePoolWithTag(PagedPool, dc->name.MaximumLength, ALLOC_TAG);
                    if (!dc->name.Buffer) {
                        ERR("out of memory\n");
                        ExFreePool(dc->utf8.Buffer);
                        ExFreePool(dc);
                        reap_fcb(fcb);
                        return STATUS_INSUFFICIENT_RESOURCES;
                    }

                    Status = utf8_to_utf16(dc->name.Buffer, utf16len, &utf16len, dc->utf8.Buffer, dc->utf8.Length);
                    if (!NT_SUCCESS(Status)) {
                        ERR("utf8_to_utf16 2 returned %08lx\n", Status);
                        ExFreePool(dc->utf8.Buffer);
                        ExFreePool(dc->name.Buffer);
                        ExFreePool(dc);
                        reap_fcb(fcb);
                        return Status;
                    }

                    Status = RtlUpcaseUnicodeString(&dc->name_uc, &dc->name, true);
                    if (!NT_SUCCESS(Status)) {
                        ERR("RtlUpcaseUnicodeString returned %08lx\n", Status);
                        ExFreePool(dc->utf8.Buffer);
                        ExFreePool(dc->name.Buffer);
                        ExFreePool(dc);
                        reap_fcb(fcb);
                        return Status;
                    }

                    dc->size = di->data_len;

                    InsertTailList(&fcb->dir_children_index, &dc->list_entry_index);
                } else {
                    xattr* xa;

                    xa = ExAllocatePoolWithTag(PagedPool, offsetof(xattr, data[0]) + di->data_len + di->name_len, ALLOC_TAG);
                    if (!xa) {
                        ERR("out of memory\n");
                        reap_fcb(fcb);
                        return STATUS_INSUFFICIENT_RESOURCES;
                    }

                    xa->namelen = di->name_len;
                    xa->valuelen = di->data_len;
                    xa->dirty = false;
                    RtlCopyMemory(xa->data, &di[1], di->data_len + di->name_len);

                    InsertTailList(&fcb->xattrs, &xa->list_entry);
                }

                len -= (ULONG)sizeof(struct btrfs_dir_item) + di->data_len + di->name_len;

                if (len < sizeof(struct btrfs_dir_item))
                    break;

                di = (struct btrfs_dir_item*)((uint8_t*)&di[1] + di->data_len + di->name_len);
            } while (true);
        } else if (tp.item->key.type == BTRFS_EXTENT_DATA_KEY) {
            extent* ext;
            bool unique = false;
            const char* wrong;

            ed = (struct btrfs_file_extent_item*)tp.item->data;

            wrong = check_file_extent(&params, tp.item->key.offset, tp.item->data, tp.item->size, &extents_end);
            if (wrong) {
                ERR("(%I64x,%x,%I64x) in subvol %I64x: invalid %s\n", tp.item->key.objectid, tp.item->key.type, tp.item->key.offset, subvol->id, wrong);
                reap_fcb(fcb);
                return STATUS_FILE_CORRUPT_ERROR;
            }

            if (ed->type == BTRFS_FILE_EXTENT_REG || ed->type == BTRFS_FILE_EXTENT_PREALLOC) {
                if (ed->disk_bytenr == 0 || ed->disk_num_bytes == 0) // sparse
                    continue;

                if (ed->disk_num_bytes != 0 && is_tree_unique(Vcb, tp.tree, Irp))
                    unique = is_extent_unique(Vcb, ed->disk_bytenr, ed->disk_num_bytes, Irp);
            }

            ext = ExAllocatePoolWithTag(pooltype, offsetof(extent, extent_data) + tp.item->size, ALLOC_TAG);
            if (!ext) {
                ERR("out of memory\n");
                reap_fcb(fcb);
                return STATUS_INSUFFICIENT_RESOURCES;
            }

            ext->offset = tp.item->key.offset;
            RtlCopyMemory(&ext->extent_data, tp.item->data, tp.item->size);
            ext->datalen = tp.item->size;
            ext->unique = unique;
            ext->ignore = false;
            ext->inserted = false;
            ext->csum_owner = NULL;
            ext->csum = NULL;

            InsertTailList(&fcb->extents, &ext->list_entry);
        }
    }

    if (fcb->type == BTRFS_FT_DIR) {
        Status = load_dir_children(Vcb, fcb, false, Irp);
        if (!NT_SUCCESS(Status)) {
            ERR("load_dir_children returned %08lx\n", Status);
            reap_fcb(fcb);
            return Status;
        }
    }

    if (no_data) {
        fcb->Header.AllocationSize.QuadPart = 0;
        fcb->Header.FileSize.QuadPart = 0;
        fcb->Header.ValidDataLength.QuadPart = 0;
    } else {
        if (ed && ed->type == BTRFS_FILE_EXTENT_INLINE)
            fcb->Header.AllocationSize.QuadPart = fcb->inode_item.size;
        else
            fcb->Header.AllocationSize.QuadPart = sector_align(fcb->inode_item.size, fcb->Vcb->superblock.sectorsize);

        fcb->Header.FileSize.QuadPart = fcb->inode_item.size;
        fcb->Header.ValidDataLength.QuadPart = fcb->inode_item.size;
    }

    if (!atts_set)
        fcb->atts = get_file_attributes(Vcb, fcb->subvol, fcb->inode, fcb->type, utf8 && utf8->Buffer[0] == '.', true, Irp);

    if (!sd_set) {
        if (parent)
            ExAcquireResourceSharedLite(parent->Header.Resource, true);

        Status = fcb_get_sd(fcb, parent, false, Irp);

        if (parent)
            ExReleaseResourceLite(parent->Header.Resource);

        if (!NT_SUCCESS(Status)) {
            ERR("fcb_get_sd returned %08lx\n", Status);
            reap_fcb(fcb);
            return Status;
        }
    }

    acquire_fcb_lock_exclusive(Vcb);

    if (subvol->fcbs_version != fcbs_version) { // somebody else might have opened it in the meantime
        struct _fcb* fcb2 = find_open_fcb(subvol, inode, hash);

        if (fcb2) {
            InterlockedIncrement(&fcb2->refcount);
            *pfcb = fcb2;
            reap_fcb(fcb);
            release_fcb_lock(Vcb);

            return STATUS_SUCCESS;
        }
    }

    if (fcb->type == BTRFS_FT_DIR && fcb->atts & FILE_ATTRIBUTE_REPARSE_POINT && fcb->reparse_xattr.Length == 0) {
        fcb->atts &= ~FILE_ATTRIBUTE_REPARSE_POINT;

        if (!Vcb->readonly && !is_subvol_readonly(subvol, Irp)) {
            fcb->atts_changed = true;
            mark_fcb_dirty(fcb);
        }
    }

    add_fcb_to_subvol(fcb);

    if (fcb->inode == BTRFS_FIRST_FREE_OBJECTID && fcb->subvol->id == BTRFS_FS_TREE_OBJECTID && fcb->subvol != Vcb->root_fileref->fcb->subvol)
        fcb->atts |= FILE_ATTRIBUTE_HIDDEN;

    subvol->fcbs_version++;

    InsertTailList(&Vcb->all_fcbs, &fcb->list_entry_all);

    release_fcb_lock(Vcb);

    fcb->Header.IsFastIoPossible = fast_io_possible(fcb);

    *pfcb = fcb;

    return STATUS_SUCCESS;
}

static NTSTATUS open_fcb_stream(_Requires_lock_held_(_Curr_->tree_lock) _Requires_exclusive_lock_held_(_Curr_->fcb_lock) device_extension* Vcb,
                                dir_child* dc, fcb* parent, fcb** pfcb, PIRP Irp) {
    fcb* fcb;
    uint8_t* xattrdata;
    uint16_t xattrlen, overhead;
    NTSTATUS Status;
    struct btrfs_key searchkey;
    traverse_ptr tp;
    static const char xapref[] = "user.";
    ANSI_STRING xattr;
    uint32_t crc32;

    xattr.Length = sizeof(xapref) - 1 + dc->utf8.Length;
    xattr.MaximumLength = xattr.Length + 1;
    xattr.Buffer = ExAllocatePoolWithTag(PagedPool, xattr.MaximumLength, ALLOC_TAG);
    if (!xattr.Buffer) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlCopyMemory(xattr.Buffer, xapref, sizeof(xapref) - 1);
    RtlCopyMemory(&xattr.Buffer[sizeof(xapref) - 1], dc->utf8.Buffer, dc->utf8.Length);
    xattr.Buffer[xattr.Length] = 0;

    fcb = create_fcb(Vcb, PagedPool);
    if (!fcb) {
        ERR("out of memory\n");
        ExFreePool(xattr.Buffer);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    fcb->Vcb = Vcb;

    crc32 = calc_crc32c(0xfffffffe, (uint8_t*)xattr.Buffer, xattr.Length);

    if (!get_xattr(Vcb, parent->subvol, parent->inode, xattr.Buffer, crc32, &xattrdata, &xattrlen, Irp)) {
        ERR("get_xattr failed\n");
        reap_fcb(fcb);
        ExFreePool(xattr.Buffer);
        return STATUS_INTERNAL_ERROR;
    }

    fcb->subvol = parent->subvol;
    fcb->inode = parent->inode;
    fcb->type = BTRFS_FT_REG_FILE; // Streams are always data, even those of a directory. This means that code checking for directories doesn't have to know about streams.
    fcb->ads = true;
    fcb->adshash = crc32;
    fcb->adsxattr = xattr;
    fcb->adsdata.Buffer = (char*)xattrdata; // freed by reap_fcb
    fcb->adsdata.Length = fcb->adsdata.MaximumLength = xattrlen;

    // find XATTR_ITEM overhead and hence calculate maximum length

    searchkey.objectid = parent->inode;
    searchkey.type = BTRFS_XATTR_ITEM_KEY;
    searchkey.offset = crc32;

    Status = find_item(Vcb, parent->subvol, &tp, &searchkey, false, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("find_item returned %08lx\n", Status);
        reap_fcb(fcb);
        return Status;
    }

    if (keycmp(tp.item->key, searchkey)) {
        ERR("error - could not find key for xattr\n");
        reap_fcb(fcb);
        return STATUS_INTERNAL_ERROR;
    }

    if (tp.item->size < xattrlen) {
        ERR("(%I64x,%x,%I64x) was %u bytes, expected at least %u\n", tp.item->key.objectid, tp.item->key.type, tp.item->key.offset, tp.item->size, xattrlen);
        reap_fcb(fcb);
        return STATUS_INTERNAL_ERROR;
    }

    overhead = tp.item->size - xattrlen;

    fcb->adsmaxlen = Vcb->superblock.nodesize - sizeof(struct btrfs_header) - sizeof(struct btrfs_item) - overhead;

    fcb->Header.IsFastIoPossible = fast_io_possible(fcb);
    fcb->Header.AllocationSize.QuadPart = xattrlen;
    fcb->Header.FileSize.QuadPart = xattrlen;
    fcb->Header.ValidDataLength.QuadPart = xattrlen;

    TRACE("stream found: size = %x, hash = %08x\n", xattrlen, fcb->adshash);

    *pfcb = fcb;

    return STATUS_SUCCESS;
}

// Returns the fileref of a stream being opened through the filename sf. A stream only has one fileref, whose
// parent is the filename that it was first opened by. If nobody has the stream open or if that filename has
// been deleted, change the parent to sf. Otherwise the stream would appear to have been deleted for the
// file's other names as well.
//
// All of a file's names share an fcb, and so also dir_children_lock. This has to be held exclusively, or
// shared with fileref_lock held exclusively. The old parent only gets freed with tree_lock held exclusively,
// as others might still be looking at it.
static file_ref* reference_stream_fileref(_In_ device_extension* Vcb, _In_ dir_child* dc, _In_ file_ref* sf) {
    file_ref* fr = dc->fileref;
    file_ref* old = fr->parent;

    increase_fileref_refcount(fr);

    if (!old || old == sf || old->fcb != sf->fcb || (fr->open_count > 0 && !old->deleted && !old->delete_on_close))
        return fr;

    increase_fileref_refcount(sf);

    ExAcquireResourceExclusiveLite(&Vcb->name_lock, true);
    fr->parent = sf;
    ExReleaseResourceLite(&Vcb->name_lock);

    RemoveEntryList(&fr->list_entry);
    InsertTailList(&sf->children, &fr->list_entry);

    free_fileref(old);

    return fr;
}

NTSTATUS open_fileref_child(_Requires_lock_held_(_Curr_->tree_lock) _Requires_exclusive_lock_held_(_Curr_->fcb_lock) _In_ device_extension* Vcb,
                            _In_ file_ref* sf, _In_ PUNICODE_STRING name, _In_ bool case_sensitive, _In_ bool lastpart, _In_ bool streampart,
                            _In_ POOL_TYPE pooltype, _Out_ file_ref** psf2, _In_opt_ PIRP Irp) {
    NTSTATUS Status;
    file_ref* sf2;

    if (sf->fcb == Vcb->dummy_fcb)
        return STATUS_OBJECT_NAME_NOT_FOUND;

    if (streampart) {
        bool locked = false;
        LIST_ENTRY* le;
        UNICODE_STRING name_uc;
        dir_child* dc = NULL;
        fcb* fcb;
        struct _fcb* duff_fcb = NULL;
        file_ref* duff_fr = NULL;

        if (!case_sensitive) {
            Status = RtlUpcaseUnicodeString(&name_uc, name, true);
            if (!NT_SUCCESS(Status)) {
                ERR("RtlUpcaseUnicodeString returned %08lx\n", Status);
                return Status;
            }
        }

        if (!ExIsResourceAcquiredSharedLite(&sf->fcb->nonpaged->dir_children_lock)) {
            ExAcquireResourceSharedLite(&sf->fcb->nonpaged->dir_children_lock, true);
            locked = true;
        }

        le = sf->fcb->dir_children_index.Flink;
        while (le != &sf->fcb->dir_children_index) {
            dir_child* dc2 = CONTAINING_RECORD(le, dir_child, list_entry_index);

            if (dc2->index == 0) {
                if ((case_sensitive && dc2->name.Length == name->Length && RtlCompareMemory(dc2->name.Buffer, name->Buffer, dc2->name.Length) == dc2->name.Length) ||
                    (!case_sensitive && dc2->name_uc.Length == name_uc.Length && RtlCompareMemory(dc2->name_uc.Buffer, name_uc.Buffer, dc2->name_uc.Length) == dc2->name_uc.Length)
                ) {
                    dc = dc2;
                    break;
                }
            } else
                break;

            le = le->Flink;
        }

        if (!dc) {
            if (locked)
                ExReleaseResourceLite(&sf->fcb->nonpaged->dir_children_lock);

            if (!case_sensitive)
                ExFreePool(name_uc.Buffer);

            return STATUS_OBJECT_NAME_NOT_FOUND;
        }

        if (locked)
            ExReleaseResourceLite(&sf->fcb->nonpaged->dir_children_lock);

        if (!case_sensitive)
            ExFreePool(name_uc.Buffer);

        if (dc->fileref) { // valid for as long as tree_lock is held
            if (locked)
                ExAcquireResourceExclusiveLite(&sf->fcb->nonpaged->dir_children_lock, true);

            *psf2 = reference_stream_fileref(Vcb, dc, sf);

            if (locked)
                ExReleaseResourceLite(&sf->fcb->nonpaged->dir_children_lock);

            return STATUS_SUCCESS;
        }

        Status = open_fcb_stream(Vcb, dc, sf->fcb, &fcb, Irp);
        if (!NT_SUCCESS(Status)) {
            ERR("open_fcb_stream returned %08lx\n", Status);
            return Status;
        }

        fcb->hash = sf->fcb->hash;

        acquire_fcb_lock_exclusive(Vcb);

        LIST_ENTRY* list = fcb_hash_list(sf->fcb->subvol, fcb->hash);

        for (le = list->Flink; le != list; le = le->Flink) {
            struct _fcb* fcb2 = CONTAINING_RECORD(le, struct _fcb, list_entry_hash);

            // skip a deleted stream that's still open, as another one might have its name now
            if (fcb2->inode == fcb->inode && fcb2->ads && !fcb2->deleted && fcb2->adshash == fcb->adshash && fcb2->adsxattr.Length == fcb->adsxattr.Length &&
                RtlCompareMemory(fcb2->adsxattr.Buffer, fcb->adsxattr.Buffer, fcb->adsxattr.Length) == fcb->adsxattr.Length) {
                duff_fcb = fcb;
                fcb = fcb2;
                break;
            }
        }

        if (!duff_fcb) {
            add_fcb_to_subvol(fcb);
            InsertTailList(&Vcb->all_fcbs, &fcb->list_entry_all);
            fcb->subvol->fcbs_version++;
        }

        release_fcb_lock(Vcb);

        if (duff_fcb) {
            reap_fcb(duff_fcb);
            InterlockedIncrement(&fcb->refcount);
        }

        sf2 = create_fileref(Vcb);
        if (!sf2) {
            ERR("out of memory\n");
            free_fcb(fcb);
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        ExAcquireResourceExclusiveLite(&sf->fcb->nonpaged->dir_children_lock, true);

        if (dc->fileref) {
            duff_fr = sf2;
            sf2 = reference_stream_fileref(Vcb, dc, sf);
        } else {
            sf2->fcb = fcb;
            sf2->parent = (struct _file_ref*)sf;
            sf2->dc = dc;
            dc->fileref = sf2;
            increase_fileref_refcount(sf);
            InsertTailList(&sf->children, &sf2->list_entry);
        }

        ExReleaseResourceLite(&sf->fcb->nonpaged->dir_children_lock);

        if (duff_fr)
            ExFreeToPagedLookasideList(&Vcb->fileref_lookaside, duff_fr);
    } else {
        root* subvol;
        uint64_t inode;
        dir_child* dc;

        Status = find_file_in_dir(name, sf->fcb, &subvol, &inode, &dc, case_sensitive);
        if (Status == STATUS_OBJECT_NAME_NOT_FOUND) {
            TRACE("could not find %.*S\n", (int)(name->Length / sizeof(WCHAR)), name->Buffer);

            return lastpart ? STATUS_OBJECT_NAME_NOT_FOUND : STATUS_OBJECT_PATH_NOT_FOUND;
        } else if (Status == STATUS_OBJECT_NAME_INVALID) {
            TRACE("invalid filename: %.*S\n", (int)(name->Length / sizeof(WCHAR)), name->Buffer);
            return Status;
        } else if (!NT_SUCCESS(Status)) {
            ERR("find_file_in_dir returned %08lx\n", Status);
            return Status;
        } else {
            fcb* fcb;
            file_ref* duff_fr = NULL;

            if (dc->fileref) {
                if (!lastpart && dc->type != BTRFS_FT_DIR) {
                    TRACE("passed path including file as subdirectory\n");
                    return STATUS_OBJECT_PATH_NOT_FOUND;
                }

                InterlockedIncrement(&dc->fileref->refcount);
                *psf2 = dc->fileref;
                return STATUS_SUCCESS;
            }

            if (!subvol || (subvol != Vcb->root_fileref->fcb->subvol && inode == BTRFS_FIRST_FREE_OBJECTID && subvol->parent != sf->fcb->subvol->id && !dc->root_dir)) {
                fcb = Vcb->dummy_fcb;
                InterlockedIncrement(&fcb->refcount);
            } else {
                Status = open_fcb(Vcb, subvol, inode, dc->type, &dc->utf8, false, sf->fcb, &fcb, pooltype, Irp);

                if (!NT_SUCCESS(Status)) {
                    ERR("open_fcb returned %08lx\n", Status);
                    return Status;
                }
            }

            if (fcb->type != BTRFS_FT_DIR && !lastpart && !(fcb->atts & FILE_ATTRIBUTE_REPARSE_POINT)) {
                TRACE("passed path including file as subdirectory\n");
                free_fcb(fcb);
                return STATUS_OBJECT_PATH_NOT_FOUND;
            }

            sf2 = create_fileref(Vcb);
            if (!sf2) {
                ERR("out of memory\n");
                free_fcb(fcb);
                return STATUS_INSUFFICIENT_RESOURCES;
            }

            sf2->fcb = fcb;

            ExAcquireResourceExclusiveLite(&sf->fcb->nonpaged->dir_children_lock, true);

            dc->type = fcb->type; // see open_fcb

            if (!dc->fileref) {
                sf2->parent = (struct _file_ref*)sf;
                sf2->dc = dc;
                dc->fileref = sf2;
                InsertTailList(&sf->children, &sf2->list_entry);
                increase_fileref_refcount(sf);

                if (dc->type == BTRFS_FT_DIR)
                    fcb->fileref = sf2;
            } else {
                duff_fr = sf2;
                sf2 = dc->fileref;
                increase_fileref_refcount(sf2);
            }

            ExReleaseResourceLite(&sf->fcb->nonpaged->dir_children_lock);

            if (duff_fr)
                reap_fileref(Vcb, duff_fr);
        }
    }

    *psf2 = sf2;

    return STATUS_SUCCESS;
}

// Whether a create wants the reparse point itself. If so, a stream name refers to a stream of the link rather
// than of its target.
static bool opens_reparse_point(PIRP Irp) {
    PIO_STACK_LOCATION IrpSp;

    if (!Irp)
        return false;

    IrpSp = IoGetCurrentIrpStackLocation(Irp);

    return IrpSp->MajorFunction == IRP_MJ_CREATE && IrpSp->Parameters.Create.Options & FILE_OPEN_REPARSE_POINT;
}

NTSTATUS open_fileref(_Requires_lock_held_(_Curr_->tree_lock) _Requires_exclusive_lock_held_(_Curr_->fcb_lock) _In_ device_extension* Vcb, _Out_ file_ref** pfr,
                      _In_ PUNICODE_STRING fnus, _In_opt_ file_ref* related, _In_ bool parent, _Out_opt_ USHORT* parsed, _Out_opt_ ULONG* fn_offset, _In_ POOL_TYPE pooltype,
                      _In_ bool case_sensitive, _In_opt_ PIRP Irp) {
    UNICODE_STRING fnus2;
    file_ref *dir, *sf, *sf2;
    LIST_ENTRY parts;
    bool has_stream = false;
    NTSTATUS Status;
    LIST_ENTRY* le;

    TRACE("(%p, %p, %p, %u, %p)\n", Vcb, pfr, related, parent, parsed);

    if (Vcb->removing || Vcb->locked)
        return STATUS_ACCESS_DENIED;

    fnus2 = *fnus;

    if (fnus2.Length < sizeof(WCHAR) && !related) {
        ERR("error - fnus was too short\n");
        return STATUS_INTERNAL_ERROR;
    }

    if (related && fnus->Length == 0) {
        increase_fileref_refcount(related);

        *pfr = related;
        return STATUS_SUCCESS;
    }

    if (related) {
        dir = related;
    } else {
        if (fnus2.Buffer[0] != '\\') {
            ERR("error - filename %.*S did not begin with \\\n", (int)(fnus2.Length / sizeof(WCHAR)), fnus2.Buffer);
            return STATUS_OBJECT_PATH_NOT_FOUND;
        }

        // if path starts with two backslashes, ignore one of them
        if (fnus2.Length >= 2 * sizeof(WCHAR) && fnus2.Buffer[1] == '\\') {
            fnus2.Buffer++;
            fnus2.Length -= sizeof(WCHAR);
            fnus2.MaximumLength -= sizeof(WCHAR);
        }

        if (fnus2.Length == sizeof(WCHAR)) {
            if (Vcb->root_fileref->open_count == 0 && !(Vcb->Vpb->Flags & VPB_MOUNTED)) // don't allow root to be opened on unmounted FS
                return STATUS_DEVICE_NOT_READY;

            increase_fileref_refcount(Vcb->root_fileref);
            *pfr = Vcb->root_fileref;

            if (fn_offset)
                *fn_offset = 0;

            return STATUS_SUCCESS;
        } else if (fnus2.Length >= 2 * sizeof(WCHAR) && fnus2.Buffer[1] == '\\')
            return STATUS_OBJECT_NAME_INVALID;

        dir = Vcb->root_fileref;

        fnus2.Buffer++;
        fnus2.Length -= sizeof(WCHAR);
        fnus2.MaximumLength -= sizeof(WCHAR);
    }

    if (dir->fcb->type != BTRFS_FT_DIR && (fnus->Length < sizeof(WCHAR) || fnus->Buffer[0] != ':')) {
        WARN("passed related fileref which isn't a directory (fnus = %.*S)\n",
             (int)(fnus->Length / sizeof(WCHAR)), fnus->Buffer);
        return STATUS_OBJECT_PATH_NOT_FOUND;
    }

    InitializeListHead(&parts);

    if (fnus->Length != 0 &&
        (fnus->Length != sizeof(datastring) - sizeof(WCHAR) || RtlCompareMemory(fnus->Buffer, datastring, sizeof(datastring) - sizeof(WCHAR)) != sizeof(datastring) - sizeof(WCHAR))) {
        Status = split_path(Vcb, &fnus2, &parts, &has_stream);
        if (!NT_SUCCESS(Status)) {
            ERR("split_path returned %08lx\n", Status);
            return Status;
        }
    }

    sf = dir;
    increase_fileref_refcount(dir);

    if (parent && !IsListEmpty(&parts)) {
        name_bit* nb;

        nb = CONTAINING_RECORD(RemoveTailList(&parts), name_bit, list_entry);
        ExFreeToPagedLookasideList(&Vcb->name_bit_lookaside, nb);

        if (has_stream && !IsListEmpty(&parts)) {
            nb = CONTAINING_RECORD(RemoveTailList(&parts), name_bit, list_entry);
            ExFreeToPagedLookasideList(&Vcb->name_bit_lookaside, nb);

            has_stream = false;
        }
    }

    if (IsListEmpty(&parts)) {
        Status = STATUS_SUCCESS;
        *pfr = dir;

        if (fn_offset)
            *fn_offset = 0;

        goto end2;
    }

    le = parts.Flink;
    do {
        name_bit* nb = CONTAINING_RECORD(le, name_bit, list_entry);
        bool lastpart = le->Flink == &parts || (has_stream && le->Flink->Flink == &parts);
        bool streampart = has_stream && le->Flink == &parts;
        bool cs = case_sensitive;

        if (!cs) {
            if (streampart && sf->parent)
                cs = sf->parent->fcb->case_sensitive;
            else
                cs = sf->fcb->case_sensitive;
        }

        Status = open_fileref_child(Vcb, sf, &nb->us, cs, lastpart, streampart, pooltype, &sf2, Irp);

        if (!NT_SUCCESS(Status)) {
            if (Status == STATUS_OBJECT_PATH_NOT_FOUND || Status == STATUS_OBJECT_NAME_NOT_FOUND || Status == STATUS_OBJECT_NAME_INVALID)
                TRACE("open_fileref_child returned %08lx\n", Status);
            else
                ERR("open_fileref_child returned %08lx\n", Status);

            goto end;
        }

        if (le->Flink == &parts) { // last entry
            if (parent && sf2->fcb->atts & FILE_ATTRIBUTE_REPARSE_POINT) {
                Status = STATUS_REPARSE;

                if (parsed)
                    *parsed = ((USHORT)(nb->us.Buffer - fnus->Buffer) * sizeof(WCHAR)) + nb->us.Length;
            }

            if (fn_offset) {
                if (has_stream)
                    nb = CONTAINING_RECORD(le->Blink, name_bit, list_entry);

                *fn_offset = (ULONG)(nb->us.Buffer - fnus->Buffer);
            }

            break;
        }

        if (sf2->fcb->atts & FILE_ATTRIBUTE_REPARSE_POINT && !(has_stream && le->Flink->Flink == &parts && opens_reparse_point(Irp))) {
            Status = STATUS_REPARSE;

            if (parsed) {
                name_bit* nb2 = CONTAINING_RECORD(le->Flink, name_bit, list_entry);

                *parsed = (USHORT)(nb2->us.Buffer - fnus->Buffer - 1) * sizeof(WCHAR);
            }

            break;
        }

        free_fileref(sf);
        sf = sf2;

        le = le->Flink;
    } while (le != &parts);

    if (Status != STATUS_REPARSE)
        Status = STATUS_SUCCESS;
    *pfr = sf2;

end:
    free_fileref(sf);

    while (!IsListEmpty(&parts)) {
        name_bit* nb = CONTAINING_RECORD(RemoveHeadList(&parts), name_bit, list_entry);
        ExFreeToPagedLookasideList(&Vcb->name_bit_lookaside, nb);
    }

end2:
    TRACE("returning %08lx\n", Status);

    return Status;
}

NTSTATUS add_dir_child(fcb* fcb, uint64_t inode, bool subvol, PANSI_STRING utf8,
                       PUNICODE_STRING name, uint8_t type, dir_child** pdc,
                       LIST_ENTRY* rollback) {
    NTSTATUS Status;
    dir_child* dc;
    bool locked;
    rollback_item* ri;

    if (rollback) {
        ri = ExAllocatePoolWithTag(PagedPool, sizeof(rollback_item), ALLOC_TAG);
        if (!ri) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        ri->type = ROLLBACK_ADD_DIR_CHILD;
        ri->dir_child.parent = fcb;
    }

    dc = ExAllocatePoolWithTag(PagedPool, sizeof(dir_child), ALLOC_TAG);
    if (!dc) {
        ERR("out of memory\n");

        if (rollback)
            ExFreePool(ri);

        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(dc, sizeof(dir_child));

    dc->utf8.Buffer = ExAllocatePoolWithTag(PagedPool, utf8->Length, ALLOC_TAG);
    if (!dc->utf8.Buffer) {
        ERR("out of memory\n");
        ExFreePool(dc);

        if (rollback)
            ExFreePool(ri);

        return STATUS_INSUFFICIENT_RESOURCES;
    }

    dc->name.Buffer = ExAllocatePoolWithTag(PagedPool, name->Length, ALLOC_TAG);
    if (!dc->name.Buffer) {
        ERR("out of memory\n");
        ExFreePool(dc->utf8.Buffer);
        ExFreePool(dc);

        if (rollback)
            ExFreePool(ri);

        return STATUS_INSUFFICIENT_RESOURCES;
    }

    dc->key.objectid = inode;
    dc->key.type = subvol ? BTRFS_ROOT_ITEM_KEY : BTRFS_INODE_ITEM_KEY;
    dc->key.offset = subvol ? 0xffffffffffffffff : 0;
    dc->type = type;
    dc->fileref = NULL;

    dc->utf8.Length = dc->utf8.MaximumLength = utf8->Length;
    RtlCopyMemory(dc->utf8.Buffer, utf8->Buffer, utf8->Length);

    dc->name.Length = dc->name.MaximumLength = name->Length;
    RtlCopyMemory(dc->name.Buffer, name->Buffer, name->Length);

    Status = RtlUpcaseUnicodeString(&dc->name_uc, name, true);
    if (!NT_SUCCESS(Status)) {
        ERR("RtlUpcaseUnicodeString returned %08lx\n", Status);
        ExFreePool(dc->utf8.Buffer);
        ExFreePool(dc->name.Buffer);
        ExFreePool(dc);

        if (rollback)
            ExFreePool(ri);

        return Status;
    }

    dc->hash = calc_crc32c(0xffffffff, (uint8_t*)dc->name.Buffer, dc->name.Length);
    dc->hash_uc = calc_crc32c(0xffffffff, (uint8_t*)dc->name_uc.Buffer, dc->name_uc.Length);

    locked = ExIsResourceAcquiredExclusive(&fcb->nonpaged->dir_children_lock);

    if (!locked)
        ExAcquireResourceExclusiveLite(&fcb->nonpaged->dir_children_lock, true);

    if (!has_room_for_name(fcb, utf8)) {
        if (!locked)
            ExReleaseResourceLite(&fcb->nonpaged->dir_children_lock);

        ExFreePool(dc->name_uc.Buffer);
        ExFreePool(dc->utf8.Buffer);
        ExFreePool(dc->name.Buffer);
        ExFreePool(dc);

        if (rollback)
            ExFreePool(ri);

        return STATUS_FILE_SYSTEM_LIMITATION;
    }

    if (IsListEmpty(&fcb->dir_children_index))
        dc->index = 2;
    else {
        dir_child* dc2 = CONTAINING_RECORD(fcb->dir_children_index.Blink, dir_child, list_entry_index);

        dc->index = max(2, dc2->index + 1);
    }

    InsertTailList(&fcb->dir_children_index, &dc->list_entry_index);

    insert_dir_child_into_hash_lists(fcb, dc);

    if (!locked)
        ExReleaseResourceLite(&fcb->nonpaged->dir_children_lock);

    if (rollback) {
        ri->dir_child.dc = dc;
        InsertTailList(rollback, &ri->list_entry);
    }

    *pdc = dc;

    return STATUS_SUCCESS;
}

uint32_t inherit_mode(fcb* parfcb, bool is_dir) {
    uint32_t mode;

    if (!parfcb)
        return 0755;

    mode = parfcb->inode_item.mode & ~S_IFDIR;
    mode &= ~S_ISVTX; // clear sticky bit
    mode &= ~S_ISUID; // clear setuid bit

    if (!is_dir)
        mode &= ~S_ISGID; // if not directory, clear setgid bit

    return mode;
}

// Returns the mode for something created from Windows. This comes from the volume's options (DefaultFileMode,
// DefaultDirMode) if set, or else from the parent directory, without the execute bits for files. As on Linux,
// subdirectories inherit the setgid bit.
uint32_t new_mode(fcb* parfcb, bool is_dir) {
    uint32_t mode = inherit_mode(parfcb, is_dir);

    if (parfcb && is_dir && parfcb->Vcb->options.dir_mode != MODE_INHERIT)
        mode = (parfcb->Vcb->options.dir_mode & 0777) | (mode & S_ISGID);
    else if (parfcb && !is_dir && parfcb->Vcb->options.file_mode != MODE_INHERIT)
        mode = parfcb->Vcb->options.file_mode & 0777;
    else if (!is_dir)
        mode &= ~(S_IXUSR | S_IXGRP | S_IXOTH);

    return mode;
}

static NTSTATUS file_create_parse_ea(fcb* fcb, FILE_FULL_EA_INFORMATION* ea) {
    NTSTATUS Status;
    LIST_ENTRY ealist, *le;
    uint32_t size = 0;
    char* buf;

    InitializeListHead(&ealist);

    do {
        STRING s;
        bool found = false;

        s.Length = s.MaximumLength = ea->EaNameLength;
        s.Buffer = ea->EaName;

        RtlUpperString(&s, &s);

        le = ealist.Flink;
        while (le != &ealist) {
            ea_item* item = CONTAINING_RECORD(le, ea_item, list_entry);

            if (item->name.Length == s.Length && RtlCompareMemory(item->name.Buffer, s.Buffer, s.Length) == s.Length) {
                item->flags = ea->Flags;
                item->value.Length = item->value.MaximumLength = ea->EaValueLength;
                item->value.Buffer = &ea->EaName[ea->EaNameLength + 1];
                found = true;
                break;
            }

            le = le->Flink;
        }

        if (!found) {
            ea_item* item = ExAllocatePoolWithTag(PagedPool, sizeof(ea_item), ALLOC_TAG);
            if (!item) {
                ERR("out of memory\n");
                Status = STATUS_INSUFFICIENT_RESOURCES;
                goto end;
            }

            item->name.Length = item->name.MaximumLength = ea->EaNameLength;
            item->name.Buffer = ea->EaName;

            item->value.Length = item->value.MaximumLength = ea->EaValueLength;
            item->value.Buffer = &ea->EaName[ea->EaNameLength + 1];

            item->flags = ea->Flags;

            InsertTailList(&ealist, &item->list_entry);
        }

        if (ea->NextEntryOffset == 0)
            break;

        ea = (FILE_FULL_EA_INFORMATION*)(((uint8_t*)ea) + ea->NextEntryOffset);
    } while (true);

    // handle LXSS values
    le = ealist.Flink;
    while (le != &ealist) {
        LIST_ENTRY* le2 = le->Flink;
        ea_item* item = CONTAINING_RECORD(le, ea_item, list_entry);

        if (item->name.Length == sizeof(lxuid) - 1 && RtlCompareMemory(item->name.Buffer, lxuid, item->name.Length) == item->name.Length) {
            if (item->value.Length < sizeof(uint32_t)) {
                ERR("uid value was shorter than expected\n");
                Status = STATUS_INVALID_PARAMETER;
                goto end;
            }

            RtlCopyMemory(&fcb->inode_item.uid, item->value.Buffer, sizeof(uint32_t));
            fcb->sd_dirty = true;
            fcb->sd_deleted = false;

            RemoveEntryList(&item->list_entry);
            ExFreePool(item);
        } else if (item->name.Length == sizeof(lxgid) - 1 && RtlCompareMemory(item->name.Buffer, lxgid, item->name.Length) == item->name.Length) {
            if (item->value.Length < sizeof(uint32_t)) {
                ERR("gid value was shorter than expected\n");
                Status = STATUS_INVALID_PARAMETER;
                goto end;
            }

            RtlCopyMemory(&fcb->inode_item.gid, item->value.Buffer, sizeof(uint32_t));

            RemoveEntryList(&item->list_entry);
            ExFreePool(item);
        } else if (item->name.Length == sizeof(lxmod) - 1 && RtlCompareMemory(item->name.Buffer, lxmod, item->name.Length) == item->name.Length) {
            uint32_t allowed = S_IRUSR | S_IWUSR | S_IXUSR | S_IRGRP | S_IWGRP | S_IXGRP | S_IROTH | S_IWOTH | S_IXOTH | S_ISGID | S_ISVTX | S_ISUID;
            uint32_t val;

            if (item->value.Length < sizeof(uint32_t)) {
                ERR("mode value was shorter than expected\n");
                Status = STATUS_INVALID_PARAMETER;
                goto end;
            }

            val = *(uint32_t*)item->value.Buffer;

            fcb->inode_item.mode &= ~allowed;
            fcb->inode_item.mode |= val & allowed;

            if (fcb->type != BTRFS_FT_DIR) {
                if (__S_ISTYPE(val, __S_IFCHR)) {
                    fcb->type = BTRFS_FT_CHRDEV;
                    fcb->inode_item.mode &= ~__S_IFMT;
                    fcb->inode_item.mode |= __S_IFCHR;
                } else if (__S_ISTYPE(val, __S_IFBLK)) {
                    fcb->type = BTRFS_FT_BLKDEV;
                    fcb->inode_item.mode &= ~__S_IFMT;
                    fcb->inode_item.mode |= __S_IFBLK;
                } else if (__S_ISTYPE(val, __S_IFIFO)) {
                    fcb->type = BTRFS_FT_FIFO;
                    fcb->inode_item.mode &= ~__S_IFMT;
                    fcb->inode_item.mode |= __S_IFIFO;
                } else if (__S_ISTYPE(val, __S_IFSOCK)) {
                    fcb->type = BTRFS_FT_SOCK;
                    fcb->inode_item.mode &= ~__S_IFMT;
                    fcb->inode_item.mode |= __S_IFSOCK;
                }
            }

            RemoveEntryList(&item->list_entry);
            ExFreePool(item);
        } else if (item->name.Length == sizeof(lxdev) - 1 && RtlCompareMemory(item->name.Buffer, lxdev, item->name.Length) == item->name.Length) {
            uint32_t major, minor;

            if (item->value.Length < sizeof(uint64_t)) {
                ERR("dev value was shorter than expected\n");
                Status = STATUS_INVALID_PARAMETER;
                goto end;
            }

            major = *(uint32_t*)item->value.Buffer;
            minor = *(uint32_t*)&item->value.Buffer[sizeof(uint32_t)];

            fcb->inode_item.rdev = (minor & 0xFFFFF) | ((major & 0xFFFFFFFFFFF) << 20);

            RemoveEntryList(&item->list_entry);
            ExFreePool(item);
        }

        le = le2;
    }

    if (fcb->type != BTRFS_FT_CHRDEV && fcb->type != BTRFS_FT_BLKDEV)
        fcb->inode_item.rdev = 0;

    if (IsListEmpty(&ealist))
        return STATUS_SUCCESS;

    le = ealist.Flink;
    while (le != &ealist) {
        ea_item* item = CONTAINING_RECORD(le, ea_item, list_entry);

        if (size % 4 > 0)
            size += 4 - (size % 4);

        size += (uint32_t)offsetof(FILE_FULL_EA_INFORMATION, EaName[0]) + item->name.Length + 1 + item->value.Length;

        if (size > max_xattr_value(fcb->Vcb, sizeof(EA_EA) - 1)) {
            Status = STATUS_EA_TOO_LARGE;
            goto end;
        }

        le = le->Flink;
    }

    buf = ExAllocatePoolWithTag(PagedPool, size, ALLOC_TAG);
    if (!buf) {
        ERR("out of memory\n");
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto end;
    }

    fcb->ea_xattr.Length = fcb->ea_xattr.MaximumLength = (uint16_t)size;
    fcb->ea_xattr.Buffer = buf;

    fcb->ealen = 0;
    ea = NULL;

    le = ealist.Flink;
    while (le != &ealist) {
        ea_item* item = CONTAINING_RECORD(le, ea_item, list_entry);

        if (ea) {
            ea->NextEntryOffset = (ULONG)offsetof(FILE_FULL_EA_INFORMATION, EaName[0]) + ea->EaNameLength + 1 + ea->EaValueLength;

            if (ea->NextEntryOffset % 4 > 0)
                ea->NextEntryOffset += 4 - (ea->NextEntryOffset % 4);

            ea = (FILE_FULL_EA_INFORMATION*)(((uint8_t*)ea) + ea->NextEntryOffset);
        } else
            ea = (FILE_FULL_EA_INFORMATION*)fcb->ea_xattr.Buffer;

        ea->NextEntryOffset = 0;
        ea->Flags = item->flags;
        ea->EaNameLength = (UCHAR)item->name.Length;
        ea->EaValueLength = item->value.Length;

        RtlCopyMemory(ea->EaName, item->name.Buffer, item->name.Length);
        ea->EaName[item->name.Length] = 0;
        RtlCopyMemory(&ea->EaName[item->name.Length + 1], item->value.Buffer, item->value.Length);

        fcb->ealen += ea_entry_size(item->name.Length, item->value.Length);

        le = le->Flink;
    }

    fcb->ea_changed = true;

    Status = STATUS_SUCCESS;

end:
    while (!IsListEmpty(&ealist)) {
        ea_item* item = CONTAINING_RECORD(RemoveHeadList(&ealist), ea_item, list_entry);

        ExFreePool(item);
    }

    return Status;
}

// Returns the access granted when creating a file or stream. The access check on the parent has already
// allowed the create, so this is whatever was asked for. MAXIMUM_ALLOWED has to be converted to full access,
// as otherwise the handle wouldn't have any access at all.
static ACCESS_MASK new_file_access(ACCESS_MASK desired) {
    if (desired & MAXIMUM_ALLOWED)
        return (desired & ~MAXIMUM_ALLOWED) | FILE_ALL_ACCESS;

    return desired;
}

// Sets the share access for a new file. Nobody else can have opened it yet, so this can't conflict.
static void share_new_file(PIRP Irp, file_ref* fileref) {
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);

    IoSetShareAccess(new_file_access(IrpSp->Parameters.Create.SecurityContext->DesiredAccess), IrpSp->Parameters.Create.ShareAccess,
                     IrpSp->FileObject, &fileref->fcb->share_access);
    InterlockedIncrement(&fileref->open_count);
    InterlockedIncrement(&fileref->fcb->open_count);
}

static NTSTATUS file_create2(_In_ PIRP Irp, _Requires_exclusive_lock_held_(_Curr_->fcb_lock) _In_ device_extension* Vcb, _In_ PUNICODE_STRING fpus,
                             _In_ file_ref* parfileref, _In_ ULONG options, _In_reads_bytes_opt_(ealen) FILE_FULL_EA_INFORMATION* ea, _In_ ULONG ealen,
                             _Out_ file_ref** pfr, bool case_sensitive, bool open, _In_ LIST_ENTRY* rollback) {
    NTSTATUS Status;
    fcb* fcb;
    ULONG utf8len;
    char* utf8 = NULL;
    uint64_t inode;
    uint8_t type;
    LARGE_INTEGER time;
    struct btrfs_timespec now;
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    POOL_TYPE pool_type = IrpSp->Flags & SL_OPEN_PAGING_FILE ? NonPagedPool : PagedPool;
    USHORT defda;
    file_ref* fileref;
    dir_child* dc;
    ANSI_STRING utf8as;
    file_ref* existing_fileref = NULL;

    if (parfileref->fcb == Vcb->dummy_fcb)
        return STATUS_ACCESS_DENIED;

    if (options & FILE_DIRECTORY_FILE && IrpSp->Parameters.Create.FileAttributes & FILE_ATTRIBUTE_TEMPORARY)
        return STATUS_INVALID_PARAMETER;

    Status = utf16_to_utf8(NULL, 0, &utf8len, fpus->Buffer, fpus->Length);
    if (!NT_SUCCESS(Status)) {
        ERR("utf16_to_utf8 returned %08lx\n", Status);
        return Status;
    }

    utf8 = ExAllocatePoolWithTag(pool_type, utf8len + 1, ALLOC_TAG);
    if (!utf8) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    Status = utf16_to_utf8(utf8, utf8len, &utf8len, fpus->Buffer, fpus->Length);
    if (!NT_SUCCESS(Status)) {
        ERR("utf16_to_utf8 returned %08lx\n", Status);
        ExFreePool(utf8);
        return Status;
    }

    utf8[utf8len] = 0;

    KeQuerySystemTime(&time);
    win_time_to_unix(time, &now);

    TRACE("create file %.*S\n", (int)(fpus->Length / sizeof(WCHAR)), fpus->Buffer);
    ExAcquireResourceExclusiveLite(parfileref->fcb->Header.Resource, true);
    TRACE("parfileref->fcb->inode_item.size (inode %I64x) was %I64x\n", parfileref->fcb->inode, parfileref->fcb->inode_item.size);
    parfileref->fcb->inode_item.size += utf8len * 2;
    TRACE("parfileref->fcb->inode_item.size (inode %I64x) now %I64x\n", parfileref->fcb->inode, parfileref->fcb->inode_item.size);
    parfileref->fcb->inode_item.transid = Vcb->superblock.generation;
    parfileref->fcb->inode_item.sequence++;
    parfileref->fcb->inode_item.ctime = now;
    parfileref->fcb->inode_item.mtime = now;
    ExReleaseResourceLite(parfileref->fcb->Header.Resource);

    parfileref->fcb->inode_item_changed = true;
    mark_fcb_dirty(parfileref->fcb);

    inode = InterlockedIncrement64(&parfileref->fcb->subvol->lastinode);

    type = options & FILE_DIRECTORY_FILE ? BTRFS_FT_DIR : BTRFS_FT_REG_FILE;

    // FIXME - link FILE_ATTRIBUTE_READONLY to mode

    TRACE("requested attributes = %x\n", IrpSp->Parameters.Create.FileAttributes);

    defda = 0;

    if (utf8[0] == '.')
        defda |= FILE_ATTRIBUTE_HIDDEN;

    if (options & FILE_DIRECTORY_FILE) {
        defda |= FILE_ATTRIBUTE_DIRECTORY;
        IrpSp->Parameters.Create.FileAttributes |= FILE_ATTRIBUTE_DIRECTORY;
    } else
        IrpSp->Parameters.Create.FileAttributes &= ~FILE_ATTRIBUTE_DIRECTORY;

    if (!(IrpSp->Parameters.Create.FileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        IrpSp->Parameters.Create.FileAttributes |= FILE_ATTRIBUTE_ARCHIVE;
        defda |= FILE_ATTRIBUTE_ARCHIVE;
    }

    TRACE("defda = %x\n", defda);

    if (IrpSp->Parameters.Create.FileAttributes == FILE_ATTRIBUTE_NORMAL)
        IrpSp->Parameters.Create.FileAttributes = defda;

    fcb = create_fcb(Vcb, pool_type);
    if (!fcb) {
        ERR("out of memory\n");
        ExFreePool(utf8);

        ExAcquireResourceExclusiveLite(parfileref->fcb->Header.Resource, true);
        parfileref->fcb->inode_item.size -= utf8len * 2;
        ExReleaseResourceLite(parfileref->fcb->Header.Resource);

        return STATUS_INSUFFICIENT_RESOURCES;
    }

    fcb->Vcb = Vcb;

    if (IrpSp->Flags & SL_OPEN_PAGING_FILE)
        fcb->Header.Flags2 |= FSRTL_FLAG2_IS_PAGING_FILE;

    fcb->inode_item.generation = Vcb->superblock.generation;
    fcb->inode_item.transid = Vcb->superblock.generation;
    fcb->inode_item.size = 0;
    fcb->inode_item.nbytes = 0;
    fcb->inode_item.block_group = 0;
    fcb->inode_item.nlink = 1;
    fcb->inode_item.gid = GID_NOBODY; // FIXME?
    fcb->inode_item.mode = new_mode(parfileref->fcb, type == BTRFS_FT_DIR); // use parent's permissions by default
    fcb->inode_item.rdev = 0;
    fcb->inode_item.flags = 0;
    fcb->inode_item.sequence = 1;
    fcb->inode_item.atime = now;
    fcb->inode_item.ctime = now;
    fcb->inode_item.mtime = now;
    fcb->inode_item.otime = now;

    if (type == BTRFS_FT_DIR)
        fcb->inode_item.mode |= S_IFDIR;
    else
        fcb->inode_item.mode |= S_IFREG;

    if (IrpSp->Flags & SL_OPEN_PAGING_FILE) {
        fcb->inode_item.flags = BTRFS_INODE_NODATACOW | BTRFS_INODE_NODATASUM | BTRFS_INODE_NOCOMPRESS;
    } else {
        // inherit nodatacow flag from parent directory
        if (parfileref->fcb->inode_item.flags & BTRFS_INODE_NODATACOW || Vcb->options.nodatacow) {
            fcb->inode_item.flags |= BTRFS_INODE_NODATACOW;

            if (type != BTRFS_FT_DIR)
                fcb->inode_item.flags |= BTRFS_INODE_NODATASUM;
        }

        if (parfileref->fcb->inode_item.flags & BTRFS_INODE_COMPRESS &&
            !(fcb->inode_item.flags & BTRFS_INODE_NODATACOW)) {
            fcb->inode_item.flags |= BTRFS_INODE_COMPRESS;
        }
    }

    if (!(fcb->inode_item.flags & BTRFS_INODE_NODATACOW)) {
        fcb->prop_compression = parfileref->fcb->prop_compression;
        fcb->prop_compression_changed = fcb->prop_compression != PropCompression_None;
    } else
        fcb->prop_compression = PropCompression_None;

    fcb->inode_item_changed = true;

    fcb->Header.IsFastIoPossible = fast_io_possible(fcb);
    fcb->Header.AllocationSize.QuadPart = 0;
    fcb->Header.FileSize.QuadPart = 0;
    fcb->Header.ValidDataLength.QuadPart = 0;

    fcb->atts = IrpSp->Parameters.Create.FileAttributes & ~FILE_ATTRIBUTE_NORMAL;
    fcb->atts_changed = fcb->atts != defda;

    fcb->subvol = parfileref->fcb->subvol;
    fcb->inode = inode;
    fcb->type = type;
    fcb->created = true;
    fcb->deleted = true;

    fcb->hash = calc_crc32c(0xffffffff, (uint8_t*)&inode, sizeof(uint64_t));

    acquire_fcb_lock_exclusive(Vcb);

    add_fcb_to_subvol(fcb);
    InsertTailList(&Vcb->all_fcbs, &fcb->list_entry_all);

    fcb->subvol->fcbs_version++;

    release_fcb_lock(Vcb);

    mark_fcb_dirty(fcb);

    Status = fcb_get_new_sd(fcb, parfileref, IrpSp->Parameters.Create.SecurityContext->AccessState);

    if (!NT_SUCCESS(Status)) {
        ERR("fcb_get_new_sd returned %08lx\n", Status);
        free_fcb(fcb);

        ExAcquireResourceExclusiveLite(parfileref->fcb->Header.Resource, true);
        parfileref->fcb->inode_item.size -= utf8len * 2;
        ExReleaseResourceLite(parfileref->fcb->Header.Resource);

        ExFreePool(utf8);

        return Status;
    }

    fcb->sd_dirty = true;

    if (ea && ealen > 0) {
        Status = file_create_parse_ea(fcb, ea);
        if (!NT_SUCCESS(Status)) {
            ERR("file_create_parse_ea returned %08lx\n", Status);
            free_fcb(fcb);

            ExAcquireResourceExclusiveLite(parfileref->fcb->Header.Resource, true);
            parfileref->fcb->inode_item.size -= utf8len * 2;
            ExReleaseResourceLite(parfileref->fcb->Header.Resource);

            ExFreePool(utf8);

            return Status;
        }
    }

    fileref = create_fileref(Vcb);
    if (!fileref) {
        ERR("out of memory\n");
        free_fcb(fcb);

        ExAcquireResourceExclusiveLite(parfileref->fcb->Header.Resource, true);
        parfileref->fcb->inode_item.size -= utf8len * 2;
        ExReleaseResourceLite(parfileref->fcb->Header.Resource);

        ExFreePool(utf8);

        return STATUS_INSUFFICIENT_RESOURCES;
    }

    fileref->fcb = fcb;

    // if open is false the file is only being created for its stream, and the size is meant for that
    if (open && Irp->Overlay.AllocationSize.QuadPart > 0 && !write_fcb_compressed(fcb) && fcb->type != BTRFS_FT_DIR) {
        Status = extend_file(fcb, fileref, Irp->Overlay.AllocationSize.QuadPart, true, NULL, rollback);

        if (!NT_SUCCESS(Status)) {
            ERR("extend_file returned %08lx\n", Status);
            reap_fileref(Vcb, fileref);

            ExAcquireResourceExclusiveLite(parfileref->fcb->Header.Resource, true);
            parfileref->fcb->inode_item.size -= utf8len * 2;
            ExReleaseResourceLite(parfileref->fcb->Header.Resource);

            ExFreePool(utf8);

            return Status;
        }
    }

    if (fcb->type == BTRFS_FT_DIR) {
        Status = add_dir_hash(fcb);
        if (!NT_SUCCESS(Status)) {
            reap_fileref(Vcb, fileref);

            ExAcquireResourceExclusiveLite(parfileref->fcb->Header.Resource, true);
            parfileref->fcb->inode_item.size -= utf8len * 2;
            ExReleaseResourceLite(parfileref->fcb->Header.Resource);

            ExFreePool(utf8);

            return Status;
        }
    }

    fileref->created = true;

    fcb->subvol->root_item.ctransid = Vcb->superblock.generation;
    fcb->subvol->root_item.ctime = now;

    utf8as.Buffer = utf8;
    utf8as.Length = utf8as.MaximumLength = (uint16_t)utf8len;

    ExAcquireResourceExclusiveLite(&parfileref->fcb->nonpaged->dir_children_lock, true);

    // check again doesn't already exist
    if (case_sensitive || parfileref->fcb->case_sensitive) {
        uint32_t dc_hash = calc_crc32c(0xffffffff, (uint8_t*)fpus->Buffer, fpus->Length);

        dc = find_dir_child(parfileref->fcb, fpus, dc_hash, true);

        if (dc)
            existing_fileref = dc->fileref;
    } else {
        UNICODE_STRING fpusuc;

        Status = RtlUpcaseUnicodeString(&fpusuc, fpus, true);
        if (!NT_SUCCESS(Status)) {
            ExReleaseResourceLite(&parfileref->fcb->nonpaged->dir_children_lock);
            ERR("RtlUpcaseUnicodeString returned %08lx\n", Status);
            reap_fileref(Vcb, fileref);

            ExAcquireResourceExclusiveLite(parfileref->fcb->Header.Resource, true);
            parfileref->fcb->inode_item.size -= utf8len * 2;
            ExReleaseResourceLite(parfileref->fcb->Header.Resource);

            ExFreePool(utf8);

            return Status;
        }

        uint32_t dc_hash = calc_crc32c(0xffffffff, (uint8_t*)fpusuc.Buffer, fpusuc.Length);

        dc = find_dir_child(parfileref->fcb, &fpusuc, dc_hash, false);

        if (dc)
            existing_fileref = dc->fileref;

        ExFreePool(fpusuc.Buffer);
    }

    if (existing_fileref) {
        ExReleaseResourceLite(&parfileref->fcb->nonpaged->dir_children_lock);

        // Do the rollback here rather than leaving it to the caller, which carries on with the other file.
        // Otherwise the space allocated above would never be freed.
        do_rollback(Vcb, rollback);
        reap_fileref(Vcb, fileref);

        ExAcquireResourceExclusiveLite(parfileref->fcb->Header.Resource, true);
        parfileref->fcb->inode_item.size -= utf8len * 2;
        ExReleaseResourceLite(parfileref->fcb->Header.Resource);

        ExFreePool(utf8);

        increase_fileref_refcount(existing_fileref);
        *pfr = existing_fileref;

        return STATUS_OBJECT_NAME_COLLISION;
    }

    Status = add_dir_child(parfileref->fcb, fcb->inode, false, &utf8as, fpus,
                           fcb->type, &dc, rollback);
    if (!NT_SUCCESS(Status)) {
        ExReleaseResourceLite(&parfileref->fcb->nonpaged->dir_children_lock);
        ERR("add_dir_child returned %08lx\n", Status);
        reap_fileref(Vcb, fileref);

        ExAcquireResourceExclusiveLite(parfileref->fcb->Header.Resource, true);
        parfileref->fcb->inode_item.size -= utf8len * 2;
        ExReleaseResourceLite(parfileref->fcb->Header.Resource);

        ExFreePool(utf8);

        return Status;
    }

    if (open)
        share_new_file(Irp, fileref);

    // Don't clear this any earlier. The fcb has been on the dirty list since mark_fcb_dirty above, and stays
    // there if we fail before this point, e.g. because the name has been taken in the meantime. If it weren't
    // marked as deleted, the next commit would write an inode without a directory entry (btrfs check: "link
    // count wrong").
    fcb->deleted = false;

    fileref->parent = parfileref;
    fileref->dc = dc;
    dc->fileref = fileref;

    if (type == BTRFS_FT_DIR)
        fileref->fcb->fileref = fileref;

    InsertTailList(&parfileref->children, &fileref->list_entry);
    ExReleaseResourceLite(&parfileref->fcb->nonpaged->dir_children_lock);

    ExFreePool(utf8);

    mark_fileref_dirty(fileref);
    increase_fileref_refcount(parfileref);

    *pfr = fileref;

    TRACE("created new file in subvol %I64x, inode %I64x\n", fcb->subvol->id, fcb->inode);

    return STATUS_SUCCESS;
}

// Whether the caller is allowed to add a file or subdirectory to a directory, or a stream to a file. Somebody
// with the restore privilege is allowed to when restoring a backup, which the I/O manager has already
// checked.
static bool may_create_in(fcb* fcb, ACCESS_MASK access, ULONG options, PIRP Irp, NTSTATUS* Status) {
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    ACCESS_STATE* as = IrpSp->Parameters.Create.SecurityContext->AccessState;
    ACCESS_MASK granted;
    bool ret;

    SeLockSubjectContext(&as->SubjectSecurityContext);
    ret = check_file_access(fcb, NULL, &as->SubjectSecurityContext, access,
                            options & FILE_OPEN_FOR_BACKUP_INTENT ? as->PreviouslyGrantedAccess : 0,
                            IrpSp->Flags & SL_FORCE_ACCESS_CHECK ? UserMode : Irp->RequestorMode, &granted, Status);
    SeUnlockSubjectContext(&as->SubjectSecurityContext);

    return ret;
}

static NTSTATUS create_stream(_Requires_lock_held_(_Curr_->tree_lock) _Requires_exclusive_lock_held_(_Curr_->fcb_lock) device_extension* Vcb,
                              file_ref** pfileref, file_ref** pparfileref, PUNICODE_STRING fpus, PUNICODE_STRING stream, PIRP Irp,
                              ULONG options, POOL_TYPE pool_type, bool case_sensitive, LIST_ENTRY* rollback) {
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    file_ref *fileref, *newpar, *parfileref;
    bool made = false;
    fcb* fcb;
    static const char xapref[] = "user.";
    static const WCHAR DOSATTRIB[] = L"DOSATTRIB";
    static const WCHAR EA[] = L"EA";
    static const WCHAR reparse[] = L"reparse";
    static const WCHAR casesensitive_str[] = L"casesensitive";
    LARGE_INTEGER time;
    struct btrfs_timespec now;
    ULONG utf8len, overhead;
    NTSTATUS Status;
    struct btrfs_key searchkey;
    traverse_ptr tp;
    dir_child* dc;
    dir_child* existing_dc = NULL;

    TRACE("fpus = %.*S\n", (int)(fpus->Length / sizeof(WCHAR)), fpus->Buffer);
    TRACE("stream = %.*S\n", (int)(stream->Length / sizeof(WCHAR)), stream->Buffer);

    parfileref = *pparfileref;

    if (parfileref->fcb == Vcb->dummy_fcb)
        return STATUS_ACCESS_DENIED;

    // A stream can't be a directory. Refuse this before creating a missing base file, or we'd leave that
    // behind.
    if (options & FILE_DIRECTORY_FILE) {
        WARN("tried to create directory as stream\n");
        return STATUS_NOT_A_DIRECTORY;
    }

    Status = check_file_name_valid(stream, false, true);
    if (!NT_SUCCESS(Status))
        return Status;

    Status = open_fileref(Vcb, &newpar, fpus, parfileref, false, NULL, NULL, PagedPool, case_sensitive, Irp);

    if (Status == STATUS_OBJECT_NAME_NOT_FOUND) {
        UNICODE_STRING fpus2;

        Status = check_file_name_valid(fpus, false, false);
        if (!NT_SUCCESS(Status))
            return Status;

        fpus2.Length = fpus2.MaximumLength = fpus->Length;
        fpus2.Buffer = ExAllocatePoolWithTag(pool_type, fpus2.MaximumLength, ALLOC_TAG);

        if (!fpus2.Buffer) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        RtlCopyMemory(fpus2.Buffer, fpus->Buffer, fpus2.Length);

        if (!may_create_in(parfileref->fcb, options & FILE_DIRECTORY_FILE ? FILE_ADD_SUBDIRECTORY : FILE_ADD_FILE, options, Irp, &Status)) {
            ExFreePool(fpus2.Buffer);
            return Status;
        }

        Status = file_create2(Irp, Vcb, &fpus2, parfileref, options, NULL, 0, &newpar, case_sensitive, false, rollback);

        // A collision isn't an error. Somebody else has just created the file, and newpar refers to that one.
        if (!NT_SUCCESS(Status) && Status != STATUS_OBJECT_NAME_COLLISION) {
            ERR("file_create2 returned %08lx\n", Status);
            ExFreePool(fpus2.Buffer);
            return Status;
        } else if (Status != STATUS_OBJECT_NAME_COLLISION) {
            made = true;
            send_notification_fileref(newpar, options & FILE_DIRECTORY_FILE ? FILE_NOTIFY_CHANGE_DIR_NAME : FILE_NOTIFY_CHANGE_FILE_NAME, FILE_ACTION_ADDED, NULL);
            queue_notification_fcb(newpar->parent, FILE_NOTIFY_CHANGE_LAST_WRITE, FILE_ACTION_MODIFIED, NULL);
        }

        ExFreePool(fpus2.Buffer);
    } else if (!NT_SUCCESS(Status)) {
        ERR("open_fileref returned %08lx\n", Status);
        return Status;
    }

    // From here on parfileref is the stream's file, and we hold a reference to it. Only pass it back through
    // *pparfileref on success. If we fail we drop the reference ourselves, and the caller would otherwise
    // drop it a second time.
    parfileref = newpar;

    if (parfileref->fcb->type != BTRFS_FT_REG_FILE && parfileref->fcb->type != BTRFS_FT_SYMLINK && parfileref->fcb->type != BTRFS_FT_DIR) {
        WARN("parent not file, directory, or symlink\n");
        free_fileref(parfileref);
        return STATUS_INVALID_PARAMETER;
    }

    // if we've just created the file, its attributes and permissions don't apply to us
    if (!made && parfileref->fcb->atts & FILE_ATTRIBUTE_READONLY && !(IrpSp->Flags & SL_IGNORE_READONLY_ATTRIBUTE)) {
        free_fileref(parfileref);
        return STATUS_ACCESS_DENIED;
    }

    if (!made && !may_create_in(parfileref->fcb, FILE_WRITE_DATA, options, Irp, &Status)) {
        free_fileref(parfileref);
        return Status;
    }

    if ((stream->Length == sizeof(DOSATTRIB) - sizeof(WCHAR) && RtlCompareMemory(stream->Buffer, DOSATTRIB, stream->Length) == stream->Length) ||
        (stream->Length == sizeof(EA) - sizeof(WCHAR) && RtlCompareMemory(stream->Buffer, EA, stream->Length) == stream->Length) ||
        (stream->Length == sizeof(reparse) - sizeof(WCHAR) && RtlCompareMemory(stream->Buffer, reparse, stream->Length) == stream->Length) ||
        (stream->Length == sizeof(casesensitive_str) - sizeof(WCHAR) && RtlCompareMemory(stream->Buffer, casesensitive_str, stream->Length) == stream->Length)) {
        free_fileref(parfileref);
        return STATUS_OBJECT_NAME_INVALID;
    }

    fcb = create_fcb(Vcb, pool_type);
    if (!fcb) {
        ERR("out of memory\n");
        free_fileref(parfileref);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    fcb->Vcb = Vcb;

    fcb->Header.IsFastIoPossible = fast_io_possible(fcb);
    fcb->Header.AllocationSize.QuadPart = 0;
    fcb->Header.FileSize.QuadPart = 0;
    fcb->Header.ValidDataLength.QuadPart = 0;

    fcb->subvol = parfileref->fcb->subvol;
    fcb->inode = parfileref->fcb->inode;
    fcb->hash = parfileref->fcb->hash;
    fcb->type = BTRFS_FT_REG_FILE; // see open_fcb_stream

    fcb->ads = true;

    Status = utf16_to_utf8(NULL, 0, &utf8len, stream->Buffer, stream->Length);
    if (!NT_SUCCESS(Status)) {
        ERR("utf16_to_utf8 1 returned %08lx\n", Status);
        reap_fcb(fcb);
        free_fileref(parfileref);
        return Status;
    }

    fcb->adsxattr.Length = (uint16_t)utf8len + sizeof(xapref) - 1;
    fcb->adsxattr.MaximumLength = fcb->adsxattr.Length + 1;
    fcb->adsxattr.Buffer = ExAllocatePoolWithTag(pool_type, fcb->adsxattr.MaximumLength, ALLOC_TAG);
    if (!fcb->adsxattr.Buffer) {
        ERR("out of memory\n");
        reap_fcb(fcb);
        free_fileref(parfileref);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlCopyMemory(fcb->adsxattr.Buffer, xapref, sizeof(xapref) - 1);

    Status = utf16_to_utf8(&fcb->adsxattr.Buffer[sizeof(xapref) - 1], utf8len, &utf8len, stream->Buffer, stream->Length);
    if (!NT_SUCCESS(Status)) {
        ERR("utf16_to_utf8 2 returned %08lx\n", Status);
        reap_fcb(fcb);
        free_fileref(parfileref);
        return Status;
    }

    fcb->adsxattr.Buffer[fcb->adsxattr.Length] = 0;

    TRACE("adsxattr = %s\n", fcb->adsxattr.Buffer);

    fcb->adshash = calc_crc32c(0xfffffffe, (uint8_t*)fcb->adsxattr.Buffer, fcb->adsxattr.Length);
    TRACE("adshash = %08x\n", fcb->adshash);

    if (!is_stream_hash_free(parfileref->fcb, &fcb->adsxattr, NULL)) {
        WARN("another stream has the same hash\n");
        reap_fcb(fcb);
        free_fileref(parfileref);
        return STATUS_FILE_SYSTEM_LIMITATION;
    }

    searchkey.objectid = parfileref->fcb->inode;
    searchkey.type = BTRFS_XATTR_ITEM_KEY;
    searchkey.offset = fcb->adshash;

    Status = find_item(Vcb, parfileref->fcb->subvol, &tp, &searchkey, false, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("find_item returned %08lx\n", Status);
        reap_fcb(fcb);
        free_fileref(parfileref);
        return Status;
    }

    if (!keycmp(tp.item->key, searchkey))
        overhead = tp.item->size;
    else
        overhead = 0;

    fcb->adsmaxlen = Vcb->superblock.nodesize - sizeof(struct btrfs_header) - sizeof(struct btrfs_item) - sizeof(struct btrfs_dir_item);

    if (utf8len + sizeof(xapref) - 1 + overhead > fcb->adsmaxlen) {
        WARN("not enough room for new DIR_ITEM (%Iu + %lu > %lu)\n", utf8len + sizeof(xapref) - 1, overhead, fcb->adsmaxlen);
        reap_fcb(fcb);
        free_fileref(parfileref);
        return STATUS_DISK_FULL;
    } else
        fcb->adsmaxlen -= overhead + utf8len + sizeof(xapref) - 1;

    fcb->created = true;
    fcb->deleted = true;

    acquire_fcb_lock_exclusive(Vcb);
    add_fcb_to_subvol(fcb);
    InsertTailList(&Vcb->all_fcbs, &fcb->list_entry_all);
    parfileref->fcb->subvol->fcbs_version++;
    release_fcb_lock(Vcb);

    mark_fcb_dirty(fcb);

    fileref = create_fileref(Vcb);
    if (!fileref) {
        ERR("out of memory\n");
        free_fcb(fcb);
        free_fileref(parfileref);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    fileref->fcb = fcb;

    dc = ExAllocatePoolWithTag(PagedPool, sizeof(dir_child), ALLOC_TAG);
    if (!dc) {
        ERR("out of memory\n");
        reap_fileref(Vcb, fileref);
        free_fileref(parfileref);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(dc, sizeof(dir_child));

    dc->utf8.MaximumLength = dc->utf8.Length = fcb->adsxattr.Length + 1 - sizeof(xapref);
    dc->utf8.Buffer = ExAllocatePoolWithTag(PagedPool, dc->utf8.MaximumLength, ALLOC_TAG);
    if (!dc->utf8.Buffer) {
        ERR("out of memory\n");
        ExFreePool(dc);
        reap_fileref(Vcb, fileref);
        free_fileref(parfileref);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlCopyMemory(dc->utf8.Buffer, &fcb->adsxattr.Buffer[sizeof(xapref) - 1], fcb->adsxattr.Length + 1 - sizeof(xapref));

    dc->name.MaximumLength = dc->name.Length = stream->Length;
    dc->name.Buffer = ExAllocatePoolWithTag(pool_type, dc->name.MaximumLength, ALLOC_TAG);
    if (!dc->name.Buffer) {
        ERR("out of memory\n");
        ExFreePool(dc->utf8.Buffer);
        ExFreePool(dc);
        reap_fileref(Vcb, fileref);
        free_fileref(parfileref);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlCopyMemory(dc->name.Buffer, stream->Buffer, stream->Length);

    Status = RtlUpcaseUnicodeString(&dc->name_uc, &dc->name, true);
    if (!NT_SUCCESS(Status)) {
        ERR("RtlUpcaseUnicodeString returned %08lx\n", Status);
        ExFreePool(dc->utf8.Buffer);
        ExFreePool(dc->name.Buffer);
        ExFreePool(dc);
        reap_fileref(Vcb, fileref);
        free_fileref(parfileref);
        return Status;
    }

    KeQuerySystemTime(&time);
    win_time_to_unix(time, &now);

    ExAcquireResourceExclusiveLite(&parfileref->fcb->nonpaged->dir_children_lock, true);

    // as in open_fileref, the file's parent determines this for its streams as well
    if (parfileref->parent && parfileref->parent->fcb->case_sensitive)
        case_sensitive = true;

    LIST_ENTRY* le = parfileref->fcb->dir_children_index.Flink;
    while (le != &parfileref->fcb->dir_children_index) {
        dir_child* dc2 = CONTAINING_RECORD(le, dir_child, list_entry_index);

        if (dc2->index == 0) {
            if ((case_sensitive && dc2->name.Length == dc->name.Length && RtlCompareMemory(dc2->name.Buffer, dc->name.Buffer, dc2->name.Length) == dc2->name.Length) ||
                (!case_sensitive && dc2->name_uc.Length == dc->name_uc.Length && RtlCompareMemory(dc2->name_uc.Buffer, dc->name_uc.Buffer, dc2->name_uc.Length) == dc2->name_uc.Length)
            ) {
                existing_dc = dc2;
                break;
            }
        } else
            break;

        le = le->Flink;
    }

    if (existing_dc) {
        increase_fileref_refcount(existing_dc->fileref);
        *pfileref = existing_dc->fileref;

        ExReleaseResourceLite(&parfileref->fcb->nonpaged->dir_children_lock);

        ExFreePool(dc->utf8.Buffer);
        ExFreePool(dc->name.Buffer);
        ExFreePool(dc->name_uc.Buffer);
        ExFreePool(dc);
        reap_fileref(Vcb, fileref);
        free_fileref(parfileref);

        return STATUS_OBJECT_NAME_COLLISION;
    }

    dc->fileref = fileref;
    fileref->dc = dc;
    fileref->parent = (struct _file_ref*)parfileref;
    share_new_file(Irp, fileref);
    fcb->deleted = false;

    InsertHeadList(&parfileref->fcb->dir_children_index, &dc->list_entry_index);

    InsertTailList(&parfileref->children, &fileref->list_entry);

    ExReleaseResourceLite(&parfileref->fcb->nonpaged->dir_children_lock);

    mark_fileref_dirty(fileref);

    ExAcquireResourceExclusiveLite(parfileref->fcb->Header.Resource, true);
    parfileref->fcb->inode_item.transid = Vcb->superblock.generation;
    parfileref->fcb->inode_item.sequence++;
    parfileref->fcb->inode_item.ctime = now;
    parfileref->fcb->inode_item_changed = true;
    ExReleaseResourceLite(parfileref->fcb->Header.Resource);

    mark_fcb_dirty(parfileref->fcb);

    parfileref->fcb->subvol->root_item.ctransid = Vcb->superblock.generation;
    parfileref->fcb->subvol->root_item.ctime = now;

    increase_fileref_refcount(parfileref);

    *pfileref = fileref;
    *pparfileref = parfileref;

    send_notification_fileref(parfileref, FILE_NOTIFY_CHANGE_STREAM_NAME, FILE_ACTION_ADDED_STREAM, &dc->name); // fileref->dc might be NULL by now

    return STATUS_SUCCESS;
}

// LXSS programs can be distinguished by the fact they have a NULL PEB.
#ifdef _AMD64_
static __inline bool called_from_lxss() {
    NTSTATUS Status;
    PROCESS_BASIC_INFORMATION pbi;
    ULONG retlen;

    Status = ZwQueryInformationProcess(NtCurrentProcess(), ProcessBasicInformation, &pbi, sizeof(pbi), &retlen);

    if (!NT_SUCCESS(Status)) {
        ERR("ZwQueryInformationProcess returned %08lx\n", Status);
        return false;
    }

    return !pbi.PebBaseAddress;
}
#else
#define called_from_lxss() false
#endif

// Removes the share access and drops the reference of an open that has failed. If the file was deleted by
// somebody else in the meantime, the last user has to delete it. drv_create does this, as it has the lock
// needed.
static void unshare_file(PFILE_OBJECT FileObject, file_ref* fileref, open_context* ctx) {
    bool last;

    ExAcquireResourceExclusiveLite(fileref->fcb->Header.Resource, true);
    IoRemoveShareAccess(FileObject, &fileref->fcb->share_access);
    InterlockedDecrement(&fileref->fcb->open_count);
    last = InterlockedDecrement(&fileref->open_count) == 0 && fileref->delete_on_close && !fileref->deleted;
    last = last || is_unused_orphan(fileref->fcb);
    ExReleaseResourceLite(fileref->fcb->Header.Resource);

    if (last)
        ctx->fileref = fileref;
    else
        free_fileref(fileref);
}

// Undoes a successful open_file3 or file_create if the create goes on to fail. The I/O manager doesn't send a
// close in this case, so we have to drop the references here. Otherwise Vcb->open_files would never get to
// zero, and a dismounted or removed volume would never be freed, nor the device it was mounted on (harness
// F17, fcb_load_csums failing under Driver Verifier's low resources simulation).
static void undo_open(device_extension* Vcb, PFILE_OBJECT FileObject, open_context* ctx) {
    ccb* ccb = FileObject->FsContext2;
    file_ref* fileref = ccb->fileref;

    InterlockedDecrement(&Vcb->open_files);

    FileObject->FsContext = NULL;
    FileObject->FsContext2 = NULL;
    FileObject->SectionObjectPointer = NULL;

    if (ccb->filename.Buffer)
        ExFreePool(ccb->filename.Buffer);

    ExFreePool(ccb);

    unshare_file(FileObject, fileref, ctx);
}

// Returns NULL if somebody else has just deleted the name, which for a stream also happens when its file gets
// overwritten. Otherwise it's valid for as long as we have tree_lock, even if the name gets deleted in the
// meantime.
static dir_child* get_dir_child(file_ref* fileref) {
    return *(dir_child* volatile*)&fileref->dc;
}

static NTSTATUS file_create(PIRP Irp, _Requires_lock_held_(_Curr_->tree_lock) _Requires_exclusive_lock_held_(_Curr_->fcb_lock) device_extension* Vcb,
                            PFILE_OBJECT FileObject, file_ref* related, bool loaded_related, PUNICODE_STRING fnus, ULONG disposition, ULONG options,
                            file_ref** existing_fileref, LIST_ENTRY* rollback, open_context* ctx) {
    NTSTATUS Status;
    file_ref *fileref, *parfileref = NULL;
    ULONG i, j;
    ccb* ccb;
    static const WCHAR datasuf[] = {':','$','D','A','T','A',0};
    UNICODE_STRING dsus, fpus, stream;
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    POOL_TYPE pool_type = IrpSp->Flags & SL_OPEN_PAGING_FILE ? NonPagedPool : PagedPool;
    ECP_LIST* ecp_list;
    ATOMIC_CREATE_ECP_CONTEXT* acec = NULL;
    dir_child* dc;

    TRACE("(%p, %p, %p, %.*S, %lx, %lx)\n", Irp, Vcb, FileObject, (int)(fnus->Length / sizeof(WCHAR)), fnus->Buffer, disposition, options);

    if (Vcb->readonly)
        return STATUS_MEDIA_WRITE_PROTECTED;

    if (options & FILE_DELETE_ON_CLOSE && IrpSp->Parameters.Create.FileAttributes & FILE_ATTRIBUTE_READONLY &&
        !(IrpSp->Flags & SL_IGNORE_READONLY_ATTRIBUTE)) {
        return STATUS_CANNOT_DELETE;
    }

    if (fFsRtlGetEcpListFromIrp && fFsRtlGetNextExtraCreateParameter) {
        if (NT_SUCCESS(fFsRtlGetEcpListFromIrp(Irp, &ecp_list)) && ecp_list) {
            void* ctx = NULL;
            GUID type;
            ULONG ctxsize;

            do {
                Status = fFsRtlGetNextExtraCreateParameter(ecp_list, ctx, &type, &ctx, &ctxsize);

                if (NT_SUCCESS(Status)) {
                    if (RtlCompareMemory(&type, &GUID_ECP_ATOMIC_CREATE, sizeof(GUID)) == sizeof(GUID)) {
                        if (ctxsize >= sizeof(ATOMIC_CREATE_ECP_CONTEXT))
                            acec = ctx;
                        else {
                            ERR("GUID_ECP_ATOMIC_CREATE context was too short: %lu bytes, expected %Iu\n", ctxsize,
                                sizeof(ATOMIC_CREATE_ECP_CONTEXT));
                        }
                    } else if (RtlCompareMemory(&type, &GUID_ECP_QUERY_ON_CREATE, sizeof(GUID)) == sizeof(GUID))
                        WARN("unhandled ECP GUID_ECP_QUERY_ON_CREATE\n");
                    else if (RtlCompareMemory(&type, &GUID_ECP_CREATE_REDIRECTION, sizeof(GUID)) == sizeof(GUID))
                        WARN("unhandled ECP GUID_ECP_CREATE_REDIRECTION\n");
                    else {
                        WARN("unhandled ECP {%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}\n", type.Data1, type.Data2,
                             type.Data3, type.Data4[0], type.Data4[1], type.Data4[2], type.Data4[3], type.Data4[4], type.Data4[5],
                             type.Data4[6], type.Data4[7]);
                    }
                }
            } while (NT_SUCCESS(Status));
        }
    }

    // do this before creating anything, as there's no way to undo a new stream
    ccb = ExAllocatePoolWithTag(NonPagedPool, sizeof(*ccb), ALLOC_TAG);
    if (!ccb) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    dsus.Buffer = (WCHAR*)datasuf;
    dsus.Length = dsus.MaximumLength = sizeof(datasuf) - sizeof(WCHAR);
    fpus.Buffer = NULL;

    if (!loaded_related) {
        Status = open_fileref(Vcb, &parfileref, fnus, related, true, NULL, NULL, pool_type, IrpSp->Flags & SL_CASE_SENSITIVE, Irp);

        if (!NT_SUCCESS(Status))
            goto end;
    } else
        parfileref = related;

    // can happen through a handle to something that has already been deleted
    if (parfileref->deleted || parfileref->fcb->deleted) {
        Status = STATUS_FILE_DELETED;
        goto end;
    }

    if (parfileref->fcb->type != BTRFS_FT_DIR && (fnus->Length < sizeof(WCHAR) || fnus->Buffer[0] != ':')) {
        Status = STATUS_OBJECT_PATH_NOT_FOUND;
        goto end;
    }

    if (is_subvol_readonly(parfileref->fcb->subvol, Irp)) {
        Status = STATUS_ACCESS_DENIED;
        goto end;
    }

    i = (fnus->Length / sizeof(WCHAR))-1;
    while ((fnus->Buffer[i] == '\\' || fnus->Buffer[i] == '/') && i > 0) { i--; }

    j = i;

    while (i > 0 && fnus->Buffer[i-1] != '\\' && fnus->Buffer[i-1] != '/') { i--; }

    if ((j - i + 2) * sizeof(WCHAR) > 0xffff) { // the longest a name can be, and there'd be no room for the null
        Status = STATUS_OBJECT_NAME_INVALID;
        goto end;
    }

    fpus.MaximumLength = (USHORT)((j - i + 2) * sizeof(WCHAR));
    fpus.Buffer = ExAllocatePoolWithTag(pool_type, fpus.MaximumLength, ALLOC_TAG);
    if (!fpus.Buffer) {
        ERR("out of memory\n");
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto end;
    }

    fpus.Length = (USHORT)((j - i + 1) * sizeof(WCHAR));

    RtlCopyMemory(fpus.Buffer, &fnus->Buffer[i], (j - i + 1) * sizeof(WCHAR));
    fpus.Buffer[j - i + 1] = 0;

    if (fpus.Length > dsus.Length) { // check for :$DATA suffix
        UNICODE_STRING lb;

        lb.Buffer = &fpus.Buffer[(fpus.Length - dsus.Length)/sizeof(WCHAR)];
        lb.Length = lb.MaximumLength = dsus.Length;

        TRACE("lb = %.*S\n", (int)(lb.Length/sizeof(WCHAR)), lb.Buffer);

        if (FsRtlAreNamesEqual(&dsus, &lb, true, NULL)) {
            TRACE("ignoring :$DATA suffix\n");

            fpus.Length -= lb.Length;

            if (fpus.Length > sizeof(WCHAR) && fpus.Buffer[(fpus.Length-1)/sizeof(WCHAR)] == ':')
                fpus.Length -= sizeof(WCHAR);

            TRACE("fpus = %.*S\n", (int)(fpus.Length / sizeof(WCHAR)), fpus.Buffer);
        }
    }

    stream.Length = 0;

    for (i = 0; i < fpus.Length / sizeof(WCHAR); i++) {
        if (fpus.Buffer[i] == ':') {
            stream.Length = (USHORT)(fpus.Length - (i * sizeof(WCHAR)) - sizeof(WCHAR));
            stream.Buffer = &fpus.Buffer[i+1];
            fpus.Buffer[i] = 0;
            fpus.Length = (USHORT)(i * sizeof(WCHAR));
            break;
        }
    }

    if (stream.Length > 0) {
        file_ref* streampar = parfileref;

        Status = create_stream(Vcb, &fileref, &streampar, &fpus, &stream, Irp, options, pool_type, IrpSp->Flags & SL_CASE_SENSITIVE, rollback);
        if (Status == STATUS_OBJECT_NAME_COLLISION) {
            // somebody else created it in the meantime, so the caller opens that one instead
            *existing_fileref = fileref;
            goto end;
        } else if (!NT_SUCCESS(Status)) {
            ERR("create_stream returned %08lx\n", Status);
            goto end;
        }

        // drop our reference to the stream's file. parfileref still has the one to the directory.
        free_fileref(streampar);
    } else {
        Status = check_file_name_valid(&fpus, false, false);
        if (!NT_SUCCESS(Status))
            goto end;

        if (!may_create_in(parfileref->fcb, options & FILE_DIRECTORY_FILE ? FILE_ADD_SUBDIRECTORY : FILE_ADD_FILE, options, Irp, &Status))
            goto end;

        if (Irp->AssociatedIrp.SystemBuffer && IrpSp->Parameters.Create.EaLength > 0) {
            ULONG offset;

            Status = IoCheckEaBufferValidity(Irp->AssociatedIrp.SystemBuffer, IrpSp->Parameters.Create.EaLength, &offset);
            if (!NT_SUCCESS(Status)) {
                ERR("IoCheckEaBufferValidity returned %08lx (error at offset %lu)\n", Status, offset);
                goto end;
            }
        }

        Status = file_create2(Irp, Vcb, &fpus, parfileref, options, Irp->AssociatedIrp.SystemBuffer, IrpSp->Parameters.Create.EaLength,
                              &fileref, IrpSp->Flags & SL_CASE_SENSITIVE, true, rollback);

        if (Status == STATUS_OBJECT_NAME_COLLISION) {
            *existing_fileref = fileref;
            goto end;
        } else if (!NT_SUCCESS(Status)) {
            ERR("file_create2 returned %08lx\n", Status);
            goto end;
        }

        send_notification_fileref(fileref, options & FILE_DIRECTORY_FILE ? FILE_NOTIFY_CHANGE_DIR_NAME : FILE_NOTIFY_CHANGE_FILE_NAME, FILE_ACTION_ADDED, NULL);
        queue_notification_fcb(fileref->parent, FILE_NOTIFY_CHANGE_LAST_WRITE, FILE_ACTION_MODIFIED, NULL);
    }

    FileObject->FsContext = fileref->fcb;

    RtlZeroMemory(ccb, sizeof(*ccb));

    ccb->fileref = fileref;

    ccb->NodeType = BTRFS_NODE_TYPE_CCB;
    ccb->NodeSize = sizeof(*ccb);
    KeInitializeMutex(&ccb->query_dir_mutex, 0);
    ccb->disposition = disposition;
    ccb->options = options;
    ccb->query_dir_offset = 0;
    ccb->query_dir_hash = 0;
    RtlInitUnicodeString(&ccb->query_string, NULL);
    ccb->has_wildcard = false;
    ccb->specific_file = false;
    ccb->access = new_file_access(IrpSp->Parameters.Create.SecurityContext->DesiredAccess);
    ccb->case_sensitive = IrpSp->Flags & SL_CASE_SENSITIVE;
    ccb->reserving = false;
    ccb->lxss = called_from_lxss();

    InterlockedIncrement(&Vcb->open_files);

    FileObject->FsContext2 = ccb;

    FileObject->SectionObjectPointer = &fileref->fcb->nonpaged->segment_object;

    // FIXME - ATOMIC_CREATE_ECP_IN_FLAG_BEST_EFFORT
    if (acec && acec->InFlags & ATOMIC_CREATE_ECP_IN_FLAG_REPARSE_POINT_SPECIFIED) {
        if (acec->ReparseBufferLength > sizeof(uint32_t) && *(uint32_t*)acec->ReparseBuffer == IO_REPARSE_TAG_SYMLINK) {
            fileref->fcb->inode_item.mode &= ~(__S_IFIFO | __S_IFCHR | __S_IFBLK | __S_IFSOCK);
            fileref->fcb->type = BTRFS_FT_REG_FILE;
            fileref->fcb->atts &= ~FILE_ATTRIBUTE_DIRECTORY;
        }

        if (fileref->fcb->type == BTRFS_FT_SOCK || fileref->fcb->type == BTRFS_FT_FIFO ||
            fileref->fcb->type == BTRFS_FT_CHRDEV || fileref->fcb->type == BTRFS_FT_BLKDEV) {
            // NOP. If called from LXSS, humour it - we hardcode the values elsewhere.
        } else {
            Status = set_reparse_point2(fileref->fcb, acec->ReparseBuffer, acec->ReparseBufferLength, NULL, NULL, Irp, rollback);
            if (!NT_SUCCESS(Status)) {
                ERR("set_reparse_point2 returned %08lx\n", Status);
                fileref->deleted = true;
                fileref->fcb->deleted = true;

                undo_open(Vcb, FileObject, ctx); // frees fileref, which now belongs to the ccb
                goto opened;
            }
        }

        acec->OutFlags |= ATOMIC_CREATE_ECP_OUT_FLAG_REPARSE_POINT_SET;
    }

    if (acec && acec->InFlags & ATOMIC_CREATE_ECP_IN_FLAG_OP_FLAGS_SPECIFIED) {
        if (acec->InOpFlags & ATOMIC_CREATE_ECP_IN_OP_FLAG_CASE_SENSITIVE_FLAGS_SPECIFIED && fileref->fcb->atts & FILE_ATTRIBUTE_DIRECTORY) {
            if ((acec->InCaseSensitiveFlags & acec->CaseSensitiveFlagsMask) & FILE_CS_FLAG_CASE_SENSITIVE_DIR) {
                acec->OutCaseSensitiveFlags = FILE_CS_FLAG_CASE_SENSITIVE_DIR;
                fileref->fcb->case_sensitive = true;
                ccb->case_sensitive = true;
            }

            acec->OutOpFlags |= ATOMIC_CREATE_ECP_OUT_OP_FLAG_CASE_SENSITIVE_FLAGS_SET;
        }

        acec->OutFlags |= ATOMIC_CREATE_ECP_OUT_FLAG_OP_FLAGS_HONORED;
    }

    dc = get_dir_child(fileref);
    if (dc)
        dc->type = fileref->fcb->type;

opened:
    ccb = NULL; // belongs to the file object, or has been freed with it

end:
    if (ccb)
        ExFreePool(ccb);

    if (fpus.Buffer)
        ExFreePool(fpus.Buffer);

    if (parfileref && !loaded_related)
        free_fileref(parfileref);

    return Status;
}

static __inline void debug_create_options(ULONG RequestedOptions) {
    if (RequestedOptions != 0) {
        ULONG options = RequestedOptions;

        TRACE("requested options:\n");

        if (options & FILE_DIRECTORY_FILE) {
            TRACE("    FILE_DIRECTORY_FILE\n");
            options &= ~FILE_DIRECTORY_FILE;
        }

        if (options & FILE_WRITE_THROUGH) {
            TRACE("    FILE_WRITE_THROUGH\n");
            options &= ~FILE_WRITE_THROUGH;
        }

        if (options & FILE_SEQUENTIAL_ONLY) {
            TRACE("    FILE_SEQUENTIAL_ONLY\n");
            options &= ~FILE_SEQUENTIAL_ONLY;
        }

        if (options & FILE_NO_INTERMEDIATE_BUFFERING) {
            TRACE("    FILE_NO_INTERMEDIATE_BUFFERING\n");
            options &= ~FILE_NO_INTERMEDIATE_BUFFERING;
        }

        if (options & FILE_SYNCHRONOUS_IO_ALERT) {
            TRACE("    FILE_SYNCHRONOUS_IO_ALERT\n");
            options &= ~FILE_SYNCHRONOUS_IO_ALERT;
        }

        if (options & FILE_SYNCHRONOUS_IO_NONALERT) {
            TRACE("    FILE_SYNCHRONOUS_IO_NONALERT\n");
            options &= ~FILE_SYNCHRONOUS_IO_NONALERT;
        }

        if (options & FILE_NON_DIRECTORY_FILE) {
            TRACE("    FILE_NON_DIRECTORY_FILE\n");
            options &= ~FILE_NON_DIRECTORY_FILE;
        }

        if (options & FILE_CREATE_TREE_CONNECTION) {
            TRACE("    FILE_CREATE_TREE_CONNECTION\n");
            options &= ~FILE_CREATE_TREE_CONNECTION;
        }

        if (options & FILE_COMPLETE_IF_OPLOCKED) {
            TRACE("    FILE_COMPLETE_IF_OPLOCKED\n");
            options &= ~FILE_COMPLETE_IF_OPLOCKED;
        }

        if (options & FILE_NO_EA_KNOWLEDGE) {
            TRACE("    FILE_NO_EA_KNOWLEDGE\n");
            options &= ~FILE_NO_EA_KNOWLEDGE;
        }

        if (options & FILE_OPEN_REMOTE_INSTANCE) {
            TRACE("    FILE_OPEN_REMOTE_INSTANCE\n");
            options &= ~FILE_OPEN_REMOTE_INSTANCE;
        }

        if (options & FILE_RANDOM_ACCESS) {
            TRACE("    FILE_RANDOM_ACCESS\n");
            options &= ~FILE_RANDOM_ACCESS;
        }

        if (options & FILE_DELETE_ON_CLOSE) {
            TRACE("    FILE_DELETE_ON_CLOSE\n");
            options &= ~FILE_DELETE_ON_CLOSE;
        }

        if (options & FILE_OPEN_BY_FILE_ID) {
            TRACE("    FILE_OPEN_BY_FILE_ID\n");
            options &= ~FILE_OPEN_BY_FILE_ID;
        }

        if (options & FILE_OPEN_FOR_BACKUP_INTENT) {
            TRACE("    FILE_OPEN_FOR_BACKUP_INTENT\n");
            options &= ~FILE_OPEN_FOR_BACKUP_INTENT;
        }

        if (options & FILE_NO_COMPRESSION) {
            TRACE("    FILE_NO_COMPRESSION\n");
            options &= ~FILE_NO_COMPRESSION;
        }

#if NTDDI_VERSION >= NTDDI_WIN7
        if (options & FILE_OPEN_REQUIRING_OPLOCK) {
            TRACE("    FILE_OPEN_REQUIRING_OPLOCK\n");
            options &= ~FILE_OPEN_REQUIRING_OPLOCK;
        }

        if (options & FILE_DISALLOW_EXCLUSIVE) {
            TRACE("    FILE_DISALLOW_EXCLUSIVE\n");
            options &= ~FILE_DISALLOW_EXCLUSIVE;
        }
#endif

        if (options & FILE_RESERVE_OPFILTER) {
            TRACE("    FILE_RESERVE_OPFILTER\n");
            options &= ~FILE_RESERVE_OPFILTER;
        }

        if (options & FILE_OPEN_REPARSE_POINT) {
            TRACE("    FILE_OPEN_REPARSE_POINT\n");
            options &= ~FILE_OPEN_REPARSE_POINT;
        }

        if (options & FILE_OPEN_NO_RECALL) {
            TRACE("    FILE_OPEN_NO_RECALL\n");
            options &= ~FILE_OPEN_NO_RECALL;
        }

        if (options & FILE_OPEN_FOR_FREE_SPACE_QUERY) {
            TRACE("    FILE_OPEN_FOR_FREE_SPACE_QUERY\n");
            options &= ~FILE_OPEN_FOR_FREE_SPACE_QUERY;
        }

        if (options)
            TRACE("    unknown options: %lx\n", options);
    } else {
        TRACE("requested options: (none)\n");
    }
}

static NTSTATUS get_reparse_block(fcb* fcb, uint8_t** data) {
    NTSTATUS Status;

    if (reparse_point_is_data(fcb) || fcb->type == BTRFS_FT_SYMLINK) {
        ULONG size, bytes_read, i;

        if (fcb->type == BTRFS_FT_REG_FILE && fcb->inode_item.size < sizeof(ULONG)) {
            WARN("file was too short to be a reparse point\n");
            return STATUS_INVALID_PARAMETER;
        }

        // 0x10007 = 0xffff (maximum length of data buffer) + 8 bytes header
        size = (ULONG)min(0x10007, fcb->inode_item.size);

        if (size == 0)
            return STATUS_INVALID_PARAMETER;

        *data = ExAllocatePoolWithTag(PagedPool, size, ALLOC_TAG);
        if (!*data) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        Status = read_file(fcb, *data, 0, size, &bytes_read, NULL);
        if (!NT_SUCCESS(Status)) {
            ERR("read_file_fcb returned %08lx\n", Status);
            ExFreePool(*data);
            return Status;
        }

        if (fcb->type == BTRFS_FT_SYMLINK) {
            ULONG stringlen, reqlen;
            uint16_t subnamelen, printnamelen;
            REPARSE_DATA_BUFFER* rdb;

            Status = utf8_to_utf16(NULL, 0, &stringlen, (char*)*data, bytes_read);
            if (!NT_SUCCESS(Status)) {
                ERR("utf8_to_utf16 1 returned %08lx\n", Status);
                ExFreePool(*data);
                return Status;
            }

            if (stringlen > MAX_LINK_LENGTH) {
                ERR("inode %I64x: target of symlink is too long\n", fcb->inode);
                ExFreePool(*data);
                return STATUS_INVALID_PARAMETER;
            }

            subnamelen = printnamelen = (USHORT)stringlen;

            reqlen = offsetof(REPARSE_DATA_BUFFER, SymbolicLinkReparseBuffer.PathBuffer) + subnamelen + printnamelen;

            rdb = ExAllocatePoolWithTag(PagedPool, reqlen, ALLOC_TAG);

            if (!rdb) {
                ERR("out of memory\n");
                ExFreePool(*data);
                return STATUS_INSUFFICIENT_RESOURCES;
            }

            rdb->ReparseTag = IO_REPARSE_TAG_SYMLINK;
            rdb->ReparseDataLength = (USHORT)(reqlen - offsetof(REPARSE_DATA_BUFFER, SymbolicLinkReparseBuffer));
            rdb->Reserved = 0;

            rdb->SymbolicLinkReparseBuffer.SubstituteNameOffset = 0;
            rdb->SymbolicLinkReparseBuffer.SubstituteNameLength = subnamelen;
            rdb->SymbolicLinkReparseBuffer.PrintNameOffset = subnamelen;
            rdb->SymbolicLinkReparseBuffer.PrintNameLength = printnamelen;
            rdb->SymbolicLinkReparseBuffer.Flags = SYMLINK_FLAG_RELATIVE;

            Status = utf8_to_utf16(&rdb->SymbolicLinkReparseBuffer.PathBuffer[rdb->SymbolicLinkReparseBuffer.SubstituteNameOffset / sizeof(WCHAR)],
                                    stringlen, &stringlen, (char*)*data, size);

            if (!NT_SUCCESS(Status)) {
                ERR("utf8_to_utf16 2 returned %08lx\n", Status);
                ExFreePool(rdb);
                ExFreePool(*data);
                return Status;
            }

            for (i = 0; i < stringlen / sizeof(WCHAR); i++) {
                if (rdb->SymbolicLinkReparseBuffer.PathBuffer[(rdb->SymbolicLinkReparseBuffer.SubstituteNameOffset / sizeof(WCHAR)) + i] == '/')
                    rdb->SymbolicLinkReparseBuffer.PathBuffer[(rdb->SymbolicLinkReparseBuffer.SubstituteNameOffset / sizeof(WCHAR)) + i] = '\\';
            }

            RtlCopyMemory(&rdb->SymbolicLinkReparseBuffer.PathBuffer[rdb->SymbolicLinkReparseBuffer.PrintNameOffset / sizeof(WCHAR)],
                        &rdb->SymbolicLinkReparseBuffer.PathBuffer[rdb->SymbolicLinkReparseBuffer.SubstituteNameOffset / sizeof(WCHAR)],
                        rdb->SymbolicLinkReparseBuffer.SubstituteNameLength);

            ExFreePool(*data);

            *data = (uint8_t*)rdb;
        } else {
            Status = fFsRtlValidateReparsePointBuffer(bytes_read, (REPARSE_DATA_BUFFER*)*data);
            if (!NT_SUCCESS(Status)) {
                ERR("FsRtlValidateReparsePointBuffer returned %08lx\n", Status);
                ExFreePool(*data);
                return Status;
            }
        }
    } else if (fcb->type == BTRFS_FT_DIR || fcb->type == BTRFS_FT_REG_FILE) {
        if (!fcb->reparse_xattr.Buffer || fcb->reparse_xattr.Length == 0)
            return STATUS_INTERNAL_ERROR;

        if (fcb->reparse_xattr.Length < sizeof(ULONG)) {
            WARN("xattr was too short to be a reparse point\n");
            return STATUS_INTERNAL_ERROR;
        }

        Status = fFsRtlValidateReparsePointBuffer(fcb->reparse_xattr.Length, (REPARSE_DATA_BUFFER*)fcb->reparse_xattr.Buffer);
        if (!NT_SUCCESS(Status)) {
            ERR("FsRtlValidateReparsePointBuffer returned %08lx\n", Status);
            return Status;
        }

        *data = ExAllocatePoolWithTag(PagedPool, fcb->reparse_xattr.Length, ALLOC_TAG);
        if (!*data) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        RtlCopyMemory(*data, fcb->reparse_xattr.Buffer, fcb->reparse_xattr.Length);
    } else
        return STATUS_INVALID_PARAMETER;

    return STATUS_SUCCESS;
}

static NTSTATUS fcb_load_csums(_Requires_lock_held_(_Curr_->tree_lock) device_extension* Vcb, fcb* fcb, PIRP Irp) {
    NTSTATUS Status;

    if (fcb->csum_loaded)
        return STATUS_SUCCESS;

    if (IsListEmpty(&fcb->extents) || fcb->inode_item.flags & BTRFS_INODE_NODATASUM) {
        fcb->csum_loaded = true;
        return STATUS_SUCCESS;
    }

    for (LIST_ENTRY* le = fcb->extents.Flink; le != &fcb->extents; le = le->Flink) {
        extent* ext = CONTAINING_RECORD(le, extent, list_entry);

        // others already had their checksums loaded by an earlier attempt that ran out of memory
        if (!ext->ignore && !ext->csum && ext->extent_data.type == BTRFS_FILE_EXTENT_REG) {
            uint64_t len;

            len = (ext->extent_data.compression == BTRFS_COMPRESS_NONE ? ext->extent_data.num_bytes : ext->extent_data.disk_num_bytes) >> Vcb->sector_shift;

            ext->csum_owner = NULL;
            ext->csum = ExAllocatePoolWithTag(NonPagedPool, (ULONG)(len * Vcb->csum_size), ALLOC_TAG);
            if (!ext->csum) {
                ERR("out of memory\n");
                return STATUS_INSUFFICIENT_RESOURCES;
            }

            Status = load_csum(Vcb, ext->csum, ext->extent_data.disk_bytenr + (ext->extent_data.compression == BTRFS_COMPRESS_NONE ? ext->extent_data.offset : 0), len, Irp);

            if (!NT_SUCCESS(Status)) {
                ERR("load_csum returned %08lx\n", Status);
                free_csum(ext);
                return Status;
            }
        }
    }

    fcb->csum_loaded = true;

    return STATUS_SUCCESS;
}

// Truncates a file to zero. Others might have it open and be writing to it, so take its lock. We have to tell
// the cache too, or the old contents would reappear when the file grows.
static NTSTATUS empty_file(device_extension* Vcb, PIRP Irp, file_ref* fileref, LIST_ENTRY* rollback) {
    NTSTATUS Status;
    fcb* fcb = fileref->fcb;
    PFILE_OBJECT FileObject = IoGetCurrentIrpStackLocation(Irp)->FileObject;

    ExAcquireResourceExclusiveLite(fcb->Header.Resource, true);

    if (fcb->ads) {
        Status = stream_set_end_of_file_information(Vcb, 0, fcb, fileref);
        if (!NT_SUCCESS(Status)) {
            ERR("stream_set_end_of_file_information returned %08lx\n", Status);
            goto end;
        }
    } else {
        if (fcb->type == BTRFS_FT_SYMLINK)
            symlink_to_file(fcb, fileref, NULL);

        Status = truncate_file(fcb, 0, Irp, rollback);
        if (!NT_SUCCESS(Status)) {
            ERR("truncate_file returned %08lx\n", Status);
            goto end;
        }
    }

    if (Irp->Overlay.AllocationSize.QuadPart > 0) {
        Status = extend_file(fcb, fileref, Irp->Overlay.AllocationSize.QuadPart, true, NULL, rollback);

        if (!NT_SUCCESS(Status)) {
            ERR("extend_file returned %08lx\n", Status);
            goto end;
        }
    }

    if (fcb->nonpaged->segment_object.DataSectionObject) {
        CC_FILE_SIZES ccfs;

        ccfs.AllocationSize = fcb->Header.AllocationSize;
        ccfs.FileSize = fcb->Header.FileSize;
        ccfs.ValidDataLength = fcb->Header.ValidDataLength;

        FileObject->SectionObjectPointer = &fcb->nonpaged->segment_object;
        InterlockedIncrement(&fcb->cache_writes); // might zero the rest of the last page

        try {
            CcSetFileSizes(FileObject, &ccfs);
        } except (EXCEPTION_EXECUTE_HANDLER) {
            Status = GetExceptionCode();
        }

        FileObject->SectionObjectPointer = NULL; // not set until the open succeeds

        if (!NT_SUCCESS(Status))
            ERR("CcSetFileSizes threw exception %08lx\n", Status);
    }

end:
    ExReleaseResourceLite(fcb->Header.Resource);

    return Status;
}

static NTSTATUS open_file3(device_extension* Vcb, PIRP Irp, ACCESS_MASK granted_access, file_ref* fileref, LIST_ENTRY* rollback) {
    NTSTATUS Status;
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    ULONG options = IrpSp->Parameters.Create.Options & FILE_VALID_OPTION_FLAGS;
    ULONG RequestedDisposition = ((IrpSp->Parameters.Create.Options >> 24) & 0xff);
    PFILE_OBJECT FileObject = IrpSp->FileObject;
    POOL_TYPE pool_type = IrpSp->Flags & SL_OPEN_PAGING_FILE ? NonPagedPool : PagedPool;
    ccb* ccb;

    if (granted_access & FILE_WRITE_DATA || options & FILE_DELETE_ON_CLOSE) {
        if (!MmFlushImageSection(&fileref->fcb->nonpaged->segment_object, MmFlushForWrite))
            return (options & FILE_DELETE_ON_CLOSE) ? STATUS_CANNOT_DELETE : STATUS_SHARING_VIOLATION;
    }

    if (RequestedDisposition == FILE_OVERWRITE || RequestedDisposition == FILE_OVERWRITE_IF || RequestedDisposition == FILE_SUPERSEDE) {
        ULONG defda, oldatts, filter;
        dir_child* dc;
        LARGE_INTEGER time;
        struct btrfs_timespec now;

        // The caller has to specify the hidden and system attributes if the file already has them. The
        // opposite is allowed, i.e. overwriting a normal file can make it hidden or system.
        if (!fileref->fcb->ads && fileref->fcb->atts & ~IrpSp->Parameters.Create.FileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM))
            return STATUS_ACCESS_DENIED;

        if (!fileref->fcb->ads && Irp->AssociatedIrp.SystemBuffer && IrpSp->Parameters.Create.EaLength > max_xattr_value(Vcb, sizeof(EA_EA) - 1))
            return STATUS_EA_TOO_LARGE;

        Status = empty_file(Vcb, Irp, fileref, rollback);
        if (!NT_SUCCESS(Status))
            return Status;

        if (!fileref->fcb->ads) {
            LIST_ENTRY* le;
            char *ea = NULL, *old_ea;
            ULONG ealen = 0;

            if (Irp->AssociatedIrp.SystemBuffer && IrpSp->Parameters.Create.EaLength > 0) {
                ULONG offset;
                FILE_FULL_EA_INFORMATION* eainfo;

                Status = IoCheckEaBufferValidity(Irp->AssociatedIrp.SystemBuffer, IrpSp->Parameters.Create.EaLength, &offset);
                if (!NT_SUCCESS(Status)) {
                    ERR("IoCheckEaBufferValidity returned %08lx (error at offset %lu)\n", Status, offset);
                    return Status;
                }

                // capitalize EA name
                eainfo = Irp->AssociatedIrp.SystemBuffer;
                do {
                    STRING s;

                    s.Length = s.MaximumLength = eainfo->EaNameLength;
                    s.Buffer = eainfo->EaName;

                    RtlUpperString(&s, &s);

                    ealen += ea_entry_size(eainfo->EaNameLength, eainfo->EaValueLength);

                    if (eainfo->NextEntryOffset == 0)
                        break;

                    eainfo = (FILE_FULL_EA_INFORMATION*)(((uint8_t*)eainfo) + eainfo->NextEntryOffset);
                } while (true);

                ea = ExAllocatePoolWithTag(pool_type, IrpSp->Parameters.Create.EaLength, ALLOC_TAG);
                if (!ea) {
                    ERR("out of memory\n");
                    return STATUS_INSUFFICIENT_RESOURCES;
                }

                RtlCopyMemory(ea, Irp->AssociatedIrp.SystemBuffer, IrpSp->Parameters.Create.EaLength);
            }

            // others with the file open might be reading its EAs, or overwriting it as well
            ExAcquireResourceExclusiveLite(fileref->fcb->Header.Resource, true);

            old_ea = fileref->fcb->ea_xattr.Buffer;

            if (ea || old_ea) {
                fileref->fcb->ea_xattr.Buffer = ea;
                fileref->fcb->ea_xattr.Length = fileref->fcb->ea_xattr.MaximumLength = ea ? (USHORT)IrpSp->Parameters.Create.EaLength : 0;
                fileref->fcb->ealen = ealen;
                fileref->fcb->ea_changed = true;
            }

            ExReleaseResourceLite(fileref->fcb->Header.Resource);

            if (old_ea)
                ExFreePool(old_ea);

            // Collect streams under dir_children_lock and copy their names under name_lock before
            // releasing the locks and deleting them, as another thread can concurrently create,
            // rename, or delete streams on this file while tree_lock is held shared.
            {
                typedef struct {
                    LIST_ENTRY list_entry;
                    file_ref* fr;
                    UNICODE_STRING name;
                } stream_del;

                LIST_ENTRY to_del;

                InitializeListHead(&to_del);

                ExAcquireResourceSharedLite(&fileref->fcb->nonpaged->dir_children_lock, true);

                le = fileref->fcb->dir_children_index.Flink;
                while (le != &fileref->fcb->dir_children_index) {
                    dir_child* dc = CONTAINING_RECORD(le, dir_child, list_entry_index);
                    stream_del* sd;

                    if (dc->index != 0)
                        break;

                    sd = ExAllocatePoolWithTag(PagedPool, sizeof(stream_del), ALLOC_TAG);
                    if (!sd) {
                        ExReleaseResourceLite(&fileref->fcb->nonpaged->dir_children_lock);
                        while (!IsListEmpty(&to_del)) {
                            stream_del* d = CONTAINING_RECORD(RemoveHeadList(&to_del), stream_del, list_entry);
                            if (d->fr)
                                free_fileref(d->fr);
                            if (d->name.Buffer)
                                ExFreePool(d->name.Buffer);
                            ExFreePool(d);
                        }
                        ERR("out of memory\n");
                        return STATUS_INSUFFICIENT_RESOURCES;
                    }

                    sd->fr = dc->fileref;
                    if (sd->fr)
                        increase_fileref_refcount(sd->fr);

                    sd->name.Length = sd->name.MaximumLength = 0;
                    sd->name.Buffer = NULL;

                    ExAcquireResourceSharedLite(&Vcb->name_lock, true);
                    if (dc->name.Length > 0) {
                        sd->name.Buffer = ExAllocatePoolWithTag(PagedPool, dc->name.Length, ALLOC_TAG);
                        if (sd->name.Buffer) {
                            RtlCopyMemory(sd->name.Buffer, dc->name.Buffer, dc->name.Length);
                            sd->name.Length = sd->name.MaximumLength = dc->name.Length;
                        }
                    }
                    ExReleaseResourceLite(&Vcb->name_lock);

                    if (dc->name.Length > 0 && !sd->name.Buffer) {
                        if (sd->fr)
                            free_fileref(sd->fr);
                        ExFreePool(sd);
                        ExReleaseResourceLite(&fileref->fcb->nonpaged->dir_children_lock);
                        while (!IsListEmpty(&to_del)) {
                            stream_del* d = CONTAINING_RECORD(RemoveHeadList(&to_del), stream_del, list_entry);
                            if (d->fr)
                                free_fileref(d->fr);
                            if (d->name.Buffer)
                                ExFreePool(d->name.Buffer);
                            ExFreePool(d);
                        }
                        ERR("out of memory\n");
                        return STATUS_INSUFFICIENT_RESOURCES;
                    }

                    InsertTailList(&to_del, &sd->list_entry);

                    le = le->Flink;
                }

                ExReleaseResourceLite(&fileref->fcb->nonpaged->dir_children_lock);

                Status = STATUS_SUCCESS;

                while (!IsListEmpty(&to_del)) {
                    stream_del* sd = CONTAINING_RECORD(RemoveHeadList(&to_del), stream_del, list_entry);
                    file_ref* fr2 = sd->fr;

                    if (NT_SUCCESS(Status)) {
                        if (!fr2) {
                            NTSTATUS Status2 = open_fileref_child(Vcb, fileref, &sd->name, true, true, true, PagedPool, &fr2, NULL);
                            if (!NT_SUCCESS(Status2)) {
                                WARN("open_fileref_child returned %08lx\n", Status2);
                                fr2 = NULL;
                            }
                        }

                        if (fr2) {
                            queue_notification_fcb(fileref, FILE_NOTIFY_CHANGE_STREAM_NAME, FILE_ACTION_REMOVED_STREAM, &sd->name);

                            Status = delete_fileref(fr2, NULL, NULL, rollback);

                            free_fileref(fr2);

                            if (!NT_SUCCESS(Status))
                                ERR("delete_fileref returned %08lx\n", Status);
                        }
                    } else if (fr2) {
                        free_fileref(fr2);
                    }

                    if (sd->name.Buffer)
                        ExFreePool(sd->name.Buffer);

                    ExFreePool(sd);
                }

                if (!NT_SUCCESS(Status))
                    return Status;
            }
        }

        KeQuerySystemTime(&time);
        win_time_to_unix(time, &now);

        filter = FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE;

        if (fileref->fcb->ads) {
            ExAcquireResourceExclusiveLite(fileref->parent->fcb->Header.Resource, true);
            fileref->parent->fcb->inode_item.mtime = now;
            fileref->parent->fcb->inode_item_changed = true;
            ExReleaseResourceLite(fileref->parent->fcb->Header.Resource);

            mark_fcb_dirty(fileref->parent->fcb);

            dc = get_dir_child(fileref);
            if (dc)
                queue_notification_fcb(fileref->parent, filter, FILE_ACTION_MODIFIED, &dc->name);
        } else {
            ExAcquireResourceExclusiveLite(fileref->fcb->Header.Resource, true);

            mark_fcb_dirty(fileref->fcb);

            oldatts = fileref->fcb->atts;
            dc = get_dir_child(fileref);

            defda = get_file_attributes(Vcb, fileref->fcb->subvol, fileref->fcb->inode, fileref->fcb->type,
                                        dc && dc->name.Length >= sizeof(WCHAR) && dc->name.Buffer[0] == '.', true, Irp);

            if (RequestedDisposition == FILE_SUPERSEDE)
                fileref->fcb->atts = 0;

            fileref->fcb->atts |= (IrpSp->Parameters.Create.FileAttributes & ~FILE_ATTRIBUTE_NORMAL) | FILE_ATTRIBUTE_ARCHIVE;

            if (fileref->fcb->atts != oldatts) {
                fileref->fcb->atts_changed = true;
                fileref->fcb->atts_deleted = fileref->fcb->atts == defda;
                filter |= FILE_NOTIFY_CHANGE_ATTRIBUTES;
            }

            fileref->fcb->inode_item.transid = Vcb->superblock.generation;
            fileref->fcb->inode_item.sequence++;
            fileref->fcb->inode_item.ctime = now;
            fileref->fcb->inode_item.mtime = now;
            fileref->fcb->inode_item_changed = true;

            ExReleaseResourceLite(fileref->fcb->Header.Resource);

            queue_notification_fcb(fileref, filter, FILE_ACTION_MODIFIED, NULL);
        }
    } else {
        if (options & FILE_NO_EA_KNOWLEDGE) {
            FILE_FULL_EA_INFORMATION* ffei;
            bool needed = false;

            ExAcquireResourceSharedLite(fileref->fcb->Header.Resource, true);

            ffei = fileref->fcb->ea_xattr.Length > 0 ? (FILE_FULL_EA_INFORMATION*)fileref->fcb->ea_xattr.Buffer : NULL;

            while (ffei) {
                if (ffei->Flags & FILE_NEED_EA) {
                    needed = true;
                    break;
                }

                if (ffei->NextEntryOffset == 0)
                    break;

                ffei = (FILE_FULL_EA_INFORMATION*)(((uint8_t*)ffei) + ffei->NextEntryOffset);
            }

            ExReleaseResourceLite(fileref->fcb->Header.Resource);

            if (needed) {
                WARN("returning STATUS_ACCESS_DENIED as no EA knowledge\n");
                return STATUS_ACCESS_DENIED;
            }
        }
    }

    FileObject->FsContext = fileref->fcb;

    ccb = ExAllocatePoolWithTag(NonPagedPool, sizeof(*ccb), ALLOC_TAG);
    if (!ccb) {
        ERR("out of memory\n");

        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(ccb, sizeof(*ccb));

    ccb->NodeType = BTRFS_NODE_TYPE_CCB;
    ccb->NodeSize = sizeof(*ccb);
    KeInitializeMutex(&ccb->query_dir_mutex, 0);
    ccb->disposition = RequestedDisposition;
    ccb->options = options;
    ccb->query_dir_offset = 0;
    ccb->query_dir_hash = 0;
    RtlInitUnicodeString(&ccb->query_string, NULL);
    ccb->has_wildcard = false;
    ccb->specific_file = false;
    ccb->access = granted_access;
    ccb->case_sensitive = IrpSp->Flags & SL_CASE_SENSITIVE;
    ccb->reserving = false;
    ccb->lxss = called_from_lxss();

    ccb->fileref = fileref;

    FileObject->FsContext2 = ccb;
    FileObject->SectionObjectPointer = &fileref->fcb->nonpaged->segment_object;

    switch (RequestedDisposition) {
        case FILE_SUPERSEDE:
            Irp->IoStatus.Information = FILE_SUPERSEDED;
            break;

        case FILE_OPEN:
        case FILE_OPEN_IF:
            Irp->IoStatus.Information = FILE_OPENED;
            break;

        case FILE_OVERWRITE:
        case FILE_OVERWRITE_IF:
            Irp->IoStatus.Information = FILE_OVERWRITTEN;
            break;
    }

    // Make sure paging files don't have any extents marked as being prealloc,
    // as this would mean we'd have to lock exclusively when writing.
    if (IrpSp->Flags & SL_OPEN_PAGING_FILE) {
        LIST_ENTRY* le;
        bool changed = false;

        ExAcquireResourceExclusiveLite(fileref->fcb->Header.Resource, true);

        le = fileref->fcb->extents.Flink;

        while (le != &fileref->fcb->extents) {
            extent* ext = CONTAINING_RECORD(le, extent, list_entry);

            if (ext->extent_data.type == BTRFS_FILE_EXTENT_PREALLOC) {
                ext->extent_data.type = BTRFS_FILE_EXTENT_REG;
                changed = true;
            }

            le = le->Flink;
        }

        ExReleaseResourceLite(fileref->fcb->Header.Resource);

        if (changed) {
            fileref->fcb->extents_changed = true;
            mark_fcb_dirty(fileref->fcb);
        }

        fileref->fcb->Header.Flags2 |= FSRTL_FLAG2_IS_PAGING_FILE;
    }

    InterlockedIncrement(&Vcb->open_files);

    return STATUS_SUCCESS;
}

// FILE_OPEN_REQUIRING_OPLOCK and FILE_RESERVE_OPFILTER make an open hold the oplock that the caller is about
// to request, so that nobody can get at the file in between. The open fails if there's a conflicting oplock.
static NTSTATUS reserve_oplock(PIRP Irp, file_ref* fileref) {
    NTSTATUS Status;
    fcb* fcb = fileref->fcb;
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);

    if (!(IrpSp->Parameters.Create.Options & (FILE_OPEN_REQUIRING_OPLOCK | FILE_RESERVE_OPFILTER)) || fcb->type == BTRFS_FT_DIR)
        return STATUS_SUCCESS;

    ExAcquireResourceExclusiveLite(fcb->Header.Resource, true);

    Status = FsRtlOplockFsctrl(fcb_oplock(fcb), Irp, fcb->open_count);
    fcb->Header.IsFastIoPossible = fast_io_possible(fcb);

    ExReleaseResourceLite(fcb->Header.Resource);

    return NT_SUCCESS(Status) ? STATUS_SUCCESS : Status;
}

// Called when the oplock's holder has acknowledged the break, or the open has been cancelled. This runs in
// the holder's thread, which might hold locks of ours, so all we do is wake up drv_create.
static void __stdcall oplock_complete(PVOID Context, PIRP Irp) {
    open_context* ctx = Context;

    ctx->Status = Irp->IoStatus.Status;
    KeSetEvent(&ctx->event, 0, false);
}

// Waits for the oplock's holder to acknowledge the break, which oplock_complete records in ctx. Called
// without holding any locks. If the thread is being terminated we cancel the request, which calls the
// completion routine immediately. CancelSynchronousIo uses a kernel APC and waits for it, so APCs have to be
// enabled. This doesn't work for reads and writes, as the filter manager disables APCs for those.
static void wait_for_answer(open_context* ctx, PIRP Irp) {
    FsRtlExitFileSystem();

    if (fFsRtlCancellableWaitForSingleObject && !NT_SUCCESS(fFsRtlCancellableWaitForSingleObject(&ctx->event, NULL, Irp)))
        IoCancelIrp(Irp);

    KeWaitForSingleObject(&ctx->event, Executive, KernelMode, false, NULL);

    FsRtlEnterFileSystem();

    IoGetCurrentIrpStackLocation(Irp)->Control &= ~SL_PENDING_RETURNED; // set by FsRtl, but the request carries on here
}

// Notifies the holder of an oplock on fcb about Irp, and waits for the acknowledgement. Called without
// holding any locks. If handle is true, this only asks those keeping the file open for later use to close it.
// On failure the request was cancelled before being acknowledged, and mustn't continue, as the holder might
// still have changes to write.
//
// We can't let FsRtl do the waiting. Once a level 1, batch or filter oplock is out of the way it continues
// without its own lock, and crashes if somebody has acquired another oplock in the meantime. If given a
// completion routine, it returns instead.
NTSTATUS wait_for_oplock(fcb* fcb, PIRP Irp, bool handle) {
    open_context ctx;
    NTSTATUS Status;

    do {
        KeInitializeEvent(&ctx.event, NotificationEvent, false);

        if (handle)
            Status = fFsRtlOplockBreakH(fcb_oplock(fcb), Irp, 0, &ctx, oplock_complete, NULL);
        else
            Status = FsRtlCheckOplock(fcb_oplock(fcb), Irp, &ctx, oplock_complete, NULL);

        if (Status != STATUS_PENDING)
            return Status;

        wait_for_answer(&ctx, Irp);
    } while (NT_SUCCESS(ctx.Status));

    return ctx.Status;
}

static bool is_link(fcb* fcb) {
    return fcb->type == BTRFS_FT_SYMLINK || fcb->atts & FILE_ATTRIBUTE_REPARSE_POINT;
}

// Returns STATUS_REPARSE so that Windows continues with the link's target, unless the link can't be read.
static NTSTATUS follow_link(fcb* fcb, UNICODE_STRING* fn, PIRP Irp) {
    REPARSE_DATA_BUFFER* data;
    NTSTATUS Status;

    /* How reparse points work from the point of view of the filesystem appears to
     * undocumented. When returning STATUS_REPARSE, MSDN encourages us to return
     * IO_REPARSE in Irp->IoStatus.Information, but that means we have to do our own
     * translation. If we instead return the reparse tag in Information, and store
     * a pointer to the reparse data buffer in Irp->Tail.Overlay.AuxiliaryBuffer,
     * IopSymlinkProcessReparse will do the translation for us. */

    ExAcquireResourceSharedLite(fcb->Header.Resource, true);
    Status = get_reparse_block(fcb, (uint8_t**)&data);
    ExReleaseResourceLite(fcb->Header.Resource);

    if (!NT_SUCCESS(Status)) {
        ERR("get_reparse_block returned %08lx\n", Status);
        return Status;
    }

    Irp->IoStatus.Information = data->ReparseTag;

    if (fn->Length >= sizeof(WCHAR) && fn->Buffer[(fn->Length / sizeof(WCHAR)) - 1] == '\\')
        data->Reserved = sizeof(WCHAR);

    Irp->Tail.Overlay.AuxiliaryBuffer = (void*)data;

    return STATUS_REPARSE;
}

// Whether the file or a parent directory will be deleted when its last handle is closed.
static bool is_delete_pending(file_ref* fileref) {
    for (file_ref* fr = fileref; fr; fr = fr->parent) {
        if (fr->delete_on_close)
            return true;
    }

    return false;
}

static NTSTATUS check_sharing(fcb* fcb, ACCESS_MASK access, USHORT share, PFILE_OBJECT FileObject) {
    // A program with the file mapped can still write to it after closing its handles.
    if (!(share & FILE_SHARE_WRITE) && access & (FILE_READ_DATA | FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_EXECUTE | DELETE) &&
        fcb->type != BTRFS_FT_DIR && MmDoesFileHaveUserWritableReferences(&fcb->nonpaged->segment_object))
        return STATUS_SHARING_VIOLATION;

    return IoCheckShareAccess(access, share, FileObject, &fcb->share_access, false);
}

// Returns the error for FILE_CREATE when the name already exists.
static NTSTATUS refuse_to_create(file_ref* fileref, UNICODE_STRING* fn, ULONG options, PIRP Irp) {
    NTSTATUS Status;

    // programs retry in this case, as the name is about to become available
    if (is_delete_pending(fileref))
        return STATUS_DELETE_PENDING;

    if (fileref->fcb->type == BTRFS_FT_DIR && options & FILE_NON_DIRECTORY_FILE)
        return STATUS_FILE_IS_A_DIRECTORY;

    if (!is_link(fileref->fcb) || options & FILE_OPEN_REPARSE_POINT)
        return STATUS_OBJECT_NAME_COLLISION;

    // create the new file at the link's target, if that doesn't exist yet
    Status = follow_link(fileref->fcb, fn, Irp);

    return Status == STATUS_REPARSE || out_of_resources(Status) ? Status : STATUS_OBJECT_NAME_COLLISION;
}

static NTSTATUS open_file2(device_extension* Vcb, ULONG RequestedDisposition, file_ref* fileref, ACCESS_MASK* granted_access,
                           PFILE_OBJECT FileObject, UNICODE_STRING* fn, ULONG options, PIRP Irp, LIST_ENTRY* rollback,
                           open_context* ctx) {
    NTSTATUS Status;
    file_ref* sf;
    bool readonly, underway = false, is_batch_oplock, is_handle_oplock = false;
    ACCESS_MASK shared; // what the others with the file open have to allow
    bool empties = RequestedDisposition == FILE_SUPERSEDE || RequestedDisposition == FILE_OVERWRITE || RequestedDisposition == FILE_OVERWRITE_IF;
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);

    if (empties) {
        if (fileref->fcb->type == BTRFS_FT_DIR || is_subvol_readonly(fileref->fcb->subvol, Irp)) {
            Status = STATUS_ACCESS_DENIED;
            goto end;
        }

        if (Vcb->readonly) {
            Status = STATUS_MEDIA_WRITE_PROTECTED;
            goto end;
        }

        // These options modify the file, whatever access was asked for.
        {
            ACCESS_STATE* as = IrpSp->Parameters.Create.SecurityContext->AccessState;
            file_ref* sd_fileref = (fileref->fcb->ads || fileref->fcb == Vcb->dummy_fcb) ? fileref->parent : fileref;
            ACCESS_MASK needed = RequestedDisposition == FILE_SUPERSEDE ? DELETE : FILE_WRITE_DATA | FILE_WRITE_EA | FILE_WRITE_ATTRIBUTES;
            ACCESS_MASK granted;
            bool allowed;

            SeLockSubjectContext(&as->SubjectSecurityContext);
            allowed = check_file_access(sd_fileref->fcb, sd_fileref->parent ? sd_fileref->parent->fcb : NULL,
                                        &as->SubjectSecurityContext, needed,
                                        options & FILE_OPEN_FOR_BACKUP_INTENT ? as->PreviouslyGrantedAccess : 0,
                                        IrpSp->Flags & SL_FORCE_ACCESS_CHECK ? UserMode : Irp->RequestorMode, &granted, &Status);
            SeUnlockSubjectContext(&as->SubjectSecurityContext);

            if (!allowed)
                goto end;
        }
    }

    if (IrpSp->Parameters.Create.SecurityContext->DesiredAccess != 0) {
        ACCESS_STATE* as = IrpSp->Parameters.Create.SecurityContext->AccessState;
        file_ref* sd_fileref = (fileref->fcb->ads || fileref->fcb == Vcb->dummy_fcb) ? fileref->parent : fileref;

        SeLockSubjectContext(&as->SubjectSecurityContext);

        if (!check_file_access(sd_fileref->fcb, sd_fileref->parent ? sd_fileref->parent->fcb : NULL,
                               &as->SubjectSecurityContext, IrpSp->Parameters.Create.SecurityContext->DesiredAccess,
                               options & FILE_OPEN_FOR_BACKUP_INTENT ? as->PreviouslyGrantedAccess : 0,
                               IrpSp->Flags & SL_FORCE_ACCESS_CHECK ? UserMode : Irp->RequestorMode, granted_access, &Status)) {
            SeUnlockSubjectContext(&as->SubjectSecurityContext);
            TRACE("access check failed, returning %08lx\n", Status);
            goto end;
        }

        SeUnlockSubjectContext(&IrpSp->Parameters.Create.SecurityContext->AccessState->SubjectSecurityContext);
    } else
        *granted_access = 0;

    TRACE("deleted = %s\n", fileref->deleted ? "true" : "false");

    if (is_delete_pending(fileref)) {
        TRACE("could not open as deletion pending\n");
        Status = STATUS_DELETE_PENDING;
        goto end;
    }

    readonly = (!fileref->fcb->ads && fileref->fcb->atts & FILE_ATTRIBUTE_READONLY && !(IrpSp->Flags & SL_IGNORE_READONLY_ATTRIBUTE)) ||
               (fileref->fcb->ads && fileref->parent->fcb->atts & FILE_ATTRIBUTE_READONLY && !(IrpSp->Flags & SL_IGNORE_READONLY_ATTRIBUTE)) ||
               is_subvol_readonly(fileref->fcb->subvol, Irp) || fileref->fcb == Vcb->dummy_fcb || Vcb->readonly;

    if (options & FILE_DELETE_ON_CLOSE && (fileref == Vcb->root_fileref || readonly || is_name_readonly(fileref, Irp))) {
        Status = STATUS_CANNOT_DELETE;
        goto end;
    }

    readonly |= fileref->fcb->inode_item.flags & ((uint64_t)BTRFS_INODE_RO_VERITY << 32);

    if (readonly) {
        ACCESS_MASK allowed;

        allowed = READ_CONTROL | SYNCHRONIZE | ACCESS_SYSTEM_SECURITY | FILE_READ_DATA |
                    FILE_READ_EA | FILE_READ_ATTRIBUTES | FILE_EXECUTE | FILE_LIST_DIRECTORY |
                    FILE_TRAVERSE;

        if (!Vcb->readonly && (fileref->fcb == Vcb->dummy_fcb || fileref->fcb->inode == BTRFS_FIRST_FREE_OBJECTID))
            allowed |= DELETE;

        if (fileref->fcb != Vcb->dummy_fcb && !is_subvol_readonly(fileref->fcb->subvol, Irp) && !Vcb->readonly) {
            allowed |= DELETE | WRITE_OWNER | WRITE_DAC | FILE_WRITE_EA | FILE_WRITE_ATTRIBUTES;

            if (!fileref->fcb->ads && fileref->fcb->type == BTRFS_FT_DIR)
                allowed |= FILE_ADD_SUBDIRECTORY | FILE_ADD_FILE | FILE_DELETE_CHILD;
        } else if (fileref->fcb->inode == BTRFS_FIRST_FREE_OBJECTID && is_subvol_readonly(fileref->fcb->subvol, Irp) && !Vcb->readonly) {
            // We allow a subvolume root to be opened read-write even if its readonly flag is set, so it can be cleared

            allowed |= FILE_WRITE_ATTRIBUTES;
        }

        if (IrpSp->Parameters.Create.SecurityContext->DesiredAccess & MAXIMUM_ALLOWED) {
            *granted_access &= allowed;
            IrpSp->Parameters.Create.SecurityContext->AccessState->PreviouslyGrantedAccess &= allowed;
        } else if (*granted_access & ~allowed) {
            Status = Vcb->readonly ? STATUS_MEDIA_WRITE_PROTECTED : STATUS_ACCESS_DENIED;
            goto end;
        }

        if (RequestedDisposition == FILE_OVERWRITE || RequestedDisposition == FILE_OVERWRITE_IF) {
            WARN("cannot overwrite readonly file\n");
            Status = STATUS_ACCESS_DENIED;
            goto end;
        }
    }

    if (is_link(fileref->fcb) && !(options & FILE_OPEN_REPARSE_POINT)) {
        Status = follow_link(fileref->fcb, fn, Irp);

        // the caller wants the link's target rather than the link itself
        if (Status == STATUS_REPARSE || out_of_resources(Status))
            goto end;

        Status = STATUS_SUCCESS;
    }

    if (fileref->fcb->type == BTRFS_FT_DIR && !fileref->fcb->ads) {
        if (options & FILE_NON_DIRECTORY_FILE) { // this includes opening a junction or directory symlink itself
            Status = STATUS_FILE_IS_A_DIRECTORY;
            goto end;
        }
    } else if (options & FILE_DIRECTORY_FILE) {
        TRACE("returning STATUS_NOT_A_DIRECTORY (type = %u)\n", fileref->fcb->type);
        Status = STATUS_NOT_A_DIRECTORY;
        goto end;
    }

    // Truncating the file is a write, whatever access was asked for.
    shared = *granted_access | (empties ? FILE_WRITE_DATA : 0);

    // From checking the share access and oplocks until this open is counted, nobody else may open the file
    // (by any of its names), acquire an oplock or close it.
    ExAcquireResourceExclusiveLite(fileref->fcb->Header.Resource, true);

    for (sf = fileref; sf; sf = sf->parent) {
        if (sf->delete_on_close || sf->deleted) {
            Status = STATUS_DELETE_PENDING;
            goto unlock;
        }
    }

    // Check batch and filter oplocks before the share access. IoCheckShareAccess records the share access in
    // the file object, and after that FsRtl doesn't break filter oplocks even if the file is being opened for
    // writing.
    is_batch_oplock = FsRtlCurrentBatchOplock(fcb_oplock(fileref->fcb));

    if (!is_batch_oplock) {
        Status = check_sharing(fileref->fcb, shared, IrpSp->Parameters.Create.ShareAccess, FileObject);

        if (Status == STATUS_SHARING_VIOLATION && fFsRtlCurrentOplockH && !(IrpSp->Parameters.Create.Options & FILE_COMPLETE_IF_OPLOCKED))
            is_handle_oplock = fFsRtlCurrentOplockH(fcb_oplock(fileref->fcb));

        if (!NT_SUCCESS(Status) && !is_handle_oplock) {
            TRACE("check_sharing failed, returning %08lx\n", Status);
            goto unlock;
        }
    }

    KeInitializeEvent(&ctx->event, NotificationEvent, false);

    if (is_handle_oplock) {
        Status = fFsRtlOplockBreakH(fcb_oplock(fileref->fcb), Irp, 0, ctx, oplock_complete, NULL);
    } else {
        PIO_SECURITY_CONTEXT sc = IrpSp->Parameters.Create.SecurityContext;
        ACCESS_MASK desired = sc->DesiredAccess;

        // FsRtl looks at the access asked for, but truncating the file is always a write.
        if (empties)
            sc->DesiredAccess |= FILE_WRITE_DATA;

        Status = FsRtlCheckOplock(fcb_oplock(fileref->fcb), Irp, ctx, oplock_complete, NULL);

        sc->DesiredAccess = desired;
    }

    if (Status == STATUS_PENDING) {
        ExReleaseResourceLite(fileref->fcb->Header.Resource);
        ctx->fileref = fileref; // keeps the reference
        return Status;
    }

    // FILE_COMPLETE_IF_OPLOCKED: don't wait for the oplock's holder, but let the caller know
    underway = Status == STATUS_OPLOCK_BREAK_IN_PROGRESS;

    if (!NT_SUCCESS(Status)) {
        WARN("%s returned %08lx\n", is_handle_oplock ? "FsRtlOplockBreakH" : "FsRtlCheckOplock", Status);
        goto unlock;
    }

    if (is_handle_oplock && underway) {
        Status = STATUS_SHARING_VIOLATION;
        goto unlock;
    }

    // needs the lock, as we also can't truncate a file while its cache is being purged
    if (empties && fileref->fcb->Header.FileSize.QuadPart > 0) {
        LARGE_INTEGER zero;

        zero.QuadPart = 0;
        if (!MmCanFileBeTruncated(&fileref->fcb->nonpaged->segment_object, &zero)) {
            Status = STATUS_USER_MAPPED_FILE;
            goto unlock;
        }
    }

    Status = check_sharing(fileref->fcb, shared, IrpSp->Parameters.Create.ShareAccess, FileObject);

    // once the file is open, use the access that was granted
    if (NT_SUCCESS(Status))
        Status = IoCheckShareAccess(*granted_access, IrpSp->Parameters.Create.ShareAccess, FileObject, &fileref->fcb->share_access, true);

    if (NT_SUCCESS(Status)) {
        InterlockedIncrement(&fileref->open_count);
        InterlockedIncrement(&fileref->fcb->open_count);
    } else {
        TRACE("IoCheckShareAccess failed, returning %08lx\n", Status);

        if (underway)
            Irp->IoStatus.Information = FILE_OPBATCH_BREAK_UNDERWAY;
    }

unlock:
    ExReleaseResourceLite(fileref->fcb->Header.Resource);

    if (!NT_SUCCESS(Status))
        goto end;

    Status = open_file3(Vcb, Irp, *granted_access, fileref, rollback);

    if (!NT_SUCCESS(Status)) {
        unshare_file(FileObject, fileref, ctx); // frees fileref
        return Status;
    }

    if (underway)
        return STATUS_OPLOCK_BREAK_IN_PROGRESS;

    Status = reserve_oplock(Irp, fileref);

    if (!NT_SUCCESS(Status)) {
        clear_rollback(rollback); // keep the changes to the file, whether or not it was overwritten
        undo_open(Vcb, FileObject, ctx); // frees fileref
    }

    return Status;

end:
    // STATUS_REPARSE counts as success, but nothing was opened, as Windows continues with the link's target
    if (!NT_SUCCESS(Status) || Status == STATUS_REPARSE)
        free_fileref(fileref);

    return Status;
}

// Converts a name on the disk to UTF-16. The caller has to free name->Buffer.
static NTSTATUS convert_name(PUNICODE_STRING name, char* utf8, uint16_t utf8len) {
    NTSTATUS Status;
    ULONG stringlen;

    Status = utf8_to_utf16(NULL, 0, &stringlen, utf8, utf8len);
    if (!NT_SUCCESS(Status)) {
        ERR("utf8_to_utf16 1 returned %08lx\n", Status);
        return Status;
    }

    if (stringlen == 0 || stringlen > UINT16_MAX) {
        ERR("invalid name\n");
        return STATUS_INTERNAL_ERROR;
    }

    name->Buffer = ExAllocatePoolWithTag(PagedPool, stringlen, ALLOC_TAG);
    if (!name->Buffer) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    name->Length = name->MaximumLength = (uint16_t)stringlen;

    Status = utf8_to_utf16(name->Buffer, stringlen, &stringlen, utf8, utf8len);
    if (!NT_SUCCESS(Status)) {
        ERR("utf8_to_utf16 2 returned %08lx\n", Status);
        ExFreePool(name->Buffer);
        name->Buffer = NULL;
    }

    return Status;
}

// Returns the fileref of an fcb that is new or has been moved, and so might not have its name in the tree.
static file_ref* find_dirty_fileref(device_extension* Vcb, fcb* fcb) {
    file_ref* found = NULL;
    LIST_ENTRY* le;

    ExAcquireResourceSharedLite(&Vcb->dirty_filerefs_lock, true);

    le = Vcb->dirty_filerefs.Flink;
    while (le != &Vcb->dirty_filerefs) {
        file_ref* fr = CONTAINING_RECORD(le, file_ref, list_entry_dirty);

        if (fr->fcb == fcb && !fr->deleted) { // moving a file leaves a deleted fileref behind
            increase_fileref_refcount(fr);
            found = fr;
            break;
        }

        le = le->Flink;
    }

    ExReleaseResourceLite(&Vcb->dirty_filerefs_lock);

    return found;
}

// Looks for the first of an inode's names in the tree, and the directory that it's in.
static NTSTATUS find_name_in_tree(device_extension* Vcb, root* subvol, uint64_t inode, PUNICODE_STRING name, uint64_t* parent, PIRP Irp) {
    struct btrfs_key searchkey;
    traverse_ptr tp, next_tp;
    NTSTATUS Status;

    searchkey.objectid = inode;
    searchkey.type = BTRFS_INODE_REF_KEY;
    searchkey.offset = 0;

    Status = find_item(Vcb, subvol, &tp, &searchkey, false, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("find_item returned %08lx\n", Status);
        return Status;
    }

    do {
        if (tp.item->key.objectid > inode || (tp.item->key.objectid == inode && tp.item->key.type > BTRFS_INODE_EXTREF_KEY))
            break;

        if (tp.item->key.objectid == inode && tp.item->key.type == BTRFS_INODE_REF_KEY) {
            struct btrfs_inode_ref* ir = (struct btrfs_inode_ref*)tp.item->data;

            if (tp.item->size < sizeof(struct btrfs_inode_ref) || tp.item->size < sizeof(struct btrfs_inode_ref) + ir->name_len) {
                ERR("INODE_REF was too short\n");
                return STATUS_INTERNAL_ERROR;
            }

            *parent = tp.item->key.offset;

            return convert_name(name, (char*)&ir[1], ir->name_len);
        } else if (tp.item->key.objectid == inode && tp.item->key.type == BTRFS_INODE_EXTREF_KEY) {
            struct btrfs_inode_extref* ier = (struct btrfs_inode_extref*)tp.item->data;

            if (tp.item->size < offsetof(struct btrfs_inode_extref, name) || tp.item->size < offsetof(struct btrfs_inode_extref, name) + ier->name_len) {
                ERR("INODE_EXTREF was too short\n");
                return STATUS_INTERNAL_ERROR;
            }

            *parent = ier->parent_objectid;

            return convert_name(name, (char*)ier->name, ier->name_len);
        }

        if (!find_next_item(Vcb, &tp, &next_tp, false, Irp))
            break;

        tp = next_tp;
    } while (true);

    WARN("trying to open inode with no references\n");

    return STATUS_INVALID_PARAMETER;
}

// Returns the name of a subvolume, and changes subvol and inode to the directory that it's in.
static NTSTATUS find_name_of_subvol(device_extension* Vcb, root** subvol, uint64_t* inode, PUNICODE_STRING name, PIRP Irp) {
    struct btrfs_key searchkey;
    traverse_ptr tp;
    NTSTATUS Status;

    searchkey.objectid = (*subvol)->id;
    searchkey.type = BTRFS_ROOT_BACKREF_KEY;
    searchkey.offset = 0xffffffffffffffff;

    Status = find_item(Vcb, Vcb->root_root, &tp, &searchkey, false, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("find_item returned %08lx\n", Status);
        return Status;
    }

    if (tp.item->key.objectid == searchkey.objectid && tp.item->key.type == searchkey.type) {
        struct btrfs_root_ref* rr = (struct btrfs_root_ref*)tp.item->data;
        LIST_ENTRY* le;

        if (tp.item->size < sizeof(struct btrfs_root_ref) || tp.item->size < sizeof(struct btrfs_root_ref) + rr->name_len) {
            ERR("(%I64x,%x,%I64x) was too short, %u bytes\n", tp.item->key.objectid, tp.item->key.type, tp.item->key.offset, tp.item->size);
            return STATUS_INTERNAL_ERROR;
        }

        le = Vcb->roots.Flink;
        while (le != &Vcb->roots) {
            root* r = CONTAINING_RECORD(le, root, list_entry);

            if (r->id == tp.item->key.offset) {
                *subvol = r;
                *inode = rr->dirid;

                return convert_name(name, (char*)&rr[1], rr->name_len);
            }

            le = le->Flink;
        }

        ERR("couldn't find subvol %I64x\n", tp.item->key.offset);

        return STATUS_INTERNAL_ERROR;
    }

    if (Vcb->options.no_root_dir || (*subvol)->id != BTRFS_FS_TREE_OBJECTID || Vcb->root_fileref->fcb->subvol == *subvol) {
        ERR("couldn't find parent for subvol %I64x\n", (*subvol)->id);
        return STATUS_INTERNAL_ERROR;
    }

    name->Buffer = ExAllocatePoolWithTag(PagedPool, sizeof(root_dir_utf16) - sizeof(WCHAR), ALLOC_TAG);
    if (!name->Buffer) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    name->Length = name->MaximumLength = sizeof(root_dir_utf16) - sizeof(WCHAR);
    RtlCopyMemory(name->Buffer, root_dir_utf16, name->Length);

    *subvol = Vcb->root_fileref->fcb->subvol;
    *inode = BTRFS_FIRST_FREE_OBJECTID;

    return STATUS_SUCCESS;
}

// Returns the fileref of an inode if it has one. Otherwise returns its name, and changes subvol and inode to
// the directory that it's in.
static NTSTATUS find_fileref_or_name(device_extension* Vcb, root** subvol, uint64_t* inode, PUNICODE_STRING name, file_ref** pfr, PIRP Irp) {
    NTSTATUS Status;
    uint64_t parent;
    fcb* fcb;

    *pfr = NULL;
    name->Buffer = NULL;

    Status = open_fcb(Vcb, *subvol, *inode, 0, NULL, true, NULL, &fcb, PagedPool, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("open_fcb returned %08lx\n", Status);
        return Status;
    }

    ExAcquireResourceSharedLite(fcb->Header.Resource, true);

    if (fcb->inode_item.nlink == 0 || fcb->deleted) {
        ExReleaseResourceLite(fcb->Header.Resource);
        Status = STATUS_OBJECT_NAME_NOT_FOUND;
        goto end;
    }

    if (fcb->fileref) {
        *pfr = fcb->fileref;
        increase_fileref_refcount(fcb->fileref);
        ExReleaseResourceLite(fcb->Header.Resource);
        goto end;
    }

    if (!IsListEmpty(&fcb->hardlinks)) {
        hardlink* hl = CONTAINING_RECORD(fcb->hardlinks.Flink, hardlink, list_entry);

        parent = hl->parent;

        name->Buffer = ExAllocatePoolWithTag(PagedPool, max(hl->name.Length, sizeof(WCHAR)), ALLOC_TAG);
        if (name->Buffer) {
            name->Length = name->MaximumLength = hl->name.Length;
            RtlCopyMemory(name->Buffer, hl->name.Buffer, name->Length);
        } else {
            ERR("out of memory\n");
            Status = STATUS_INSUFFICIENT_RESOURCES;
        }

        ExReleaseResourceLite(fcb->Header.Resource);
    } else {
        ExReleaseResourceLite(fcb->Header.Resource);

        *pfr = find_dirty_fileref(Vcb, fcb);
        if (*pfr)
            goto end;

        Status = find_name_in_tree(Vcb, *subvol, *inode, name, &parent, Irp);
    }

    if (!NT_SUCCESS(Status))
        goto end;

    if (parent == *inode) { // subvolume root
        ExFreePool(name->Buffer);
        name->Buffer = NULL;

        Status = find_name_of_subvol(Vcb, subvol, inode, name, Irp);
    } else
        *inode = parent;

end:
    free_fcb(fcb);

    return Status;
}

// There can be any number of directories above the inode, too many to call ourselves for each of them. So go
// up to the first one that is open, remembering the names, and then open them from there.
NTSTATUS open_fileref_by_inode(_Requires_exclusive_lock_held_(_Curr_->fcb_lock) device_extension* Vcb,
                               root* subvol, uint64_t inode, file_ref** pfr, PIRP Irp) {
    NTSTATUS Status;
    LIST_ENTRY names;
    unsigned int depth = 0;
    file_ref* fr = NULL;

    InitializeListHead(&names);

    while (!fr) {
        name_bit* nb;

        if (++depth > MAX_DIR_DEPTH) {
            ERR("inode %I64x of subvol %I64x is its own parent\n", inode, subvol->id);
            Status = STATUS_FILE_CORRUPT_ERROR;
            goto end;
        }

        nb = ExAllocateFromPagedLookasideList(&Vcb->name_bit_lookaside);
        if (!nb) {
            ERR("out of memory\n");
            Status = STATUS_INSUFFICIENT_RESOURCES;
            goto end;
        }

        Status = find_fileref_or_name(Vcb, &subvol, &inode, &nb->us, &fr, Irp);

        if (!NT_SUCCESS(Status) || fr) {
            ExFreeToPagedLookasideList(&Vcb->name_bit_lookaside, nb);

            if (!NT_SUCCESS(Status))
                goto end;
        } else
            InsertHeadList(&names, &nb->list_entry);
    }

    while (!IsListEmpty(&names)) {
        name_bit* nb = CONTAINING_RECORD(RemoveHeadList(&names), name_bit, list_entry);
        file_ref* child;

        Status = open_fileref_child(Vcb, fr, &nb->us, true, true, false, PagedPool, &child, Irp);

        free_fileref(fr);
        ExFreePool(nb->us.Buffer);
        ExFreeToPagedLookasideList(&Vcb->name_bit_lookaside, nb);

        if (!NT_SUCCESS(Status)) {
            ERR("open_fileref_child returned %08lx\n", Status);
            goto end;
        }

        fr = child;
    }

    *pfr = fr;

end:
    while (!IsListEmpty(&names)) {
        name_bit* nb = CONTAINING_RECORD(RemoveHeadList(&names), name_bit, list_entry);

        ExFreePool(nb->us.Buffer);
        ExFreeToPagedLookasideList(&Vcb->name_bit_lookaside, nb);
    }

    return Status;
}

static NTSTATUS open_file(PDEVICE_OBJECT DeviceObject, _Requires_lock_held_(_Curr_->tree_lock) device_extension* Vcb, PIRP Irp,
                          LIST_ENTRY* rollback, open_context* ctx) {
    PFILE_OBJECT FileObject = NULL;
    ULONG RequestedDisposition;
    ULONG options;
    NTSTATUS Status;
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    USHORT parsed;
    ULONG fn_offset = 0;
    file_ref *related, *fileref = NULL;
    POOL_TYPE pool_type = IrpSp->Flags & SL_OPEN_PAGING_FILE ? NonPagedPool : PagedPool;
    ACCESS_MASK granted_access;
    bool loaded_related = false;
    UNICODE_STRING fn;

    Irp->IoStatus.Information = 0;

    RequestedDisposition = ((IrpSp->Parameters.Create.Options >> 24) & 0xff);
    options = IrpSp->Parameters.Create.Options & FILE_VALID_OPTION_FLAGS;

    if (options & FILE_DIRECTORY_FILE && RequestedDisposition == FILE_SUPERSEDE) {
        WARN("error - supersede requested with FILE_DIRECTORY_FILE\n");
        return STATUS_INVALID_PARAMETER;
    }

    FileObject = IrpSp->FileObject;

    if (!FileObject) {
        ERR("FileObject was NULL\n");
        return STATUS_INVALID_PARAMETER;
    }

    if (FileObject->RelatedFileObject && FileObject->RelatedFileObject->FsContext2) {
        struct _ccb* relatedccb = FileObject->RelatedFileObject->FsContext2;

        related = relatedccb->fileref;
    } else
        related = NULL;

    debug_create_options(options);

    switch (RequestedDisposition) {
        case FILE_SUPERSEDE:
            TRACE("requested disposition: FILE_SUPERSEDE\n");
            break;

        case FILE_CREATE:
            TRACE("requested disposition: FILE_CREATE\n");
            break;

        case FILE_OPEN:
            TRACE("requested disposition: FILE_OPEN\n");
            break;

        case FILE_OPEN_IF:
            TRACE("requested disposition: FILE_OPEN_IF\n");
            break;

        case FILE_OVERWRITE:
            TRACE("requested disposition: FILE_OVERWRITE\n");
            break;

        case FILE_OVERWRITE_IF:
            TRACE("requested disposition: FILE_OVERWRITE_IF\n");
            break;

        default:
            ERR("unknown disposition: %lx\n", RequestedDisposition);
            Status = STATUS_NOT_IMPLEMENTED;
            goto exit;
    }

    fn = FileObject->FileName;

    TRACE("(%.*S)\n", (int)(fn.Length / sizeof(WCHAR)), fn.Buffer);
    TRACE("FileObject = %p\n", FileObject);

    if (Vcb->readonly && (RequestedDisposition == FILE_SUPERSEDE || RequestedDisposition == FILE_CREATE || RequestedDisposition == FILE_OVERWRITE)) {
        Status = STATUS_MEDIA_WRITE_PROTECTED;
        goto exit;
    }

    if (options & FILE_OPEN_BY_FILE_ID) {
        if (RequestedDisposition != FILE_OPEN) {
            WARN("FILE_OPEN_BY_FILE_ID not supported for anything other than FILE_OPEN\n");
            Status = STATUS_INVALID_PARAMETER;
            goto exit;
        }

        if (fn.Length == sizeof(uint64_t)) {
            uint64_t id, inode;
            root* subvol;

            RtlCopyMemory(&id, fn.Buffer, sizeof(uint64_t));
            inode = id & 0xffffffffff;

            // a volume handle has no fileref, but we don't need one if the ID says which subvolume it's for
            if (!related && (id >> 40 == 0 || inode == 0)) {
                WARN("short file ID %I64x given without a related fileref\n", id);
                Status = STATUS_INVALID_PARAMETER;
                goto exit;
            }

            subvol = related ? related->fcb->subvol : NULL;

            // the upper bits identify the subvolume (see make_file_id). If they're not set, use the subvolume
            // of the handle.
            if (id >> 40 != 0 && inode != 0) {
                LIST_ENTRY* le;

                subvol = NULL;

                le = Vcb->roots.Flink;
                while (le != &Vcb->roots) {
                    root* r = CONTAINING_RECORD(le, root, list_entry);

                    if ((r->id == BTRFS_FS_TREE_OBJECTID || (r->id >= 0x100 && r->id < 0x8000000000000000)) &&
                        (r->id & 0xffffff) == id >> 40 && (!subvol || (related && r == related->fcb->subvol)))
                        subvol = r;

                    le = le->Flink;
                }

                if (!subvol) {
                    Status = STATUS_OBJECT_NAME_NOT_FOUND;
                    goto loaded;
                }
            }

            if (inode == 0 && related->fcb == Vcb->root_fileref->fcb)
                inode = Vcb->root_fileref->fcb->inode;

            if (inode == 0) { // we use 0 to mean the parent of a subvolume
                fileref = related->parent;

                if (fileref) {
                    increase_fileref_refcount(fileref);
                    Status = STATUS_SUCCESS;
                } else
                    Status = STATUS_OBJECT_NAME_NOT_FOUND;
            } else
                Status = open_fileref_by_inode(Vcb, subvol, inode, &fileref, Irp);

            goto loaded;
        } else if (fn.Length == sizeof(FILE_ID_128)) {
            uint64_t inode, subvol_id;
            root* subvol = NULL;

            RtlCopyMemory(&inode, fn.Buffer, sizeof(uint64_t));
            RtlCopyMemory(&subvol_id, (uint8_t*)fn.Buffer + sizeof(uint64_t), sizeof(uint64_t));

            if (subvol_id == BTRFS_FS_TREE_OBJECTID || (subvol_id >= 0x100 && subvol_id < 0x8000000000000000)) {
                LIST_ENTRY* le = Vcb->roots.Flink;
                while (le != &Vcb->roots) {
                    root* r = CONTAINING_RECORD(le, root, list_entry);

                    if (r->id == subvol_id) {
                        subvol = r;
                        break;
                    }

                    le = le->Flink;
                }
            }

            if (!subvol) {
                WARN("subvol %I64x not found\n", subvol_id);
                Status = STATUS_OBJECT_NAME_NOT_FOUND;
            } else
                Status = open_fileref_by_inode(Vcb, subvol, inode, &fileref, Irp);

            goto loaded;
        } else {
            WARN("invalid ID size for FILE_OPEN_BY_FILE_ID\n");
            Status = STATUS_INVALID_PARAMETER;
            goto exit;
        }
    }

    if (related && fn.Length != 0 && fn.Buffer[0] == '\\') {
        Status = STATUS_INVALID_PARAMETER;
        goto exit;
    }

    if (!related && RequestedDisposition != FILE_OPEN && !(IrpSp->Flags & SL_OPEN_TARGET_DIRECTORY)) {
        ULONG fnoff;

        Status = open_fileref(Vcb, &related, &fn, NULL, true, &parsed, &fnoff,
                              pool_type, IrpSp->Flags & SL_CASE_SENSITIVE, Irp);

        if (Status == STATUS_OBJECT_NAME_NOT_FOUND)
            Status = STATUS_OBJECT_PATH_NOT_FOUND;
        else if (Status == STATUS_REPARSE)
            fileref = related;
        else if (NT_SUCCESS(Status)) {
            fnoff *= sizeof(WCHAR);
            fnoff += (related->dc ? related->dc->name.Length : 0) + sizeof(WCHAR);

            if (related->fcb->atts & FILE_ATTRIBUTE_REPARSE_POINT) {
                Status = STATUS_REPARSE;
                fileref = related;
                parsed = (USHORT)fnoff - sizeof(WCHAR);
            } else {
                fn.Buffer = &fn.Buffer[fnoff / sizeof(WCHAR)];
                fn.Length -= (USHORT)fnoff;

                Status = open_fileref(Vcb, &fileref, &fn, related, IrpSp->Flags & SL_OPEN_TARGET_DIRECTORY, &parsed, &fn_offset,
                                      pool_type, IrpSp->Flags & SL_CASE_SENSITIVE, Irp);

                loaded_related = true;
            }
        }
    } else {
        Status = open_fileref(Vcb, &fileref, &fn, related, IrpSp->Flags & SL_OPEN_TARGET_DIRECTORY, &parsed, &fn_offset,
                              pool_type, IrpSp->Flags & SL_CASE_SENSITIVE, Irp);
    }

loaded:
    if (Status == STATUS_REPARSE) {
        REPARSE_DATA_BUFFER* data;

        ExAcquireResourceSharedLite(fileref->fcb->Header.Resource, true);
        Status = get_reparse_block(fileref->fcb, (uint8_t**)&data);
        ExReleaseResourceLite(fileref->fcb->Header.Resource);

        if (!NT_SUCCESS(Status)) {
            ERR("get_reparse_block returned %08lx\n", Status);

            if (out_of_resources(Status)) { // the caller wants the link's target rather than the link itself
                free_fileref(fileref);
                goto exit;
            }

            Status = STATUS_SUCCESS;
        } else {
            Status = STATUS_REPARSE;
            RtlCopyMemory(&Irp->IoStatus.Information, data, sizeof(ULONG));

            data->Reserved = FileObject->FileName.Length - parsed;

            Irp->Tail.Overlay.AuxiliaryBuffer = (void*)data;

            free_fileref(fileref);

            goto exit;
        }
    }

    if (NT_SUCCESS(Status) && fileref->deleted) {
        free_fileref(fileref);
        fileref = NULL;
        Status = STATUS_OBJECT_NAME_NOT_FOUND;
    }

    if (NT_SUCCESS(Status)) {
        if (RequestedDisposition == FILE_CREATE) {
            Status = refuse_to_create(fileref, &fn, options, Irp);

            free_fileref(fileref);

            goto exit;
        }
    } else if (Status == STATUS_OBJECT_NAME_NOT_FOUND) {
        if (RequestedDisposition == FILE_OPEN || RequestedDisposition == FILE_OVERWRITE) {
            TRACE("file doesn't exist, returning STATUS_OBJECT_NAME_NOT_FOUND\n");
            goto exit;
        }
    } else if (Status == STATUS_OBJECT_PATH_NOT_FOUND || Status == STATUS_OBJECT_NAME_INVALID) {
        TRACE("open_fileref returned %08lx\n", Status);
        goto exit;
    } else {
        ERR("open_fileref returned %08lx\n", Status);
        goto exit;
    }

    if (NT_SUCCESS(Status)) { // file already exists
        Status = open_file2(Vcb, RequestedDisposition, fileref, &granted_access, FileObject, &fn,
                            options, Irp, rollback, ctx);
    } else {
        file_ref* existing_file = NULL;

        Status = file_create(Irp, Vcb, FileObject, related, loaded_related, &fn, RequestedDisposition, options, &existing_file, rollback, ctx);

        if (Status == STATUS_OBJECT_NAME_COLLISION && RequestedDisposition == FILE_CREATE)
            free_fileref(existing_file);
        else if (Status == STATUS_OBJECT_NAME_COLLISION) { // already exists
            fileref = existing_file;

            Status = open_file2(Vcb, RequestedDisposition, fileref, &granted_access, FileObject, &fn,
                                options, Irp, rollback, ctx);
        } else {
            if (NT_SUCCESS(Status)) {
                Status = reserve_oplock(Irp, ((struct _ccb*)FileObject->FsContext2)->fileref);

                if (!NT_SUCCESS(Status)) {
                    clear_rollback(rollback); // keep the new file
                    undo_open(Vcb, FileObject, ctx);
                }
            }

            Irp->IoStatus.Information = NT_SUCCESS(Status) ? FILE_CREATED : 0;
            granted_access = new_file_access(IrpSp->Parameters.Create.SecurityContext->DesiredAccess);
        }
    }

    if (NT_SUCCESS(Status) && !(options & FILE_NO_INTERMEDIATE_BUFFERING))
        FileObject->Flags |= FO_CACHE_SUPPORTED;

exit:
    if (loaded_related)
        free_fileref(related);

    if (Status == STATUS_SUCCESS || Status == STATUS_OPLOCK_BREAK_IN_PROGRESS) {
        NTSTATUS Status2;
        fcb* fcb2;

        IrpSp->Parameters.Create.SecurityContext->AccessState->PreviouslyGrantedAccess |= granted_access;
        IrpSp->Parameters.Create.SecurityContext->AccessState->RemainingDesiredAccess &= ~(granted_access | MAXIMUM_ALLOWED);

        if (!FileObject->Vpb)
            FileObject->Vpb = DeviceObject->Vpb;

        fcb2 = FileObject->FsContext;

        if (fcb2->ads) {
            struct _ccb* ccb2 = FileObject->FsContext2;

            fcb2 = ccb2->fileref->parent->fcb;
        }

        // We only need the checksums if the data is going to be accessed. Most opens are to read attributes,
        // or to rename or delete the file.
        Status2 = STATUS_SUCCESS;

        if (!fcb2->csum_loaded && (granted_access & (FILE_READ_DATA | FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_EXECUTE) ||
                                   Irp->RequestorMode == KernelMode || IsListEmpty(&fcb2->extents))) {
            ExAcquireResourceExclusiveLite(fcb2->Header.Resource, true);
            Status2 = fcb_load_csums(Vcb, fcb2, Irp);
            ExReleaseResourceLite(fcb2->Header.Resource);
        }

        if (!NT_SUCCESS(Status2)) {
            undo_open(Vcb, FileObject, ctx);
            Status = Status2;
        }
    } else if (Status != STATUS_REPARSE && Status != STATUS_OBJECT_NAME_NOT_FOUND && Status != STATUS_OBJECT_PATH_NOT_FOUND)
        TRACE("returning %08lx\n", Status);

    return Status;
}

static NTSTATUS verify_vcb(device_extension* Vcb, PIRP Irp) {
    NTSTATUS Status;
    LIST_ENTRY* le;
    bool need_verify = false, lost = false;

    ExAcquireResourceSharedLite(&Vcb->tree_lock, true);

    le = Vcb->devices.Flink;
    while (le != &Vcb->devices) {
        device* dev = CONTAINING_RECORD(le, device, list_entry);

        if (dev->devobj && dev->removable) {
            ULONG cc;
            IO_STATUS_BLOCK iosb;

            Status = dev_ioctl(dev->devobj, IOCTL_STORAGE_CHECK_VERIFY, NULL, 0, &cc, sizeof(ULONG), true, &iosb);

            if (IoIsErrorUserInduced(Status)) {
                ERR("IOCTL_STORAGE_CHECK_VERIFY returned %08lx (user-induced)\n", Status);
                need_verify = true;
            } else if (!NT_SUCCESS(Status)) {
                ERR("IOCTL_STORAGE_CHECK_VERIFY returned %08lx\n", Status);

                // the disk itself is gone, rather than just its medium
                if ((Status == STATUS_NO_SUCH_DEVICE || Status == STATUS_DEVICE_DOES_NOT_EXIST || Status == STATUS_DEVICE_REMOVED) &&
                    (Vcb->superblock.num_devices == 1 || !Vcb->options.allow_degraded))
                    lost = true;

                goto end;
            } else if (iosb.Information < sizeof(ULONG)) {
                ERR("iosb.Information was too short\n");
                Status = STATUS_INTERNAL_ERROR;
            } else if (cc != dev->change_count) {
                dev->devobj->Flags |= DO_VERIFY_VOLUME;
                need_verify = true;
            }
        }

        le = le->Flink;
    }

    Status = STATUS_SUCCESS;

end:
    ExReleaseResourceLite(&Vcb->tree_lock);

    if (lost) {
        volume_lost(Vcb); // might free Vcb
        return Status;
    }

    if (need_verify) {
        PDEVICE_OBJECT devobj;

        devobj = IoGetDeviceToVerify(Irp->Tail.Overlay.Thread);
        IoSetDeviceToVerify(Irp->Tail.Overlay.Thread, NULL);

        if (!devobj) {
            devobj = IoGetDeviceToVerify(PsGetCurrentThread());
            IoSetDeviceToVerify(PsGetCurrentThread(), NULL);
        }

        devobj = Vcb->Vpb ? Vcb->Vpb->RealDevice : NULL;

        if (devobj)
            Status = IoVerifyVolume(devobj, false);
        else
            Status = STATUS_VERIFY_REQUIRED;
    }

    return Status;
}

// Whether this user is allowed to read or write the volume's device, even if the handle was opened with less
// access. Administrators lock and dismount volumes through such handles (fsutil), and their privileges are
// disabled unless the program enables them.
static bool may_access_device(PDEVICE_OBJECT device, ACCESS_STATE* access_state, KPROCESSOR_MODE processor_mode) {
    NTSTATUS Status;
    PSECURITY_DESCRIPTOR sd = NULL;
    BOOLEAN allocated = false;
    ACCESS_MASK granted = 0;
    bool allowed = false;

    Status = ObGetObjectSecurity(device, &sd, &allocated);
    if (!NT_SUCCESS(Status)) {
        ERR("ObGetObjectSecurity returned %08lx\n", Status);
        return false;
    }

    if (sd) {
        allowed = SeAccessCheck(sd, &access_state->SubjectSecurityContext, false, MAXIMUM_ALLOWED, 0, NULL,
                                IoGetFileObjectGenericMapping(), processor_mode, &granted, &Status) &&
                  granted & (FILE_READ_DATA | FILE_WRITE_DATA);
    }

    ObReleaseObjectSecurity(sd, allocated);

    return allowed;
}

static bool has_manage_volume_privilege(ACCESS_STATE* access_state, KPROCESSOR_MODE processor_mode) {
    PRIVILEGE_SET privset;

    privset.PrivilegeCount = 1;
    privset.Control = PRIVILEGE_SET_ALL_NECESSARY;
    privset.Privilege[0].Luid = RtlConvertLongToLuid(SE_MANAGE_VOLUME_PRIVILEGE);
    privset.Privilege[0].Attributes = 0;

    return SePrivilegeCheck(&privset, &access_state->SubjectSecurityContext, processor_mode) ? true : false;
}

// Deletes a file whose deletion was left to an open that then failed. See unshare_file.
static void delete_abandoned(device_extension* Vcb, file_ref* fileref, PIRP Irp) {
    fcb* fcb = fileref->fcb;
    bool is_subvol = fileref->parent && fcb->subvol != fileref->parent->fcb->subvol; // needs tree_lock held exclusively

    ExAcquireResourceExclusiveLite(&Vcb->fileref_lock, true);

    if (fileref->open_count == 0 && !fileref->deleted && !is_subvol && fileref != Vcb->root_fileref &&
        (fcb->type != BTRFS_FT_DIR || fcb->inode_item.size == 0)) {
        LIST_ENTRY rollback;
        NTSTATUS Status;

        InitializeListHead(&rollback);

        if (fcb->ads)
            send_notification_fileref(fileref->parent, FILE_NOTIFY_CHANGE_FILE_NAME, FILE_ACTION_REMOVED, &fileref->dc->name);
        else
            send_notification_fileref(fileref, fcb->type == BTRFS_FT_DIR ? FILE_NOTIFY_CHANGE_DIR_NAME : FILE_NOTIFY_CHANGE_FILE_NAME, FILE_ACTION_REMOVED, NULL);

        Status = delete_fileref(fileref, NULL, Irp, &rollback);
        if (NT_SUCCESS(Status))
            clear_rollback(&rollback);
        else {
            ERR("delete_fileref returned %08lx\n", Status);
            do_rollback(Vcb, &rollback);
        }
    }

    ExReleaseResourceLite(&Vcb->fileref_lock);

    delete_unused_orphan(fileref, Irp);
    free_fileref(fileref);
}

// Programs that format, check or copy a whole volume rely on exclusive access if they've asked for it.
static NTSTATUS share_volume(device_extension* Vcb, PFILE_OBJECT FileObject, ACCESS_MASK access, USHORT share) {
    fcb* fcb = Vcb->volume_fcb;
    NTSTATUS Status = STATUS_SUCCESS;

    ExAcquireResourceSharedLite(&Vcb->tree_lock, true);
    ExAcquireResourceSharedLite(&Vcb->fileref_lock, true);
    ExAcquireResourceExclusiveLite(fcb->Header.Resource, true);

    if (Vcb->locked)
        Status = STATUS_ACCESS_DENIED;
    else if (!(share & (FILE_SHARE_READ | FILE_SHARE_WRITE)) && has_open_files(Vcb))
        Status = STATUS_SHARING_VIOLATION;
    else if (fcb->open_count > 0)
        Status = IoCheckShareAccess(access, share, FileObject, &fcb->share_access, true);
    else
        IoSetShareAccess(access, share, FileObject, &fcb->share_access);

    if (NT_SUCCESS(Status))
        InterlockedIncrement(&fcb->open_count);

    ExReleaseResourceLite(fcb->Header.Resource);
    ExReleaseResourceLite(&Vcb->fileref_lock);
    ExReleaseResourceLite(&Vcb->tree_lock);

    return Status;
}

// if so, we have to check the medium on every open. See verify_vcb.
static bool has_removable_device(device_extension* Vcb) {
    bool found = false;

    ExAcquireResourceSharedLite(&Vcb->tree_lock, true);

    for (LIST_ENTRY* le = Vcb->devices.Flink; le != &Vcb->devices && !found; le = le->Flink)
        found = CONTAINING_RECORD(le, device, list_entry)->removable;

    ExReleaseResourceLite(&Vcb->tree_lock);

    return found;
}

// Whether the file or a parent directory is about to be deleted.
static bool is_going_away(file_ref* fileref) {
    for (file_ref* fr = fileref; fr; fr = fr->parent) {
        if (fr->delete_on_close || fr->deleted)
            return true;
    }

    return is_delete_pending(fileref);
}

// Looks up a file for fast_io_query_open. STATUS_NOT_SUPPORTED means that it has to be opened normally.
static NTSTATUS query_by_name(device_extension* Vcb, PIRP Irp, FILE_NETWORK_OPEN_INFORMATION* info) {
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    PIO_SECURITY_CONTEXT security = IrpSp->Parameters.Create.SecurityContext;
    PFILE_OBJECT related_object = IrpSp->FileObject->RelatedFileObject;
    ccb* related_ccb = related_object ? related_object->FsContext2 : NULL;
    LONG length = sizeof(*info);
    ACCESS_MASK granted;
    file_ref* fileref;
    NTSTATUS Status;
    bool allowed;

    Status = open_fileref(Vcb, &fileref, &IrpSp->FileObject->FileName, related_ccb ? related_ccb->fileref : NULL, false, NULL, NULL,
                          PagedPool, IrpSp->Flags & SL_CASE_SENSITIVE, Irp);

    if (Status == STATUS_OBJECT_NAME_NOT_FOUND || Status == STATUS_OBJECT_PATH_NOT_FOUND)
        return Status;
    else if (Status != STATUS_SUCCESS) {
        if (Status == STATUS_REPARSE)
            free_fileref(fileref);

        return STATUS_NOT_SUPPORTED;
    }

    if (fileref->fcb->ads || fileref->fcb == Vcb->dummy_fcb || fileref->fcb->atts & FILE_ATTRIBUTE_REPARSE_POINT ||
        is_link(fileref->fcb) || is_going_away(fileref)) {
        free_fileref(fileref);
        return STATUS_NOT_SUPPORTED;
    }

    SeLockSubjectContext(&security->AccessState->SubjectSecurityContext);
    allowed = check_file_access(fileref->fcb, fileref->parent ? fileref->parent->fcb : NULL, &security->AccessState->SubjectSecurityContext,
                                security->DesiredAccess, 0, IrpSp->Flags & SL_FORCE_ACCESS_CHECK ? UserMode : Irp->RequestorMode,
                                &granted, &Status);
    SeUnlockSubjectContext(&security->AccessState->SubjectSecurityContext);

    if (allowed) {
        ExAcquireResourceSharedLite(fileref->fcb->Header.Resource, true);
        Status = fill_in_file_network_open_information(info, fileref->fcb, fileref, &length);
        ExReleaseResourceLite(fileref->fcb->Header.Resource);
    } else
        Status = STATUS_NOT_SUPPORTED; // a privilege might allow it

    free_fileref(fileref);

    return NT_SUCCESS(Status) ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED;
}

static bool can_query_by_name(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
    device_extension* Vcb = DeviceObject->DeviceExtension;
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    PFILE_OBJECT related;
    UNICODE_STRING* name;

    if (DeviceObject == master_devobj || !Vcb || Vcb->type != VCB_TYPE_FS || !IrpSp->FileObject)
        return false;

    related = IrpSp->FileObject->RelatedFileObject;
    name = &IrpSp->FileObject->FileName;

    if (related && (!related->FsContext || !related->FsContext2 || ((fcb*)related->FsContext)->Vcb != Vcb ||
                    !((ccb*)related->FsContext2)->fileref || name->Length < sizeof(WCHAR) || name->Buffer[0] == '\\'))
        return false;

    // the volume itself has no name
    if (name->Length < sizeof(WCHAR) || name->Length % sizeof(WCHAR) || name->Buffer[(name->Length / sizeof(WCHAR)) - 1] == '\\')
        return false;

    return IrpSp->Parameters.Create.Options >> 24 == FILE_OPEN &&
           !(IrpSp->Parameters.Create.Options & FILE_VALID_OPTION_FLAGS &
             ~(FILE_OPEN_REPARSE_POINT | FILE_SYNCHRONOUS_IO_ALERT | FILE_SYNCHRONOUS_IO_NONALERT)) &&
           !(IrpSp->Flags & ~(SL_CASE_SENSITIVE | SL_FORCE_ACCESS_CHECK)) &&
           !(IrpSp->Parameters.Create.SecurityContext->DesiredAccess & ~(FILE_READ_ATTRIBUTES | SYNCHRONIZE)) &&
           Vcb->Vpb->Flags & VPB_MOUNTED && !Vcb->removing && !Vcb->locked && !has_removable_device(Vcb) &&
           !ExIsResourceAcquiredExclusiveLite(&Vcb->tree_lock);
}

// Programs query a file's size and times by name more often than they open one. This avoids having to open
// and close it.
_Function_class_(FAST_IO_QUERY_OPEN)
BOOLEAN __stdcall fast_io_query_open(PIRP Irp, FILE_NETWORK_OPEN_INFORMATION* info, PDEVICE_OBJECT DeviceObject) {
    device_extension* Vcb;
    NTSTATUS Status;
    bool top_level;

    FsRtlEnterFileSystem();

    if (!can_query_by_name(DeviceObject, Irp)) {
        FsRtlExitFileSystem();
        return false;
    }

    Vcb = DeviceObject->DeviceExtension;
    top_level = is_top_level(Irp);

    ExAcquireResourceSharedLite(&Vcb->load_lock, true);
    ExAcquireResourceSharedLite(&Vcb->tree_lock, true);
    ExAcquireResourceSharedLite(&Vcb->fileref_lock, true);

    Status = query_by_name(Vcb, Irp, info);

    ExReleaseResourceLite(&Vcb->fileref_lock);
    ExReleaseResourceLite(&Vcb->tree_lock);
    ExReleaseResourceLite(&Vcb->load_lock);

    if (top_level)
        IoSetTopLevelIrp(NULL);

    FsRtlExitFileSystem();

    if (Status == STATUS_NOT_SUPPORTED)
        return false;

    Irp->IoStatus.Status = Status;
    Irp->IoStatus.Information = NT_SUCCESS(Status) ? sizeof(*info) : 0;

    return true;
}

_Dispatch_type_(IRP_MJ_CREATE)
_Function_class_(DRIVER_DISPATCH)
NTSTATUS __stdcall drv_create(IN PDEVICE_OBJECT DeviceObject, IN PIRP Irp) {
    NTSTATUS Status;
    PIO_STACK_LOCATION IrpSp;
    device_extension* Vcb = DeviceObject->DeviceExtension;
    bool top_level, locked = false;
    open_context ctx;
    unsigned int mapped_tries = 0;

    FsRtlEnterFileSystem();

    TRACE("create (flags = %lx)\n", Irp->Flags);

    top_level = is_top_level(Irp);

    /* return success if just called for FS device object */
    if (DeviceObject == master_devobj)  {
        TRACE("create called for FS device object\n");

        Irp->IoStatus.Information = FILE_OPENED;
        Status = STATUS_SUCCESS;

        goto exit;
    } else if (Vcb && Vcb->type == VCB_TYPE_VOLUME) {
        Status = vol_create(DeviceObject, Irp);
        goto exit;
    } else if (!Vcb || Vcb->type != VCB_TYPE_FS) {
        Status = STATUS_INVALID_PARAMETER;
        goto exit;
    }

again:
    if (!(Vcb->Vpb->Flags & VPB_MOUNTED)) {
        Status = STATUS_DEVICE_NOT_READY;
        goto exit;
    }

    if (Vcb->removing) {
        Status = STATUS_ACCESS_DENIED;
        goto exit;
    }

    Status = verify_vcb(Vcb, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("verify_vcb returned %08lx\n", Status);
        goto exit;
    }

    ExAcquireResourceSharedLite(&Vcb->load_lock, true);
    locked = true;

    IrpSp = IoGetCurrentIrpStackLocation(Irp);

    if (IrpSp->Flags != 0) {
        uint32_t flags = IrpSp->Flags;

        TRACE("flags:\n");

        if (flags & SL_CASE_SENSITIVE) {
            TRACE("SL_CASE_SENSITIVE\n");
            flags &= ~SL_CASE_SENSITIVE;
        }

        if (flags & SL_FORCE_ACCESS_CHECK) {
            TRACE("SL_FORCE_ACCESS_CHECK\n");
            flags &= ~SL_FORCE_ACCESS_CHECK;
        }

        if (flags & SL_OPEN_PAGING_FILE) {
            TRACE("SL_OPEN_PAGING_FILE\n");
            flags &= ~SL_OPEN_PAGING_FILE;
        }

        if (flags & SL_OPEN_TARGET_DIRECTORY) {
            TRACE("SL_OPEN_TARGET_DIRECTORY\n");
            flags &= ~SL_OPEN_TARGET_DIRECTORY;
        }

        if (flags & SL_STOP_ON_SYMLINK) {
            TRACE("SL_STOP_ON_SYMLINK\n");
            flags &= ~SL_STOP_ON_SYMLINK;
        }

        if (flags & SL_IGNORE_READONLY_ATTRIBUTE) {
            TRACE("SL_IGNORE_READONLY_ATTRIBUTE\n");
            flags &= ~SL_IGNORE_READONLY_ATTRIBUTE;
        }

        if (flags)
            WARN("unknown flags: %x\n", flags);
    } else {
        TRACE("flags: (none)\n");
    }

    if (!IrpSp->FileObject) {
        ERR("FileObject was NULL\n");
        Status = STATUS_INVALID_PARAMETER;
        goto exit;
    }

    if (IrpSp->FileObject->RelatedFileObject) {
        fcb* relatedfcb = IrpSp->FileObject->RelatedFileObject->FsContext;

        if (relatedfcb && relatedfcb->Vcb != Vcb) {
            WARN("RelatedFileObject was for different device\n");
            Status = STATUS_INVALID_PARAMETER;
            goto exit;
        }
    }

    // opening volume
    if (IrpSp->FileObject->FileName.Length == 0 && !IrpSp->FileObject->RelatedFileObject) {
        ULONG RequestedDisposition = ((IrpSp->Parameters.Create.Options >> 24) & 0xff);
        ULONG RequestedOptions = IrpSp->Parameters.Create.Options & FILE_VALID_OPTION_FLAGS;
#ifdef DEBUG_FCB_REFCOUNTS
        LONG rc;
#endif
        ccb* ccb;

        TRACE("open operation for volume\n");

        if (RequestedDisposition != FILE_OPEN && RequestedDisposition != FILE_OPEN_IF) {
            Status = STATUS_ACCESS_DENIED;
            goto exit;
        }

        if (RequestedOptions & FILE_DIRECTORY_FILE) {
            Status = STATUS_NOT_A_DIRECTORY;
            goto exit;
        }

        ccb = ExAllocatePoolWithTag(NonPagedPool, sizeof(*ccb), ALLOC_TAG);
        if (!ccb) {
            ERR("out of memory\n");
            Status = STATUS_INSUFFICIENT_RESOURCES;
            goto exit;
        }

        RtlZeroMemory(ccb, sizeof(*ccb));

        ccb->NodeType = BTRFS_NODE_TYPE_CCB;
        ccb->NodeSize = sizeof(*ccb);
        KeInitializeMutex(&ccb->query_dir_mutex, 0);
        ccb->disposition = RequestedDisposition;
        ccb->options = RequestedOptions;
        ccb->access = IrpSp->Parameters.Create.SecurityContext->AccessState->PreviouslyGrantedAccess;
        ccb->manage_volume_privilege = has_manage_volume_privilege(IrpSp->Parameters.Create.SecurityContext->AccessState,
                                                                   IrpSp->Flags & SL_FORCE_ACCESS_CHECK ? UserMode : Irp->RequestorMode);
        ccb->may_access_device = may_access_device(IrpSp->FileObject->DeviceObject, IrpSp->Parameters.Create.SecurityContext->AccessState,
                                                   IrpSp->Flags & SL_FORCE_ACCESS_CHECK ? UserMode : Irp->RequestorMode);
        ccb->reserving = false;
        ccb->lxss = called_from_lxss();

        Status = share_volume(Vcb, IrpSp->FileObject, ccb->access, IrpSp->Parameters.Create.ShareAccess);
        if (!NT_SUCCESS(Status)) {
            ExFreePool(ccb);
            goto exit;
        }

#ifdef DEBUG_FCB_REFCOUNTS
        rc = InterlockedIncrement(&Vcb->volume_fcb->refcount);
        WARN("fcb %p: refcount now %i (volume)\n", Vcb->volume_fcb, rc);
#else
        InterlockedIncrement(&Vcb->volume_fcb->refcount);
#endif
        IrpSp->FileObject->FsContext = Vcb->volume_fcb;
        IrpSp->FileObject->FsContext2 = ccb;

        IrpSp->FileObject->SectionObjectPointer = &Vcb->volume_fcb->nonpaged->segment_object;

        if (!IrpSp->FileObject->Vpb)
            IrpSp->FileObject->Vpb = DeviceObject->Vpb;

        InterlockedIncrement(&Vcb->open_files);

        Irp->IoStatus.Information = FILE_OPENED;
        Status = STATUS_SUCCESS;
    } else {
        LIST_ENTRY rollback;
        bool skip_lock;

        InitializeListHead(&rollback);

        TRACE("file name: %.*S\n", (int)(IrpSp->FileObject->FileName.Length / sizeof(WCHAR)), IrpSp->FileObject->FileName.Buffer);

        if (IrpSp->FileObject->RelatedFileObject)
            TRACE("related file = %p\n", IrpSp->FileObject->RelatedFileObject);

        // Don't lock again if we're being called from within CcCopyRead etc.
        skip_lock = ExIsResourceAcquiredExclusiveLite(&Vcb->tree_lock);

        if (!skip_lock)
            ExAcquireResourceSharedLite(&Vcb->tree_lock, true);

        ExAcquireResourceSharedLite(&Vcb->fileref_lock, true);

        // Windows leaves setting this to the filesystem. The cache manager and fast I/O check it.
        if (IrpSp->Parameters.Create.Options & FILE_WRITE_THROUGH)
            IrpSp->FileObject->Flags |= FO_WRITE_THROUGH;

        ctx.fileref = NULL;
        Status = open_file(DeviceObject, Vcb, Irp, &rollback, &ctx);

        if (!NT_SUCCESS(Status))
            do_rollback(Vcb, &rollback);
        else
            clear_rollback(&rollback);

        ExReleaseResourceLite(&Vcb->fileref_lock);

        if (ctx.fileref && Status != STATUS_PENDING)
            delete_abandoned(Vcb, ctx.fileref, Irp);

        if (!skip_lock)
            ExReleaseResourceLite(&Vcb->tree_lock);

        // A file can't be truncated while it's mapped. Virus scanners briefly map files after they've been
        // written, which isn't a good reason to refuse this, so retry.
        if (Status == STATUS_USER_MAPPED_FILE && !skip_lock && mapped_tries++ < 10) {
            LARGE_INTEGER delay;

            ExReleaseResourceLite(&Vcb->load_lock);
            locked = false;

            delay.QuadPart = -100000; // 10 ms
            KeDelayExecutionThread(KernelMode, false, &delay);

            goto again;
        }

        // Somebody has an oplock on the file. Once they've acknowledged the break, start the open again from
        // the beginning without holding any locks, as everything about the file might have changed.
        if (Status == STATUS_PENDING) {
            bool removing;

            InterlockedIncrement(&Vcb->open_files); // so that a close can't free the volume in the meantime
            ExReleaseResourceLite(&Vcb->load_lock);
            locked = false;

            wait_for_answer(&ctx, Irp);

            Irp->IoStatus.Information = 0;
            Status = ctx.Status;

            if (Vcb->Vpb->Flags & VPB_MOUNTED)
                free_fileref(ctx.fileref);

            removing = Vcb->removing;
            release_volume(Vcb);

            if (NT_SUCCESS(Status) && removing)
                Status = STATUS_ACCESS_DENIED;

            if (!NT_SUCCESS(Status))
                goto exit;

            goto again;
        }

        // if a write-through handle creates or truncates a file, that has to be on disk when the call returns
        if ((Status == STATUS_SUCCESS || Status == STATUS_OPLOCK_BREAK_IN_PROGRESS) && !skip_lock && top_level &&
            IrpSp->Parameters.Create.Options & FILE_WRITE_THROUGH && !(IrpSp->Flags & SL_OPEN_TARGET_DIRECTORY) && Irp->IoStatus.Information != FILE_OPENED)
            commit_for_flush(Vcb, NULL, Irp->IoStatus.Information == FILE_CREATED ? Flush_Names : Flush_Metadata, Irp);
    }

exit:
    Irp->IoStatus.Status = Status;
    IoCompleteRequest(Irp, NT_SUCCESS(Status) ? IO_DISK_INCREMENT : IO_NO_INCREMENT);

    if (locked)
        ExReleaseResourceLite(&Vcb->load_lock);

    TRACE("create returning %08lx\n", Status);

    if (top_level)
        IoSetTopLevelIrp(NULL);

    FsRtlExitFileSystem();

    return Status;
}
