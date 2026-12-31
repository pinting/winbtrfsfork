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

extern tFsRtlValidateReparsePointBuffer fFsRtlValidateReparsePointBuffer;
extern tCcGetFileObjectFromSectionPtrsRef fCcGetFileObjectFromSectionPtrsRef;
extern tObDereferenceObjectDeferDelete fObDereferenceObjectDeferDelete;

typedef struct {
    uint32_t unknown;
    char name[1];
} REPARSE_DATA_BUFFER_LX_SYMLINK;

NTSTATUS get_reparse_point(PFILE_OBJECT FileObject, void* buffer, DWORD buflen, ULONG_PTR* retlen) {
    USHORT subnamelen, printnamelen, i;
    ULONG stringlen;
    DWORD reqlen;
    REPARSE_DATA_BUFFER* rdb = buffer;
    fcb* fcb = FileObject->FsContext;
    ccb* ccb = FileObject->FsContext2;
    NTSTATUS Status;

    TRACE("(%p, %p, %lx, %p)\n", FileObject, buffer, buflen, retlen);

    if (!ccb)
        return STATUS_INVALID_PARAMETER;

    if (fcb->ads) // belongs to the file, as in set_reparse_point
        fcb = ccb->fileref->parent->fcb;

    ExAcquireResourceSharedLite(&fcb->Vcb->tree_lock, true);
    ExAcquireResourceSharedLite(fcb->Header.Resource, true);

    if (fcb->type == BTRFS_FT_SYMLINK) {
        if (ccb->lxss) {
            reqlen = offsetof(REPARSE_DATA_BUFFER, GenericReparseBuffer.DataBuffer) + sizeof(uint32_t);

            if (buflen < reqlen) {
                Status = STATUS_BUFFER_OVERFLOW;
                goto end;
            }

            rdb->ReparseTag = IO_REPARSE_TAG_LX_SYMLINK;
            rdb->ReparseDataLength = offsetof(REPARSE_DATA_BUFFER, GenericReparseBuffer.DataBuffer) + sizeof(uint32_t);
            rdb->Reserved = 0;

            *((uint32_t*)rdb->GenericReparseBuffer.DataBuffer) = 1;

            *retlen = reqlen;
        } else {
            char* data;

            if (fcb->inode_item.size == 0 || fcb->inode_item.size > 0xffff) {
                Status = STATUS_INVALID_PARAMETER;
                goto end;
            }

            data = ExAllocatePoolWithTag(PagedPool, (ULONG)fcb->inode_item.size, ALLOC_TAG);
            if (!data) {
                ERR("out of memory\n");
                Status = STATUS_INSUFFICIENT_RESOURCES;
                goto end;
            }

            TRACE("data = %p, size = %I64x\n", data, fcb->inode_item.size);
            Status = read_file(fcb, (uint8_t*)data, 0, fcb->inode_item.size, NULL, NULL);

            if (!NT_SUCCESS(Status)) {
                ERR("read_file returned %08lx\n", Status);
                ExFreePool(data);
                goto end;
            }

            Status = utf8_to_utf16(NULL, 0, &stringlen, data, (ULONG)fcb->inode_item.size);
            if (!NT_SUCCESS(Status)) {
                ERR("utf8_to_utf16 1 returned %08lx\n", Status);
                ExFreePool(data);
                goto end;
            }

            if (stringlen > MAX_LINK_LENGTH) {
                ERR("inode %I64x: target of symlink is too long\n", fcb->inode);
                ExFreePool(data);
                Status = STATUS_INVALID_PARAMETER;
                goto end;
            }

            subnamelen = (uint16_t)stringlen;
            printnamelen = (uint16_t)stringlen;

            reqlen = offsetof(REPARSE_DATA_BUFFER, SymbolicLinkReparseBuffer.PathBuffer) + subnamelen + printnamelen;

            if (buflen >= offsetof(REPARSE_DATA_BUFFER, ReparseDataLength))
                rdb->ReparseTag = IO_REPARSE_TAG_SYMLINK;

            if (buflen >= offsetof(REPARSE_DATA_BUFFER, Reserved))
                rdb->ReparseDataLength = (USHORT)(reqlen - offsetof(REPARSE_DATA_BUFFER, SymbolicLinkReparseBuffer));

            if (buflen >= offsetof(REPARSE_DATA_BUFFER, SymbolicLinkReparseBuffer.SubstituteNameOffset))
                rdb->Reserved = 0;

            if (buflen < reqlen) {
                ExFreePool(data);
                Status = STATUS_BUFFER_OVERFLOW;
                *retlen = min(buflen, offsetof(REPARSE_DATA_BUFFER, SymbolicLinkReparseBuffer.SubstituteNameOffset));
                goto end;
            }

            rdb->SymbolicLinkReparseBuffer.SubstituteNameOffset = 0;
            rdb->SymbolicLinkReparseBuffer.SubstituteNameLength = subnamelen;
            rdb->SymbolicLinkReparseBuffer.PrintNameOffset = subnamelen;
            rdb->SymbolicLinkReparseBuffer.PrintNameLength = printnamelen;
            rdb->SymbolicLinkReparseBuffer.Flags = SYMLINK_FLAG_RELATIVE;

            Status = utf8_to_utf16(&rdb->SymbolicLinkReparseBuffer.PathBuffer[rdb->SymbolicLinkReparseBuffer.SubstituteNameOffset / sizeof(WCHAR)],
                                       stringlen, &stringlen, data, (ULONG)fcb->inode_item.size);

            if (!NT_SUCCESS(Status)) {
                ERR("utf8_to_utf16 2 returned %08lx\n", Status);
                ExFreePool(data);
                goto end;
            }

            for (i = 0; i < stringlen / sizeof(WCHAR); i++) {
                if (rdb->SymbolicLinkReparseBuffer.PathBuffer[(rdb->SymbolicLinkReparseBuffer.SubstituteNameOffset / sizeof(WCHAR)) + i] == '/')
                    rdb->SymbolicLinkReparseBuffer.PathBuffer[(rdb->SymbolicLinkReparseBuffer.SubstituteNameOffset / sizeof(WCHAR)) + i] = '\\';
            }

            RtlCopyMemory(&rdb->SymbolicLinkReparseBuffer.PathBuffer[rdb->SymbolicLinkReparseBuffer.PrintNameOffset / sizeof(WCHAR)],
                        &rdb->SymbolicLinkReparseBuffer.PathBuffer[rdb->SymbolicLinkReparseBuffer.SubstituteNameOffset / sizeof(WCHAR)],
                        rdb->SymbolicLinkReparseBuffer.SubstituteNameLength);

            *retlen = reqlen;

            ExFreePool(data);
        }

        Status = STATUS_SUCCESS;
    } else if (fcb->atts & FILE_ATTRIBUTE_REPARSE_POINT) {
        if (reparse_point_is_data(fcb)) {
            ULONG len = 0;

            Status = read_file(fcb, buffer, 0, buflen, &len, NULL);

            if (!NT_SUCCESS(Status)) {
                ERR("read_file returned %08lx\n", Status);
            } else if (len < fcb->inode_item.size)
                Status = STATUS_BUFFER_OVERFLOW;

            *retlen = len;
        } else if (fcb->type == BTRFS_FT_DIR || fcb->type == BTRFS_FT_REG_FILE) {
            if (!fcb->reparse_xattr.Buffer || fcb->reparse_xattr.Length < sizeof(ULONG)) {
                Status = STATUS_NOT_A_REPARSE_POINT;
                goto end;
            }

            if (buflen > 0) {
                *retlen = min(buflen, fcb->reparse_xattr.Length);
                RtlCopyMemory(buffer, fcb->reparse_xattr.Buffer, *retlen);
            } else
                *retlen = 0;

            Status = *retlen == fcb->reparse_xattr.Length ? STATUS_SUCCESS : STATUS_BUFFER_OVERFLOW;
        } else
            Status = STATUS_NOT_A_REPARSE_POINT;
    } else {
        Status = STATUS_NOT_A_REPARSE_POINT;
    }

end:
    ExReleaseResourceLite(fcb->Header.Resource);
    ExReleaseResourceLite(&fcb->Vcb->tree_lock);

    return Status;
}

// The data of a symlink in Btrfs is its target. Linux keeps this in a single inline extent, and doesn't allow
// writing to it. NTFS allows writing to a symlink reparse point and changing its size. So before doing that,
// convert it to a regular file containing the target as text, the same as if its reparse point had been
// deleted. The caller holds the locks needed to change the inode.
void symlink_to_file(fcb* fcb, file_ref* fileref, ccb* ccb) {
    LARGE_INTEGER time;
    struct btrfs_timespec now;

    KeQuerySystemTime(&time);
    win_time_to_unix(time, &now);

    fcb->type = BTRFS_FT_REG_FILE;
    fcb->inode_item.mode &= ~__S_IFLNK;
    fcb->inode_item.mode |= __S_IFREG;
    fcb->inode_item.generation = fcb->Vcb->superblock.generation; // so we don't confuse btrfs send on Linux
    fcb->inode_item.transid = fcb->Vcb->superblock.generation;
    fcb->inode_item.sequence++;

    if (!ccb || !ccb->user_set_change_time)
        fcb->inode_item.ctime = now;

    if (!ccb || !ccb->user_set_write_time)
        fcb->inode_item.mtime = now;

    fcb->atts &= ~FILE_ATTRIBUTE_REPARSE_POINT;

    if (fileref) {
        if (fileref->dc)
            fileref->dc->type = fcb->type;

        mark_fileref_dirty(fileref);
    }

    fcb->inode_item_changed = true;
    mark_fcb_dirty(fcb);

    fcb->subvol->root_item.ctransid = fcb->Vcb->superblock.generation;
    fcb->subvol->root_item.ctime = now;
}

// Writes the uncompressed data of an empty file. Used for the target of a symlink.
static NTSTATUS write_small_data(fcb* fcb, PIRP Irp, const void* buf, ULONG length, LIST_ENTRY* rollback) {
    NTSTATUS Status;
    bool make_inline = length <= fcb->Vcb->options.max_inline;
    ULONG header = make_inline ? offsetof(struct btrfs_file_extent_item, disk_bytenr) : 0;
    ULONG alloc = header + (make_inline ? length : (ULONG)sector_align(length, fcb->Vcb->superblock.sectorsize));
    uint8_t* data;

    if (length == 0)
        return STATUS_SUCCESS;

    data = alloc_patiently(PagedPool, alloc);
    if (!data) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(data, alloc);
    RtlCopyMemory(data + header, buf, length);

    if (make_inline) {
        struct btrfs_file_extent_item* ed = (struct btrfs_file_extent_item*)data;

        ed->generation = fcb->Vcb->superblock.generation;
        ed->ram_bytes = length;
        ed->compression = BTRFS_COMPRESS_NONE;
        ed->type = BTRFS_FILE_EXTENT_INLINE;

        Status = add_extent_to_fcb(fcb, 0, ed, (uint16_t)alloc, false, NULL, rollback);
        if (NT_SUCCESS(Status))
            fcb->inode_item.nbytes += length;
    } else {
        Status = reserve_data_space(fcb, 0, alloc, true); // make sure that we don't use space reserved for cached data
        if (NT_SUCCESS(Status)) {
            Status = do_write_file(fcb, 0, alloc, data, Irp, false, 0, rollback);
            release_data_space(fcb, 0, alloc);
        }
    }

    ExFreePool(data);

    return Status;
}

// Replaces the file's data with that of the reparse point. The handle might be for a stream of the file. If
// this fails the file is unchanged, and we only undo what was done here, as the caller's rollback list might
// include creating the file itself. Called with tree_lock and the file's lock held.
static NTSTATUS replace_data(fcb* fcb, PIRP Irp, const void* buf, ULONG length, LIST_ENTRY* rollback) {
    NTSTATUS Status;
    LARGE_INTEGER allocation_size = fcb->Header.AllocationSize, file_size = fcb->Header.FileSize,
        valid_data_length = fcb->Header.ValidDataLength;
    uint64_t size = fcb->inode_item.size;
    LIST_ENTRY own;
    PFILE_OBJECT cached = NULL;

    // write out cached data first, as the file keeps it if we fail
    if (fcb->nonpaged->segment_object.DataSectionObject) {
        IO_STATUS_BLOCK iosb;

        ExAcquireResourceExclusiveLite(fcb->Header.PagingIoResource, true);

        CcFlushCache(&fcb->nonpaged->segment_object, NULL, 0, &iosb);

        if (NT_SUCCESS(iosb.Status))
            CcPurgeCacheSection(&fcb->nonpaged->segment_object, NULL, 0, false);

        ExReleaseResourceLite(fcb->Header.PagingIoResource);

        if (!NT_SUCCESS(iosb.Status)) {
            ERR("CcFlushCache returned %08lx\n", iosb.Status);
            return iosb.Status;
        }
    }

    InitializeListHead(&own);

    Status = truncate_file(fcb, 0, Irp, &own);
    if (!NT_SUCCESS(Status))
        ERR("truncate_file returned %08lx\n", Status);
    else {
        Status = write_small_data(fcb, Irp, buf, length, &own);
        if (!NT_SUCCESS(Status))
            ERR("write_small_data returned %08lx\n", Status);
    }

    fcb->extents_changed = true;
    fcb->inode_item_changed = true;
    mark_fcb_dirty(fcb);

    if (!NT_SUCCESS(Status)) {
        do_rollback(fcb->Vcb, &own);

        fcb->inode_item.size = size;
        fcb->Header.AllocationSize = allocation_size;
        fcb->Header.FileSize = file_size;
        fcb->Header.ValidDataLength = valid_data_length;

        return Status;
    }

    fcb->inode_item.size = length;
    fcb->Header.AllocationSize.QuadPart = sector_align(length, fcb->Vcb->superblock.sectorsize);
    fcb->Header.FileSize.QuadPart = fcb->Header.ValidDataLength.QuadPart = length;

    if (!IsListEmpty(&own)) { // add these to the end of the caller's list
        own.Flink->Blink = rollback->Blink;
        rollback->Blink->Flink = own.Flink;
        own.Blink->Flink = rollback;
        rollback->Blink = own.Blink;
    }

    if (fCcGetFileObjectFromSectionPtrsRef && fObDereferenceObjectDeferDelete)
        cached = fCcGetFileObjectFromSectionPtrsRef(&fcb->nonpaged->segment_object);

    if (cached) {
        CC_FILE_SIZES ccfs;

        ccfs.AllocationSize = fcb->Header.AllocationSize;
        ccfs.FileSize = fcb->Header.FileSize;
        ccfs.ValidDataLength = fcb->Header.ValidDataLength;

        InterlockedIncrement(&fcb->cache_writes); // might zero the rest of the last page

        try {
            CcSetFileSizes(cached, &ccfs);
        } except (EXCEPTION_EXECUTE_HANDLER) {
            ERR("CcSetFileSizes threw exception %08lx\n", GetExceptionCode());
        }

        fObDereferenceObjectDeferDelete(cached); // we're holding locks, so don't let the last close happen here
    }

    return STATUS_SUCCESS;
}

static NTSTATUS set_symlink(PIRP Irp, file_ref* fileref, fcb* fcb, ccb* ccb, REPARSE_DATA_BUFFER* rdb, ULONG buflen, LIST_ENTRY* rollback) {
    NTSTATUS Status;
    ANSI_STRING target;
    bool target_alloc = false;
    LARGE_INTEGER time;
    struct btrfs_timespec now;

    if (rdb->ReparseTag == IO_REPARSE_TAG_SYMLINK) {
        UNICODE_STRING subname;
        ULONG minlen, len;

        minlen = offsetof(REPARSE_DATA_BUFFER, SymbolicLinkReparseBuffer.PathBuffer) + sizeof(WCHAR);
        if (buflen < minlen) {
            WARN("buffer was less than minimum length (%lu < %lu)\n", buflen, minlen);
            return STATUS_INVALID_PARAMETER;
        }

        if (rdb->SymbolicLinkReparseBuffer.SubstituteNameLength < sizeof(WCHAR)) {
            WARN("rdb->SymbolicLinkReparseBuffer.SubstituteNameLength was too short\n");
            return STATUS_INVALID_PARAMETER;
        }

        subname.Buffer = &rdb->SymbolicLinkReparseBuffer.PathBuffer[rdb->SymbolicLinkReparseBuffer.SubstituteNameOffset / sizeof(WCHAR)];
        subname.MaximumLength = subname.Length = rdb->SymbolicLinkReparseBuffer.SubstituteNameLength;

        TRACE("substitute name = %.*S\n", (int)(subname.Length / sizeof(WCHAR)), subname.Buffer);

        Status = utf16_to_utf8(NULL, 0, &len, subname.Buffer, subname.Length);
        if (!NT_SUCCESS(Status)) {
            ERR("utf16_to_utf8 1 failed with error %08lx\n", Status);
            return Status;
        }

        target.MaximumLength = target.Length = (USHORT)len;
        target.Buffer = ExAllocatePoolWithTag(PagedPool, target.MaximumLength, ALLOC_TAG);
        if (!target.Buffer) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        target_alloc = true;

        Status = utf16_to_utf8(target.Buffer, target.Length, &len, subname.Buffer, subname.Length);
        if (!NT_SUCCESS(Status)) {
            ERR("utf16_to_utf8 2 failed with error %08lx\n", Status);
            ExFreePool(target.Buffer);
            return Status;
        }

        for (USHORT i = 0; i < target.Length; i++) {
            if (target.Buffer[i] == '\\')
                target.Buffer[i] = '/';
        }
    } else if (rdb->ReparseTag == IO_REPARSE_TAG_LX_SYMLINK) {
        REPARSE_DATA_BUFFER_LX_SYMLINK* buf;

        if (buflen < offsetof(REPARSE_DATA_BUFFER, GenericReparseBuffer.DataBuffer) + rdb->ReparseDataLength) {
            WARN("buffer was less than expected length (%lu < %lu)\n", buflen,
                 (unsigned long)(offsetof(REPARSE_DATA_BUFFER, GenericReparseBuffer.DataBuffer) + rdb->ReparseDataLength));
            return STATUS_INVALID_PARAMETER;
        }

        buf = (REPARSE_DATA_BUFFER_LX_SYMLINK*)rdb->GenericReparseBuffer.DataBuffer;

        // an empty target isn't valid either, get_reparse_point and Linux both refuse it
        if (rdb->ReparseDataLength <= offsetof(REPARSE_DATA_BUFFER_LX_SYMLINK, name)) {
            WARN("reparse data was too short (%u <= %lu)\n", rdb->ReparseDataLength,
                 (unsigned long)(offsetof(REPARSE_DATA_BUFFER_LX_SYMLINK, name)));
            return STATUS_INVALID_PARAMETER;
        }

        target.Buffer = buf->name;
        target.Length = target.MaximumLength = rdb->ReparseDataLength - offsetof(REPARSE_DATA_BUFFER_LX_SYMLINK, name);
    } else {
        ERR("unexpected reparse tag %08lx\n", rdb->ReparseTag);
        return STATUS_INTERNAL_ERROR;
    }

    Status = replace_data(fcb, Irp, target.Buffer, target.Length, rollback);

    if (target_alloc)
        ExFreePool(target.Buffer);

    if (!NT_SUCCESS(Status)) // it stays a regular file
        return Status;

    fcb->type = BTRFS_FT_SYMLINK;
    fcb->inode_item.mode &= ~__S_IFMT;
    fcb->inode_item.mode |= __S_IFLNK;
    fcb->inode_item.generation = fcb->Vcb->superblock.generation; // so we don't confuse btrfs send on Linux

    if (fileref && fileref->dc)
        fileref->dc->type = fcb->type;

    KeQuerySystemTime(&time);
    win_time_to_unix(time, &now);

    fcb->inode_item.transid = fcb->Vcb->superblock.generation;
    fcb->inode_item.sequence++;

    if (!ccb || !ccb->user_set_change_time)
        fcb->inode_item.ctime = now;

    if (!ccb || !ccb->user_set_write_time)
        fcb->inode_item.mtime = now;

    fcb->subvol->root_item.ctransid = fcb->Vcb->superblock.generation;
    fcb->subvol->root_item.ctime = now;

    fcb->inode_item_changed = true;
    mark_fcb_dirty(fcb);

    if (fileref)
        mark_fileref_dirty(fileref);

    return Status;
}

// A reparse point belongs to whoever defined its tag, or its GUID if it's not a Microsoft tag. It can't be
// replaced or deleted using a different one.
static NTSTATUS check_reparse_owner(fcb* fcb, REPARSE_DATA_BUFFER* rdb, ULONG buflen, PIRP Irp) {
    REPARSE_GUID_DATA_BUFFER old;
    ULONG len = 0;

    if (reparse_point_is_data(fcb)) {
        NTSTATUS Status = read_file(fcb, (uint8_t*)&old, 0, REPARSE_GUID_DATA_BUFFER_HEADER_SIZE, &len, Irp);

        if (!NT_SUCCESS(Status) && Status != STATUS_END_OF_FILE) {
            ERR("read_file returned %08lx\n", Status);
            return Status;
        }
    } else if (fcb->reparse_xattr.Buffer) {
        len = min(fcb->reparse_xattr.Length, REPARSE_GUID_DATA_BUFFER_HEADER_SIZE);
        RtlCopyMemory(&old, fcb->reparse_xattr.Buffer, len);
    }

    if (len < sizeof(ULONG)) // it's damaged, so allow it to be replaced or removed
        return STATUS_SUCCESS;

    if (old.ReparseTag != rdb->ReparseTag)
        return STATUS_IO_REPARSE_TAG_MISMATCH;

    if (!IsReparseTagMicrosoft(old.ReparseTag) && len == REPARSE_GUID_DATA_BUFFER_HEADER_SIZE) {
        if (buflen < REPARSE_GUID_DATA_BUFFER_HEADER_SIZE)
            return STATUS_IO_REPARSE_DATA_INVALID;

        if (!RtlEqualMemory(&old.ReparseGuid, &((REPARSE_GUID_DATA_BUFFER*)rdb)->ReparseGuid, sizeof(GUID)))
            return STATUS_REPARSE_ATTRIBUTE_CONFLICT;
    }

    return STATUS_SUCCESS;
}

NTSTATUS set_reparse_point2(fcb* fcb, REPARSE_DATA_BUFFER* rdb, ULONG buflen, ccb* ccb, file_ref* fileref, PIRP Irp, LIST_ENTRY* rollback) {
    NTSTATUS Status;
    ULONG tag;
    bool keep_data;

    if (fcb->type == BTRFS_FT_SYMLINK) {
        WARN("tried to set a reparse point on an existing symlink\n");
        return STATUS_INVALID_PARAMETER;
    }

    // FIXME - die if not file or directory

    if (fcb->type == BTRFS_FT_DIR && fcb->inode_item.size > 0) {
        TRACE("directory not empty\n");
        return STATUS_DIRECTORY_NOT_EMPTY;
    }

    if (buflen < sizeof(ULONG)) {
        WARN("buffer was not long enough to hold tag\n");
        return STATUS_INVALID_BUFFER_SIZE;
    }

    Status = fFsRtlValidateReparsePointBuffer(buflen, rdb);
    if (!NT_SUCCESS(Status)) {
        ERR("FsRtlValidateReparsePointBuffer returned %08lx\n", Status);
        return Status;
    }

    tag = *(ULONG*)rdb;

    if (tag == IO_REPARSE_TAG_MOUNT_POINT && fcb->type != BTRFS_FT_DIR)
        return STATUS_NOT_A_DIRECTORY;

    if (fcb->atts & FILE_ATTRIBUTE_REPARSE_POINT) {
        Status = check_reparse_owner(fcb, rdb, buflen, Irp);
        if (!NT_SUCCESS(Status))
            return Status;
    }

    // If the file has its own data, keep it.
    keep_data = fcb->type == BTRFS_FT_REG_FILE &&
                (fcb->reparse_xattr.Buffer || (!(fcb->atts & FILE_ATTRIBUTE_REPARSE_POINT) && fcb->inode_item.size > 0));

    if (fcb->type == BTRFS_FT_REG_FILE && !keep_data &&
        ((tag == IO_REPARSE_TAG_SYMLINK && rdb->SymbolicLinkReparseBuffer.Flags & SYMLINK_FLAG_RELATIVE) || tag == IO_REPARSE_TAG_LX_SYMLINK)) {
        Status = set_symlink(Irp, fileref, fcb, ccb, rdb, buflen, rollback);
        if (!NT_SUCCESS(Status))
            return Status;

        fcb->atts |= FILE_ATTRIBUTE_REPARSE_POINT;
    } else {
        LARGE_INTEGER time;
        struct btrfs_timespec now;

        if (fcb->type == BTRFS_FT_DIR || fcb->type == BTRFS_FT_CHRDEV || fcb->type == BTRFS_FT_BLKDEV || keep_data) { // store as xattr
            ANSI_STRING buf;

            if (buflen > max_xattr_value(fcb->Vcb, sizeof(EA_REPARSE) - 1))
                return STATUS_IO_REPARSE_DATA_INVALID;

            buf.Buffer = ExAllocatePoolWithTag(PagedPool, buflen, ALLOC_TAG);
            if (!buf.Buffer) {
                ERR("out of memory\n");
                return STATUS_INSUFFICIENT_RESOURCES;
            }
            buf.Length = buf.MaximumLength = (uint16_t)buflen;

            if (fcb->reparse_xattr.Buffer)
                ExFreePool(fcb->reparse_xattr.Buffer);

            fcb->reparse_xattr = buf;
            RtlCopyMemory(buf.Buffer, rdb, buflen);

            fcb->reparse_xattr_changed = true;

            Status = STATUS_SUCCESS;
        } else { // otherwise, store as file data
            if (fcb->type != BTRFS_FT_REG_FILE && fcb->type != BTRFS_FT_SYMLINK)
                return STATUS_INVALID_DEVICE_REQUEST;

            Status = replace_data(fcb, Irp, rdb, buflen, rollback);
            if (!NT_SUCCESS(Status))
                return Status;

            if (fcb->type == BTRFS_FT_SYMLINK)
                symlink_to_file(fcb, fileref, ccb);
        }

        KeQuerySystemTime(&time);
        win_time_to_unix(time, &now);

        fcb->inode_item.transid = fcb->Vcb->superblock.generation;
        fcb->inode_item.sequence++;

        if (!ccb || !ccb->user_set_change_time)
            fcb->inode_item.ctime = now;

        if (!ccb || !ccb->user_set_write_time)
            fcb->inode_item.mtime = now;

        fcb->atts |= FILE_ATTRIBUTE_REPARSE_POINT;
        fcb->atts_changed = true;

        fcb->subvol->root_item.ctransid = fcb->Vcb->superblock.generation;
        fcb->subvol->root_item.ctime = now;

        fcb->inode_item_changed = true;
        mark_fcb_dirty(fcb);
    }

    return STATUS_SUCCESS;
}

NTSTATUS set_reparse_point(PIRP Irp) {
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    PFILE_OBJECT FileObject = IrpSp->FileObject;
    void* buffer = Irp->AssociatedIrp.SystemBuffer;
    REPARSE_DATA_BUFFER* rdb = buffer;
    DWORD buflen = IrpSp->Parameters.DeviceIoControl.InputBufferLength;
    NTSTATUS Status = STATUS_SUCCESS;
    fcb* fcb;
    ccb* ccb;
    file_ref* fileref;
    LIST_ENTRY rollback;

    TRACE("(%p)\n", Irp);

    InitializeListHead(&rollback);

    if (!FileObject) {
        ERR("FileObject was NULL\n");
        return STATUS_INVALID_PARAMETER;
    }

    // IFSTest insists on this, for some reason...
    if (Irp->UserBuffer)
        return STATUS_INVALID_PARAMETER;

    fcb = FileObject->FsContext;
    ccb = FileObject->FsContext2;

    if (!ccb) {
        ERR("ccb was NULL\n");
        return STATUS_INVALID_PARAMETER;
    }

    if (Irp->RequestorMode == UserMode && !(ccb->access & (FILE_WRITE_ATTRIBUTES | FILE_WRITE_DATA))) {
        WARN("insufficient privileges\n");
        return STATUS_ACCESS_DENIED;
    }

    fileref = ccb->fileref;

    if (!fileref) {
        ERR("fileref was NULL\n");
        return STATUS_INVALID_PARAMETER;
    }

    if (fcb->ads) {
        fileref = fileref->parent;
        fcb = fileref->fcb;
    }

    ExAcquireResourceSharedLite(&fcb->Vcb->tree_lock, true);
    ExAcquireResourceExclusiveLite(fcb->Header.Resource, true);

    Status = check_writable(fcb, Irp);
    if (!NT_SUCCESS(Status))
        goto end;

    Status = set_reparse_point2(fcb, rdb, buflen, ccb, fileref, Irp, &rollback);
    if (!NT_SUCCESS(Status)) {
        ERR("set_reparse_point2 returned %08lx\n", Status);
        goto end;
    }

    queue_notification_fcb(fileref, FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_ATTRIBUTES, FILE_ACTION_MODIFIED, NULL);

end:
    if (NT_SUCCESS(Status))
        clear_rollback(&rollback);
    else
        do_rollback(fcb->Vcb, &rollback);

    ExReleaseResourceLite(fcb->Header.Resource);
    ExReleaseResourceLite(&fcb->Vcb->tree_lock);

    return Status;
}

NTSTATUS delete_reparse_point(PIRP Irp) {
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    PFILE_OBJECT FileObject = IrpSp->FileObject;
    REPARSE_DATA_BUFFER* rdb = Irp->AssociatedIrp.SystemBuffer;
    DWORD buflen = IrpSp->Parameters.DeviceIoControl.InputBufferLength;
    NTSTATUS Status;
    fcb* fcb;
    ccb* ccb;
    file_ref* fileref;
    LIST_ENTRY rollback;

    TRACE("(%p)\n", Irp);

    InitializeListHead(&rollback);

    if (!FileObject) {
        ERR("FileObject was NULL\n");
        return STATUS_INVALID_PARAMETER;
    }

    fcb = FileObject->FsContext;

    if (!fcb) {
        ERR("fcb was NULL\n");
        return STATUS_INVALID_PARAMETER;
    }

    ccb = FileObject->FsContext2;

    if (!ccb) {
        ERR("ccb was NULL\n");
        return STATUS_INVALID_PARAMETER;
    }

    if (Irp->RequestorMode == UserMode && !(ccb->access & (FILE_WRITE_ATTRIBUTES | FILE_WRITE_DATA))) {
        WARN("insufficient privileges\n");
        return STATUS_ACCESS_DENIED;
    }

    fileref = ccb->fileref;

    if (!fileref) {
        ERR("fileref was NULL\n");
        return STATUS_INVALID_PARAMETER;
    }

    if (fcb->ads) { // the reparse point belongs to the file, as in set_reparse_point
        fileref = fileref->parent;
        fcb = fileref->fcb;
    }

    ExAcquireResourceSharedLite(&fcb->Vcb->tree_lock, true);
    ExAcquireResourceExclusiveLite(fcb->Header.Resource, true);

    Status = check_writable(fcb, Irp);
    if (!NT_SUCCESS(Status))
        goto end;

    if (buflen < offsetof(REPARSE_DATA_BUFFER, GenericReparseBuffer.DataBuffer)) {
        ERR("buffer was too short\n");
        Status = STATUS_INVALID_PARAMETER;
        goto end;
    }

    if (rdb->ReparseDataLength > 0) {
        WARN("rdb->ReparseDataLength was not zero\n");
        Status = STATUS_INVALID_PARAMETER;
        goto end;
    }

    if (fcb->type == BTRFS_FT_SYMLINK) {
        if (rdb->ReparseTag != IO_REPARSE_TAG_SYMLINK) {
            WARN("reparse tag was not IO_REPARSE_TAG_SYMLINK\n");
            Status = STATUS_INVALID_PARAMETER;
            goto end;
        }

        symlink_to_file(fcb, fileref, ccb);
    } else if (!(fcb->atts & FILE_ATTRIBUTE_REPARSE_POINT)) {
        // the reparse point is the file's data, so the code below truncates the file
        Status = STATUS_NOT_A_REPARSE_POINT;
        goto end;
    } else if (!NT_SUCCESS(Status = check_reparse_owner(fcb, rdb, buflen, Irp))) {
        WARN("reparse point has a different owner (%08lx)\n", Status);
        goto end;
    } else if (reparse_point_is_data(fcb)) {
        LARGE_INTEGER time;
        struct btrfs_timespec now;

        Status = truncate_file(fcb, 0, Irp, &rollback);
        if (!NT_SUCCESS(Status)) {
            ERR("truncate_file returned %08lx\n", Status);
            goto end;
        }

        fcb->atts &= ~FILE_ATTRIBUTE_REPARSE_POINT;
        fcb->atts_changed = true;

        KeQuerySystemTime(&time);
        win_time_to_unix(time, &now);

        fcb->inode_item.transid = fcb->Vcb->superblock.generation;
        fcb->inode_item.sequence++;

        if (!ccb->user_set_change_time)
            fcb->inode_item.ctime = now;

        if (!ccb->user_set_write_time)
            fcb->inode_item.mtime = now;

        fcb->inode_item_changed = true;
        mark_fcb_dirty(fcb);

        fcb->subvol->root_item.ctransid = fcb->Vcb->superblock.generation;
        fcb->subvol->root_item.ctime = now;
    } else if (fcb->type == BTRFS_FT_DIR || fcb->type == BTRFS_FT_REG_FILE) {
        LARGE_INTEGER time;
        struct btrfs_timespec now;

        fcb->atts &= ~FILE_ATTRIBUTE_REPARSE_POINT;
        fcb->atts_changed = true;

        if (fcb->reparse_xattr.Buffer) {
            ExFreePool(fcb->reparse_xattr.Buffer);
            fcb->reparse_xattr.Buffer = NULL;
        }

        fcb->reparse_xattr_changed = true;

        KeQuerySystemTime(&time);
        win_time_to_unix(time, &now);

        fcb->inode_item.transid = fcb->Vcb->superblock.generation;
        fcb->inode_item.sequence++;

        if (!ccb->user_set_change_time)
            fcb->inode_item.ctime = now;

        if (!ccb->user_set_write_time)
            fcb->inode_item.mtime = now;

        fcb->inode_item_changed = true;
        mark_fcb_dirty(fcb);

        fcb->subvol->root_item.ctransid = fcb->Vcb->superblock.generation;
        fcb->subvol->root_item.ctime = now;
    } else {
        ERR("unsupported file type %u\n", fcb->type);
        Status = STATUS_INVALID_PARAMETER;
        goto end;
    }

    Status = STATUS_SUCCESS;

    queue_notification_fcb(fileref, FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_ATTRIBUTES, FILE_ACTION_MODIFIED, NULL);

end:
    if (NT_SUCCESS(Status))
        clear_rollback(&rollback);
    else
        do_rollback(fcb->Vcb, &rollback);

    ExReleaseResourceLite(fcb->Header.Resource);
    ExReleaseResourceLite(&fcb->Vcb->tree_lock);

    return Status;
}
