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

#ifdef _DEBUG
#define DEBUG
#endif

#include "btrfs_drv.h"
#include "checkitem.h"
#include "zstd/lib/common/xxhash.h"
#include "crc32c.h"
#ifndef _MSC_VER
#include <cpuid.h>
#else
#include <intrin.h>
#endif
#include <ntddscsi.h>
#include "btrfs.h"
#include <ata.h>

#ifndef _MSC_VER
#include <initguid.h>
#include <ntddstor.h>
#undef INITGUID
#endif

#include <ntdddisk.h>
#include <ntddvol.h>

#ifdef _MSC_VER
#include <initguid.h>
#include <ntddstor.h>
#undef INITGUID
#endif

#ifdef _ARM64_
#define ARM64_ID_AA64ISAR0_EL1 0x4030
#endif

#include <ntstrsafe.h>

#define INCOMPAT_SUPPORTED (BTRFS_FEATURE_INCOMPAT_MIXED_BACKREF | BTRFS_FEATURE_INCOMPAT_DEFAULT_SUBVOL | BTRFS_FEATURE_INCOMPAT_MIXED_GROUPS | \
                            BTRFS_FEATURE_INCOMPAT_COMPRESS_LZO | BTRFS_FEATURE_INCOMPAT_BIG_METADATA | BTRFS_FEATURE_INCOMPAT_RAID56 | \
                            BTRFS_FEATURE_INCOMPAT_EXTENDED_IREF | BTRFS_FEATURE_INCOMPAT_SKINNY_METADATA | BTRFS_FEATURE_INCOMPAT_NO_HOLES | \
                            BTRFS_FEATURE_INCOMPAT_COMPRESS_ZSTD | BTRFS_FEATURE_INCOMPAT_METADATA_UUID | BTRFS_FEATURE_INCOMPAT_RAID1C34)
#define COMPAT_RO_SUPPORTED (BTRFS_FEATURE_COMPAT_RO_FREE_SPACE_TREE | BTRFS_FEATURE_COMPAT_RO_FREE_SPACE_TREE_VALID | \
                             BTRFS_FEATURE_COMPAT_RO_VERITY | BTRFS_FEATURE_COMPAT_RO_BLOCK_GROUP_TREE)

static const WCHAR device_name[] = {'\\','B','t','r','f','s',0};
static const WCHAR dosdevice_name[] = {'\\','D','o','s','D','e','v','i','c','e','s','\\','B','t','r','f','s',0};

DEFINE_GUID(BtrfsBusInterface, 0x4d414874, 0x6865, 0x6761, 0x6d, 0x65, 0x83, 0x69, 0x17, 0x9a, 0x7d, 0x1d);

PDRIVER_OBJECT drvobj;
PDEVICE_OBJECT master_devobj, busobj;
LIST_ENTRY uid_map_list, gid_map_list;
static LIST_ENTRY VcbList;       // mounted volumes, plus dismounted ones that are still in use
static KSPIN_LOCK VcbList_lock; // also protects each volume's open_files dropping to 0, and its removal from the list
uint32_t debug_log_level = 0;
uint32_t mount_compress = 0;
uint32_t mount_compress_force = 0;
uint32_t mount_compress_type = 0;
uint32_t mount_zlib_level = 3;
uint32_t mount_zstd_level = 3;
uint32_t mount_flush_interval = 30;
uint32_t mount_max_inline = 2048;
uint32_t mount_skip_balance = 0;
uint32_t mount_no_barrier = 0;
uint32_t mount_no_trim = 0;
uint32_t mount_clear_cache = 0;
uint32_t mount_allow_degraded = 0;
uint32_t mount_readonly = 0;
uint32_t mount_no_root_dir = 0;
uint32_t mount_nodatacow = 0;
uint32_t mount_no_log_tree = 0;
uint32_t mount_allow_removable = 1;
uint32_t mount_file_mode = MODE_INHERIT;
uint32_t mount_dir_mode = MODE_INHERIT;
uint32_t no_pnp = 0;
bool log_started = false;
UNICODE_STRING log_device, log_file, registry_path;
tPsUpdateDiskCounters fPsUpdateDiskCounters;
tCcCopyReadEx fCcCopyReadEx;
tCcCopyWriteEx fCcCopyWriteEx;
tCcGetFileObjectFromSectionPtrsRef fCcGetFileObjectFromSectionPtrsRef;
tObDereferenceObjectDeferDelete fObDereferenceObjectDeferDelete;
tCcSetAdditionalCacheAttributesEx fCcSetAdditionalCacheAttributesEx;
tFsRtlUpdateDiskCounters fFsRtlUpdateDiskCounters;
tIoUnregisterPlugPlayNotificationEx fIoUnregisterPlugPlayNotificationEx;
tFsRtlGetEcpListFromIrp fFsRtlGetEcpListFromIrp;
tFsRtlGetNextExtraCreateParameter fFsRtlGetNextExtraCreateParameter;
tFsRtlValidateReparsePointBuffer fFsRtlValidateReparsePointBuffer;
tFsRtlCheckLockForOplockRequest fFsRtlCheckLockForOplockRequest;
tFsRtlAreThereCurrentOrInProgressFileLocks fFsRtlAreThereCurrentOrInProgressFileLocks;
tFsRtlCurrentOplockH fFsRtlCurrentOplockH;
tFsRtlOplockBreakH fFsRtlOplockBreakH;
tFsRtlCancellableWaitForSingleObject fFsRtlCancellableWaitForSingleObject;
bool diskacc = false;
void *notification_entry = NULL, *notification_entry2 = NULL, *notification_entry3 = NULL;
ERESOURCE pdo_list_lock, mapping_lock;
LIST_ENTRY pdo_list;
bool finished_probing = false;
HANDLE degraded_wait_handle = NULL, mountmgr_thread_handle = NULL;
bool degraded_wait = true;
KEVENT mountmgr_thread_event;
bool shutting_down = false;
ERESOURCE boot_lock;
bool is_windows_8;
extern uint64_t boot_subvol;

#ifdef _DEBUG
PFILE_OBJECT comfo = NULL;
PDEVICE_OBJECT comdo = NULL;
HANDLE log_handle = NULL;
ERESOURCE log_lock;
HANDLE serial_thread_handle = NULL;

static void init_serial(bool first_time);

// The log file is written by its own thread, log_writer. Messages can come from anywhere, including paging
// I/O and code holding the volume's locks, and writing to a file from there could deadlock.
typedef struct {
    LIST_ENTRY list_entry;
    char text[1];
} log_message;

#define MAX_LOG_MESSAGES 4096 // waiting to be written, any more than this get lost

static LIST_ENTRY log_messages;
static KSPIN_LOCK log_messages_lock;
static KSEMAPHORE log_messages_waiting;
static ULONG num_log_messages = 0, num_lost_log_messages = 0;
static PKTHREAD log_writer_thread = NULL;
#endif

static NTSTATUS close_file(_In_ PFILE_OBJECT FileObject, _In_ PIRP Irp);
static void __stdcall do_xor_basic(uint8_t* buf1, uint8_t* buf2, uint32_t len);

xor_func do_xor = do_xor_basic;

typedef struct {
    KEVENT Event;
    IO_STATUS_BLOCK iosb;
} read_context;

// no longer in Windows headers??
extern BOOLEAN WdmlibRtlIsNtDdiVersionAvailable(ULONG Version);

#ifdef _DEBUG
_Function_class_(IO_COMPLETION_ROUTINE)
static NTSTATUS __stdcall dbg_completion(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp, _In_ PVOID conptr) {
    read_context* context = conptr;

    UNUSED(DeviceObject);

    context->iosb = Irp->IoStatus;
    KeSetEvent(&context->Event, 0, false);

    return STATUS_MORE_PROCESSING_REQUIRED;
}

#define DEBUG_MESSAGE_LEN 1024

static void queue_log_message(log_message* msg) {
    KIRQL irql;
    bool queued;

    KeAcquireSpinLock(&log_messages_lock, &irql);

    queued = num_log_messages < MAX_LOG_MESSAGES;

    if (queued) {
        InsertTailList(&log_messages, &msg->list_entry);
        num_log_messages++;
    } else
        num_lost_log_messages++;

    KeReleaseSpinLock(&log_messages_lock, irql);

    if (queued)
        KeReleaseSemaphore(&log_messages_waiting, IO_NO_INCREMENT, 1, false);
    else
        ExFreePool(msg);
}

_Function_class_(KSTART_ROUTINE)
static void __stdcall log_writer(void* context) {
    UNUSED(context);

    while (true) {
        log_message* msg;
        ULONG lost;
        KIRQL irql;
        IO_STATUS_BLOCK iosb;
        NTSTATUS Status;

        KeWaitForSingleObject(&log_messages_waiting, Executive, KernelMode, false, NULL);

        KeAcquireSpinLock(&log_messages_lock, &irql);

        if (IsListEmpty(&log_messages)) { // called by DriverUnload
            KeReleaseSpinLock(&log_messages_lock, irql);
            break;
        }

        msg = CONTAINING_RECORD(RemoveHeadList(&log_messages), log_message, list_entry);
        num_log_messages--;
        lost = num_lost_log_messages;
        num_lost_log_messages = 0;
        KeReleaseSpinLock(&log_messages_lock, irql);

        Status = ZwWriteFile(log_handle, NULL, NULL, NULL, &iosb, msg->text, (ULONG)strlen(msg->text), NULL, NULL);
        if (!NT_SUCCESS(Status))
            DbgPrint("failed to write to file - error %08lx\n", Status);

        if (lost > 0) {
            sprintf(msg->text, "(%lu messages are missing here)\n", lost);
            ZwWriteFile(log_handle, NULL, NULL, NULL, &iosb, msg->text, (ULONG)strlen(msg->text), NULL, NULL);
        }

        ExFreePool(msg);
    }

    PsTerminateSystemThread(STATUS_SUCCESS);
}

#ifdef DEBUG_LONG_MESSAGES
void _debug_message(_In_ const char* func, _In_ const char* file, _In_ unsigned int line, _In_ char* s, ...) {
#else
void _debug_message(_In_ const char* func, _In_ char* s, ...) {
#endif
    LARGE_INTEGER offset;
    PIO_STACK_LOCATION IrpSp;
    NTSTATUS Status;
    PIRP Irp;
    va_list ap;
    log_message* msg;
    char *buf2, *buf;
    read_context context;
    uint32_t length;

    msg = ExAllocatePoolWithTag(NonPagedPool, offsetof(log_message, text[0]) + DEBUG_MESSAGE_LEN, ALLOC_TAG);

    if (!msg) {
        DbgPrint("Couldn't allocate buffer in debug_message\n");
        return;
    }

    buf2 = msg->text;

#ifdef DEBUG_LONG_MESSAGES
    sprintf(buf2, "%p:%s:%s:%u:", (void*)PsGetCurrentThread(), func, file, line);
#else
    sprintf(buf2, "%p:%s:", (void*)PsGetCurrentThread(), func);
#endif
    buf = &buf2[strlen(buf2)];

    va_start(ap, s);

    RtlStringCbVPrintfA(buf, DEBUG_MESSAGE_LEN - strlen(buf2), s, ap);

    ExAcquireResourceSharedLite(&log_lock, true);

    if (!log_started || (log_device.Length == 0 && log_file.Length == 0)) {
        DbgPrint("%s", buf2); // this can contain file names
    } else if (log_device.Length > 0) {
        if (!comdo) {
            DbgPrint("%s", buf2); // this can contain file names
            goto exit2;
        }

        length = (uint32_t)strlen(buf2);

        offset.u.LowPart = 0;
        offset.u.HighPart = 0;

        RtlZeroMemory(&context, sizeof(read_context));

        KeInitializeEvent(&context.Event, NotificationEvent, false);

        Irp = IoAllocateIrp(comdo->StackSize, false);

        if (!Irp) {
            DbgPrint("IoAllocateIrp failed\n");
            goto exit2;
        }

        IrpSp = IoGetNextIrpStackLocation(Irp);
        IrpSp->MajorFunction = IRP_MJ_WRITE;
        IrpSp->FileObject = comfo;

        if (comdo->Flags & DO_BUFFERED_IO) {
            Irp->AssociatedIrp.SystemBuffer = buf2;

            Irp->Flags = IRP_BUFFERED_IO;
        } else if (comdo->Flags & DO_DIRECT_IO) {
            Irp->MdlAddress = IoAllocateMdl(buf2, length, false, false, NULL);
            if (!Irp->MdlAddress) {
                DbgPrint("IoAllocateMdl failed\n");
                goto exit;
            }

            MmBuildMdlForNonPagedPool(Irp->MdlAddress);
        } else {
            Irp->UserBuffer = buf2;
        }

        IrpSp->Parameters.Write.Length = length;
        IrpSp->Parameters.Write.ByteOffset = offset;

        Irp->UserIosb = &context.iosb;

        Irp->UserEvent = &context.Event;

        IoSetCompletionRoutine(Irp, dbg_completion, &context, true, true, true);

        Status = IoCallDriver(comdo, Irp);

        if (Status == STATUS_PENDING) {
            KeWaitForSingleObject(&context.Event, Executive, KernelMode, false, NULL);
            Status = context.iosb.Status;
        }

        if (comdo->Flags & DO_DIRECT_IO)
            IoFreeMdl(Irp->MdlAddress);

        if (!NT_SUCCESS(Status)) {
            DbgPrint("failed to write to COM1 - error %08lx\n", Status);
            goto exit;
        }

exit:
        IoFreeIrp(Irp);
    } else if (log_handle != NULL) {
        queue_log_message(msg);
        msg = NULL;
    }

exit2:
    ExReleaseResourceLite(&log_lock);

    va_end(ap);

    if (msg)
        ExFreePool(msg);
}
#endif

bool is_top_level(_In_ PIRP Irp) {
    if (!IoGetTopLevelIrp()) {
        IoSetTopLevelIrp(Irp);
        return true;
    }

    return false;
}

static void __stdcall do_xor_basic(uint8_t* buf1, uint8_t* buf2, uint32_t len) {
    uint32_t j;

#if defined(_ARM_) || defined(_ARM64_)
    uint64x2_t x1, x2;

    if (((uintptr_t)buf1 & 0xf) == 0 && ((uintptr_t)buf2 & 0xf) == 0) {
        while (len >= 16) {
            x1 = vld1q_u64((const uint64_t*)buf1);
            x2 = vld1q_u64((const uint64_t*)buf2);
            x1 = veorq_u64(x1, x2);
            vst1q_u64((uint64_t*)buf1, x1);

            buf1 += 16;
            buf2 += 16;
            len -= 16;
        }
    }
#endif

#if defined(_AMD64_) || defined(_ARM64_)
    while (len > 8) {
        *(uint64_t*)buf1 ^= *(uint64_t*)buf2;
        buf1 += 8;
        buf2 += 8;
        len -= 8;
    }
#endif

    while (len > 4) {
        *(uint32_t*)buf1 ^= *(uint32_t*)buf2;
        buf1 += 4;
        buf2 += 4;
        len -= 4;
    }

    for (j = 0; j < len; j++) {
        *buf1 ^= *buf2;
        buf1++;
        buf2++;
    }
}

_Function_class_(DRIVER_UNLOAD)
static void __stdcall DriverUnload(_In_ PDRIVER_OBJECT DriverObject) {
    UNICODE_STRING dosdevice_nameW;

    TRACE("(%p)\n", DriverObject);

    dosdevice_nameW.Buffer = (WCHAR*)dosdevice_name;
    dosdevice_nameW.Length = dosdevice_nameW.MaximumLength = sizeof(dosdevice_name) - sizeof(WCHAR);

    IoDeleteSymbolicLink(&dosdevice_nameW);
    IoDeleteDevice(DriverObject->DeviceObject);

    while (!IsListEmpty(&uid_map_list)) {
        LIST_ENTRY* le = RemoveHeadList(&uid_map_list);
        uid_map* um = CONTAINING_RECORD(le, uid_map, listentry);

        ExFreePool(um->sid);

        ExFreePool(um);
    }

    while (!IsListEmpty(&gid_map_list)) {
        gid_map* gm = CONTAINING_RECORD(RemoveHeadList(&gid_map_list), gid_map, listentry);

        ExFreePool(gm->sid);
        ExFreePool(gm);
    }

    // FIXME - free volumes and their devpaths

#ifdef _DEBUG
    if (comfo)
        ObDereferenceObject(comfo);

    if (log_writer_thread) {
        KeReleaseSemaphore(&log_messages_waiting, IO_NO_INCREMENT, 1, false);
        KeWaitForSingleObject(log_writer_thread, Executive, KernelMode, false, NULL);
        ObDereferenceObject(log_writer_thread);
    }

    if (log_handle)
        ZwClose(log_handle);
#endif

    ExDeleteResourceLite(&pdo_list_lock);

    if (log_device.Buffer)
        ExFreePool(log_device.Buffer);

    if (log_file.Buffer)
        ExFreePool(log_file.Buffer);

    if (registry_path.Buffer)
        ExFreePool(registry_path.Buffer);

#ifdef _DEBUG
    ExDeleteResourceLite(&log_lock);
#endif
    ExDeleteResourceLite(&mapping_lock);
}

static NTSTATUS get_last_inode(_In_ _Requires_exclusive_lock_held_(_Curr_->tree_lock) device_extension* Vcb, _In_ root* r, _In_opt_ PIRP Irp) {
    struct btrfs_key searchkey;
    traverse_ptr tp, prev_tp;
    NTSTATUS Status;

    // get last entry
    searchkey.objectid = 0xffffffffffffffff;
    searchkey.type = 0xff;
    searchkey.offset = 0xffffffffffffffff;

    Status = find_item(Vcb, r, &tp, &searchkey, false, Irp);
    if (Status == STATUS_NOT_FOUND) { // tree is empty
        r->lastinode = BTRFS_FIRST_FREE_OBJECTID;
        return STATUS_SUCCESS;
    }

    if (!NT_SUCCESS(Status)) {
        ERR("error - find_item returned %08lx\n", Status);
        return Status;
    }

    if ((tp.item->key.type == BTRFS_INODE_ITEM_KEY || tp.item->key.type == BTRFS_ROOT_ITEM_KEY) && tp.item->key.objectid <= BTRFS_LAST_FREE_OBJECTID) {
        r->lastinode = tp.item->key.objectid;
        TRACE("last inode for tree %I64x is %I64x\n", r->id, r->lastinode);
        return STATUS_SUCCESS;
    }

    while (NT_SUCCESS(Status = get_prev_item(Vcb, &tp, &prev_tp, Irp))) {
        tp = prev_tp;

        TRACE("moving on to %I64x,%x,%I64x\n", tp.item->key.objectid, tp.item->key.type, tp.item->key.offset);

        if ((tp.item->key.type == BTRFS_INODE_ITEM_KEY || tp.item->key.type == BTRFS_ROOT_ITEM_KEY) && tp.item->key.objectid <= BTRFS_LAST_FREE_OBJECTID) {
            r->lastinode = tp.item->key.objectid;
            TRACE("last inode for tree %I64x is %I64x\n", r->id, r->lastinode);
            return STATUS_SUCCESS;
        }
    }

    if (Status != STATUS_NO_MORE_ENTRIES) {
        ERR("get_prev_item returned %08lx\n", Status);
        return Status;
    }

    r->lastinode = BTRFS_FIRST_FREE_OBJECTID;

    WARN("no INODE_ITEMs in tree %I64x\n", r->id);

    return STATUS_SUCCESS;
}

_Success_(return)
static bool extract_xattr(_In_reads_bytes_(size) void* item, _In_ USHORT size, _In_z_ char* name, _Out_ uint8_t** data, _Out_ uint16_t* datalen) {
    struct btrfs_dir_item* xa = (struct btrfs_dir_item*)item;
    USHORT xasize;

    while (true) {
        if (size < sizeof(struct btrfs_dir_item) || size < (sizeof(struct btrfs_dir_item) + xa->data_len + xa->name_len)) {
            WARN("DIR_ITEM is truncated\n");
            return false;
        }

        if (xa->name_len == strlen(name) && RtlCompareMemory(name, &xa[1], xa->name_len) == xa->name_len) {
            TRACE("found xattr %s\n", name);

            *datalen = xa->data_len;

            if (xa->data_len > 0) {
                *data = ExAllocatePoolWithTag(PagedPool, xa->data_len, ALLOC_TAG);
                if (!*data) {
                    ERR("out of memory\n");
                    return false;
                }

                RtlCopyMemory(*data, (char*)&xa[1] + xa->name_len, xa->data_len);
            } else
                *data = NULL;

            return true;
        }

        xasize = sizeof(struct btrfs_dir_item) + xa->data_len + xa->name_len;

        if (size > xasize) {
            size -= xasize;
            xa = (struct btrfs_dir_item*)((uint8_t*)&xa[1] + xa->data_len + xa->name_len);
        } else
            break;
    }

    TRACE("xattr %s not found\n", name);

    return false;
}

_Success_(return)
bool get_xattr(_In_ _Requires_lock_held_(_Curr_->tree_lock) device_extension* Vcb, _In_ root* subvol, _In_ uint64_t inode, _In_z_ char* name, _In_ uint32_t crc32,
               _Out_ uint8_t** data, _Out_ uint16_t* datalen, _In_opt_ PIRP Irp) {
    struct btrfs_key searchkey;
    traverse_ptr tp;
    NTSTATUS Status;

    TRACE("(%p, %I64x, %I64x, %s, %08x, %p, %p)\n", Vcb, subvol->id, inode, name, crc32, data, datalen);

    searchkey.objectid = inode;
    searchkey.type = BTRFS_XATTR_ITEM_KEY;
    searchkey.offset = crc32;

    Status = find_item(Vcb, subvol, &tp, &searchkey, false, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("error - find_item returned %08lx\n", Status);
        return false;
    }

    if (keycmp(tp.item->key, searchkey)) {
        TRACE("could not find item (%I64x,%x,%I64x)\n", searchkey.objectid, searchkey.type, searchkey.offset);
        return false;
    }

    if (tp.item->size < sizeof(struct btrfs_dir_item)) {
        ERR("(%I64x,%x,%I64x) was %u bytes, expected at least %Iu\n", tp.item->key.objectid, tp.item->key.type, tp.item->key.offset, tp.item->size, sizeof(struct btrfs_dir_item));
        return false;
    }

    return extract_xattr(tp.item->data, tp.item->size, name, data, datalen);
}

_Dispatch_type_(IRP_MJ_CLOSE)
_Function_class_(DRIVER_DISPATCH)
static NTSTATUS __stdcall drv_close(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp) {
    NTSTATUS Status;
    PIO_STACK_LOCATION IrpSp;
    device_extension* Vcb = DeviceObject->DeviceExtension;
    bool top_level;

    FsRtlEnterFileSystem();

    TRACE("close\n");

    top_level = is_top_level(Irp);

    if (DeviceObject == master_devobj) {
        TRACE("Closing file system\n");
        Status = STATUS_SUCCESS;
        goto end;
    } else if (Vcb && Vcb->type == VCB_TYPE_VOLUME) {
        Status = vol_close(DeviceObject, Irp);
        goto end;
    } else if (!Vcb || Vcb->type != VCB_TYPE_FS) {
        Status = STATUS_INVALID_PARAMETER;
        goto end;
    }

    IrpSp = IoGetCurrentIrpStackLocation(Irp);

    // FIXME - call FsRtlNotifyUninitializeSync(&Vcb->NotifySync) if unmounting

    Status = close_file(IrpSp->FileObject, Irp);

end:
    Irp->IoStatus.Status = Status;
    Irp->IoStatus.Information = 0;

    IoCompleteRequest( Irp, IO_DISK_INCREMENT );

    if (top_level)
        IoSetTopLevelIrp(NULL);

    TRACE("returning %08lx\n", Status);

    FsRtlExitFileSystem();

    return Status;
}

// Called with tree_lock held exclusively.
static NTSTATUS commit_now(device_extension* Vcb, PIRP Irp) {
    NTSTATUS Status;

    if (!Vcb->need_write)
        return STATUS_SUCCESS;

    if (Vcb->removing) // the disk was removed before the changes could be written
        return STATUS_VOLUME_DISMOUNTED;

    if (Vcb->readonly) // a commit has failed, so its changes are lost
        return STATUS_MEDIA_WRITE_PROTECTED;

    Status = do_write(Vcb, Irp);

    if (!NT_SUCCESS(Status))
        ERR("do_write returned %08lx\n", Status);

    trim_memory(Vcb);

    return Status;
}

// Makes one file and all names safe. While one thread is writing the log, others that want the same queue up,
// and the next one does it for all of them at once. If that isn't possible, a commit does.
static NTSTATUS log_or_commit(device_extension* Vcb, fcb* fcb, PIRP Irp) {
    LIST_ENTRY requests;
    log_request request;

    request.fcb = fcb;
    request.done = false;
    request.Status = STATUS_SUCCESS;

    ExAcquireFastMutex(&Vcb->log_requests_lock);
    InsertTailList(&Vcb->log_requests, &request.list_entry);
    ExReleaseFastMutex(&Vcb->log_requests_lock);

    ExAcquireResourceExclusiveLite(&Vcb->log_lock, true);

    if (!request.done) {
        NTSTATUS Status = STATUS_NOT_SUPPORTED;

        ExAcquireResourceExclusiveLite(&Vcb->tree_lock, true);

        InitializeListHead(&requests);

        ExAcquireFastMutex(&Vcb->log_requests_lock);

        while (!IsListEmpty(&Vcb->log_requests)) {
            InsertTailList(&requests, RemoveHeadList(&Vcb->log_requests));
        }

        ExReleaseFastMutex(&Vcb->log_requests_lock);

        if (!Vcb->removing && !Vcb->readonly && Vcb->need_write) {
            Status = log_writes(Vcb, &requests);

            // log_writes may have made tree_lock shared, which can't be undone without releasing it
            if (!NT_SUCCESS(Status)) {
                ExReleaseResourceLite(&Vcb->tree_lock);
                ExAcquireResourceExclusiveLite(&Vcb->tree_lock, true);
            }
        }

        if (!NT_SUCCESS(Status))
            Status = commit_now(Vcb, Irp);

        ExReleaseResourceLite(&Vcb->tree_lock);

        // these belong to threads that are waiting for log_lock
        while (!IsListEmpty(&requests)) {
            log_request* lr = CONTAINING_RECORD(RemoveHeadList(&requests), log_request, list_entry);

            lr->Status = Status;
            lr->done = true;
        }
    }

    ExReleaseResourceLite(&Vcb->log_lock);

    return request.Status;
}

// Makes sure that flushed data survives a power cut. Writing the data isn't enough on its own, as the metadata
// has to refer to it. Must not be called with any locks held.
NTSTATUS commit_for_flush(device_extension* Vcb, fcb* fcb, flush_scope scope, PIRP Irp) {
    NTSTATUS Status, flush_status = STATUS_SUCCESS;

    // if only this file or the names have to be safe, it's enough to write their changes to the log
    if (scope == Flush_File || scope == Flush_Names)
        return log_or_commit(Vcb, scope == Flush_File ? fcb : NULL, Irp);

    ExAcquireResourceExclusiveLite(&Vcb->tree_lock, true);

    if (scope == Flush_Volume && !Vcb->removing && !Vcb->readonly)
        flush_status = flush_fcb_caches(Vcb, false);

    Status = commit_now(Vcb, Irp);

    ExReleaseResourceLite(&Vcb->tree_lock);

    return NT_SUCCESS(Status) ? flush_status : Status;
}

_Dispatch_type_(IRP_MJ_FLUSH_BUFFERS)
_Function_class_(DRIVER_DISPATCH)
static NTSTATUS __stdcall drv_flush_buffers(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp) {
    NTSTATUS Status;
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation( Irp );
    PFILE_OBJECT FileObject = IrpSp->FileObject;
    fcb* fcb;
    device_extension* Vcb = DeviceObject->DeviceExtension;
    bool top_level;

    FsRtlEnterFileSystem();

    TRACE("flush buffers\n");

    top_level = is_top_level(Irp);

    if (Vcb && Vcb->type == VCB_TYPE_VOLUME) {
        Status = STATUS_SUCCESS;
        goto end;
    } else if (!Vcb || Vcb->type != VCB_TYPE_FS) {
        Status = STATUS_SUCCESS;
        goto end;
    }

    // Flushes of a device, such as those from flush_disk_caches, have no file object. One of these reaching a
    // volume device of ours caused a crash here.
    fcb = FileObject ? FileObject->FsContext : NULL;

    if (!fcb) {
        ERR("fcb was NULL\n");
        Status = STATUS_SUCCESS;
        goto end;
    }

    Irp->IoStatus.Information = 0;

    if (fcb == Vcb->volume_fcb) {
        Status = commit_for_flush(Vcb, NULL, Flush_Volume, Irp);
        Irp->IoStatus.Status = Status;
        goto end;
    }

    FsRtlCheckOplock(fcb_oplock(fcb), Irp, NULL, NULL, NULL);

    fcb->Header.IsFastIoPossible = fast_io_possible(fcb);

    Status = STATUS_SUCCESS;
    Irp->IoStatus.Status = Status;

    if (fcb->type != BTRFS_FT_DIR) {
        Status = flush_cached_data(fcb, 0, 0);
        Irp->IoStatus.Status = Status;

        if (fcb->Header.PagingIoResource) {
            ExAcquireResourceExclusiveLite(fcb->Header.PagingIoResource, true);
            ExReleaseResourceLite(fcb->Header.PagingIoResource);
        }
    }

    if (NT_SUCCESS(Status)) {
        Status = commit_for_flush(Vcb, fcb, Flush_File, Irp);
        Irp->IoStatus.Status = Status;
    }

end:
    IoCompleteRequest(Irp, IO_NO_INCREMENT);

    TRACE("returning %08lx\n", Status);

    if (top_level)
        IoSetTopLevelIrp(NULL);

    FsRtlExitFileSystem();

    return Status;
}

// usable is the free space available to files, i.e. without what is reserved for metadata
static void calculate_total_space(_In_ device_extension* Vcb, _Out_ uint64_t* totalsize, _Out_ uint64_t* freespace, _Out_ uint64_t* usable) {
    uint64_t nfactor, dfactor, sectors_used;
    LONG64 used;

    if (Vcb->data_flags & BTRFS_BLOCK_GROUP_DUP || Vcb->data_flags & BTRFS_BLOCK_GROUP_RAID1 || Vcb->data_flags & BTRFS_BLOCK_GROUP_RAID10) {
        nfactor = 1;
        dfactor = 2;
    } else if (Vcb->data_flags & BTRFS_BLOCK_GROUP_RAID5) {
        nfactor = Vcb->superblock.num_devices - 1;
        dfactor = Vcb->superblock.num_devices;
    } else if (Vcb->data_flags & BTRFS_BLOCK_GROUP_RAID6) {
        nfactor = Vcb->superblock.num_devices - 2;
        dfactor = Vcb->superblock.num_devices;
    } else if (Vcb->data_flags & BTRFS_BLOCK_GROUP_RAID1C3) {
        nfactor = 1;
        dfactor = 3;
    } else if (Vcb->data_flags & BTRFS_BLOCK_GROUP_RAID1C4) {
        nfactor = 1;
        dfactor = 4;
    } else {
        nfactor = 1;
        dfactor = 1;
    }

    // bytes_used is from the last commit
    used = (LONG64)(Vcb->superblock.bytes_used + Vcb->data_reserved) + Vcb->data_since_commit - Vcb->data_to_free;
    sectors_used = used > 0 ? (uint64_t)used >> Vcb->sector_shift : 0;

    *totalsize = (Vcb->superblock.total_bytes >> Vcb->sector_shift) * nfactor / dfactor;
    *freespace = sectors_used > *totalsize ? 0 : (*totalsize - sectors_used);
    *usable = min(*freespace, data_space_to_use(Vcb) >> Vcb->sector_shift);
}

// simplified version of FsRtlAreNamesEqual, which can be a bottleneck!
static bool compare_strings(const UNICODE_STRING* us1, const UNICODE_STRING* us2) {
    if (us1->Length != us2->Length)
        return false;

    WCHAR* s1 = us1->Buffer;
    WCHAR* s2 = us2->Buffer;

    for (unsigned int i = 0; i < us1->Length / sizeof(WCHAR); i++) {
        WCHAR c1 = *s1;
        WCHAR c2 = *s2;

        if (c1 != c2) {
            if (c1 >= 'a' && c1 <= 'z')
                c1 = c1 - 'a' + 'A';

            if (c2 >= 'a' && c2 <= 'z')
                c2 = c2 - 'a' + 'A';

            if (c1 != c2)
                return false;
        }

        s1++;
        s2++;
    }

    return true;
}

// Reads memory of the calling program, which might contain anything and change at any time. Raises an exception
// if it can't.
static void read_user_memory(void* dest, const void* src, ULONG length) {
    ProbeForRead((void*)src, length, 1);
    RtlCopyMemory(dest, src, length);
}

// Whether the path of a module of the calling program ends with this name. Can raise an exception.
static bool is_module_name(const UNICODE_STRING* path, const WCHAR* name) {
    WCHAR buf[16];
    UNICODE_STRING us1, us2;

    us1.Buffer = (WCHAR*)name;
    us1.Length = us1.MaximumLength = (USHORT)(wcslen(name) * sizeof(WCHAR));

    if (path->Length < us1.Length || us1.Length > sizeof(buf))
        return false;

    us2.Buffer = buf;
    us2.Length = us2.MaximumLength = us1.Length;

    read_user_memory(buf, &path->Buffer[(path->Length - us1.Length) / sizeof(WCHAR)], us1.Length);

    return compare_strings(&us1, &us2);
}

#define MAX_MODULES 4096 // a program could make its list go round in circles

// This function exists because we have to lie about our FS type in certain situations.
// MPR!MprGetConnection queries the FS type, and compares it to a whitelist. If it doesn't match,
// it will return ERROR_NO_NET_OR_BAD_PATH, which prevents UAC from working.
// The command mklink refuses to create hard links on anything other than NTFS, so we have to
// blacklist cmd.exe too.

static bool lie_about_fs_type() {
    NTSTATUS Status;
    PROCESS_BASIC_INFORMATION pbi;
    ULONG retlen;
    bool ret = false;
#ifdef _AMD64_
    ULONG_PTR wow64info;
#endif

    /* Not doing a Volkswagen, honest! Some IFS tests won't run if not recognized FS. */
    static const WCHAR* const names[] = { L"MPR.DLL", L"CMD.EXE", L"FSUTIL.EXE", L"STORSVC.DLL", L"IFSTEST.EXE" };

    if (!PsGetCurrentProcess())
        return false;

#ifdef _AMD64_
    Status = ZwQueryInformationProcess(NtCurrentProcess(), ProcessWow64Information, &wow64info, sizeof(wow64info), NULL);

    if (NT_SUCCESS(Status) && wow64info != 0)
        return true;
#endif

    Status = ZwQueryInformationProcess(NtCurrentProcess(), ProcessBasicInformation, &pbi, sizeof(pbi), &retlen);

    if (!NT_SUCCESS(Status)) {
        ERR("ZwQueryInformationProcess returned %08lx\n", Status);
        return false;
    }

    if (!pbi.PebBaseAddress)
        return false;

    // The list belongs to the program, which might be loading a module right now.
    try {
        PPEB_LDR_DATA ldr;
        LIST_ENTRY *head, *le;
        unsigned int num;

        read_user_memory(&ldr, &pbi.PebBaseAddress->Ldr, sizeof(ldr));

        if (ldr) {
            head = &ldr->InMemoryOrderModuleList;
            read_user_memory(&le, &head->Flink, sizeof(le));

            for (num = 0; le != head && num < MAX_MODULES && !ret; num++) {
                LDR_DATA_TABLE_ENTRY entry;
                bool blacklist = false;
                unsigned int i;

                read_user_memory(&entry, CONTAINING_RECORD(le, LDR_DATA_TABLE_ENTRY, InMemoryOrderLinks), sizeof(entry));

                for (i = 0; i < sizeof(names) / sizeof(names[0]) && !blacklist; i++) {
                    blacklist = is_module_name(&entry.FullDllName, names[i]);
                }

                if (blacklist) {
                    void** frames;
                    ULONG num_frames, j;

                    frames = ExAllocatePoolWithTag(PagedPool, 256 * sizeof(void*), ALLOC_TAG);
                    if (!frames) {
                        ERR("out of memory\n");
                        break;
                    }

                    num_frames = RtlWalkFrameChain(frames, 256, 1);

                    for (j = 0; j < num_frames && !ret; j++) {
                        // entry.Reserved3[1] appears to be the image size
                        if (frames[j] >= entry.DllBase && (ULONG_PTR)frames[j] <= (ULONG_PTR)entry.DllBase + (ULONG_PTR)entry.Reserved3[1])
                            ret = true;
                    }

                    ExFreePool(frames);
                }

                le = entry.InMemoryOrderLinks.Flink;
            }
        }
    } except (EXCEPTION_EXECUTE_HANDLER) {
        TRACE("exception %08lx\n", GetExceptionCode());
        ret = false;
    }

    return ret;
}

// version of RtlUTF8ToUnicodeN for Vista and below
NTSTATUS utf8_to_utf16(WCHAR* dest, ULONG dest_max, ULONG* dest_len, char* src, ULONG src_len) {
    NTSTATUS Status = STATUS_SUCCESS;
    uint8_t* in = (uint8_t*)src;
    uint16_t* out = (uint16_t*)dest;
    ULONG needed = 0, left = dest_max / sizeof(uint16_t);

    for (ULONG i = 0; i < src_len; i++) {
        uint32_t cp;

        if (!(in[i] & 0x80))
            cp = in[i];
        else if ((in[i] & 0xe0) == 0xc0) {
            if (i == src_len - 1 || (in[i+1] & 0xc0) != 0x80) {
                cp = 0xfffd;
                Status = STATUS_SOME_NOT_MAPPED;
            } else {
                cp = ((in[i] & 0x1f) << 6) | (in[i+1] & 0x3f);
                i++;
            }
        } else if ((in[i] & 0xf0) == 0xe0) {
            if (i + 2 >= src_len || (in[i+1] & 0xc0) != 0x80 || (in[i+2] & 0xc0) != 0x80) {
                cp = 0xfffd;
                Status = STATUS_SOME_NOT_MAPPED;
            } else {
                cp = ((in[i] & 0xf) << 12) | ((in[i+1] & 0x3f) << 6) | (in[i+2] & 0x3f);
                i += 2;
            }
        } else if ((in[i] & 0xf8) == 0xf0) {
            if (i + 3 >= src_len || (in[i+1] & 0xc0) != 0x80 || (in[i+2] & 0xc0) != 0x80 || (in[i+3] & 0xc0) != 0x80) {
                cp = 0xfffd;
                Status = STATUS_SOME_NOT_MAPPED;
            } else {
                cp = ((in[i] & 0x7) << 18) | ((in[i+1] & 0x3f) << 12) | ((in[i+2] & 0x3f) << 6) | (in[i+3] & 0x3f);
                i += 3;
            }
        } else {
            cp = 0xfffd;
            Status = STATUS_SOME_NOT_MAPPED;
        }

        if (cp > 0x10ffff) {
            cp = 0xfffd;
            Status = STATUS_SOME_NOT_MAPPED;
        }

        if (cp <= 0xffff)
            needed += sizeof(uint16_t);
        else
            needed += 2 * sizeof(uint16_t);

        if (dest) {
            if (cp <= 0xffff) {
                if (left < 1)
                    return STATUS_BUFFER_OVERFLOW;

                *out = (uint16_t)cp;
                out++;

                left--;
            } else {
                if (left < 2)
                    return STATUS_BUFFER_OVERFLOW;

                cp -= 0x10000;

                *out = 0xd800 | ((cp & 0xffc00) >> 10);
                out++;

                *out = 0xdc00 | (cp & 0x3ff);
                out++;

                left -= 2;
            }
        }
    }

    if (dest_len)
        *dest_len = needed;

    return Status;
}

// version of RtlUnicodeToUTF8N for Vista and below
NTSTATUS utf16_to_utf8(char* dest, ULONG dest_max, ULONG* dest_len, WCHAR* src, ULONG src_len) {
    NTSTATUS Status = STATUS_SUCCESS;
    uint16_t* in = (uint16_t*)src;
    uint8_t* out = (uint8_t*)dest;
    ULONG in_len = src_len / sizeof(uint16_t);
    ULONG needed = 0, left = dest_max;

    for (ULONG i = 0; i < in_len; i++) {
        uint32_t cp = *in;
        in++;

        if ((cp & 0xfc00) == 0xd800) {
            if (i == in_len - 1 || (*in & 0xfc00) != 0xdc00) {
                cp = 0xfffd;
                Status = STATUS_SOME_NOT_MAPPED;
            } else {
                cp = (cp & 0x3ff) << 10;
                cp |= *in & 0x3ff;
                cp += 0x10000;

                in++;
                i++;
            }
        } else if ((cp & 0xfc00) == 0xdc00) {
            cp = 0xfffd;
            Status = STATUS_SOME_NOT_MAPPED;
        }

        if (cp > 0x10ffff) {
            cp = 0xfffd;
            Status = STATUS_SOME_NOT_MAPPED;
        }

        if (dest) {
            if (cp < 0x80) {
                if (left < 1)
                    return STATUS_BUFFER_OVERFLOW;

                *out = (uint8_t)cp;
                out++;

                left--;
            } else if (cp < 0x800) {
                if (left < 2)
                    return STATUS_BUFFER_OVERFLOW;

                *out = 0xc0 | ((cp & 0x7c0) >> 6);
                out++;

                *out = 0x80 | (cp & 0x3f);
                out++;

                left -= 2;
            } else if (cp < 0x10000) {
                if (left < 3)
                    return STATUS_BUFFER_OVERFLOW;

                *out = 0xe0 | ((cp & 0xf000) >> 12);
                out++;

                *out = 0x80 | ((cp & 0xfc0) >> 6);
                out++;

                *out = 0x80 | (cp & 0x3f);
                out++;

                left -= 3;
            } else {
                if (left < 4)
                    return STATUS_BUFFER_OVERFLOW;

                *out = 0xf0 | ((cp & 0x1c0000) >> 18);
                out++;

                *out = 0x80 | ((cp & 0x3f000) >> 12);
                out++;

                *out = 0x80 | ((cp & 0xfc0) >> 6);
                out++;

                *out = 0x80 | (cp & 0x3f);
                out++;

                left -= 4;
            }
        }

        if (cp < 0x80)
            needed++;
        else if (cp < 0x800)
            needed += 2;
        else if (cp < 0x10000)
            needed += 3;
        else
            needed += 4;
    }

    if (dest_len)
        *dest_len = needed;

    return Status;
}

// The label on a damaged volume might not be terminated.
static ULONG get_label_length(const char* label) {
    ULONG len = 0;

    while (len < BTRFS_LABEL_SIZE && label[len] != 0) {
        len++;
    }

    return len;
}

_Dispatch_type_(IRP_MJ_QUERY_VOLUME_INFORMATION)
_Function_class_(DRIVER_DISPATCH)
static NTSTATUS __stdcall drv_query_volume_information(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp) {
    PIO_STACK_LOCATION IrpSp;
    NTSTATUS Status;
    ULONG BytesCopied = 0;
    device_extension* Vcb = DeviceObject->DeviceExtension;
    bool top_level;

    FsRtlEnterFileSystem();

    TRACE("query volume information\n");
    top_level = is_top_level(Irp);

    if (Vcb && Vcb->type == VCB_TYPE_VOLUME) {
        Status = STATUS_INVALID_DEVICE_REQUEST;
        goto end;
    } else if (!Vcb || Vcb->type != VCB_TYPE_FS) {
        Status = STATUS_INVALID_PARAMETER;
        goto end;
    }

    IrpSp = IoGetCurrentIrpStackLocation(Irp);

    Status = STATUS_NOT_IMPLEMENTED;

    switch (IrpSp->Parameters.QueryVolume.FsInformationClass) {
        case FileFsAttributeInformation:
        {
            FILE_FS_ATTRIBUTE_INFORMATION* data = Irp->AssociatedIrp.SystemBuffer;
            bool overflow = false;
            static const WCHAR ntfs[] = L"NTFS";
            static const WCHAR btrfs[] = L"Btrfs";
            const WCHAR* fs_name;
            ULONG fs_name_len, orig_fs_name_len;

            if (Irp->RequestorMode == UserMode && lie_about_fs_type()) {
                fs_name = ntfs;
                orig_fs_name_len = fs_name_len = sizeof(ntfs) - sizeof(WCHAR);
            } else {
                fs_name = btrfs;
                orig_fs_name_len = fs_name_len = sizeof(btrfs) - sizeof(WCHAR);
            }

            TRACE("FileFsAttributeInformation\n");

            if (IrpSp->Parameters.QueryVolume.Length < sizeof(FILE_FS_ATTRIBUTE_INFORMATION) - sizeof(WCHAR) + fs_name_len) {
                if (IrpSp->Parameters.QueryVolume.Length > sizeof(FILE_FS_ATTRIBUTE_INFORMATION) - sizeof(WCHAR))
                    fs_name_len = IrpSp->Parameters.QueryVolume.Length - sizeof(FILE_FS_ATTRIBUTE_INFORMATION) + sizeof(WCHAR);
                else
                    fs_name_len = 0;

                overflow = true;
            }

            data->FileSystemAttributes = FILE_CASE_PRESERVED_NAMES | FILE_CASE_SENSITIVE_SEARCH |
                                         FILE_UNICODE_ON_DISK | FILE_NAMED_STREAMS | FILE_SUPPORTS_HARD_LINKS | FILE_PERSISTENT_ACLS |
                                         FILE_SUPPORTS_REPARSE_POINTS | FILE_SUPPORTS_SPARSE_FILES | FILE_SUPPORTS_OBJECT_IDS |
                                         FILE_SUPPORTS_OPEN_BY_FILE_ID | FILE_SUPPORTS_EXTENDED_ATTRIBUTES | FILE_SUPPORTS_BLOCK_REFCOUNTING |
                                         FILE_SUPPORTS_POSIX_UNLINK_RENAME;
            if (Vcb->readonly)
                data->FileSystemAttributes |= FILE_READ_ONLY_VOLUME;

            // should also be FILE_FILE_COMPRESSION when supported
            data->MaximumComponentNameLength = 255; // FIXME - check
            data->FileSystemNameLength = orig_fs_name_len;
            RtlCopyMemory(data->FileSystemName, fs_name, fs_name_len);

            BytesCopied = sizeof(FILE_FS_ATTRIBUTE_INFORMATION) - sizeof(WCHAR) + fs_name_len;
            Status = overflow ? STATUS_BUFFER_OVERFLOW : STATUS_SUCCESS;
            break;
        }

        case FileFsDeviceInformation:
        {
            FILE_FS_DEVICE_INFORMATION* ffdi = Irp->AssociatedIrp.SystemBuffer;

            TRACE("FileFsDeviceInformation\n");

            ffdi->DeviceType = FILE_DEVICE_DISK;

            ExAcquireResourceSharedLite(&Vcb->tree_lock, true);
            ffdi->Characteristics = Vcb->Vpb->RealDevice->Characteristics;
            ExReleaseResourceLite(&Vcb->tree_lock);

            if (Vcb->readonly)
                ffdi->Characteristics |= FILE_READ_ONLY_DEVICE;
            else
                ffdi->Characteristics &= ~FILE_READ_ONLY_DEVICE;

            BytesCopied = sizeof(FILE_FS_DEVICE_INFORMATION);
            Status = STATUS_SUCCESS;

            break;
        }

        case FileFsFullSizeInformation:
        {
            FILE_FS_FULL_SIZE_INFORMATION* ffsi = Irp->AssociatedIrp.SystemBuffer;

            TRACE("FileFsFullSizeInformation\n");

            calculate_total_space(Vcb, (uint64_t*)&ffsi->TotalAllocationUnits.QuadPart, (uint64_t*)&ffsi->ActualAvailableAllocationUnits.QuadPart,
                                  (uint64_t*)&ffsi->CallerAvailableAllocationUnits.QuadPart);
            ffsi->SectorsPerAllocationUnit = Vcb->superblock.sectorsize / 512;
            ffsi->BytesPerSector = 512;

            BytesCopied = sizeof(FILE_FS_FULL_SIZE_INFORMATION);
            Status = STATUS_SUCCESS;

            break;
        }

        case FileFsObjectIdInformation:
        {
            FILE_FS_OBJECTID_INFORMATION* ffoi = Irp->AssociatedIrp.SystemBuffer;

            TRACE("FileFsObjectIdInformation\n");

            RtlCopyMemory(ffoi->ObjectId, Vcb->superblock.fsid, sizeof(UCHAR) * 16);
            RtlZeroMemory(ffoi->ExtendedInfo, sizeof(ffoi->ExtendedInfo));

            BytesCopied = sizeof(FILE_FS_OBJECTID_INFORMATION);
            Status = STATUS_SUCCESS;

            break;
        }

        case FileFsSizeInformation:
        {
            FILE_FS_SIZE_INFORMATION* ffsi = Irp->AssociatedIrp.SystemBuffer;
            uint64_t freespace;

            TRACE("FileFsSizeInformation\n");

            calculate_total_space(Vcb, (uint64_t*)&ffsi->TotalAllocationUnits.QuadPart, &freespace, (uint64_t*)&ffsi->AvailableAllocationUnits.QuadPart);
            ffsi->SectorsPerAllocationUnit = Vcb->superblock.sectorsize / 512;
            ffsi->BytesPerSector = 512;

            BytesCopied = sizeof(FILE_FS_SIZE_INFORMATION);
            Status = STATUS_SUCCESS;

            break;
        }

        case FileFsVolumeInformation:
        {
            FILE_FS_VOLUME_INFORMATION* data = Irp->AssociatedIrp.SystemBuffer;
            FILE_FS_VOLUME_INFORMATION ffvi;
            bool overflow = false;
            ULONG label_len, orig_label_len;

            TRACE("FileFsVolumeInformation\n");
            TRACE("max length = %lu\n", IrpSp->Parameters.QueryVolume.Length);

            ExAcquireResourceSharedLite(&Vcb->tree_lock, true);

            Status = utf8_to_utf16(NULL, 0, &label_len, Vcb->superblock.label, get_label_length(Vcb->superblock.label));
            if (!NT_SUCCESS(Status)) {
                ERR("utf8_to_utf16 returned %08lx\n", Status);
                ExReleaseResourceLite(&Vcb->tree_lock);
                break;
            }

            orig_label_len = label_len;

            if (IrpSp->Parameters.QueryVolume.Length < offsetof(FILE_FS_VOLUME_INFORMATION, VolumeLabel) + label_len) {
                if (IrpSp->Parameters.QueryVolume.Length > offsetof(FILE_FS_VOLUME_INFORMATION, VolumeLabel))
                    label_len = IrpSp->Parameters.QueryVolume.Length - offsetof(FILE_FS_VOLUME_INFORMATION, VolumeLabel);
                else
                    label_len = 0;

                overflow = true;
            }

            TRACE("label_len = %lu\n", label_len);

            RtlZeroMemory(&ffvi, offsetof(FILE_FS_VOLUME_INFORMATION, VolumeLabel));

            ffvi.VolumeSerialNumber = Vcb->superblock.fsid[12] << 24 | Vcb->superblock.fsid[13] << 16 | Vcb->superblock.fsid[14] << 8 | Vcb->superblock.fsid[15];
            ffvi.VolumeLabelLength = orig_label_len;

            RtlCopyMemory(data, &ffvi, min(offsetof(FILE_FS_VOLUME_INFORMATION, VolumeLabel), IrpSp->Parameters.QueryVolume.Length));

            if (label_len > 0) {
                ULONG bytecount;

                Status = utf8_to_utf16(&data->VolumeLabel[0], label_len, &bytecount, Vcb->superblock.label, get_label_length(Vcb->superblock.label));
                if (!NT_SUCCESS(Status) && Status != STATUS_BUFFER_OVERFLOW) {
                    ERR("utf8_to_utf16 returned %08lx\n", Status);
                    ExReleaseResourceLite(&Vcb->tree_lock);
                    break;
                }

                TRACE("label = %.*S\n", (int)(label_len / sizeof(WCHAR)), data->VolumeLabel);
            }

            ExReleaseResourceLite(&Vcb->tree_lock);

            BytesCopied = offsetof(FILE_FS_VOLUME_INFORMATION, VolumeLabel) + label_len;
            Status = overflow ? STATUS_BUFFER_OVERFLOW : STATUS_SUCCESS;
            break;
        }

#ifdef _MSC_VER // not in mingw yet
        case FileFsSectorSizeInformation:
        {
            FILE_FS_SECTOR_SIZE_INFORMATION* data = Irp->AssociatedIrp.SystemBuffer;

            data->LogicalBytesPerSector = Vcb->superblock.sectorsize;
            data->PhysicalBytesPerSectorForAtomicity = Vcb->superblock.sectorsize;
            data->PhysicalBytesPerSectorForPerformance = Vcb->superblock.sectorsize;
            data->FileSystemEffectivePhysicalBytesPerSectorForAtomicity = Vcb->superblock.sectorsize;
            data->ByteOffsetForSectorAlignment = 0;
            data->ByteOffsetForPartitionAlignment = 0;

            data->Flags = SSINFO_FLAGS_ALIGNED_DEVICE | SSINFO_FLAGS_PARTITION_ALIGNED_ON_DEVICE;

            if (Vcb->trim && !Vcb->options.no_trim)
                data->Flags |= SSINFO_FLAGS_TRIM_ENABLED;

            BytesCopied = sizeof(FILE_FS_SECTOR_SIZE_INFORMATION);
            Status = STATUS_SUCCESS;

            break;
        }
#endif

        default:
            Status = STATUS_INVALID_PARAMETER;
            WARN("unknown FsInformationClass %u\n", IrpSp->Parameters.QueryVolume.FsInformationClass);
            break;
    }

    if (!NT_SUCCESS(Status) && Status != STATUS_BUFFER_OVERFLOW)
        Irp->IoStatus.Information = 0;
    else
        Irp->IoStatus.Information = BytesCopied;

end:
    Irp->IoStatus.Status = Status;

    IoCompleteRequest( Irp, IO_DISK_INCREMENT );

    if (top_level)
        IoSetTopLevelIrp(NULL);

    TRACE("query volume information returning %08lx\n", Status);

    FsRtlExitFileSystem();

    return Status;
}

_Function_class_(IO_COMPLETION_ROUTINE)
static NTSTATUS __stdcall read_completion(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp, _In_ PVOID conptr) {
    read_context* context = conptr;

    UNUSED(DeviceObject);

    context->iosb = Irp->IoStatus;
    KeSetEvent(&context->Event, 0, false);

    return STATUS_MORE_PROCESSING_REQUIRED;
}

NTSTATUS create_root(_In_ _Requires_exclusive_lock_held_(_Curr_->tree_lock) device_extension* Vcb, _In_ uint64_t id,
                     _Out_ root** rootptr, _In_ bool no_tree, _In_ uint64_t offset, _In_opt_ PIRP Irp) {
    NTSTATUS Status;
    root* r;
    struct btrfs_root_item* ri;
    traverse_ptr tp;

    r = ExAllocatePoolWithTag(PagedPool, sizeof(root), ALLOC_TAG);
    if (!r) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    r->nonpaged = ExAllocatePoolWithTag(NonPagedPool, sizeof(root_nonpaged), ALLOC_TAG);
    if (!r->nonpaged) {
        ERR("out of memory\n");
        ExFreePool(r);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    ri = ExAllocatePoolWithTag(PagedPool, sizeof(struct btrfs_root_item), ALLOC_TAG);
    if (!ri) {
        ERR("out of memory\n");

        ExFreePool(r->nonpaged);
        ExFreePool(r);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    r->id = id;
    r->treeholder.address = 0;
    r->treeholder.generation = Vcb->superblock.generation;
    r->treeholder.tree = NULL;
    r->committed_address = 0;
    r->committed_generation = 0;
    r->lastinode = 0;
    r->lastinode_unknown = false;
    r->dirty = false;
    r->received = false;
    r->reserved = NULL;
    r->parent = 0;
    r->send_ops = 0;
    RtlZeroMemory(&r->root_item, sizeof(struct btrfs_root_item));
    r->root_item.refs = 1;
    r->fcbs_version = 0;
    r->checked_for_orphans = true;
    r->dropped = false;
    init_fcb_lists(r);

    RtlCopyMemory(ri, &r->root_item, sizeof(struct btrfs_root_item));

    // We ask here for a traverse_ptr to the item we're inserting, so we can
    // copy some of the tree's variables

    Status = insert_tree_item(Vcb, Vcb->root_root, id, BTRFS_ROOT_ITEM_KEY, offset, ri, sizeof(struct btrfs_root_item), &tp, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("insert_tree_item returned %08lx\n", Status);
        ExFreePool(ri);
        ExFreePool(r->nonpaged);
        ExFreePool(r);
        return Status;
    }

    ExInitializeResourceLite(&r->nonpaged->load_tree_lock);

    InsertTailList(&Vcb->roots, &r->list_entry);

    if (!no_tree) {
        tree* t = ExAllocatePoolWithTag(PagedPool, sizeof(tree), ALLOC_TAG);
        if (!t) {
            ERR("out of memory\n");

            delete_tree_item(Vcb, &tp);

            // it's in the volume's list of roots, and Windows has its lock in its list of resources
            RemoveEntryList(&r->list_entry);
            ExDeleteResourceLite(&r->nonpaged->load_tree_lock);

            ExFreePool(r->nonpaged);
            ExFreePool(r); // ri still belongs to the deleted item
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        t->nonpaged = NULL;

        t->is_unique = true;
        t->uniqueness_determined = true;
        t->own_data = true;
        t->write = false;
        t->used = true;
        t->buf = NULL;

        r->treeholder.tree = t;

        RtlZeroMemory(&t->header, sizeof(struct btrfs_header));
        memcpy(t->header.fsid, tp.tree->header.fsid, BTRFS_UUID_SIZE);
        t->header.bytenr = 0;
        t->header.flags = (BTRFS_MIXED_BACKREF_REV << BTRFS_BACKREF_REV_SHIFT) | BTRFS_HEADER_FLAG_WRITTEN;
        memcpy(t->header.chunk_tree_uuid, tp.tree->header.chunk_tree_uuid,
               BTRFS_UUID_SIZE);
        t->header.generation = Vcb->superblock.generation;
        t->header.owner = id;
        t->header.nritems = 0;
        t->header.level = 0;

        t->has_address = false;
        t->size = 0;
        t->Vcb = Vcb;
        t->parent = NULL;
        t->paritem = NULL;
        t->root = r;

        InitializeListHead(&t->itemlist);
        t->marks = NULL;
        t->num_marks = t->max_marks = 0;

        t->new_address = 0;
        t->has_new_address = false;
        t->updated_extents = false;

        InsertTailList(&Vcb->trees, &t->list_entry);
        t->list_entry_hash.Flink = NULL;

        set_tree_dirty(t);
        Vcb->need_write = true;
    }

    *rootptr = r;

    return STATUS_SUCCESS;
}

static NTSTATUS set_label(_In_ device_extension* Vcb, _In_ FILE_FS_LABEL_INFORMATION* ffli, _In_ ULONG length) {
    ULONG utf8len;
    NTSTATUS Status;
    ULONG vollen, i;

    if (length < offsetof(FILE_FS_LABEL_INFORMATION, VolumeLabel) ||
        ffli->VolumeLabelLength > length - offsetof(FILE_FS_LABEL_INFORMATION, VolumeLabel))
        return STATUS_INVALID_PARAMETER;

    TRACE("label = %.*S\n", (int)(ffli->VolumeLabelLength / sizeof(WCHAR)), ffli->VolumeLabel);

    vollen = ffli->VolumeLabelLength;

    for (i = 0; i < ffli->VolumeLabelLength / sizeof(WCHAR); i++) {
        if (ffli->VolumeLabel[i] == 0) {
            vollen = i * sizeof(WCHAR);
            break;
        } else if (ffli->VolumeLabel[i] == '/' || ffli->VolumeLabel[i] == '\\') {
            Status = STATUS_INVALID_VOLUME_LABEL;
            goto end;
        }
    }

    if (vollen == 0) {
        utf8len = 0;
    } else {
        Status = utf16_to_utf8(NULL, 0, &utf8len, ffli->VolumeLabel, vollen);
        if (!NT_SUCCESS(Status))
            goto end;

        if (utf8len >= BTRFS_LABEL_SIZE) { // it ends with a zero
            Status = STATUS_INVALID_VOLUME_LABEL;
            goto end;
        }
    }

    ExAcquireResourceExclusiveLite(&Vcb->tree_lock, true);

    if (utf8len > 0) {
        Status = utf16_to_utf8((PCHAR)&Vcb->superblock.label, BTRFS_LABEL_SIZE, &utf8len, ffli->VolumeLabel, vollen);
        if (!NT_SUCCESS(Status))
            goto release;
    } else
        Status = STATUS_SUCCESS;

    if (utf8len < BTRFS_LABEL_SIZE)
        RtlZeroMemory(Vcb->superblock.label + utf8len, BTRFS_LABEL_SIZE - utf8len);

    Vcb->need_write = true;

release:
    ExReleaseResourceLite(&Vcb->tree_lock);

end:
    TRACE("returning %08lx\n", Status);

    return Status;
}

_Dispatch_type_(IRP_MJ_SET_VOLUME_INFORMATION)
_Function_class_(DRIVER_DISPATCH)
static NTSTATUS __stdcall drv_set_volume_information(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp) {
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    device_extension* Vcb = DeviceObject->DeviceExtension;
    NTSTATUS Status;
    bool top_level;

    FsRtlEnterFileSystem();

    TRACE("set volume information\n");

    top_level = is_top_level(Irp);

    if (Vcb && Vcb->type == VCB_TYPE_VOLUME) {
        Status = STATUS_INVALID_DEVICE_REQUEST;
        goto end;
    } else if (!Vcb || Vcb->type != VCB_TYPE_FS) {
        Status = STATUS_INVALID_PARAMETER;
        goto end;
    }

    Status = STATUS_NOT_IMPLEMENTED;

    if (Vcb->readonly) {
        Status = STATUS_MEDIA_WRITE_PROTECTED;
        goto end;
    }

    if (Vcb->removing || Vcb->locked) {
        Status = STATUS_ACCESS_DENIED;
        goto end;
    }

    switch (IrpSp->Parameters.SetVolume.FsInformationClass) {
        case FileFsControlInformation:
            FIXME("STUB: FileFsControlInformation\n");
            break;

        case FileFsLabelInformation:
            TRACE("FileFsLabelInformation\n");

            Status = set_label(Vcb, Irp->AssociatedIrp.SystemBuffer, IrpSp->Parameters.SetVolume.Length);
            break;

        case FileFsObjectIdInformation:
            FIXME("STUB: FileFsObjectIdInformation\n");
            break;

        default:
            WARN("Unrecognized FsInformationClass 0x%x\n", IrpSp->Parameters.SetVolume.FsInformationClass);
            break;
    }

end:
    Irp->IoStatus.Status = Status;
    Irp->IoStatus.Information = 0;

    TRACE("returning %08lx\n", Status);

    IoCompleteRequest( Irp, IO_NO_INCREMENT );

    if (top_level)
        IoSetTopLevelIrp(NULL);

    FsRtlExitFileSystem();

    return Status;
}

void send_notification_fileref(_In_ file_ref* fileref, _In_ ULONG filter_match, _In_ ULONG action, _In_opt_ PUNICODE_STRING stream) {
    UNICODE_STRING fn;
    NTSTATUS Status;
    ULONG reqlen;
    USHORT name_offset;
    fcb* fcb = fileref->fcb;

    fn.Length = fn.MaximumLength = 0;
    Status = fileref_get_filename(fileref, &fn, NULL, &reqlen);
    if (Status != STATUS_BUFFER_OVERFLOW) {
        ERR("fileref_get_filename returned %08lx\n", Status);
        return;
    }

    if (reqlen > 0xffff) {
        WARN("reqlen was too long for FsRtlNotifyFilterReportChange\n");
        return;
    }

    fn.Buffer = ExAllocatePoolWithTag(PagedPool, reqlen, ALLOC_TAG);
    if (!fn.Buffer) {
        ERR("out of memory\n");
        return;
    }

    fn.MaximumLength = (USHORT)reqlen;
    fn.Length = 0;

    Status = fileref_get_filename(fileref, &fn, &name_offset, &reqlen);
    if (!NT_SUCCESS(Status)) {
        ERR("fileref_get_filename returned %08lx\n", Status);
        ExFreePool(fn.Buffer);
        return;
    }

    FsRtlNotifyFilterReportChange(fcb->Vcb->NotifySync, &fcb->Vcb->DirNotifyList, (PSTRING)&fn, name_offset,
                                  (PSTRING)stream, NULL, filter_match, action, NULL, NULL);
    ExFreePool(fn.Buffer);
}

static void send_notification_fcb(_In_ file_ref* fileref, _In_ ULONG filter_match, _In_ ULONG action, _In_opt_ PUNICODE_STRING stream) {
    fcb* fcb = fileref->fcb;
    LIST_ENTRY* le;
    NTSTATUS Status;

    // no point looking for hardlinks if nlink == 1
    if (fileref->fcb->inode_item.nlink == 1) {
        ExAcquireResourceExclusiveLite(&fcb->Vcb->fileref_lock, true);
        send_notification_fileref(fileref, filter_match, action, stream);
        ExReleaseResourceLite(&fcb->Vcb->fileref_lock);
        return;
    }

    ExAcquireResourceExclusiveLite(&fcb->Vcb->fileref_lock, true);

    le = fcb->hardlinks.Flink;
    while (le != &fcb->hardlinks) {
        hardlink* hl = CONTAINING_RECORD(le, hardlink, list_entry);
        file_ref* parfr;

        Status = open_fileref_by_inode(fcb->Vcb, fcb->subvol, hl->parent, &parfr, NULL);

        if (!NT_SUCCESS(Status))
            ERR("open_fileref_by_inode returned %08lx\n", Status);
        else if (!parfr->deleted) {
            UNICODE_STRING fn;
            ULONG pathlen;

            fn.Length = fn.MaximumLength = 0;
            Status = fileref_get_filename(parfr, &fn, NULL, &pathlen);
            if (Status != STATUS_BUFFER_OVERFLOW) {
                ERR("fileref_get_filename returned %08lx\n", Status);
                free_fileref(parfr);
                break;
            }

            if (parfr != fcb->Vcb->root_fileref)
                pathlen += sizeof(WCHAR);

            if (pathlen + hl->name.Length > 0xffff) {
                WARN("pathlen + hl->name.Length was too long for FsRtlNotifyFilterReportChange\n");
                free_fileref(parfr);
                break;
            }

            fn.MaximumLength = (USHORT)(pathlen + hl->name.Length);
            fn.Buffer = ExAllocatePoolWithTag(PagedPool, fn.MaximumLength, ALLOC_TAG);
            if (!fn.Buffer) {
                ERR("out of memory\n");
                free_fileref(parfr);
                break;
            }

            Status = fileref_get_filename(parfr, &fn, NULL, NULL);
            if (!NT_SUCCESS(Status)) {
                ERR("fileref_get_filename returned %08lx\n", Status);
                free_fileref(parfr);
                ExFreePool(fn.Buffer);
                break;
            }

            if (parfr != fcb->Vcb->root_fileref) {
                fn.Buffer[(pathlen / sizeof(WCHAR)) - 1] = '\\';
                fn.Length += sizeof(WCHAR);
            }

            RtlCopyMemory(&fn.Buffer[pathlen / sizeof(WCHAR)], hl->name.Buffer, hl->name.Length);
            fn.Length += hl->name.Length;

            FsRtlNotifyFilterReportChange(fcb->Vcb->NotifySync, &fcb->Vcb->DirNotifyList, (PSTRING)&fn, (USHORT)pathlen,
                                          (PSTRING)stream, NULL, filter_match, action, NULL, NULL);

            ExFreePool(fn.Buffer);

            free_fileref(parfr);
        }

        le = le->Flink;
    }

    ExReleaseResourceLite(&fcb->Vcb->fileref_lock);
}

typedef struct {
    file_ref* fileref;
    ULONG filter_match;
    ULONG action;
    UNICODE_STRING stream; // copy stored after this struct, as the stream might be gone by the time the work item runs
    PIO_WORKITEM work_item;
    bool merged; // if true, use fileref->changes_to_tell rather than filter_match
} notification_fcb;

_Function_class_(IO_WORKITEM_ROUTINE)
static void __stdcall notification_work_item(PDEVICE_OBJECT DeviceObject, PVOID con) {
    notification_fcb* nf = con;
    device_extension* Vcb = nf->fileref->fcb->Vcb;

    UNUSED(DeviceObject);

    ExAcquireResourceSharedLite(&Vcb->tree_lock, TRUE); // protect us from fileref being reaped

    if (nf->merged) // any change after this needs a new work item
        nf->filter_match = InterlockedExchange(&nf->fileref->changes_to_tell, 0);

    send_notification_fcb(nf->fileref, nf->filter_match, nf->action, nf->stream.Buffer ? &nf->stream : NULL);

    free_fileref(nf->fileref);

    ExReleaseResourceLite(&Vcb->tree_lock);

    IoFreeWorkItem(nf->work_item);

    ExFreePool(nf);

    release_volume(Vcb); // this might free it
}

void queue_notification_fcb(_In_ file_ref* fileref, _In_ ULONG filter_match, _In_ ULONG action, _In_opt_ PUNICODE_STRING stream) {
    bool merged = action == FILE_ACTION_MODIFIED && !stream;
    notification_fcb* nf;
    PIO_WORKITEM work_item;

    // Every write causes at least one notification, and usually nobody is listening. If somebody starts
    // listening at this very moment, it's fine for them to miss this one.
    if (shutting_down || IsListEmpty(&fileref->fcb->Vcb->DirNotifyList))
        return;

    // the work item already queued will report this change as well
    if (merged && InterlockedOr(&fileref->changes_to_tell, filter_match) != 0)
        return;

    if (stream)
        ExAcquireResourceSharedLite(&fileref->fcb->Vcb->name_lock, true);

    nf = ExAllocatePoolWithTag(PagedPool, sizeof(notification_fcb) + (stream ? stream->Length : 0), ALLOC_TAG);
    if (nf) {
        RtlZeroMemory(&nf->stream, sizeof(nf->stream));

        if (stream) {
            nf->stream.Buffer = (WCHAR*)&nf[1];
            nf->stream.Length = nf->stream.MaximumLength = stream->Length;
            RtlCopyMemory(nf->stream.Buffer, stream->Buffer, stream->Length);
        }
    }

    if (stream)
        ExReleaseResourceLite(&fileref->fcb->Vcb->name_lock);

    if (!nf) {
        ERR("out of memory\n");
        goto fail;
    }

    work_item = IoAllocateWorkItem(master_devobj);
    if (!work_item) {
        ERR("out of memory\n");
        ExFreePool(nf);
        goto fail;
    }

    // by the time the work item runs, the volume might have been dismounted and its last file closed
    if (!hold_volume(fileref->fcb->Vcb)) {
        IoFreeWorkItem(work_item);
        ExFreePool(nf);
        goto fail;
    }

    InterlockedIncrement(&fileref->refcount);

    nf->fileref = fileref;
    nf->filter_match = filter_match;
    nf->action = action;
    nf->merged = merged;
    nf->work_item = work_item;

    IoQueueWorkItem(work_item, notification_work_item, DelayedWorkQueue, nf);

    return;

fail:
    if (merged)
        InterlockedExchange(&fileref->changes_to_tell, 0);
}

static void add_dirty_fcb(_In_ fcb* fcb) {
    if (!fcb->dirty) {
        ExAcquireResourceExclusiveLite(&fcb->Vcb->dirty_fcbs_lock, true);

        if (!fcb->dirty) {
#ifdef DEBUG_FCB_REFCOUNTS
            LONG rc;
#endif
            fcb->dirty = true;

#ifdef DEBUG_FCB_REFCOUNTS
            rc = InterlockedIncrement(&fcb->refcount);
            WARN("fcb %p: refcount now %i\n", fcb, rc);
#else
            InterlockedIncrement(&fcb->refcount);
#endif

            InsertTailList(&fcb->Vcb->dirty_fcbs, &fcb->list_entry_dirty);
        }

        ExReleaseResourceLite(&fcb->Vcb->dirty_fcbs_lock);
    }

    fcb->Vcb->need_write = true;
}

void mark_fcb_dirty(_In_ fcb* fcb) {
    fcb->log_changed = true;

    if (fcb->plain_writer != KeGetCurrentThread())
        fcb->log_full = true;

    add_dirty_fcb(fcb);
}

// For a file with a new name whose INODE_ITEM hasn't changed otherwise, except for its times. The log can
// have the names of files known to the last commit, so this doesn't need a commit. New files have to be
// logged again along with their name.
void mark_renamed_fcb_dirty(_In_ fcb* fcb) {
    fcb->log_changed = true;

    if (fcb->created)
        fcb->log_full = true;

    add_dirty_fcb(fcb);
}

void mark_fileref_dirty(_In_ file_ref* fileref) {
    // The name has been deleted, and that's already been committed, so there's nothing left to write. This
    // happens when somebody who still has the file open changes it.
    if (fileref->deleted && !fileref->dc && !fileref->oldutf8.Buffer)
        return;

    if (!fileref->dirty) {
        ExAcquireResourceExclusiveLite(&fileref->fcb->Vcb->dirty_filerefs_lock, true);

        if (!fileref->dirty) {
            fileref->dirty = true;
            increase_fileref_refcount(fileref);

            InsertTailList(&fileref->fcb->Vcb->dirty_filerefs, &fileref->list_entry_dirty);
        }

        ExReleaseResourceLite(&fileref->fcb->Vcb->dirty_filerefs_lock);
    }

    fileref->fcb->Vcb->need_write = true;
}

// Drops a reference unless it's the last one. The last one has to be dropped with unused_mutex held, as the
// object then gets put on a list. This means that a commit doesn't have to search every file in memory for
// those with no references.
static bool drop_reference(_Inout_ LONG* refcount) {
    LONG n = *refcount;

    while (n > 1) {
        LONG now = InterlockedCompareExchange(refcount, n - 1, n);

        if (now == n)
            return true;

        n = now;
    }

    return false;
}

#ifdef DEBUG_FCB_REFCOUNTS
void _free_fcb(_Inout_ fcb* fcb, _In_ const char* func) {
    LONG rc = fcb->refcount - 1;
#else
void free_fcb(_Inout_ fcb* fcb) {
#endif
    if (!drop_reference(&fcb->refcount)) {
        device_extension* Vcb = fcb->Vcb;

        ExAcquireFastMutex(&Vcb->unused_mutex);

        if (InterlockedDecrement(&fcb->refcount) == 0 && !fcb->unused) {
            fcb->unused = true;
            InsertTailList(&Vcb->unused_fcbs, &fcb->list_entry_unused);
        }

        ExReleaseFastMutex(&Vcb->unused_mutex);
    }

#ifdef DEBUG_FCB_REFCOUNTS
    ERR("fcb %p (%s): refcount now %i (subvol %I64x, inode %I64x)\n", fcb, func, rc, fcb->subvol ? fcb->subvol->id : 0, fcb->inode);
#endif
}

void reap_fcb(fcb* fcb) {
    ExAcquireFastMutex(&fcb->Vcb->unused_mutex);

    if (fcb->unused)
        RemoveEntryList(&fcb->list_entry_unused);

    ExReleaseFastMutex(&fcb->Vcb->unused_mutex);

    forget_log_ranges(fcb);

    InterlockedDecrement(&fcb->Vcb->num_fcbs);
    release_data_space(fcb, 0, UINT64_MAX);

    if (fcb->list_entry.Flink) {
        remove_fcb_from_subvol(fcb);

        if (fcb->subvol->dropped && IsListEmpty(&fcb->subvol->fcbs)) {
            free_fcb_hash(fcb->subvol);
            ExDeleteResourceLite(&fcb->subvol->nonpaged->load_tree_lock);
            ExFreePool(fcb->subvol->nonpaged);
            ExFreePool(fcb->subvol);
        }
    }

    if (fcb->list_entry_all.Flink)
        RemoveEntryList(&fcb->list_entry_all);

    ExDeleteResourceLite(&fcb->nonpaged->resource);
    ExDeleteResourceLite(&fcb->nonpaged->paging_resource);
    ExDeleteResourceLite(&fcb->nonpaged->dir_children_lock);

    ExFreeToNPagedLookasideList(&fcb->Vcb->fcb_np_lookaside, fcb->nonpaged);

    if (fcb->sd)
        ExFreePool(fcb->sd);

    if (fcb->adsxattr.Buffer)
        ExFreePool(fcb->adsxattr.Buffer);

    if (fcb->reparse_xattr.Buffer)
        ExFreePool(fcb->reparse_xattr.Buffer);

    if (fcb->ea_xattr.Buffer)
        ExFreePool(fcb->ea_xattr.Buffer);

    if (fcb->adsdata.Buffer)
        ExFreePool(fcb->adsdata.Buffer);

    drop_extent_index(fcb);

    while (!IsListEmpty(&fcb->extents)) {
        LIST_ENTRY* le = RemoveHeadList(&fcb->extents);
        extent* ext = CONTAINING_RECORD(le, extent, list_entry);

        free_csum(ext);

        ExFreePool(ext);
    }

    while (!IsListEmpty(&fcb->hardlinks)) {
        LIST_ENTRY* le = RemoveHeadList(&fcb->hardlinks);
        hardlink* hl = CONTAINING_RECORD(le, hardlink, list_entry);

        if (hl->name.Buffer)
            ExFreePool(hl->name.Buffer);

        if (hl->utf8.Buffer)
            ExFreePool(hl->utf8.Buffer);

        ExFreePool(hl);
    }

    while (!IsListEmpty(&fcb->xattrs)) {
        xattr* xa = CONTAINING_RECORD(RemoveHeadList(&fcb->xattrs), xattr, list_entry);

        ExFreePool(xa);
    }

    while (!IsListEmpty(&fcb->dir_children_index)) {
        LIST_ENTRY* le = RemoveHeadList(&fcb->dir_children_index);
        dir_child* dc = CONTAINING_RECORD(le, dir_child, list_entry_index);

        ExFreePool(dc->utf8.Buffer);
        ExFreePool(dc->name.Buffer);
        ExFreePool(dc->name_uc.Buffer);
        ExFreePool(dc);
    }

    if (fcb->dir_hash)
        ExFreePool(fcb->dir_hash);

    FsRtlTeardownPerStreamContexts(&fcb->Header);
    FsRtlUninitializeFileLock(&fcb->lock);
    FsRtlUninitializeOplock(fcb_oplock(fcb));

    if (fcb->pool_type == NonPagedPool)
        ExFreePool(fcb);
    else
        ExFreeToPagedLookasideList(&fcb->Vcb->fcb_lookaside, fcb);
}

static __inline bool is_mapped_orphan(fcb* fcb) {
    return fcb->mapped_orphan && fcb->inode_item.nlink == 0 && !fcb->deleted;
}

// If the last name of a file is deleted while it's mapped but no longer has any handles, it keeps its data
// until it's unmapped. It becomes an orphan, the same as a file deleted while open.
bool keep_while_mapped(fcb* fcb) {
    LARGE_INTEGER zero;

    zero.QuadPart = 0;

    if (fcb->ads || fcb->type != BTRFS_FT_REG_FILE || !fcb->nonpaged->segment_object.DataSectionObject ||
        MmCanFileBeTruncated(&fcb->nonpaged->segment_object, &zero))
        return false;

    fcb->mapped_orphan = true;
    InterlockedExchange(&fcb->Vcb->mapped_orphans, 1);

    return true;
}

// Frees the extents of these files once nothing refers to them. The change gets written by the next commit,
// or if there isn't one the next mount does it, as after a crash. Called with tree_lock held exclusively,
// after a commit. Returns the number of files added to cached, with a reference taken. These should be passed
// to purge_mapped_orphans after releasing tree_lock.
unsigned int free_mapped_orphans(device_extension* Vcb, fcb** cached) {
    LONG left = 0;
    unsigned int num_cached = 0;
    LIST_ENTRY* le;

    if (!InterlockedExchange(&Vcb->mapped_orphans, 0))
        return 0;

    le = Vcb->all_fcbs.Flink;
    while (le != &Vcb->all_fcbs) {
        fcb* fcb = CONTAINING_RECORD(le, struct _fcb, list_entry_all);
        LIST_ENTRY rollback;
        uint64_t end;

        if (!is_mapped_orphan(fcb)) {
            le = le->Flink;
            continue;
        }

        if (fcb->refcount > 0) {
            if (fcb->nonpaged->segment_object.DataSectionObject && num_cached < MAX_CACHED_ORPHANS) {
                InterlockedIncrement(&fcb->refcount);
                cached[num_cached] = fcb;
                num_cached++;
            }

            left = 1;
            le = le->Flink;
            continue;
        }

        InitializeListHead(&rollback);
        ExAcquireResourceExclusiveLite(fcb->Header.Resource, true);

        end = fcb_extents_end(fcb);

        if (end > 0) {
            NTSTATUS Status = excise_extents(Vcb, fcb, 0, end, NULL, &rollback);

            if (!NT_SUCCESS(Status)) {
                ERR("excise_extents returned %08lx\n", Status);
                do_rollback(Vcb, &rollback);
                ExReleaseResourceLite(fcb->Header.Resource);
                left = 1;
                le = le->Flink;
                continue;
            }

            clear_rollback(&rollback);
        }

        fcb->Header.AllocationSize.QuadPart = 0;
        fcb->Header.FileSize.QuadPart = 0;
        fcb->Header.ValidDataLength.QuadPart = 0;
        set_inode_deleted(fcb);

        ExReleaseResourceLite(fcb->Header.Resource);

        le = le->Flink;
    }

    if (left)
        InterlockedExchange(&Vcb->mapped_orphans, 1);

    return num_cached;
}

// Nobody has the file mapped any more, but its cached pages hold a reference to the file object until Windows
// runs low on memory, so discard them. Called without tree_lock, as writing a page needs it.
void purge_mapped_orphans(fcb** cached, unsigned int num_cached) {
    LARGE_INTEGER zero;
    unsigned int i;

    zero.QuadPart = 0;

    for (i = 0; i < num_cached; i++) {
        fcb* fcb = cached[i];

        ExAcquireResourceExclusiveLite(fcb->Header.Resource, true);
        ExAcquireResourceExclusiveLite(fcb->Header.PagingIoResource, true);

        if (MmCanFileBeTruncated(&fcb->nonpaged->segment_object, &zero))
            CcPurgeCacheSection(&fcb->nonpaged->segment_object, NULL, 0, false);

        ExReleaseResourceLite(fcb->Header.PagingIoResource);
        ExReleaseResourceLite(fcb->Header.Resource);

        free_fcb(fcb);
    }
}

// Frees fcbs that nobody has open. Called with tree_lock held exclusively, so that nobody can find them in
// the meantime.
void reap_fcbs(device_extension* Vcb) {
    LIST_ENTRY keep;

    InitializeListHead(&keep);

    ExAcquireFastMutex(&Vcb->unused_mutex);

    while (!IsListEmpty(&Vcb->unused_fcbs)) {
        fcb* fcb = CONTAINING_RECORD(RemoveHeadList(&Vcb->unused_fcbs), struct _fcb, list_entry_unused);

        if (fcb->refcount == 0 && is_mapped_orphan(fcb) && !Vcb->readonly && !Vcb->removing) {
            // deleted file that was mapped, free_mapped_orphans still has to free its extents
            InsertTailList(&keep, &fcb->list_entry_unused);
            continue;
        }

        fcb->unused = false;

        if (fcb->refcount == 0) {
            ExReleaseFastMutex(&Vcb->unused_mutex);
            reap_fcb(fcb);
            ExAcquireFastMutex(&Vcb->unused_mutex);
        }
    }

    while (!IsListEmpty(&keep)) {
        InsertTailList(&Vcb->unused_fcbs, RemoveHeadList(&keep));
    }

    ExReleaseFastMutex(&Vcb->unused_mutex);
}

void free_fileref(_Inout_ file_ref* fr) {
#if defined(_DEBUG) || defined(DEBUG_FCB_REFCOUNTS)
    LONG rc = fr->refcount - 1;

#ifdef DEBUG_FCB_REFCOUNTS
    ERR("fileref %p: refcount now %i\n", fr, rc);
#endif

#ifdef _DEBUG
    if (rc < 0) {
        ERR("fileref %p: refcount now %li\n", fr, rc);
        int3;
    }
#endif
#endif

    if (!drop_reference(&fr->refcount)) {
        device_extension* Vcb = fr->fcb->Vcb;

        ExAcquireFastMutex(&Vcb->unused_mutex);

        if (InterlockedDecrement(&fr->refcount) == 0 && !fr->unused) {
            fr->unused = true;
            InsertTailList(&Vcb->unused_filerefs, &fr->list_entry_unused);
        }

        ExReleaseFastMutex(&Vcb->unused_mutex);
    }
}

void reap_fileref(device_extension* Vcb, file_ref* fr) {
    // FIXME - do we need a file_ref lock?

    // FIXME - do delete if needed

    // FIXME - throw error if children not empty

    ExAcquireFastMutex(&Vcb->unused_mutex);

    if (fr->unused)
        RemoveEntryList(&fr->list_entry_unused);

    ExReleaseFastMutex(&Vcb->unused_mutex);

    if (fr->fcb->fileref == fr)
        fr->fcb->fileref = NULL;

    if (fr->dc) {
        if (fr->fcb->ads)
            fr->dc->size = fr->fcb->adsdata.Length;

        fr->dc->fileref = NULL;

    }

    if (fr->dead_dc) {
        ExFreePool(fr->dead_dc->name.Buffer);
        ExFreePool(fr->dead_dc->name_uc.Buffer);
        ExFreePool(fr->dead_dc);

        if (fr->dead_utf8)
            ExFreePool(fr->dead_utf8);
    }

    if (fr->list_entry.Flink)
        RemoveEntryList(&fr->list_entry);

    if (fr->parent)
        free_fileref(fr->parent);

    free_fcb(fr->fcb);

    if (fr->oldutf8.Buffer)
        ExFreePool(fr->oldutf8.Buffer);

    ExFreeToPagedLookasideList(&Vcb->fileref_lookaside, fr);
}

// The same for filerefs. Freeing one drops the reference to its parent, which might add that to the list as
// well.
void reap_filerefs(device_extension* Vcb) {
    ExAcquireFastMutex(&Vcb->unused_mutex);

    while (!IsListEmpty(&Vcb->unused_filerefs)) {
        file_ref* fr = CONTAINING_RECORD(RemoveHeadList(&Vcb->unused_filerefs), file_ref, list_entry_unused);

        fr->unused = false;

        if (fr->refcount == 0) {
            ExReleaseFastMutex(&Vcb->unused_mutex);
            reap_fileref(Vcb, fr);
            ExAcquireFastMutex(&Vcb->unused_mutex);
        }
    }

    ExReleaseFastMutex(&Vcb->unused_mutex);
}

static NTSTATUS close_file(_In_ PFILE_OBJECT FileObject, _In_ PIRP Irp) {
    fcb* fcb;
    ccb* ccb;
    file_ref* fileref = NULL;
    device_extension* Vcb;

    UNUSED(Irp);

    TRACE("FileObject = %p\n", FileObject);

    fcb = FileObject->FsContext;
    if (!fcb) {
        TRACE("FCB was NULL, returning success\n");
        return STATUS_SUCCESS;
    }

    Vcb = fcb->Vcb;
    ccb = FileObject->FsContext2;

    TRACE("close called for fcb %p)\n", fcb);

    // FIXME - make sure notification gets sent if file is being deleted

    if (ccb) {
        if (ccb->query_string.Buffer)
            RtlFreeUnicodeString(&ccb->query_string);

        if (ccb->filename.Buffer)
            ExFreePool(ccb->filename.Buffer);

        // FIXME - use refcounts for fileref
        fileref = ccb->fileref;

        // Only take the lock if a send was started through this file. Windows can close a file while we're
        // changing the size of another and hold tree_lock, but somebody waiting for the data of a send has
        // this lock, and its thread needs tree_lock. Nobody can start one now, and once its thread has
        // cleared this it doesn't use the ccb any more.
        if (ccb->send) {
            ExAcquireResourceExclusiveLite(&Vcb->send_load_lock, true);

            if (ccb->send) {
                ccb->send->cancelling = true;
                KeSetEvent(&ccb->send->cleared_event, 0, false);
            }

            ExReleaseResourceLite(&Vcb->send_load_lock);

            while (ccb->send) {
                ExAcquireResourceExclusiveLite(&Vcb->send_load_lock, true);
                ExReleaseResourceLite(&Vcb->send_load_lock);
            }
        }

        ExFreePool(ccb);
    }

    CcUninitializeCacheMap(FileObject, NULL, NULL);

    if (Vcb->Vpb->Flags & VPB_MOUNTED) {
        if (fileref)
            free_fileref(fileref);
        else
            free_fcb(fcb);
    }

    release_volume(Vcb); // do this last, as another close could free the volume after this

    return STATUS_SUCCESS;
}

static void free_root_file(_In_ device_extension* Vcb) {
    PFILE_OBJECT root_file = Vcb->root_file;
    CACHE_UNINITIALIZE_EVENT event;
    LARGE_INTEGER zero;

    // The cache manager has its own reference to the file object. Without this, neither it nor the device it
    // was opened on would ever go away.

    KeInitializeEvent(&event.Event, NotificationEvent, false);
    zero.QuadPart = 0;

    CcUninitializeCacheMap(root_file, &zero, &event);
    KeWaitForSingleObject(&event.Event, Executive, KernelMode, false, NULL);

    // Our volume is gone, so the IRP_MJ_CLOSE for this will go to somebody else.

    ExFreePool(root_file->FsContext2);

    root_file->FsContext = NULL;
    root_file->FsContext2 = Vcb->root_file_vde; // vol_close only decrements its open count if this is set
    root_file->SectionObjectPointer = NULL;

    ObDereferenceObject(root_file);

    if (Vcb->root_file_vpb) {
        KIRQL irql;

        IoAcquireVpbSpinLock(&irql);
        Vcb->root_file_vpb->ReferenceCount--;
        IoReleaseVpbSpinLock(irql);
    }
}

void free_chunk(_In_ _Post_ptr_invalid_ chunk* c) {
    clear_space_list(&c->space);

    clear_space_list(&c->deleting);

    clear_space_list(&c->untrimmed);

    if (c->devices)
        ExFreePool(c->devices);

    ExDeleteResourceLite(&c->range_locks_lock);
    ExDeleteResourceLite(&c->partial_stripes_lock);
    ExDeleteResourceLite(&c->lock);
    ExDeleteResourceLite(&c->changed_extents_lock);

    if (c->changed_index)
        ExFreePool(c->changed_index);

    ExFreePool(c->chunk_item);
    ExFreePool(c);
}

// Don't call this with tree_lock held, as both threads need it to finish. finished is set even if there was
// never a balance or scrub, and it's the last thing in Vcb that the threads touch.
void stop_balance_and_scrub(device_extension* Vcb) {
    if (Vcb->balance.thread) {
        Vcb->balance.paused = false;
        Vcb->balance.stopping = true;
        KeSetEvent(&Vcb->balance.event, 0, false);
    }

    KeWaitForSingleObject(&Vcb->balance.finished, Executive, KernelMode, false, NULL);

    if (Vcb->scrub.thread) {
        Vcb->scrub.paused = false;
        Vcb->scrub.stopping = true;
        KeSetEvent(&Vcb->scrub.event, 0, false);
    }

    KeWaitForSingleObject(&Vcb->scrub.finished, Executive, KernelMode, false, NULL);
}

// Initializes everything a volume needs before anything is read from its disks. free_volume undoes this and
// frees whatever has been loaded since, so that a mount can fail at any point.
static void init_volume(_Out_ device_extension* Vcb) {
    unsigned int j;

    RtlZeroMemory(Vcb, sizeof(device_extension));
    Vcb->type = VCB_TYPE_FS;

    ExInitializeResourceLite(&Vcb->tree_lock);
    ExInitializeResourceLite(&Vcb->log_lock);
    ExInitializeFastMutex(&Vcb->log_requests_lock);
    InitializeListHead(&Vcb->log_requests);
    ExInitializeResourceLite(&Vcb->load_lock);
    ExInitializeResourceLite(&Vcb->fcb_lock);
    ExInitializeResourceLite(&Vcb->fileref_lock);
    ExInitializeResourceLite(&Vcb->name_lock);
    ExInitializeResourceLite(&Vcb->chunk_lock);
    ExInitializeResourceLite(&Vcb->dirty_fcbs_lock);
    ExInitializeResourceLite(&Vcb->dirty_filerefs_lock);
    ExInitializeResourceLite(&Vcb->dirty_subvols_lock);
    ExInitializeResourceLite(&Vcb->scrub.stats_lock);
    ExInitializeResourceLite(&Vcb->send_load_lock);

    ExInitializeFastMutex(&Vcb->reserve_mutex);
    ExInitializeFastMutex(&Vcb->trees_list_mutex);

    KeInitializeEvent(&Vcb->balance.finished, NotificationEvent, true); // none running yet
    KeInitializeEvent(&Vcb->scrub.finished, NotificationEvent, true);
    KeInitializeEvent(&Vcb->flush_thread_finished, NotificationEvent, false);
    KeInitializeTimer(&Vcb->flush_thread_timer);

    InitializeListHead(&Vcb->devices);
    InitializeListHead(&Vcb->roots);
    InitializeListHead(&Vcb->drop_roots);
    InitializeListHead(&Vcb->sys_chunks);
    InitializeListHead(&Vcb->chunks);
    InitializeListHead(&Vcb->dropped_chunks);
    init_log(Vcb);
    InitializeListHead(&Vcb->trees);
    InitializeListHead(&Vcb->dirty_trees);

    for (j = 0; j < TREES_HASH_SIZE; j++) {
        InitializeListHead(&Vcb->trees_hash[j]);
    }

    InitializeListHead(&Vcb->all_fcbs);
    InitializeListHead(&Vcb->unused_fcbs);
    InitializeListHead(&Vcb->unused_filerefs);
    ExInitializeFastMutex(&Vcb->unused_mutex);
    InitializeListHead(&Vcb->dirty_fcbs);
    InitializeListHead(&Vcb->dirty_filerefs);
    InitializeListHead(&Vcb->dirty_subvols);
    InitializeListHead(&Vcb->send_ops);
    InitializeListHead(&Vcb->DirNotifyList);
    InitializeSListHead(&Vcb->copy_buffers);
    ExInitializeRundownProtection(&Vcb->devices_used);
    KeInitializeEvent(&Vcb->devices_settled, NotificationEvent, true);
    init_side_writes(Vcb);
    InitializeListHead(&Vcb->scrub.errors);

    ExInitializePagedLookasideList(&Vcb->tree_data_lookaside, NULL, NULL, 0, sizeof(tree_data), ALLOC_TAG, 0);
    ExInitializePagedLookasideList(&Vcb->traverse_ptr_lookaside, NULL, NULL, 0, sizeof(traverse_ptr), ALLOC_TAG, 0);
    ExInitializePagedLookasideList(&Vcb->batch_item_lookaside, NULL, NULL, 0, sizeof(batch_item), ALLOC_TAG, 0);
    ExInitializePagedLookasideList(&Vcb->fileref_lookaside, NULL, NULL, 0, sizeof(file_ref), ALLOC_TAG, 0);
    ExInitializePagedLookasideList(&Vcb->fcb_lookaside, NULL, NULL, 0, sizeof(fcb), ALLOC_TAG, 0);
    ExInitializePagedLookasideList(&Vcb->name_bit_lookaside, NULL, NULL, 0, sizeof(name_bit), ALLOC_TAG, 0);
    ExInitializeNPagedLookasideList(&Vcb->range_lock_lookaside, NULL, NULL, 0, sizeof(range_lock), ALLOC_TAG, 0);
    ExInitializeNPagedLookasideList(&Vcb->fcb_np_lookaside, NULL, NULL, 0, sizeof(fcb_nonpaged), ALLOC_TAG, 0);
}

static void free_root(_In_ _Post_ptr_invalid_ root* r) {
    ExDeleteResourceLite(&r->nonpaged->load_tree_lock);
    ExFreePool(r->nonpaged);
    free_fcb_hash(r);
    ExFreePool(r);
}

// Frees everything belonging to a volume, whether or not it was completely mounted. By this point its threads
// have finished and no files are open. The caller has to delete the device itself.
static void free_volume(_In_ device_extension* Vcb) {
    LIST_ENTRY* le;

    free_loaded_trees(Vcb);
    free_log(Vcb);

    if (Vcb->volume_fcb)
        reap_fcb(Vcb->volume_fcb);

    if (Vcb->dummy_fcb)
        reap_fcb(Vcb->dummy_fcb);

    if (Vcb->root_file)
        free_root_file(Vcb);

    if (Vcb->root_fileref) {
        // the driver holds a reference to the root for the lifetime of the volume
        free_fileref(Vcb->root_fileref);
        reap_filerefs(Vcb);
    }

    for (le = Vcb->chunks.Flink; le != &Vcb->chunks; le = le->Flink) {
        chunk* c = CONTAINING_RECORD(le, chunk, list_entry);

        if (c->cache) {
            reap_fcb(c->cache);
            c->cache = NULL;
        }
    }

    while (!IsListEmpty(&Vcb->all_fcbs)) {
        reap_fcb(CONTAINING_RECORD(Vcb->all_fcbs.Flink, struct _fcb, list_entry_all));
    }

    while (!IsListEmpty(&Vcb->sys_chunks)) {
        sys_chunk* sc = CONTAINING_RECORD(RemoveHeadList(&Vcb->sys_chunks), sys_chunk, list_entry);

        ExFreePool(sc->data);
        ExFreePool(sc);
    }

    while (!IsListEmpty(&Vcb->roots)) {
        free_root(CONTAINING_RECORD(RemoveHeadList(&Vcb->roots), root, list_entry));
    }

    // subvolumes whose deletion was never committed
    while (!IsListEmpty(&Vcb->drop_roots)) {
        free_root(CONTAINING_RECORD(RemoveHeadList(&Vcb->drop_roots), root, list_entry));
    }

    while (!IsListEmpty(&Vcb->chunks)) {
        free_chunk(CONTAINING_RECORD(RemoveHeadList(&Vcb->chunks), chunk, list_entry));
    }

    Vcb->chunk_index_ok = false;

    if (Vcb->chunk_index) {
        ExFreePool(Vcb->chunk_index);
        Vcb->chunk_index = NULL;
        Vcb->chunk_index_size = 0;
    }

    while (!IsListEmpty(&Vcb->devices)) {
        device* dev = CONTAINING_RECORD(RemoveHeadList(&Vcb->devices), device, list_entry);

        clear_space_list(&dev->space);

        while (!IsListEmpty(&dev->trim_list)) {
            ExFreePool(CONTAINING_RECORD(RemoveHeadList(&dev->trim_list), space, list_entry));
        }

        ExFreePool(dev);
    }

    while (!IsListEmpty(&Vcb->scrub.errors)) {
        ExFreePool(CONTAINING_RECORD(RemoveHeadList(&Vcb->scrub.errors), scrub_error, list_entry));
    }

    if (Vcb->NotifySync)
        FsRtlNotifyUninitializeSync(&Vcb->NotifySync);

    ExDeleteResourceLite(&Vcb->tree_lock);
    ExDeleteResourceLite(&Vcb->log_lock);
    ExDeleteResourceLite(&Vcb->load_lock);
    ExDeleteResourceLite(&Vcb->fcb_lock);
    ExDeleteResourceLite(&Vcb->fileref_lock);
    ExDeleteResourceLite(&Vcb->name_lock);
    ExDeleteResourceLite(&Vcb->chunk_lock);
    ExDeleteResourceLite(&Vcb->dirty_fcbs_lock);
    ExDeleteResourceLite(&Vcb->dirty_filerefs_lock);
    ExDeleteResourceLite(&Vcb->dirty_subvols_lock);
    ExDeleteResourceLite(&Vcb->scrub.stats_lock);
    ExDeleteResourceLite(&Vcb->send_load_lock);

    ExDeletePagedLookasideList(&Vcb->tree_data_lookaside);
    ExDeletePagedLookasideList(&Vcb->traverse_ptr_lookaside);
    ExDeletePagedLookasideList(&Vcb->batch_item_lookaside);
    ExDeletePagedLookasideList(&Vcb->fileref_lookaside);
    free_copy_buffers(Vcb);
    ExDeletePagedLookasideList(&Vcb->fcb_lookaside);
    ExDeletePagedLookasideList(&Vcb->name_bit_lookaside);
    ExDeleteNPagedLookasideList(&Vcb->range_lock_lookaside);
    ExDeleteNPagedLookasideList(&Vcb->fcb_np_lookaside);
}

// Volume references
//
// open_files counts everything using a volume, i.e. open files plus calls to hold_volume. After a volume has
// been dismounted or its disk removed, Vcb->removing is set, and the volume is freed when the last reference
// is dropped. This only happens in release_volume, where the count reaching 0 and the removal from the list
// happen in one step, so that nobody can find the volume afterwards and it's only freed once.
//
// VcbList_lock is a spin lock, so do nothing else while holding it. To go through all volumes use
// next_volume, which holds a reference to each one in turn.
bool hold_volume(_In_ device_extension* Vcb) {
    KIRQL irql;
    bool there;

    KeAcquireSpinLock(&VcbList_lock, &irql);

    there = !Vcb->gone;

    if (there)
        InterlockedIncrement(&Vcb->open_files);

    KeReleaseSpinLock(&VcbList_lock, irql);

    return there;
}

void add_volume(_In_ device_extension* Vcb) {
    KIRQL irql;

    KeAcquireSpinLock(&VcbList_lock, &irql);
    InsertTailList(&VcbList, &Vcb->list_entry);
    KeReleaseSpinLock(&VcbList_lock, irql);
}

// Returns the volume after Vcb with a reference held, or the first one if Vcb is NULL. Returns NULL after the
// last one. Drops the reference to Vcb.
device_extension* next_volume(_In_opt_ device_extension* Vcb) {
    device_extension* next = NULL;
    LIST_ENTRY* le;
    KIRQL irql;

    KeAcquireSpinLock(&VcbList_lock, &irql);

    le = Vcb ? Vcb->list_entry.Flink : VcbList.Flink;

    if (le != &VcbList) { // volumes that are gone aren't in the list
        next = CONTAINING_RECORD(le, device_extension, list_entry);
        InterlockedIncrement(&next->open_files);
    }

    KeReleaseSpinLock(&VcbList_lock, irql);

    if (Vcb)
        release_volume(Vcb);

    return next;
}

static void uninit(_In_ device_extension* Vcb) {
    uint64_t i;
    PDEVICE_OBJECT mounted_on;
    KIRQL irql;
    NTSTATUS Status;
    LARGE_INTEGER time;

    if (!Vcb->removing) {
        ExAcquireResourceExclusiveLite(&Vcb->tree_lock, true);
        Vcb->removing = true;
        ExReleaseResourceLite(&Vcb->tree_lock);
    }

    // Stop flush_thread before tearing down the volume, VPB, or calcthreads so it can't
    // submit writes/TRIM after dismount or clear calcthreads.event while calcthreads are exiting.
    {
        LARGE_INTEGER wait;

        time.QuadPart = 0;
        wait.QuadPart = -500000; // 50 ms

        do {
            KeSetTimer(&Vcb->flush_thread_timer, time, NULL);
        } while (KeWaitForSingleObject(&Vcb->flush_thread_finished, Executive, KernelMode, false, &wait) == STATUS_TIMEOUT);

        KeCancelTimer(&Vcb->flush_thread_timer);
    }

    leave_volume_device(Vcb);

    IoAcquireVpbSpinLock(&irql);
    // This might have been locked because the disk was removed, and the disk might then have come straight
    // back. Windows refuses to open a device if its VPB is locked, so nothing could be mounted on it again.
    Vcb->Vpb->Flags &= ~(VPB_MOUNTED | VPB_LOCKED);
    Vcb->Vpb->Flags |= VPB_DIRECT_WRITES_ALLOWED;
    Vcb->Vpb->DeviceObject = NULL;
    IoReleaseVpbSpinLock(irql);

    stop_balance_and_scrub(Vcb);

    cancel_sends(Vcb);

    Status = registry_mark_volume_unmounted(Vcb->superblock.fsid);
    if (!NT_SUCCESS(Status) && Status != STATUS_TOO_LATE)
        WARN("registry_mark_volume_unmounted returned %08lx\n", Status);

    for (i = 0; i < Vcb->calcthreads.num_threads; i++) {
        Vcb->calcthreads.threads[i].quit = true;
    }

    KeSetEvent(&Vcb->calcthreads.event, 0, false);

    for (i = 0; i < Vcb->calcthreads.num_threads; i++) {
        KeWaitForSingleObject(&Vcb->calcthreads.threads[i].finished, Executive, KernelMode, false, NULL);

        ZwClose(Vcb->calcthreads.threads[i].handle);
    }

    ExFreePool(Vcb->calcthreads.threads);

    free_volume(Vcb);

    ZwClose(Vcb->flush_thread_handle);

    // Don't call IoDetachDevice(Vcb->devobj) here. The device attached to ours belongs to the filter manager,
    // so it isn't ours to detach. Deleting our device notifies it through FastIoDetachDevice, and it then
    // frees its volume and drops its reference to the device we were mounted on. If we detach it ourselves it
    // never does that, and the device and its driver stay loaded until a restart.

    // The I/O manager frees a device's VPB when it deletes the device. But unless it's been given a new one,
    // this VPB is still being used by the device we were mounted on.

    IoAcquireVpbSpinLock(&irql);

    if (Vcb->Vpb->RealDevice->Vpb == Vcb->Vpb) {
        Vcb->devobj->Vpb = NULL;
        Vcb->Vpb->ReferenceCount--;
    }

    IoReleaseVpbSpinLock(irql);

    mounted_on = Vcb->mounted_on;

    IoDeleteDevice(Vcb->devobj);

    // drop the reference that the I/O manager took when mounting
    ObDereferenceObject(mounted_on);
}

// Drops a reference taken by hold_volume or by opening a file. This might free the volume.
void release_volume(_In_ device_extension* Vcb) {
    KIRQL irql;
    bool last;

    KeAcquireSpinLock(&VcbList_lock, &irql);

    last = InterlockedDecrement(&Vcb->open_files) == 0 && Vcb->removing && !Vcb->gone;

    if (last) {
        Vcb->gone = true;

        if (Vcb->list_entry.Flink) // not in the list if the mount never finished
            RemoveEntryList(&Vcb->list_entry);
    }

    KeReleaseSpinLock(&VcbList_lock, irql);

    if (last)
        uninit(Vcb);
}

// Returns the sector-aligned end of a file's extents. This can be past the end of the file if space was
// preallocated (FileAllocationInformation, or an allocation size when creating it). Deleting a file has to
// drop all of its extents, as otherwise the preallocated ones keep their references forever.
uint64_t fcb_extents_end(fcb* fcb) {
    uint64_t end = sector_align(fcb->inode_item.size, fcb->Vcb->superblock.sectorsize);
    LIST_ENTRY* le;

    for (le = fcb->extents.Flink; le != &fcb->extents; le = le->Flink) {
        extent* ext = CONTAINING_RECORD(le, extent, list_entry);
        uint64_t len;

        if (ext->ignore)
            continue;

        if (ext->extent_data.type == BTRFS_FILE_EXTENT_INLINE)
            len = ext->extent_data.ram_bytes;
        else
            len = ext->extent_data.num_bytes;

        if (ext->offset + len > end)
            end = sector_align(ext->offset + len, fcb->Vcb->superblock.sectorsize);
    }

    return end;
}

// Marks an inode or stream as deleted, for the next commit to remove. Its extents have to have been dropped
// already. Deleting an inode also deletes all its streams, whichever name they were opened by, as any stream
// left out would get written after the inode is gone.
void set_inode_deleted(_In_ fcb* fcb) {
    device_extension* Vcb = fcb->Vcb;

    fcb->deleted = true;
    mark_fcb_dirty(fcb);

    if (fcb->ads)
        return;

    acquire_fcb_lock_shared(Vcb);

    if (fcb->list_entry.Flink) {
        LIST_ENTRY* list = fcb_hash_list(fcb->subvol, fcb->hash);
        LIST_ENTRY* le;

        le = list->Flink;
        while (le != list) {
            struct _fcb* fcb2 = CONTAINING_RECORD(le, struct _fcb, list_entry_hash);

            if (fcb2->ads && fcb2->inode == fcb->inode && !fcb2->deleted) {
                fcb2->deleted = true;
                mark_fcb_dirty(fcb2);
            }

            le = le->Flink;
        }
    }

    release_fcb_lock(Vcb);
}

static NTSTATUS delete_fileref_fcb(_In_ file_ref* fileref, _In_opt_ PFILE_OBJECT FileObject, _In_opt_ PIRP Irp, _In_ LIST_ENTRY* rollback) {
    NTSTATUS Status;
    uint64_t end;

    // excise extents

    if (fileref->fcb->type != BTRFS_FT_DIR && (end = fcb_extents_end(fileref->fcb)) > 0) {
        Status = excise_extents(fileref->fcb->Vcb, fileref->fcb, 0, end, Irp, rollback);
        if (!NT_SUCCESS(Status)) {
            ERR("excise_extents returned %08lx\n", Status);
            return Status;
        }
    }

    fileref->fcb->Header.AllocationSize.QuadPart = 0;
    fileref->fcb->Header.FileSize.QuadPart = 0;
    fileref->fcb->Header.ValidDataLength.QuadPart = 0;

    if (FileObject) {
        CC_FILE_SIZES ccfs;

        ccfs.AllocationSize = fileref->fcb->Header.AllocationSize;
        ccfs.FileSize = fileref->fcb->Header.FileSize;
        ccfs.ValidDataLength = fileref->fcb->Header.ValidDataLength;

        Status = STATUS_SUCCESS;

        try {
            CcSetFileSizes(FileObject, &ccfs);
        } except (EXCEPTION_EXECUTE_HANDLER) {
            Status = GetExceptionCode();
        }

        if (!NT_SUCCESS(Status)) {
            ERR("CcSetFileSizes threw exception %08lx\n", Status);
            return Status;
        }
    } else if (fileref->fcb->nonpaged->segment_object.DataSectionObject) { // nobody has it open, so discard what's cached
        ExAcquireResourceExclusiveLite(fileref->fcb->Header.PagingIoResource, true);
        CcPurgeCacheSection(&fileref->fcb->nonpaged->segment_object, NULL, 0, false);
        ExReleaseResourceLite(fileref->fcb->Header.PagingIoResource);
    }

    release_data_space(fileref->fcb, 0, UINT64_MAX); // for data that only got as far as the cache

    set_inode_deleted(fileref->fcb);

    return STATUS_SUCCESS;
}

// Whether a file lost its last name while open, and has since been closed by everybody. Called with the fcb's
// lock held.
bool is_unused_orphan(_In_ fcb* fcb) {
    return !fcb->ads && fcb->inode_item.nlink == 0 && fcb->open_count == 0 && !fcb->deleted && !fcb->Vcb->removing &&
           fcb != fcb->Vcb->volume_fcb && fcb != fcb->Vcb->dummy_fcb;
}

// Deletes the file if it's an unused orphan. This is for callers who had it open but don't get a cleanup. If
// it's still mapped, free_mapped_orphans does this instead.
void delete_unused_orphan(_In_ file_ref* fileref, _In_opt_ PIRP Irp) {
    fcb* fcb = fileref->fcb;

    ExAcquireResourceExclusiveLite(fcb->Header.Resource, true);

    if (is_unused_orphan(fcb) && !keep_while_mapped(fcb)) {
        LIST_ENTRY rollback;
        NTSTATUS Status;

        InitializeListHead(&rollback);

        Status = delete_fileref_fcb(fileref, NULL, Irp, &rollback);
        if (NT_SUCCESS(Status))
            clear_rollback(&rollback);
        else {
            ERR("delete_fileref_fcb returned %08lx\n", Status);
            do_rollback(fcb->Vcb, &rollback);
        }
    }

    ExReleaseResourceLite(fcb->Header.Resource);
}

// Removes a deleted file's name from its directory's lists. The dir_child gets freed along with the fileref,
// i.e. with tree_lock held exclusively. fileref_lock might only be held shared here, so somebody could have
// just found the name and be about to open the file. They then get the fileref, which is marked as deleted.
// If oldutf8 isn't already set, it takes over the name.
void retire_dir_child(_In_ file_ref* fileref) {
    dir_child* dc = fileref->dc;

    if (!fileref->oldutf8.Buffer)
        fileref->oldutf8 = dc->utf8;
    else
        fileref->dead_utf8 = dc->utf8.Buffer;

    fileref->oldindex = dc->index;
    fileref->dead_dc = dc;

    ExAcquireResourceExclusiveLite(&fileref->fcb->Vcb->name_lock, true);
    fileref->dc = NULL;
    ExReleaseResourceLite(&fileref->fcb->Vcb->name_lock);
}

// Deletes a name. If it was the last one this deletes the file as well, unless somebody has it open or
// mapped. In that case the file becomes an orphan, which is deleted by the last cleanup or by
// free_mapped_orphans. We have to check for this here with the fcb's lock held, as cleanup holds it when
// changing the count. If the caller checked beforehand, the handle might have been closed in the meantime.
NTSTATUS delete_fileref(_In_ file_ref* fileref, _In_opt_ PFILE_OBJECT FileObject, _In_opt_ PIRP Irp, _In_ LIST_ENTRY* rollback) {
    LARGE_INTEGER time;
    struct btrfs_timespec now;
    NTSTATUS Status;
    ULONG utf8len = 0;

    KeQuerySystemTime(&time);
    win_time_to_unix(time, &now);

    ExAcquireResourceExclusiveLite(fileref->fcb->Header.Resource, true);

    if (fileref->deleted) {
        ExReleaseResourceLite(fileref->fcb->Header.Resource);
        return STATUS_SUCCESS;
    }

    if (fileref->fcb->subvol->send_ops > 0) {
        ExReleaseResourceLite(fileref->fcb->Header.Resource);
        return STATUS_ACCESS_DENIED;
    }

    // delete INODE_ITEM (0x1)

    TRACE("nlink = %u\n", fileref->fcb->inode_item.nlink);

    if (!fileref->fcb->ads) {
        if (fileref->parent->fcb->subvol == fileref->fcb->subvol) {
            LIST_ENTRY* le;

            mark_fcb_dirty(fileref->fcb);

            fileref->fcb->inode_item_changed = true;

            // it might still be open through another name, even one that has been deleted
            if (fileref->fcb->inode_item.nlink > 1 || fileref->fcb->open_count > 0 || keep_while_mapped(fileref->fcb)) {
                fileref->fcb->inode_item.nlink--;
                fileref->fcb->inode_item.transid = fileref->fcb->Vcb->superblock.generation;
                fileref->fcb->inode_item.sequence++;
                fileref->fcb->inode_item.ctime = now;
            } else {
                Status = delete_fileref_fcb(fileref, FileObject, Irp, rollback);
                if (!NT_SUCCESS(Status)) {
                    ERR("delete_fileref_fcb returned %08lx\n", Status);
                    ExReleaseResourceLite(fileref->fcb->Header.Resource);
                    return Status;
                }
            }

            if (fileref->dc) {
                le = fileref->fcb->hardlinks.Flink;
                while (le != &fileref->fcb->hardlinks) {
                    hardlink* hl = CONTAINING_RECORD(le, hardlink, list_entry);

                    if (hl->parent == fileref->parent->fcb->inode && hl->index == fileref->dc->index) {
                        RemoveEntryList(&hl->list_entry);

                        if (hl->name.Buffer)
                            ExFreePool(hl->name.Buffer);

                        if (hl->utf8.Buffer)
                            ExFreePool(hl->utf8.Buffer);

                        ExFreePool(hl);
                        break;
                    }

                    le = le->Flink;
                }
            }
        } else if (fileref->fcb->subvol->parent == fileref->parent->fcb->subvol->id) { // valid subvolume
            if (fileref->fcb->subvol->root_item.refs > 1) {
                fileref->fcb->subvol->root_item.refs--;

                mark_fcb_dirty(fileref->fcb); // so ROOT_ITEM gets updated
            } else {
                LIST_ENTRY* le;

                // we are holding the tree_lock exclusively

                RemoveEntryList(&fileref->fcb->subvol->list_entry);

                InsertTailList(&fileref->fcb->Vcb->drop_roots, &fileref->fcb->subvol->list_entry);

                le = fileref->children.Flink;
                while (le != &fileref->children) {
                    file_ref* fr2 = CONTAINING_RECORD(le, file_ref, list_entry);

                    if (fr2->fcb->ads) {
                        fr2->fcb->deleted = true;
                        mark_fcb_dirty(fr2->fcb);
                    }

                    le = le->Flink;
                }
            }
        }
    } else
        set_inode_deleted(fileref->fcb);

    fileref->deleted = true;
    mark_fileref_dirty(fileref);

    // remove dir_child from parent

    if (fileref->dc) {
        TRACE("delete file %.*S\n", (int)(fileref->dc->name.Length / sizeof(WCHAR)), fileref->dc->name.Buffer);

        ExAcquireResourceExclusiveLite(&fileref->parent->fcb->nonpaged->dir_children_lock, true);
        RemoveEntryList(&fileref->dc->list_entry_index);

        if (!fileref->fcb->ads)
            remove_dir_child_from_hash_lists(fileref->parent->fcb, fileref->dc);

        ExReleaseResourceLite(&fileref->parent->fcb->nonpaged->dir_children_lock);

        utf8len = fileref->dc->utf8.Length;
        retire_dir_child(fileref);
    }

    // update INODE_ITEM of parent

    ExAcquireResourceExclusiveLite(fileref->parent->fcb->Header.Resource, true);

    fileref->parent->fcb->inode_item.transid = fileref->fcb->Vcb->superblock.generation;
    fileref->parent->fcb->inode_item.sequence++;
    fileref->parent->fcb->inode_item.ctime = now;

    if (!fileref->fcb->ads) {
        TRACE("fileref->parent->fcb->inode_item.size (inode %I64x) was %I64x\n", fileref->parent->fcb->inode, fileref->parent->fcb->inode_item.size);
        fileref->parent->fcb->inode_item.size -= utf8len * 2;
        TRACE("fileref->parent->fcb->inode_item.size (inode %I64x) now %I64x\n", fileref->parent->fcb->inode, fileref->parent->fcb->inode_item.size);
        fileref->parent->fcb->inode_item.mtime = now;
    }

    fileref->parent->fcb->inode_item_changed = true;
    ExReleaseResourceLite(fileref->parent->fcb->Header.Resource);

    if (!fileref->fcb->ads && fileref->parent->dc)
        send_notification_fcb(fileref->parent, FILE_NOTIFY_CHANGE_LAST_WRITE, FILE_ACTION_MODIFIED, NULL);

    mark_fcb_dirty(fileref->parent->fcb);

    fileref->fcb->subvol->root_item.ctransid = fileref->fcb->Vcb->superblock.generation;
    fileref->fcb->subvol->root_item.ctime = now;

    ExReleaseResourceLite(fileref->fcb->Header.Resource);

    return STATUS_SUCCESS;
}

// Whether to keep a file cached when nobody has it open. Windows decides when to drop the cached data, but
// the fcb, its name and those of its parents stay in memory as well, along with the lists that contain them.
// So if there are already very many, such as after scanning a whole disk, only keep larger files, as memory
// limits how many of those there can be.
static bool worth_keeping(fcb* fcb) {
    return fcb->Vcb->num_fcbs < MAX_FCBS_FOR_CACHE || fcb->Header.FileSize.QuadPart >= SMALL_FILE_SIZE;
}

_Dispatch_type_(IRP_MJ_CLEANUP)
_Function_class_(DRIVER_DISPATCH)
static NTSTATUS __stdcall drv_cleanup(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp) {
    NTSTATUS Status;
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    PFILE_OBJECT FileObject = IrpSp->FileObject;
    device_extension* Vcb = DeviceObject->DeviceExtension;
    fcb* fcb = FileObject->FsContext;
    bool top_level, handle_closed = false;

    FsRtlEnterFileSystem();

    TRACE("cleanup\n");

    top_level = is_top_level(Irp);

    if (Vcb && Vcb->type == VCB_TYPE_VOLUME) {
        Irp->IoStatus.Information = 0;
        Status = STATUS_SUCCESS;
        goto exit;
    } else if (DeviceObject == master_devobj) {
        TRACE("closing file system\n");
        Status = STATUS_SUCCESS;
        goto exit;
    } else if (!Vcb || Vcb->type != VCB_TYPE_FS) {
        Status = STATUS_INVALID_PARAMETER;
        goto exit;
    }

    if (FileObject->Flags & FO_CLEANUP_COMPLETE) {
        TRACE("FileObject %p already cleaned up\n", FileObject);
        Status = STATUS_SUCCESS;
        goto exit;
    }

    if (!fcb) {
        ERR("fcb was NULL\n");
        Status = STATUS_INVALID_PARAMETER;
        goto exit;
    }

    handle_closed = true;

    // We have to use the pointer to Vcb stored in the fcb, as we can receive cleanup
    // messages belonging to other devices.

    if (FileObject && FileObject->FsContext) {
        ccb* ccb;
        file_ref* fileref;
        bool locked = true;
        bool uninitialize_cache_map = false;
        bool flush_cache = false;
        bool is_subvol;

        ccb = FileObject->FsContext2;
        fileref = ccb ? ccb->fileref : NULL;

        TRACE("cleanup called for FileObject %p\n", FileObject);
        TRACE("fileref %p, refcount = %li, open_count = %li\n", fileref, fileref ? fileref->refcount : 0, fileref ? fileref->open_count : 0);

        is_subvol = fileref && fileref->parent && fileref->fcb->subvol != fileref->parent->fcb->subvol;

        if (is_subvol) // we might be removing root
            ExAcquireResourceExclusiveLite(&fcb->Vcb->tree_lock, true);
        else
            ExAcquireResourceSharedLite(&fcb->Vcb->tree_lock, true);

        ExAcquireResourceExclusiveLite(fcb->Header.Resource, true);

        IoRemoveShareAccess(FileObject, &fcb->share_access);

        FsRtlFastUnlockAll(&fcb->lock, FileObject, IoGetRequestorProcess(Irp), NULL);

        if (ccb) {
            ccb->closed = true;
            FsRtlNotifyCleanup(fcb->Vcb->NotifySync, &fcb->Vcb->DirNotifyList, ccb);
        }

        if (ccb && ccb->options & FILE_DELETE_ON_CLOSE && fileref)
            fileref->delete_on_close = true;

        if (fileref && fileref->delete_on_close && fcb->type == BTRFS_FT_DIR && fcb->inode_item.size > 0 && fcb != fcb->Vcb->dummy_fcb)
            fileref->delete_on_close = false;

        if (fcb->Vcb->locked && fcb->Vcb->locked_fileobj == FileObject) {
            TRACE("unlocking volume\n");
            do_unlock_volume(fcb->Vcb);
            FsRtlNotifyVolumeEvent(FileObject, FSRTL_VOLUME_UNLOCK);
        }

        if (ccb && ccb->reserving) {
            fcb->subvol->reserved = NULL;
            ccb->reserving = false;
            // FIXME - flush all of subvol's fcbs
        }

        if (fileref) {
            LONG oc = InterlockedDecrement(&fileref->open_count);
            bool last = InterlockedDecrement(&fcb->open_count) == 0; // counts handles through any of the file's names

#ifdef DEBUG_FCB_REFCOUNTS
            ERR("fileref %p: open_count now %i\n", fileref, oc);
#endif

            if (oc == 0 || (fileref->delete_on_close && fileref->posix_delete)) {
                if (!fcb->Vcb->removing) {
                    if (last && fileref->fcb->inode_item.nlink == 0 && fileref != fcb->Vcb->root_fileref &&
                        fcb != fcb->Vcb->volume_fcb && !fcb->ads && keep_while_mapped(fcb)) {
                        // still mapped, see free_mapped_orphans
                    } else if (last && fileref->fcb->inode_item.nlink == 0 && fileref != fcb->Vcb->root_fileref &&
                               fcb != fcb->Vcb->volume_fcb && !fcb->ads) { // last handle closed on POSIX-deleted file
                        LIST_ENTRY rollback;

                        InitializeListHead(&rollback);

                        Status = delete_fileref_fcb(fileref, FileObject, Irp, &rollback);
                        if (!NT_SUCCESS(Status)) {
                            // the next mount deletes it, but we still have to let go of the cache below
                            ERR("delete_fileref_fcb returned %08lx\n", Status);
                            do_rollback(fcb->Vcb, &rollback);
                        } else {
                            clear_rollback(&rollback);
                            mark_fcb_dirty(fileref->fcb);
                        }
                    } else if (fileref->delete_on_close && fileref != fcb->Vcb->root_fileref && fcb != fcb->Vcb->volume_fcb) {
                        LIST_ENTRY rollback;

                        InitializeListHead(&rollback);

                        ExReleaseResourceLite(fcb->Header.Resource);
                        locked = false;

                        // fileref_lock needs to be acquired before fcb->Header.Resource
                        ExAcquireResourceExclusiveLite(&fcb->Vcb->fileref_lock, true);

                        // Creating a file needs this lock too, so only now can we be certain that the
                        // directory is empty. A file created since the check above would have lost its
                        // parent.
                        if (fcb->type == BTRFS_FT_DIR && !fcb->ads && fcb->inode_item.size > 0 && fcb != fcb->Vcb->dummy_fcb) {
                            fileref->delete_on_close = false;
                            Status = STATUS_SUCCESS;
                        } else {
                            if (!fileref->fcb->ads || fileref->dc) {
                                if (fileref->fcb->ads) {
                                    send_notification_fileref(fileref->parent, fcb->type == BTRFS_FT_DIR ? FILE_NOTIFY_CHANGE_DIR_NAME : FILE_NOTIFY_CHANGE_FILE_NAME,
                                                            FILE_ACTION_REMOVED, &fileref->dc->name);
                                } else
                                    send_notification_fileref(fileref, fcb->type == BTRFS_FT_DIR ? FILE_NOTIFY_CHANGE_DIR_NAME : FILE_NOTIFY_CHANGE_FILE_NAME, FILE_ACTION_REMOVED, NULL);
                            }

                            Status = delete_fileref(fileref, FileObject, Irp, &rollback);
                        }

                        if (!NT_SUCCESS(Status)) {
                            ERR("delete_fileref returned %08lx\n", Status);
                            do_rollback(fcb->Vcb, &rollback);
                            fileref->delete_on_close = false; // it's still there, so it can be opened again
                        } else
                            clear_rollback(&rollback);

                        ExReleaseResourceLite(&fcb->Vcb->fileref_lock);
                    } else if (FileObject->Flags & FO_CACHE_SUPPORTED && FileObject->SectionObjectPointer->DataSectionObject)
                        flush_cache = true;
                }
            }
        }

        if (fcb == fcb->Vcb->volume_fcb)
            InterlockedDecrement(&fcb->open_count); // there's no fileref

        // Programs watching a directory want to know about a change when the file is closed, not when the
        // lazy writer gets to it.
        if (fileref && InterlockedExchange(&fileref->write_to_tell, 0) && !fileref->deleted && !fcb->Vcb->removing) {
            if (!fcb->ads)
                queue_notification_fcb(fileref, FILE_NOTIFY_CHANGE_LAST_WRITE, FILE_ACTION_MODIFIED, NULL);
            else if (fileref->parent)
                queue_notification_fcb(fileref->parent, FILE_NOTIFY_CHANGE_LAST_WRITE, FILE_ACTION_MODIFIED, NULL);
        }

        // Every file object has to uninitialize its own cache map on cleanup, not just the last one. If one
        // is left, the shared cache map keeps the section and its file object alive, so the last IRP_MJ_CLOSE
        // never arrives and the volume can't be torn down.
        if (fcb->Vcb && fcb != fcb->Vcb->volume_fcb)
            uninitialize_cache_map = true;

        // Nobody else has the file open, by any name, and nobody can open it while we have its lock. Cached
        // data stays for the next open, until Windows needs the memory or the volume goes away (see
        // purge_fcb_caches). Only then is the file object that the cache was set up with closed. Written data
        // also stays there until the lazy writer writes it out in the background, as with other filesystems.
        // This means that closing a file doesn't wait for the disk, and that most temporary files get deleted
        // before they are written. The space is already reserved, see reserve_data_space.
        if (flush_cache && fcb->share_access.OpenCount == 0 && (fcb->Vcb->quick_removal || !worth_keeping(fcb))) {
            IO_STATUS_BLOCK iosb;

            CcFlushCache(FileObject->SectionObjectPointer, NULL, 0, &iosb);

            if (!NT_SUCCESS(iosb.Status))
                ERR("CcFlushCache returned %08lx\n", iosb.Status);

            // Lock the file, as anything written between the flush and the purge would be lost.
            // CcPurgeCacheSection also records that nothing is mapped. If somebody mapped a view in the
            // meantime, every later purge failed, and CcSetFileSizes, which retries until it succeeds, never
            // returned.
            if (!NT_SUCCESS(iosb.Status) || !worth_keeping(fcb)) {
                ExAcquireResourceExclusiveLite(fcb->Header.PagingIoResource, true);
                CcPurgeCacheSection(FileObject->SectionObjectPointer, NULL, 0, false);
                ExReleaseResourceLite(fcb->Header.PagingIoResource);
            }

            TRACE("flushed cache on close (FileObject = %p, fcb = %p, AllocationSize = %I64x, FileSize = %I64x, ValidDataLength = %I64x)\n",
                  FileObject, fcb, fcb->Header.AllocationSize.QuadPart, fcb->Header.FileSize.QuadPart, fcb->Header.ValidDataLength.QuadPart);
        }

        if (locked)
            ExReleaseResourceLite(fcb->Header.Resource);

        ExReleaseResourceLite(&fcb->Vcb->tree_lock);

        /* In rare instances CcUninitializeCacheMap can block - we need to make
           sure we're not holding tree_lock if it does. */
        if (uninitialize_cache_map) {
            LARGE_INTEGER zero;

            // there's nothing left to write for a deleted file, so the cache doesn't need to keep the file
            zero.QuadPart = 0;
            CcUninitializeCacheMap(FileObject, fcb->deleted && fcb->open_count == 0 ? &zero : NULL, NULL);
        }

        // if a file is deleted through a write-through handle, it has to be gone from the disk when
        // CloseHandle returns
        if (fileref && fileref->delete_on_close && FileObject->Flags & FO_WRITE_THROUGH && top_level)
            commit_for_flush(fcb->Vcb, NULL, Flush_Names, Irp);

        if (fcb->Vcb->quick_removal && fcb->Vcb->need_write && !fcb->Vcb->readonly && !fcb->Vcb->removing)
            commit_soon(fcb->Vcb, true);

        FileObject->Flags |= FO_CLEANUP_COMPLETE;
    }

    Status = STATUS_SUCCESS;

exit:
    // This releases the handle's oplock, or acknowledges a break. Anybody waiting for that continues
    // immediately, and has to find the handle gone. So do it after updating the share access and open_count,
    // without holding any locks.
    if (handle_closed) {
        FsRtlCheckOplock(fcb_oplock(fcb), Irp, NULL, NULL, NULL);

        if (fcb->type == BTRFS_FT_REG_FILE && fcb->Header.IsFastIoPossible == FastIoIsNotPossible) {
            ExAcquireResourceExclusiveLite(fcb->Header.Resource, true);
            fcb->Header.IsFastIoPossible = fast_io_possible(fcb);
            ExReleaseResourceLite(fcb->Header.Resource);
        }
    }

    TRACE("returning %08lx\n", Status);

    Irp->IoStatus.Status = Status;
    Irp->IoStatus.Information = 0;

    IoCompleteRequest(Irp, IO_NO_INCREMENT);

    if (top_level)
        IoSetTopLevelIrp(NULL);

    FsRtlExitFileSystem();

    return Status;
}

_Success_(return)
bool get_file_attributes_from_xattr(_In_reads_bytes_(len) char* val, _In_ uint16_t len, _Out_ ULONG* atts) {
    if (len > 2 && val[0] == '0' && val[1] == 'x') {
        int i;
        ULONG dosnum = 0;

        for (i = 2; i < len; i++) {
            ULONG digit;

            if (val[i] >= '0' && val[i] <= '9')
                digit = val[i] - '0';
            else if (val[i] >= 'a' && val[i] <= 'f')
                digit = val[i] + 10 - 'a';
            else if (val[i] >= 'A' && val[i] <= 'F')
                digit = val[i] + 10 - 'A';
            else // Samba stores more after the number
                break;

            dosnum = (dosnum * 0x10) | digit;
        }

        TRACE("DOSATTRIB: %08lx\n", dosnum);

        *atts = dosnum;

        return true;
    }

    return false;
}

ULONG get_file_attributes(_In_ _Requires_lock_held_(_Curr_->tree_lock) device_extension* Vcb, _In_ root* r, _In_ uint64_t inode,
                          _In_ uint8_t type, _In_ bool dotfile, _In_ bool ignore_xa, _In_opt_ PIRP Irp) {
    ULONG att;
    char* eaval;
    uint16_t ealen;

    if (!ignore_xa && get_xattr(Vcb, r, inode, EA_DOSATTRIB, EA_DOSATTRIB_HASH, (uint8_t**)&eaval, &ealen, Irp)) {
        ULONG dosnum = 0;

        if (get_file_attributes_from_xattr(eaval, ealen, &dosnum)) {
            ExFreePool(eaval);

            if (type == BTRFS_FT_DIR)
                dosnum |= FILE_ATTRIBUTE_DIRECTORY;
            else if (type == BTRFS_FT_SYMLINK)
                dosnum |= FILE_ATTRIBUTE_REPARSE_POINT;

            if (type != BTRFS_FT_DIR)
                dosnum &= ~FILE_ATTRIBUTE_DIRECTORY;

            if (inode == BTRFS_FIRST_FREE_OBJECTID) {
                if (r->root_item.flags & BTRFS_ROOT_SUBVOL_RDONLY)
                    dosnum |= FILE_ATTRIBUTE_READONLY;
                else
                    dosnum &= ~FILE_ATTRIBUTE_READONLY;
            }

            return dosnum;
        }

        ExFreePool(eaval);
    }

    switch (type) {
        case BTRFS_FT_DIR:
            att = FILE_ATTRIBUTE_DIRECTORY;
            break;

        case BTRFS_FT_SYMLINK:
            att = FILE_ATTRIBUTE_REPARSE_POINT;
            break;

        default:
            att = 0;
            break;
    }

    if (dotfile || (r->id == BTRFS_FS_TREE_OBJECTID && inode == BTRFS_FIRST_FREE_OBJECTID))
        att |= FILE_ATTRIBUTE_HIDDEN;

    att |= FILE_ATTRIBUTE_ARCHIVE;

    if (inode == BTRFS_FIRST_FREE_OBJECTID) {
        if (r->root_item.flags & BTRFS_ROOT_SUBVOL_RDONLY)
            att |= FILE_ATTRIBUTE_READONLY;
        else
            att &= ~FILE_ATTRIBUTE_READONLY;
    }

    // FIXME - get READONLY from ii->mode
    // FIXME - return SYSTEM for block/char devices?

    if (att == 0)
        att = FILE_ATTRIBUTE_NORMAL;

    return att;
}

// A commit that fails makes the volume readonly. Memory shortages are usually over quickly, so allocations
// for a commit and its I/O retry for up to half a second before giving up.
static bool wait_for_memory(unsigned int tries) {
    LARGE_INTEGER delay;

    if (tries == 9 || KeGetCurrentIrql() > APC_LEVEL)
        return false;

    delay.QuadPart = -10000LL << tries; // 1 ms, 2 ms, 4 ms, ...
    KeDelayExecutionThread(KernelMode, false, &delay);

    return true;
}

void* alloc_patiently(_In_ POOL_TYPE type, _In_ SIZE_T size) {
    void* p;
    unsigned int tries = 0;

    do {
        p = ExAllocatePoolWithTag(type, size, ALLOC_TAG);
    } while (!p && wait_for_memory(tries++));

    return p;
}

void* alloc_item_patiently(_Inout_ PPAGED_LOOKASIDE_LIST list) {
    void* p;
    unsigned int tries = 0;

    do {
        p = ExAllocateFromPagedLookasideList(list);
    } while (!p && wait_for_memory(tries++));

    return p;
}

// A commit fails without this, and the volume becomes readonly.
PIRP build_flush_irp_patiently(_In_ PDEVICE_OBJECT DeviceObject, _Out_ IO_STATUS_BLOCK* iosb) {
    PIRP Irp;
    unsigned int tries = 0;

    do {
        Irp = IoBuildAsynchronousFsdRequest(IRP_MJ_FLUSH_BUFFERS, DeviceObject, NULL, 0, NULL, iosb);
    } while (!Irp && wait_for_memory(tries++));

    return Irp;
}

PIRP alloc_irp_patiently(_In_ CCHAR stack_size) {
    PIRP Irp;
    unsigned int tries = 0;

    do {
        Irp = IoAllocateIrp(stack_size, false);
    } while (!Irp && wait_for_memory(tries++));

    return Irp;
}

PMDL alloc_mdl_patiently(_In_opt_ void* va, _In_ ULONG length) {
    PMDL mdl;
    unsigned int tries = 0;

    do {
        mdl = IoAllocateMdl(va, length, false, false, NULL);
    } while (!mdl && wait_for_memory(tries++));

    return mdl;
}

// Windows can be unable to lock any more pages for a moment. This is for our own buffers, not for those of
// programs. A commit fails without this, and the volume becomes readonly.
NTSTATUS lock_pages_patiently(_Inout_ PMDL mdl, _In_ LOCK_OPERATION op) {
    NTSTATUS Status;
    unsigned int tries = 0;

    do {
        Status = STATUS_SUCCESS;

        try {
            MmProbeAndLockPages(mdl, KernelMode, op);
        } except (EXCEPTION_EXECUTE_HANDLER) {
            Status = GetExceptionCode();
        }
    } while ((Status == STATUS_WORKING_SET_QUOTA || Status == STATUS_INSUFFICIENT_RESOURCES) && wait_for_memory(tries++));

    return Status;
}

NTSTATUS sync_read_phys(_In_ PDEVICE_OBJECT DeviceObject, _In_ PFILE_OBJECT FileObject, _In_ uint64_t StartingOffset, _In_ ULONG Length,
                        _Out_writes_bytes_(Length) PUCHAR Buffer, _In_ bool override) {
    IO_STATUS_BLOCK IoStatus;
    LARGE_INTEGER Offset;
    PIRP Irp;
    PIO_STACK_LOCATION IrpSp;
    NTSTATUS Status;
    read_context context;

    RtlZeroMemory(&context, sizeof(read_context));
    KeInitializeEvent(&context.Event, NotificationEvent, false);

    Offset.QuadPart = (LONGLONG)StartingOffset;

    Irp = alloc_irp_patiently(DeviceObject->StackSize);

    if (!Irp) {
        ERR("IoAllocateIrp failed\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    Irp->Flags |= IRP_NOCACHE;
    IrpSp = IoGetNextIrpStackLocation(Irp);
    IrpSp->MajorFunction = IRP_MJ_READ;
    IrpSp->FileObject = FileObject;

    if (override)
        IrpSp->Flags |= SL_OVERRIDE_VERIFY_VOLUME;

    if (DeviceObject->Flags & DO_BUFFERED_IO) {
        Irp->AssociatedIrp.SystemBuffer = alloc_patiently(NonPagedPool, Length);
        if (!Irp->AssociatedIrp.SystemBuffer) {
            ERR("out of memory\n");
            Status = STATUS_INSUFFICIENT_RESOURCES;
            goto exit;
        }

        Irp->Flags |= IRP_BUFFERED_IO | IRP_INPUT_OPERATION;
    } else if (DeviceObject->Flags & DO_DIRECT_IO) {
        Irp->MdlAddress = alloc_mdl_patiently(Buffer, Length);
        if (!Irp->MdlAddress) {
            ERR("IoAllocateMdl failed\n");
            Status = STATUS_INSUFFICIENT_RESOURCES;
            goto exit;
        }

        Status = lock_pages_patiently(Irp->MdlAddress, IoWriteAccess);
        if (!NT_SUCCESS(Status)) {
            ERR("lock_pages_patiently returned %08lx\n", Status);
            IoFreeMdl(Irp->MdlAddress);
            goto exit;
        }
    } else
        Irp->UserBuffer = Buffer;

    IrpSp->Parameters.Read.Length = Length;
    IrpSp->Parameters.Read.ByteOffset = Offset;

    Irp->UserIosb = &IoStatus;

    Irp->UserEvent = &context.Event;

    IoSetCompletionRoutine(Irp, read_completion, &context, true, true, true);

    Status = IoCallDriver(DeviceObject, Irp);

    if (Status == STATUS_PENDING) {
        KeWaitForSingleObject(&context.Event, Executive, KernelMode, false, NULL);
        Status = context.iosb.Status;
    }

    if (DeviceObject->Flags & DO_BUFFERED_IO) { // read_completion stops the I/O manager from doing this
        if (NT_SUCCESS(Status))
            RtlCopyMemory(Buffer, Irp->AssociatedIrp.SystemBuffer, min(context.iosb.Information, Length));

        ExFreePool(Irp->AssociatedIrp.SystemBuffer);
    } else if (DeviceObject->Flags & DO_DIRECT_IO) {
        MmUnlockPages(Irp->MdlAddress);
        IoFreeMdl(Irp->MdlAddress);
    }

exit:
    IoFreeIrp(Irp);

    return Status;
}

// Whether the disk in a drive is still the one that we mounted, and hasn't been written to by anybody else.
// Its superblock should be the last one we wrote, or the one before if the last write didn't get there.
static bool is_our_superblock(_In_ device* dev, _In_ const struct btrfs_super_block* sb) {
    return dev->sb_known && sb->magic == BTRFS_MAGIC &&
           (RtlCompareMemory(sb->csum, dev->sb_csum[0], sizeof(sb->csum)) == sizeof(sb->csum) ||
            RtlCompareMemory(sb->csum, dev->sb_csum[1], sizeof(sb->csum)) == sizeof(sb->csum));
}

static struct btrfs_super_block* read_first_superblock(_In_ device* dev) {
    NTSTATUS Status;
    struct btrfs_super_block* sb;
    ULONG to_read = dev->devobj->SectorSize == 0 ? sizeof(struct btrfs_super_block) :
                    (ULONG)sector_align(sizeof(struct btrfs_super_block), dev->devobj->SectorSize);

    sb = ExAllocatePoolWithTag(NonPagedPool, to_read, ALLOC_TAG);
    if (!sb) {
        ERR("out of memory\n");
        return NULL;
    }

    Status = sync_read_phys(dev->devobj, dev->fileobj, superblock_addrs[0], to_read, (PUCHAR)sb, true);
    if (!NT_SUCCESS(Status) || !check_or_replace_superblock(dev->devobj, dev->fileobj, sb, to_read)) {
        WARN("couldn't read the superblock (%08lx)\n", Status);
        ExFreePool(sb);
        return NULL;
    }

    return sb;
}

static bool same_medium(_In_ device* dev) {
    struct btrfs_super_block* sb;
    PDEVICE_OBJECT base;
    bool same;

    if (!dev->sb_known)
        return false;

    sb = read_first_superblock(dev);
    if (!sb)
        return false;

    same = is_our_superblock(dev, sb);
    ExFreePool(sb);

    if (!same)
        return false;

    // the device that refuses requests until this is cleared belongs to the volume manager, below any filters
    base = IoGetDeviceAttachmentBaseRef(dev->devobj);
    base->Flags &= ~DO_VERIFY_VOLUME;
    ObDereferenceObject(base);

    dev->devobj->Flags &= ~DO_VERIFY_VOLUME;

    return true;
}

// Files are read without holding tree_lock, so that a commit doesn't stop them. This makes sure that none of
// the devices goes away or comes back in the meantime. Not needed if tree_lock is held.
void hold_devices(_In_ device_extension* Vcb) {
    while (!ExAcquireRundownProtection(&Vcb->devices_used)) {
        KeWaitForSingleObject(&Vcb->devices_settled, Executive, KernelMode, false, NULL);
    }
}

void release_devices(_In_ device_extension* Vcb) {
    ExReleaseRundownProtection(&Vcb->devices_used);
}

// Waits for everybody who's reading from the volume's devices, so that the caller can then drop its references
// to the old ones. If devobj is NULL the device is missing from now on.
void change_device(_In_ _Requires_exclusive_lock_held_(_Curr_->tree_lock) device_extension* Vcb, _Inout_ device* dev,
                   _In_opt_ PDEVICE_OBJECT devobj, _In_opt_ PFILE_OBJECT fileobj) {
    KeClearEvent(&Vcb->devices_settled);
    ExWaitForRundownProtectionRelease(&Vcb->devices_used);

    dev->devobj = devobj;
    dev->fileobj = fileobj;

    ExReInitializeRundownProtection(&Vcb->devices_used);
    KeSetEvent(&Vcb->devices_settled, 0, false);
}

// Sends one of the volume's own requests to a device. The IRP's completion routine has to return
// STATUS_MORE_PROCESSING_REQUIRED.
//
// Disks with removable media, which includes most USB sticks, fail requests with STATUS_VERIFY_REQUIRED when
// the medium might have changed, for instance if a request timed out and the device was reset, or after
// sleep. The filesystem is expected to check that it's still the same one. Treating this as an I/O error made
// the commit fail and the volume go readonly, even though nothing had happened to the stick.
//
// So requests to these devices complete here first. If one is refused, a worker thread checks the medium and
// resends the request if it's the same one. Otherwise it fails with the original error. Requests don't wait
// for each other.

typedef struct {
    device* dev;
    PIRP Irp;
    IO_STACK_LOCATION call; // as originally sent
    PIO_WORKITEM work_item;
    KEVENT event;
    bool wait; // the sender waits for completion, and retries by itself
} removable_call;

_Function_class_(IO_COMPLETION_ROUTINE)
static NTSTATUS __stdcall call_device_completion(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID conptr);

static void send_to_removable(removable_call* rc) {
    *IoGetNextIrpStackLocation(rc->Irp) = rc->call;
    IoSetCompletionRoutine(rc->Irp, call_device_completion, rc, true, true, true);

    IoCallDriver(rc->dev->devobj, rc->Irp);
}

// Resends a completed request for as long as the device wants the medium to be verified.
static void repeat_while_unverified(removable_call* rc) {
    unsigned int tries;

    rc->wait = true;

    for (tries = 0; rc->Irp->IoStatus.Status == STATUS_VERIFY_REQUIRED && tries < 5 && same_medium(rc->dev); tries++) {
        WARN("medium was verified and hasn't changed\n");

        rc->Irp->IoStatus.Status = STATUS_SUCCESS;
        rc->Irp->IoStatus.Information = 0;
        rc->Irp->PendingReturned = false;
        rc->Irp->Cancel = false;

        KeClearEvent(&rc->event);
        send_to_removable(rc);
        KeWaitForSingleObject(&rc->event, Executive, KernelMode, false, NULL);
    }
}

_Function_class_(IO_WORKITEM_ROUTINE)
static void __stdcall verify_medium_work(PDEVICE_OBJECT DeviceObject, PVOID con) {
    removable_call* rc = con;
    PIO_COMPLETION_ROUTINE routine = rc->call.CompletionRoutine;
    PVOID context = rc->call.Context;
    PIO_WORKITEM work_item = rc->work_item;
    PDEVICE_OBJECT devobj = rc->dev->devobj;
    PIRP Irp = rc->Irp;

    UNUSED(DeviceObject);

    repeat_while_unverified(rc);

    ExFreePool(rc);

    routine(devobj, Irp, context);

    IoFreeWorkItem(work_item);
}

_Function_class_(IO_COMPLETION_ROUTINE)
static NTSTATUS __stdcall call_device_completion(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID conptr) {
    removable_call* rc = conptr;
    PIO_COMPLETION_ROUTINE routine;
    PVOID context;

    if (rc->wait)
        KeSetEvent(&rc->event, 0, false);
    else if (Irp->IoStatus.Status == STATUS_VERIFY_REQUIRED)
        IoQueueWorkItem(rc->work_item, verify_medium_work, CriticalWorkQueue, rc);
    else {
        routine = rc->call.CompletionRoutine;
        context = rc->call.Context;

        IoFreeWorkItem(rc->work_item);
        ExFreePool(rc);

        routine(DeviceObject, Irp, context);
    }

    return STATUS_MORE_PROCESSING_REQUIRED;
}

void call_device(_In_ device* dev, _In_ PIRP Irp) {
    removable_call* rc;

    if (!dev->removable) {
        IoCallDriver(dev->devobj, Irp);
        return;
    }

    rc = ExAllocatePoolWithTag(NonPagedPool, sizeof(removable_call), ALLOC_TAG);

    if (rc) {
        rc->work_item = IoAllocateWorkItem(master_devobj);

        if (!rc->work_item) {
            ExFreePool(rc);
            rc = NULL;
        }
    }

    if (rc) {
        rc->dev = dev;
        rc->Irp = Irp;
        rc->call = *IoGetNextIrpStackLocation(Irp);
        rc->wait = false;
        KeInitializeEvent(&rc->event, NotificationEvent, false);

        send_to_removable(rc);
    } else { // out of memory, so wait for it here
        removable_call rc2;

        rc2.dev = dev;
        rc2.Irp = Irp;
        rc2.call = *IoGetNextIrpStackLocation(Irp);
        rc2.wait = true;
        rc2.work_item = NULL;
        KeInitializeEvent(&rc2.event, NotificationEvent, false);

        send_to_removable(&rc2);
        KeWaitForSingleObject(&rc2.event, Executive, KernelMode, false, NULL);

        repeat_while_unverified(&rc2);

        rc2.call.CompletionRoutine(dev->devobj, Irp, rc2.call.Context);
    }
}

_Function_class_(IO_COMPLETION_ROUTINE)
static NTSTATUS __stdcall repeat_completion(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID conptr) {
    UNUSED(DeviceObject);
    UNUSED(Irp);

    KeSetEvent((PKEVENT)conptr, 0, false);

    return STATUS_MORE_PROCESSING_REQUIRED;
}

// If a request failed because a driver below us was out of memory, there's nothing wrong with the disk, so
// send it again. Irp is the one that failed, and still has its buffer. Returns the new status, or the old one
// if there was another reason.
NTSTATUS repeat_if_no_memory(_In_ device* dev, _In_ PIRP Irp, _In_ UCHAR major, _In_ UCHAR flags, _In_ uint64_t address,
                             _In_ uint32_t length, _In_ NTSTATUS Status) {
    unsigned int tries = 0;

    while (out_of_resources(Status) && wait_for_memory(tries++)) {
        PIRP Irp2;
        PIO_STACK_LOCATION IrpSp;
        KEVENT Event;

        Irp2 = alloc_irp_patiently(dev->devobj->StackSize);
        if (!Irp2)
            break;

        Irp2->Flags = Irp->Flags & (IRP_BUFFERED_IO | IRP_INPUT_OPERATION);
        Irp2->MdlAddress = Irp->MdlAddress;
        Irp2->AssociatedIrp.SystemBuffer = Irp->Flags & IRP_BUFFERED_IO ? Irp->AssociatedIrp.SystemBuffer : NULL;
        Irp2->UserBuffer = Irp->UserBuffer;

        IrpSp = IoGetNextIrpStackLocation(Irp2);
        IrpSp->MajorFunction = major;
        IrpSp->Flags = flags;
        IrpSp->FileObject = dev->fileobj;

        if (major == IRP_MJ_READ) {
            IrpSp->Parameters.Read.Length = length;
            IrpSp->Parameters.Read.ByteOffset.QuadPart = address;
        } else if (major == IRP_MJ_WRITE) {
            IrpSp->Parameters.Write.Length = length;
            IrpSp->Parameters.Write.ByteOffset.QuadPart = address;
        }

        KeInitializeEvent(&Event, NotificationEvent, false);
        IoSetCompletionRoutine(Irp2, repeat_completion, &Event, true, true, true);

        call_device(dev, Irp2);
        KeWaitForSingleObject(&Event, Executive, KernelMode, false, NULL);

        Status = Irp2->IoStatus.Status;

        IoFreeIrp(Irp2);
    }

    return Status;
}

bool check_superblock_checksum(struct btrfs_super_block* sb) {
    switch (sb->csum_type) {
        case BTRFS_CSUM_TYPE_CRC32: {
            uint32_t crc32 = ~calc_crc32c(0xffffffff, (uint8_t*)&sb->fsid, (ULONG)sizeof(struct btrfs_super_block) - sizeof(sb->csum));

            if (crc32 == *((uint32_t*)sb->csum))
                return true;

            WARN("crc32 was %08x, expected %08x\n", crc32, *((uint32_t*)sb->csum));

            break;
        }

        case BTRFS_CSUM_TYPE_XXHASH: {
            uint64_t hash = XXH64(&sb->fsid, sizeof(struct btrfs_super_block) - sizeof(sb->csum), 0);

            if (hash == *((uint64_t*)sb->csum))
                return true;

            WARN("superblock hash was %I64x, expected %I64x\n", hash, *((uint64_t*)sb->csum));

            break;
        }

        case BTRFS_CSUM_TYPE_SHA256: {
            uint8_t hash[SHA256_HASH_SIZE];

            calc_sha256(hash, &sb->fsid, sizeof(struct btrfs_super_block) - sizeof(sb->csum));

            if (RtlCompareMemory(hash, sb, SHA256_HASH_SIZE) == SHA256_HASH_SIZE)
                return true;

            WARN("superblock hash was invalid\n");

            break;
        }

        case BTRFS_CSUM_TYPE_BLAKE2: {
            uint8_t hash[BLAKE2_HASH_SIZE];

            blake2b(hash, sizeof(hash), &sb->fsid, sizeof(struct btrfs_super_block) - sizeof(sb->csum));

            if (RtlCompareMemory(hash, sb, BLAKE2_HASH_SIZE) == BLAKE2_HASH_SIZE)
                return true;

            WARN("superblock hash was invalid\n");

            break;
        }

        default:
            WARN("unrecognized csum type %x\n", sb->csum_type);
    }

    return false;
}

// Whether we can use the first superblock. If the power failed while it was being written, half of it might
// be old (see send_superblocks), in which case we replace it with the first copy. A disk since formatted
// with another filesystem isn't recognized as Btrfs because of an old copy, as the magic number in the first
// superblock is gone.
bool check_or_replace_superblock(_In_ PDEVICE_OBJECT device, _In_opt_ PFILE_OBJECT fileobj, _Inout_ struct btrfs_super_block* sb, _In_ ULONG size) {
    struct btrfs_super_block* copy;
    NTSTATUS Status;
    bool good;

    if (sb->magic != BTRFS_MAGIC)
        return false;

    if (check_superblock_checksum(sb))
        return true;

    copy = alloc_patiently(NonPagedPool, size);
    if (!copy)
        return false;

    Status = sync_read_phys(device, fileobj, superblock_addrs[1], size, (PUCHAR)copy, true);

    good = NT_SUCCESS(Status) && copy->magic == BTRFS_MAGIC && check_superblock_checksum(copy) &&
           RtlCompareMemory(&copy->fsid, &sb->fsid, BTRFS_UUID_SIZE) == BTRFS_UUID_SIZE;

    if (good) {
        WARN("superblock is damaged, using copy\n");
        RtlCopyMemory(sb, copy, size);
    }

    ExFreePool(copy);

    return good;
}

static NTSTATUS read_superblock(_In_ device_extension* Vcb, _In_ PDEVICE_OBJECT device, _In_ PFILE_OBJECT fileobj, _In_ uint64_t length) {
    NTSTATUS Status;
    struct btrfs_super_block* sb;
    ULONG i, to_read;
    uint8_t valid_superblocks;
    uint8_t fsid[BTRFS_UUID_SIZE];

    to_read = device->SectorSize == 0 ? sizeof(struct btrfs_super_block) : (ULONG)sector_align(sizeof(struct btrfs_super_block), device->SectorSize);

    sb = ExAllocatePoolWithTag(NonPagedPool, to_read, ALLOC_TAG);
    if (!sb) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    if (superblock_addrs[0] + to_read > length) {
        WARN("device was too short to have any superblock\n");
        ExFreePool(sb);
        return STATUS_UNRECOGNIZED_VOLUME;
    }

    i = 0;
    valid_superblocks = 0;

    while (superblock_addrs[i] > 0) {
        if (i > 0 && superblock_addrs[i] + to_read > length)
            break;

        Status = sync_read_phys(device, fileobj, superblock_addrs[i], to_read, (PUCHAR)sb, false);
        if (!NT_SUCCESS(Status)) {
            ERR("Failed to read superblock %lu: %08lx\n", i, Status);

            // an unreadable copy doesn't matter if there's another one
            if (i > 0 && !IoIsErrorUserInduced(Status)) {
                i++;
                continue;
            }

            ExFreePool(sb);
            return Status;
        }

        if (sb->magic != BTRFS_MAGIC) {
            if (i == 0) {
                TRACE("not a BTRFS volume\n");
                ExFreePool(sb);
                return STATUS_UNRECOGNIZED_VOLUME;
            }
        } else {
            TRACE("got superblock %lu!\n", i);

            const char* wrong = check_superblock_values(sb);

            if (i == 0)
                RtlCopyMemory(fsid, &sb->fsid, BTRFS_UUID_SIZE); // near the beginning, so right even if the end wasn't written

            if (wrong)
                WARN("superblock %lu: invalid %s\n", i, wrong);
            else if (RtlCompareMemory(&sb->fsid, fsid, BTRFS_UUID_SIZE) != BTRFS_UUID_SIZE)
                WARN("superblock %lu was left behind by another filesystem\n", i);
            else if (check_superblock_checksum(sb) && (valid_superblocks == 0 || sb->generation > Vcb->superblock.generation)) {
                RtlCopyMemory(&Vcb->superblock, sb, sizeof(struct btrfs_super_block));
                valid_superblocks++;
            }
        }

        i++;
    }

    ExFreePool(sb);

    if (valid_superblocks == 0) {
        ERR("could not find any valid superblocks\n");
        return STATUS_INTERNAL_ERROR;
    }

    TRACE("label is %s\n", Vcb->superblock.label);

    return STATUS_SUCCESS;
}

NTSTATUS dev_ioctl(_In_ PDEVICE_OBJECT DeviceObject, _In_ ULONG ControlCode, _In_reads_bytes_opt_(InputBufferSize) PVOID InputBuffer, _In_ ULONG InputBufferSize,
                   _Out_writes_bytes_opt_(OutputBufferSize) PVOID OutputBuffer, _In_ ULONG OutputBufferSize, _In_ bool Override, _Out_opt_ IO_STATUS_BLOCK* iosb) {
    PIRP Irp;
    KEVENT Event;
    NTSTATUS Status;
    PIO_STACK_LOCATION IrpSp;
    IO_STATUS_BLOCK IoStatus;

    KeInitializeEvent(&Event, NotificationEvent, false);

    Irp = IoBuildDeviceIoControlRequest(ControlCode,
                                        DeviceObject,
                                        InputBuffer,
                                        InputBufferSize,
                                        OutputBuffer,
                                        OutputBufferSize,
                                        false,
                                        &Event,
                                        &IoStatus);

    if (!Irp) return STATUS_INSUFFICIENT_RESOURCES;

    if (Override) {
        IrpSp = IoGetNextIrpStackLocation(Irp);
        IrpSp->Flags |= SL_OVERRIDE_VERIFY_VOLUME;
    }

    Status = IoCallDriver(DeviceObject, Irp);

    if (Status == STATUS_PENDING) {
        KeWaitForSingleObject(&Event, Executive, KernelMode, false, NULL);
        Status = IoStatus.Status;
    }

    if (iosb)
        *iosb = IoStatus;

    return Status;
}

_Requires_exclusive_lock_held_(Vcb->tree_lock)
static NTSTATUS add_root(_Inout_ device_extension* Vcb, _In_ uint64_t id, _In_ uint64_t addr,
                         _In_ uint64_t generation, _In_opt_ traverse_ptr* tp) {
    root* r = ExAllocatePoolWithTag(PagedPool, sizeof(root), ALLOC_TAG);
    if (!r) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    r->id = id;
    r->dirty = false;
    r->received = false;
    r->reserved = NULL;
    r->treeholder.address = addr;
    r->treeholder.tree = NULL;
    r->treeholder.generation = generation;
    r->committed_address = addr;
    r->committed_generation = generation;
    r->parent = 0;
    r->send_ops = 0;
    r->fcbs_version = 0;
    r->checked_for_orphans = false;
    r->dropped = false;
    init_fcb_lists(r);

    r->nonpaged = ExAllocatePoolWithTag(NonPagedPool, sizeof(root_nonpaged), ALLOC_TAG);
    if (!r->nonpaged) {
        ERR("out of memory\n");
        ExFreePool(r);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    ExInitializeResourceLite(&r->nonpaged->load_tree_lock);

    r->lastinode = 0;
    r->lastinode_unknown = false;

    if (tp) {
        RtlCopyMemory(&r->root_item, tp->item->data, min(sizeof(struct btrfs_root_item), tp->item->size));
        if (tp->item->size < sizeof(struct btrfs_root_item))
            RtlZeroMemory(((uint8_t*)&r->root_item) + tp->item->size, sizeof(struct btrfs_root_item) - tp->item->size);
    } else
        RtlZeroMemory(&r->root_item, sizeof(struct btrfs_root_item));

    if (!Vcb->readonly && (r->id == BTRFS_ROOT_TREE_OBJECTID || r->id == BTRFS_FS_TREE_OBJECTID || (r->id >= 0x100 && !(r->id & 0xf000000000000000)))) { // FS tree root
        // FIXME - don't call this if subvol is readonly (though we will have to if we ever toggle this flag)
        if (!NT_SUCCESS(get_last_inode(Vcb, r, NULL))) {
            // Otherwise something new could be given an ID that's already in use.
            if (r->id == BTRFS_ROOT_TREE_OBJECTID) {
                WARN("setting volume to readonly as the end of the root tree can't be read\n");
                Vcb->readonly = true;
            } else {
                WARN("setting subvolume %I64x to readonly as the end of its tree can't be read\n", r->id);
                r->lastinode_unknown = true;
            }
        }

        if (r->id == BTRFS_ROOT_TREE_OBJECTID && r->lastinode < 0x100)
            r->lastinode = 0x100;
    }

    InsertTailList(&Vcb->roots, &r->list_entry);

    switch (r->id) {
        case BTRFS_ROOT_TREE_OBJECTID:
            Vcb->root_root = r;
            break;

        case BTRFS_EXTENT_TREE_OBJECTID:
            Vcb->extent_root = r;
            break;

        case BTRFS_CHUNK_TREE_OBJECTID:
            Vcb->chunk_root = r;
            break;

        case BTRFS_DEV_TREE_OBJECTID:
            Vcb->dev_root = r;
            break;

        case BTRFS_CSUM_TREE_OBJECTID:
            Vcb->checksum_root = r;
            break;

        case BTRFS_UUID_TREE_OBJECTID:
            Vcb->uuid_root = r;
            break;

        case BTRFS_FREE_SPACE_TREE_OBJECTID:
            Vcb->space_root = r;
            break;

        case BTRFS_DATA_RELOC_TREE_OBJECTID:
            Vcb->data_reloc_root = r;
            break;

        case BTRFS_BLOCK_GROUP_TREE_OBJECTID:
            if (Vcb->superblock.compat_ro_flags & BTRFS_FEATURE_COMPAT_RO_BLOCK_GROUP_TREE)
                Vcb->block_group_root = r;
            break;
    }

    return STATUS_SUCCESS;
}

static NTSTATUS look_for_roots(_Requires_exclusive_lock_held_(_Curr_->tree_lock) _In_ device_extension* Vcb, _In_opt_ PIRP Irp) {
    traverse_ptr tp;
    struct btrfs_key searchkey;
    bool end;
    NTSTATUS Status;

    searchkey.objectid = 0;
    searchkey.type = 0;
    searchkey.offset = 0;

    Status = find_item(Vcb, Vcb->root_root, &tp, &searchkey, false, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("error - find_item returned %08lx\n", Status);
        return Status;
    }

    do {
        TRACE("(%I64x,%x,%I64x)\n", tp.item->key.objectid, tp.item->key.type, tp.item->key.offset);

        if (tp.item->key.type == BTRFS_ROOT_ITEM_KEY) {
            struct btrfs_root_item* ri = (struct btrfs_root_item*)tp.item->data;

            if (tp.item->size < offsetof(struct btrfs_root_item, byte_limit)) {
                ERR("(%I64x,%x,%I64x) was %u bytes, expected at least %Iu\n", tp.item->key.objectid, tp.item->key.type, tp.item->key.offset, tp.item->size, offsetof(struct btrfs_root_item, byte_limit));
            } else {
                TRACE("root %I64x - address %I64x\n", tp.item->key.objectid, ri->bytenr);

                Status = add_root(Vcb, tp.item->key.objectid, ri->bytenr, ri->generation, &tp);
                if (!NT_SUCCESS(Status)) {
                    ERR("add_root returned %08lx\n", Status);
                    return Status;
                }
            }
        } else if (tp.item->key.type == BTRFS_ROOT_BACKREF_KEY && !IsListEmpty(&Vcb->roots)) {
            root* lastroot = CONTAINING_RECORD(Vcb->roots.Blink, root, list_entry);

            if (lastroot->id == tp.item->key.objectid)
                lastroot->parent = tp.item->key.offset;
        }

        Status = advance_item(Vcb, &tp, &end, Irp);
        if (!NT_SUCCESS(Status))
            return Status;
    } while (!end);

    // every volume has these, and nothing checks for them later on
    if (!Vcb->extent_root || !Vcb->dev_root || !Vcb->checksum_root) {
        ERR("no %s tree found\n", !Vcb->extent_root ? "extent" : (!Vcb->dev_root ? "device" : "checksum"));
        return STATUS_FILE_CORRUPT_ERROR;
    }

    if (!Vcb->readonly && !Vcb->data_reloc_root) {
        root* reloc_root;
        struct btrfs_inode_item* ii;
        uint16_t irlen;
        struct btrfs_inode_ref* ir;
        LARGE_INTEGER time;
        struct btrfs_timespec now;

        WARN("data reloc root doesn't exist, creating it\n");

        Status = create_root(Vcb, BTRFS_DATA_RELOC_TREE_OBJECTID, &reloc_root, false, 0, Irp);

        if (!NT_SUCCESS(Status)) {
            ERR("create_root returned %08lx\n", Status);
            return Status;
        }

        reloc_root->root_item.inode.generation = 1;
        reloc_root->root_item.inode.size = 3;
        reloc_root->root_item.inode.nbytes = Vcb->superblock.nodesize;
        reloc_root->root_item.inode.nlink = 1;
        reloc_root->root_item.inode.mode = 040755;
        reloc_root->root_item.inode.flags = BTRFS_INODE_ROOT_ITEM_INIT;
        reloc_root->root_item.root_dirid = BTRFS_FIRST_FREE_OBJECTID;
        reloc_root->root_item.bytes_used = Vcb->superblock.nodesize;

        ii = ExAllocatePoolWithTag(PagedPool, sizeof(struct btrfs_inode_item), ALLOC_TAG);
        if (!ii) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        KeQuerySystemTime(&time);
        win_time_to_unix(time, &now);

        RtlZeroMemory(ii, sizeof(struct btrfs_inode_item));
        ii->generation = Vcb->superblock.generation;
        ii->nbytes = Vcb->superblock.nodesize;
        ii->nlink = 1;
        ii->mode = 040755;
        ii->atime = now;
        ii->ctime = now;
        ii->mtime = now;

        Status = insert_tree_item(Vcb, reloc_root, BTRFS_FIRST_FREE_OBJECTID, BTRFS_INODE_ITEM_KEY, 0, ii, sizeof(struct btrfs_inode_item), NULL, Irp);
        if (!NT_SUCCESS(Status)) {
            ERR("insert_tree_item returned %08lx\n", Status);
            ExFreePool(ii);
            return Status;
        }

        irlen = (uint16_t)sizeof(struct btrfs_inode_ref) + 2;
        ir = ExAllocatePoolWithTag(PagedPool, irlen, ALLOC_TAG);
        if (!ir) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        ir->index = 0;
        ir->name_len = 2;
        *(char*)&ir[1] = '.';
        *((char*)&ir[1] + 1) = '.';

        Status = insert_tree_item(Vcb, reloc_root, BTRFS_FIRST_FREE_OBJECTID, BTRFS_INODE_REF_KEY, BTRFS_FIRST_FREE_OBJECTID, ir, irlen, NULL, Irp);
        if (!NT_SUCCESS(Status)) {
            ERR("insert_tree_item returned %08lx\n", Status);
            ExFreePool(ir);
            return Status;
        }

        Vcb->data_reloc_root = reloc_root;
        Vcb->need_write = true;
    }

    return STATUS_SUCCESS;
}

// Allocates a device, with nothing filled in yet.
device* new_device(void) {
    device* dev = ExAllocatePoolWithTag(NonPagedPool, sizeof(device), ALLOC_TAG);

    if (dev) {
        RtlZeroMemory(dev, sizeof(device));
        init_space_list(&dev->space);
        InitializeListHead(&dev->trim_list);
    }

    return dev;
}

static NTSTATUS find_disk_holes(_In_ _Requires_lock_held_(_Curr_->tree_lock) device_extension* Vcb, _In_ device* dev, _In_opt_ PIRP Irp) {
    struct btrfs_key searchkey;
    traverse_ptr tp;
    bool end;
    uint64_t lastaddr;
    NTSTATUS Status;

    searchkey.objectid = 0;
    searchkey.type = BTRFS_PERSISTENT_ITEM_KEY;
    searchkey.offset = dev->devitem.devid;

    Status = find_item(Vcb, Vcb->dev_root, &tp, &searchkey, false, Irp);
    if (NT_SUCCESS(Status) && !keycmp(tp.item->key, searchkey))
        RtlCopyMemory(dev->stats, tp.item->data, min(sizeof(uint64_t) * 5, tp.item->size));

    searchkey.objectid = dev->devitem.devid;
    searchkey.type = BTRFS_DEV_EXTENT_KEY;
    searchkey.offset = 0;

    Status = find_item(Vcb, Vcb->dev_root, &tp, &searchkey, false, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("error - find_item returned %08lx\n", Status);
        return Status;
    }

    lastaddr = 0;

    do {
        if (tp.item->key.objectid == dev->devitem.devid && tp.item->key.type == BTRFS_DEV_EXTENT_KEY) {
            if (tp.item->size >= sizeof(struct btrfs_dev_extent)) {
                struct btrfs_dev_extent* de = (struct btrfs_dev_extent*)tp.item->data;

                if (tp.item->key.offset > lastaddr) {
                    Status = space_list_add2(&dev->space, lastaddr, tp.item->key.offset - lastaddr, NULL, NULL);
                    if (!NT_SUCCESS(Status)) {
                        ERR("space_list_add2 returned %08lx\n", Status);
                        return Status;
                    }
                }

                lastaddr = tp.item->key.offset + de->length;
            } else {
                ERR("(%I64x,%x,%I64x) was %u bytes, expected %Iu\n", tp.item->key.objectid, tp.item->key.type, tp.item->key.offset, tp.item->size, sizeof(struct btrfs_dev_extent));
            }
        }

        Status = advance_item(Vcb, &tp, &end, Irp);
        if (!NT_SUCCESS(Status)) // extents missing from the list would be treated as free space
            return Status;

        if (!end && (tp.item->key.objectid > searchkey.objectid || tp.item->key.type > searchkey.type))
            break;
    } while (!end);

    if (lastaddr < dev->devitem.total_bytes) {
        Status = space_list_add2(&dev->space, lastaddr, dev->devitem.total_bytes - lastaddr, NULL, NULL);
        if (!NT_SUCCESS(Status)) {
            ERR("space_list_add2 returned %08lx\n", Status);
            return Status;
        }
    }

    // The Linux driver doesn't like to allocate chunks within the first megabyte of a device.

    Status = space_list_subtract2(&dev->space, 0, 0x100000, NULL, NULL);
    if (!NT_SUCCESS(Status))
        return Status;

    return STATUS_SUCCESS;
}

static void add_device_to_list(_In_ device_extension* Vcb, _In_ device* dev) {
    LIST_ENTRY* le;

    le = Vcb->devices.Flink;

    while (le != &Vcb->devices) {
        device* dev2 = CONTAINING_RECORD(le, device, list_entry);

        if (dev2->devitem.devid > dev->devitem.devid) {
            InsertHeadList(le->Blink, &dev->list_entry);
            return;
        }

        le = le->Flink;
    }

    InsertTailList(&Vcb->devices, &dev->list_entry);
}

_Ret_maybenull_
device* find_device_from_uuid(_In_ device_extension* Vcb, _In_ uint8_t* uuid) {
    volume_device_extension* vde;
    pdo_device_extension* pdode;
    LIST_ENTRY* le;

    le = Vcb->devices.Flink;
    while (le != &Vcb->devices) {
        device* dev = CONTAINING_RECORD(le, device, list_entry);

        TRACE("device %I64x, uuid %02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x\n", dev->devitem.devid,
            dev->devitem.uuid[0], dev->devitem.uuid[1], dev->devitem.uuid[2], dev->devitem.uuid[3], dev->devitem.uuid[4], dev->devitem.uuid[5], dev->devitem.uuid[6], dev->devitem.uuid[7],
            dev->devitem.uuid[8], dev->devitem.uuid[9], dev->devitem.uuid[10], dev->devitem.uuid[11], dev->devitem.uuid[12], dev->devitem.uuid[13], dev->devitem.uuid[14], dev->devitem.uuid[15]);

        if (RtlCompareMemory(&dev->devitem.uuid, uuid, BTRFS_UUID_SIZE) == BTRFS_UUID_SIZE) {
            TRACE("returning device %I64x\n", dev->devitem.devid);
            return dev;
        }

        le = le->Flink;
    }

    vde = Vcb->vde;

    if (!vde)
        goto end;

    pdode = vde->pdode;

    ExAcquireResourceSharedLite(&pdode->child_lock, true);

    if (Vcb->devices_loaded < Vcb->superblock.num_devices) {
        le = pdode->children.Flink;

        while (le != &pdode->children) {
            volume_child* vc = CONTAINING_RECORD(le, volume_child, list_entry);

            if (RtlCompareMemory(uuid, &vc->uuid, BTRFS_UUID_SIZE) == BTRFS_UUID_SIZE) {
                device* dev;

                dev = new_device();
                if (!dev) {
                    ExReleaseResourceLite(&pdode->child_lock);
                    ERR("out of memory\n");
                    return NULL;
                }

                dev->devobj = vc->devobj;
                dev->fileobj = vc->fileobj;
                memcpy(dev->devitem.uuid, uuid, BTRFS_UUID_SIZE);
                dev->devitem.devid = vc->devid;
                dev->devitem.total_bytes = vc->size;
                dev->seeding = vc->seeding;
                dev->readonly = dev->seeding;
                dev->reloc = false;
                dev->removable = false;
                dev->disk_num = vc->disk_num;
                dev->part_num = vc->part_num;
                dev->num_trim_entries = 0;
                add_device_to_list(Vcb, dev);
                Vcb->devices_loaded++;

                ExReleaseResourceLite(&pdode->child_lock);

                return dev;
            }

            le = le->Flink;
        }
    }

    ExReleaseResourceLite(&pdode->child_lock);

end:
    WARN("could not find device with uuid %02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x\n",
         uuid[0], uuid[1], uuid[2], uuid[3], uuid[4], uuid[5], uuid[6], uuid[7],
         uuid[8], uuid[9], uuid[10], uuid[11], uuid[12], uuid[13], uuid[14], uuid[15]);

    return NULL;
}

static bool is_device_removable(_In_ PDEVICE_OBJECT devobj, _Out_ bool* quick_removal) {
    NTSTATUS Status;
    STORAGE_HOTPLUG_INFO shi;

    *quick_removal = false;

    Status = dev_ioctl(devobj, IOCTL_STORAGE_GET_HOTPLUG_INFO, NULL, 0, &shi, sizeof(STORAGE_HOTPLUG_INFO), true, NULL);

    if (!NT_SUCCESS(Status)) {
        ERR("dev_ioctl returned %08lx\n", Status);
        return false;
    }

    // WriteCacheEnableOverride means that "Better performance" was chosen in the disk's properties
    *quick_removal = (shi.MediaRemovable || shi.DeviceHotplug) && !shi.WriteCacheEnableOverride;

    return shi.MediaRemovable != 0 ? true : false;
}

static ULONG get_device_change_count(_In_ PDEVICE_OBJECT devobj) {
    NTSTATUS Status;
    ULONG cc;
    IO_STATUS_BLOCK iosb;

    Status = dev_ioctl(devobj, IOCTL_STORAGE_CHECK_VERIFY, NULL, 0, &cc, sizeof(ULONG), true, &iosb);

    if (!NT_SUCCESS(Status)) {
        ERR("dev_ioctl returned %08lx\n", Status);
        return 0;
    }

    if (iosb.Information < sizeof(ULONG)) {
        ERR("iosb.Information was too short\n");
        return 0;
    }

    return cc;
}

void init_device(_In_ device_extension* Vcb, _Inout_ device* dev, _In_ bool get_nums) {
    NTSTATUS Status;
    STORAGE_PROPERTY_QUERY spq;
    DEVICE_TRIM_DESCRIPTOR dtd;
    bool quick_removal;

    dev->removable = is_device_removable(dev->devobj, &quick_removal);
    if (quick_removal)
        Vcb->quick_removal = true;
    dev->change_count = dev->removable ? get_device_change_count(dev->devobj) : 0;
    dev->sb_known = false;

    if (dev->removable) {
        struct btrfs_super_block* sb = read_first_superblock(dev);

        // a device that's just being added doesn't have a superblock until the next commit
        if (sb) {
            if (sb->magic == BTRFS_MAGIC && RtlCompareMemory(&sb->fsid, &Vcb->superblock.fsid, BTRFS_UUID_SIZE) == BTRFS_UUID_SIZE) {
                RtlCopyMemory(dev->sb_csum[0], sb->csum, sizeof(sb->csum));
                RtlCopyMemory(dev->sb_csum[1], sb->csum, sizeof(sb->csum));
                dev->sb_known = true;
            }

            ExFreePool(sb);
        }
    }

    if (get_nums) {
        STORAGE_DEVICE_NUMBER sdn;

        Status = dev_ioctl(dev->devobj, IOCTL_STORAGE_GET_DEVICE_NUMBER, NULL, 0,
                           &sdn, sizeof(STORAGE_DEVICE_NUMBER), true, NULL);

        if (!NT_SUCCESS(Status)) {
            WARN("IOCTL_STORAGE_GET_DEVICE_NUMBER returned %08lx\n", Status);
            dev->disk_num = 0xffffffff;
            dev->part_num = 0xffffffff;
        } else {
            dev->disk_num = sdn.DeviceNumber;
            dev->part_num = sdn.PartitionNumber;
        }
    }

    dev->trim = false;
    dev->readonly = dev->seeding;
    dev->reloc = false;
    dev->num_trim_entries = 0;
    dev->stats_changed = false;
    dev->missed_writes = false;
    if (!dev->readonly) {
        Status = dev_ioctl(dev->devobj, IOCTL_DISK_IS_WRITABLE, NULL, 0,
                        NULL, 0, true, NULL);
        if (Status == STATUS_MEDIA_WRITE_PROTECTED)
            dev->readonly = true;
    }

#ifdef DEBUG_TRIM_EMULATION
    dev->trim = true;
    Vcb->trim = true;
#else
    spq.PropertyId = StorageDeviceTrimProperty;
    spq.QueryType = PropertyStandardQuery;
    spq.AdditionalParameters[0] = 0;

    Status = dev_ioctl(dev->devobj, IOCTL_STORAGE_QUERY_PROPERTY, &spq, sizeof(STORAGE_PROPERTY_QUERY),
                       &dtd, sizeof(DEVICE_TRIM_DESCRIPTOR), true, NULL);

    if (NT_SUCCESS(Status)) {
        if (dtd.TrimEnabled) {
            dev->trim = true;
            Vcb->trim = true;
            TRACE("TRIM supported\n");
        } else
            TRACE("TRIM not supported\n");
    }
#endif

    RtlZeroMemory(dev->stats, sizeof(uint64_t) * 5);
}

// Whether each chunk has enough of its devices for writing to it, see start_write. Devices that something
// couldn't be written to since the last commit count as missing.
bool can_write_all_chunks(device_extension* Vcb) {
    LIST_ENTRY* le;

    le = Vcb->chunks.Flink;
    while (le != &Vcb->chunks) {
        chunk* c = CONTAINING_RECORD(le, chunk, list_entry);
        uint16_t missing = 0;

        for (uint16_t i = 0; i < c->chunk_item->num_stripes; i++) {
            if (!c->devices[i]->devobj || c->devices[i]->missed_writes)
                missing++;
        }

        if (missing > max_missing_devices(c))
            return false;

        le = le->Flink;
    }

    return true;
}

static NTSTATUS load_chunk_root(_In_ _Requires_lock_held_(_Curr_->tree_lock) device_extension* Vcb, _In_opt_ PIRP Irp) {
    traverse_ptr tp;
    struct btrfs_key searchkey;
    bool end;
    chunk* c;
    NTSTATUS Status;

    searchkey.objectid = 0;
    searchkey.type = 0;
    searchkey.offset = 0;

    Vcb->data_flags = 0;
    Vcb->metadata_flags = 0;
    Vcb->system_flags = 0;

    Status = find_item(Vcb, Vcb->chunk_root, &tp, &searchkey, false, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("error - find_item returned %08lx\n", Status);
        return Status;
    }

    do {
        TRACE("(%I64x,%x,%I64x)\n", tp.item->key.objectid, tp.item->key.type, tp.item->key.offset);

        if (tp.item->key.objectid == 1 && tp.item->key.type == BTRFS_DEV_ITEM_KEY) {
            if (tp.item->size < sizeof(struct btrfs_dev_item)) {
                ERR("(%I64x,%x,%I64x) was %u bytes, expected %Iu\n", tp.item->key.objectid, tp.item->key.type, tp.item->key.offset, tp.item->size, sizeof(struct btrfs_dev_item));
            } else {
                struct btrfs_dev_item* di = (struct btrfs_dev_item*)tp.item->data;
                LIST_ENTRY* le;
                bool done = false;

                le = Vcb->devices.Flink;
                while (le != &Vcb->devices) {
                    device* dev = CONTAINING_RECORD(le, device, list_entry);

                    if (dev->devobj && RtlCompareMemory(&dev->devitem.uuid, &di->uuid, BTRFS_UUID_SIZE) == BTRFS_UUID_SIZE) {
                        RtlCopyMemory(&dev->devitem, tp.item->data, min(tp.item->size, sizeof(struct btrfs_dev_item)));

                        if (le != Vcb->devices.Flink)
                            init_device(Vcb, dev, true);

                        done = true;
                        break;
                    }

                    le = le->Flink;
                }

                if (!done && Vcb->vde) {
                    volume_device_extension* vde = Vcb->vde;
                    pdo_device_extension* pdode = vde->pdode;

                    ExAcquireResourceSharedLite(&pdode->child_lock, true);

                    if (Vcb->devices_loaded < Vcb->superblock.num_devices) {
                        le = pdode->children.Flink;

                        while (le != &pdode->children) {
                            volume_child* vc = CONTAINING_RECORD(le, volume_child, list_entry);

                            if (RtlCompareMemory(&di->uuid, &vc->uuid, BTRFS_UUID_SIZE) == BTRFS_UUID_SIZE) {
                                device* dev;

                                dev = new_device();
                                if (!dev) {
                                    ExReleaseResourceLite(&pdode->child_lock);
                                    ERR("out of memory\n");
                                    return STATUS_INSUFFICIENT_RESOURCES;
                                }

                                dev->devobj = vc->devobj;
                                dev->fileobj = vc->fileobj;
                                RtlCopyMemory(&dev->devitem, di, min(tp.item->size, sizeof(struct btrfs_dev_item)));
                                dev->seeding = vc->seeding;
                                init_device(Vcb, dev, false);

                                if (dev->devitem.total_bytes > vc->size) {
                                    WARN("device %I64x: btrfs_dev_item says %I64x bytes, but Windows only reports %I64x\n", tp.item->key.offset,
                                         dev->devitem.total_bytes, vc->size);

                                    dev->devitem.total_bytes = vc->size;
                                }

                                dev->disk_num = vc->disk_num;
                                dev->part_num = vc->part_num;
                                add_device_to_list(Vcb, dev);
                                Vcb->devices_loaded++;

                                done = true;
                                break;
                            }

                            le = le->Flink;
                        }

                        if (!done) {
                            if (!Vcb->options.allow_degraded) {
                                ERR("volume not found: device %I64x, uuid %02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x\n", tp.item->key.offset,
                                    di->uuid[0], di->uuid[1], di->uuid[2], di->uuid[3], di->uuid[4], di->uuid[5], di->uuid[6], di->uuid[7],
                                    di->uuid[8], di->uuid[9], di->uuid[10], di->uuid[11], di->uuid[12], di->uuid[13], di->uuid[14], di->uuid[15]);
                            } else {
                                device* dev;

                                dev = new_device();
                                if (!dev) {
                                    ExReleaseResourceLite(&pdode->child_lock);
                                    ERR("out of memory\n");
                                    return STATUS_INSUFFICIENT_RESOURCES;
                                }

                                // Missing device, so we keep dev->devobj as NULL
                                RtlCopyMemory(&dev->devitem, di, min(tp.item->size, sizeof(struct btrfs_dev_item)));
                                add_device_to_list(Vcb, dev);
                                Vcb->devices_loaded++;
                            }
                        }
                    } else
                        ERR("unexpected device %I64x found\n", tp.item->key.offset);

                    ExReleaseResourceLite(&pdode->child_lock);
                }
            }
        } else if (tp.item->key.type == BTRFS_CHUNK_ITEM_KEY) {
            if (tp.item->size < offsetof(struct btrfs_chunk, stripe)) {
                ERR("(%I64x,%x,%I64x) was %u bytes, expected at least %Iu\n", tp.item->key.objectid, tp.item->key.type, tp.item->key.offset, tp.item->size, offsetof(struct btrfs_chunk, stripe));
            } else {
                c = ExAllocatePoolWithTag(NonPagedPool, sizeof(chunk), ALLOC_TAG);

                if (!c) {
                    ERR("out of memory\n");
                    return STATUS_INSUFFICIENT_RESOURCES;
                }

                c->size = tp.item->size;
                c->offset = tp.item->key.offset;
                c->used = c->oldused = 0;
                c->cache = NULL;
                c->created = false;
                c->readonly = false;
                c->reloc = false;
                c->cache_loaded = false;
                c->changed = false;
                c->space_changed = false;
                c->cache_outdated = false;
                c->using_fst_bitmaps = false;
                c->balance_num = 0;

                c->chunk_item = ExAllocatePoolWithTag(NonPagedPool, tp.item->size, ALLOC_TAG);

                if (!c->chunk_item) {
                    ERR("out of memory\n");
                    ExFreePool(c);
                    return STATUS_INSUFFICIENT_RESOURCES;
                }

                RtlCopyMemory(c->chunk_item, tp.item->data, tp.item->size);

                if (c->chunk_item->type & BTRFS_BLOCK_GROUP_DATA && c->chunk_item->type > Vcb->data_flags)
                    Vcb->data_flags = c->chunk_item->type;

                if (c->chunk_item->type & BTRFS_BLOCK_GROUP_METADATA && c->chunk_item->type > Vcb->metadata_flags)
                    Vcb->metadata_flags = c->chunk_item->type;

                if (c->chunk_item->type & BTRFS_BLOCK_GROUP_SYSTEM && c->chunk_item->type > Vcb->system_flags)
                    Vcb->system_flags = c->chunk_item->type;

                if (c->chunk_item->num_stripes > 0) {
                    uint16_t i;

                    c->devices = ExAllocatePoolWithTag(NonPagedPool, sizeof(device*) * c->chunk_item->num_stripes, ALLOC_TAG);

                    if (!c->devices) {
                        ERR("out of memory\n");
                        ExFreePool(c->chunk_item);
                        ExFreePool(c);
                        return STATUS_INSUFFICIENT_RESOURCES;
                    }

                    for (i = 0; i < c->chunk_item->num_stripes; i++) {
                        c->devices[i] = find_device_from_uuid(Vcb, c->chunk_item->stripe[i].dev_uuid);
                        TRACE("device %u = %p\n", i, c->devices[i]);

                        if (!c->devices[i]) {
                            ERR("missing device\n");
                            ExFreePool(c->devices);
                            ExFreePool(c->chunk_item);
                            ExFreePool(c);
                            return STATUS_INTERNAL_ERROR;
                        }

                        if (c->devices[i]->readonly)
                            c->readonly = true;
                    }
                } else {
                    ERR("chunk %I64x: number of stripes is 0\n", c->offset);
                    ExFreePool(c->chunk_item);
                    ExFreePool(c);
                    return STATUS_INTERNAL_ERROR;
                }

                ExInitializeResourceLite(&c->lock);
                ExInitializeResourceLite(&c->changed_extents_lock);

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

                c->last_alloc_set = false;

                c->last_stripe = 0;

                InsertTailList(&Vcb->chunks, &c->list_entry);

                c->list_entry_balance.Flink = NULL;
            }
        }

        Status = advance_item(Vcb, &tp, &end, Irp);
        if (!NT_SUCCESS(Status))
            return Status;
    } while (!end);

    index_chunks(Vcb);

    Vcb->log_to_phys_loaded = true;

    if (Vcb->data_flags == 0)
        Vcb->data_flags = BTRFS_BLOCK_GROUP_DATA | (Vcb->superblock.num_devices > 1 ? BTRFS_BLOCK_GROUP_RAID0 : 0);

    if (Vcb->metadata_flags == 0)
        Vcb->metadata_flags = BTRFS_BLOCK_GROUP_METADATA | (Vcb->superblock.num_devices > 1 ? BTRFS_BLOCK_GROUP_RAID1 : BTRFS_BLOCK_GROUP_DUP);

    if (Vcb->system_flags == 0)
        Vcb->system_flags = BTRFS_BLOCK_GROUP_SYSTEM | (Vcb->superblock.num_devices > 1 ? BTRFS_BLOCK_GROUP_RAID1 : BTRFS_BLOCK_GROUP_DUP);

    if (Vcb->superblock.incompat_flags & BTRFS_FEATURE_INCOMPAT_MIXED_GROUPS) {
        Vcb->metadata_flags |= BTRFS_BLOCK_GROUP_DATA;
        Vcb->data_flags = Vcb->metadata_flags;
    }

    return STATUS_SUCCESS;
}

NTSTATUS protect_superblocks(_Inout_ chunk* c) {
    NTSTATUS Status;
    uint16_t i = 0, j;
    uint64_t off_start, off_end;

    // The Linux driver also protects all the space before the first superblock.
    // I realize this confuses physical and logical addresses, but this is what btrfs-progs does -
    // evidently Linux assumes the chunk at 0 is always SINGLE.
    if (c->offset < superblock_addrs[0]) {
        Status = space_list_subtract(c, c->offset, superblock_addrs[0] - c->offset,
                                     NULL);
        if (!NT_SUCCESS(Status))
            return Status;
    }

    while (superblock_addrs[i] != 0) {
        struct btrfs_chunk* ci = c->chunk_item;

        if (ci->type & BTRFS_BLOCK_GROUP_RAID0 || ci->type & BTRFS_BLOCK_GROUP_RAID10) {
            for (j = 0; j < ci->num_stripes; j++) {
                uint16_t sub_stripes = max(ci->sub_stripes, 1);

                if (c->chunk_item->stripe[j].offset + (ci->length * ci->num_stripes / sub_stripes) > superblock_addrs[i] && c->chunk_item->stripe[j].offset <= superblock_addrs[i] + sizeof(struct btrfs_super_block)) {
#ifdef _DEBUG
                    uint64_t startoff;
                    uint16_t startoffstripe;
#endif

                    TRACE("cut out superblock in chunk %I64x\n", c->offset);

                    off_start = superblock_addrs[i] - c->chunk_item->stripe[j].offset;
                    off_start -= off_start % ci->stripe_len;
                    off_start *= ci->num_stripes / sub_stripes;
                    off_start += (j / sub_stripes) * ci->stripe_len;

                    off_end = off_start + ci->stripe_len;

#ifdef _DEBUG
                    get_raid0_offset(off_start, ci->stripe_len, ci->num_stripes / sub_stripes, &startoff, &startoffstripe);
                    TRACE("j = %u, startoffstripe = %u\n", j, startoffstripe);
                    TRACE("startoff = %I64x, superblock = %I64x\n", startoff + c->chunk_item->stripe[j].offset, superblock_addrs[i]);
#endif

                    Status = space_list_subtract(c, c->offset + off_start,
                                                 off_end - off_start, NULL);
                    if (!NT_SUCCESS(Status))
                        return Status;
                }
            }
        } else if (ci->type & BTRFS_BLOCK_GROUP_RAID5) {
            uint64_t stripe_size = ci->length / (ci->num_stripes - 1);

            for (j = 0; j < ci->num_stripes; j++) {
                if (c->chunk_item->stripe[j].offset + stripe_size > superblock_addrs[i] && c->chunk_item->stripe[j].offset <= superblock_addrs[i] + sizeof(struct btrfs_super_block)) {
                    TRACE("cut out superblock in chunk %I64x\n", c->offset);

                    off_start = superblock_addrs[i] - c->chunk_item->stripe[j].offset;
                    off_start -= off_start % ci->stripe_len;
                    off_start *= ci->num_stripes - 1;

                    off_end = sector_align(superblock_addrs[i] - c->chunk_item->stripe[j].offset + sizeof(struct btrfs_super_block), ci->stripe_len);
                    off_end *= ci->num_stripes - 1;

                    TRACE("cutting out %I64x, size %I64x\n", c->offset + off_start, off_end - off_start);

                    Status = space_list_subtract(c, c->offset + off_start,
                                                 off_end - off_start, NULL);
                    if (!NT_SUCCESS(Status))
                        return Status;
                }
            }
        } else if (ci->type & BTRFS_BLOCK_GROUP_RAID6) {
            uint64_t stripe_size = ci->length / (ci->num_stripes - 2);

            for (j = 0; j < ci->num_stripes; j++) {
                if (c->chunk_item->stripe[j].offset + stripe_size > superblock_addrs[i] && c->chunk_item->stripe[j].offset <= superblock_addrs[i] + sizeof(struct btrfs_super_block)) {
                    TRACE("cut out superblock in chunk %I64x\n", c->offset);

                    off_start = superblock_addrs[i] - c->chunk_item->stripe[j].offset;
                    off_start -= off_start % ci->stripe_len;
                    off_start *= ci->num_stripes - 2;

                    off_end = sector_align(superblock_addrs[i] - c->chunk_item->stripe[j].offset + sizeof(struct btrfs_super_block), ci->stripe_len);
                    off_end *= ci->num_stripes - 2;

                    TRACE("cutting out %I64x, size %I64x\n", c->offset + off_start, off_end - off_start);

                    Status = space_list_subtract(c, c->offset + off_start,
                                                 off_end - off_start, NULL);
                    if (!NT_SUCCESS(Status))
                        return Status;
                }
            }
        } else { // SINGLE, DUPLICATE, RAID1, RAID1C3, RAID1C4
            for (j = 0; j < ci->num_stripes; j++) {
                if (c->chunk_item->stripe[j].offset + ci->length > superblock_addrs[i] && c->chunk_item->stripe[j].offset <= superblock_addrs[i] + sizeof(struct btrfs_super_block)) {
                    TRACE("cut out superblock in chunk %I64x\n", c->offset);

                    // The Linux driver protects the whole stripe in which the superblock lives

                    off_start = ((superblock_addrs[i] - c->chunk_item->stripe[j].offset) / c->chunk_item->stripe_len) * c->chunk_item->stripe_len;
                    off_end = sector_align(superblock_addrs[i] - c->chunk_item->stripe[j].offset + sizeof(struct btrfs_super_block), c->chunk_item->stripe_len);

                    Status = space_list_subtract(c, c->offset + off_start,
                                                 off_end - off_start, NULL);
                    if (!NT_SUCCESS(Status))
                        return Status;
                }
            }
        }

        i++;
    }

    return STATUS_SUCCESS;
}

NTSTATUS find_chunk_usage(_In_ _Requires_lock_held_(_Curr_->tree_lock) device_extension* Vcb, _In_opt_ PIRP Irp) {
    LIST_ENTRY* le = Vcb->chunks.Flink;
    chunk* c;
    struct btrfs_key searchkey;
    traverse_ptr tp;
    struct btrfs_block_group_item* bgi;
    NTSTATUS Status;
    root* r;

    if (Vcb->superblock.compat_ro_flags & BTRFS_FEATURE_COMPAT_RO_BLOCK_GROUP_TREE) {
        r = Vcb->block_group_root;

        if (!r) {
            ERR("block_group_tree compat_ro flag set but no block group root found\n");
            return STATUS_INVALID_PARAMETER;
        }
    } else
        r = Vcb->extent_root;

    searchkey.type = BTRFS_BLOCK_GROUP_ITEM_KEY;

    Vcb->superblock.bytes_used = 0;

    while (le != &Vcb->chunks) {
        c = CONTAINING_RECORD(le, chunk, list_entry);

        searchkey.objectid = c->offset;
        searchkey.offset = c->chunk_item->length;

        Status = find_item(Vcb, r, &tp, &searchkey, false, Irp);
        if (!NT_SUCCESS(Status)) {
            ERR("error - find_item returned %08lx\n", Status);
            return Status;
        }

        if (!keycmp(searchkey, tp.item->key)) {
            if (tp.item->size >= sizeof(struct btrfs_block_group_item)) {
                bgi = (struct btrfs_block_group_item*)tp.item->data;

                c->used = c->oldused = bgi->used;

                TRACE("chunk %I64x has %I64x bytes used\n", c->offset, c->used);

                Vcb->superblock.bytes_used += bgi->used;
            } else {
                ERR("(%I64x;%I64x,%x,%I64x) is %u bytes, expected %Iu\n",
                    r->id, tp.item->key.objectid, tp.item->key.type, tp.item->key.offset, tp.item->size, sizeof(struct btrfs_block_group_item));
            }
        }

        le = le->Flink;
    }

    Vcb->chunk_usage_found = true;

    return STATUS_SUCCESS;
}

static NTSTATUS load_sys_chunks(_In_ device_extension* Vcb) {
    struct btrfs_key key;
    ULONG n = Vcb->superblock.sys_chunk_array_size; // already validated by check_superblock_values

    while (n > sizeof(struct btrfs_key)) {
        struct btrfs_chunk* ci;
        const char* wrong;
        sys_chunk* sc;

        RtlCopyMemory(&key, &Vcb->superblock.sys_chunk_array[Vcb->superblock.sys_chunk_array_size - n], sizeof(struct btrfs_key));
        n -= sizeof(struct btrfs_key);

        TRACE("bootstrap: %I64x,%x,%I64x\n", key.objectid, key.type, key.offset);

        if (key.type != BTRFS_CHUNK_ITEM_KEY) {
            ERR("unexpected item %I64x,%x,%I64x in bootstrap\n", key.objectid, key.type, key.offset);
            return STATUS_INTERNAL_ERROR;
        }

        ci = (struct btrfs_chunk*)&Vcb->superblock.sys_chunk_array[Vcb->superblock.sys_chunk_array_size - n];

        wrong = check_chunk(ci, n, key.offset, Vcb->superblock.sectorsize);
        if (wrong) {
            ERR("chunk %I64x in bootstrap: invalid %s\n", key.offset, wrong);
            return STATUS_FILE_CORRUPT_ERROR;
        }

        sc = ExAllocatePoolWithTag(PagedPool, sizeof(sys_chunk), ALLOC_TAG);

        if (!sc) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        sc->key = key;
        sc->size = (USHORT)(offsetof(struct btrfs_chunk, stripe) + (ci->num_stripes * sizeof(struct btrfs_stripe)));
        sc->data = ExAllocatePoolWithTag(PagedPool, sc->size, ALLOC_TAG);

        if (!sc->data) {
            ERR("out of memory\n");
            ExFreePool(sc);
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        RtlCopyMemory(sc->data, ci, sc->size);
        InsertTailList(&Vcb->sys_chunks, &sc->list_entry);

        n -= sc->size;
    }

    return STATUS_SUCCESS;
}

_Ret_maybenull_
root* find_default_subvol(_In_ _Requires_lock_held_(_Curr_->tree_lock) device_extension* Vcb, _In_opt_ PIRP Irp) {
    LIST_ENTRY* le;

    static const char fn[] = "default";
    static uint32_t crc32 = 0x8dbfc2d2;

    if (Vcb->options.subvol_id != 0) {
        le = Vcb->roots.Flink;
        while (le != &Vcb->roots) {
            root* r = CONTAINING_RECORD(le, root, list_entry);

            if (r->id == Vcb->options.subvol_id)
                return r;

            le = le->Flink;
        }
    }

    if (Vcb->superblock.incompat_flags & BTRFS_FEATURE_INCOMPAT_DEFAULT_SUBVOL) {
        NTSTATUS Status;
        struct btrfs_key searchkey;
        traverse_ptr tp;
        struct btrfs_dir_item* di;

        searchkey.objectid = Vcb->superblock.root_dir_objectid;
        searchkey.type = BTRFS_DIR_ITEM_KEY;
        searchkey.offset = crc32;

        Status = find_item(Vcb, Vcb->root_root, &tp, &searchkey, false, Irp);
        if (!NT_SUCCESS(Status)) {
            ERR("error - find_item returned %08lx\n", Status);
            goto end;
        }

        if (keycmp(tp.item->key, searchkey)) {
            ERR("could not find (%I64x,%x,%I64x) in root tree\n", searchkey.objectid, searchkey.type, searchkey.offset);
            goto end;
        }

        if (tp.item->size < sizeof(struct btrfs_dir_item)) {
            ERR("(%I64x,%x,%I64x) was %u bytes, expected at least %Iu\n", tp.item->key.objectid, tp.item->key.type, tp.item->key.offset, tp.item->size, sizeof(struct btrfs_dir_item));
            goto end;
        }

        di = (struct btrfs_dir_item*)tp.item->data;

        if (tp.item->size < sizeof(struct btrfs_dir_item) + di->name_len) {
            ERR("(%I64x,%x,%I64x) was %u bytes, expected %Iu\n", tp.item->key.objectid, tp.item->key.type, tp.item->key.offset, tp.item->size, sizeof(struct btrfs_dir_item) + di->name_len);
            goto end;
        }

        if (di->name_len != strlen(fn) || RtlCompareMemory(&di[1], fn, di->name_len) != di->name_len) {
            ERR("root DIR_ITEM had same CRC32, but was not \"default\"\n");
            goto end;
        }

        if (di->location.type != BTRFS_ROOT_ITEM_KEY) {
            ERR("default root has key (%I64x,%x,%I64x), expected subvolume\n", di->location.objectid, di->location.type, di->location.offset);
            goto end;
        }

        le = Vcb->roots.Flink;
        while (le != &Vcb->roots) {
            root* r = CONTAINING_RECORD(le, root, list_entry);

            if (r->id == di->location.objectid)
                return r;

            le = le->Flink;
        }

        ERR("could not find root %I64x, using default instead\n", di->location.objectid);
    }

end:
    le = Vcb->roots.Flink;
    while (le != &Vcb->roots) {
        root* r = CONTAINING_RECORD(le, root, list_entry);

        if (r->id == BTRFS_FS_TREE_OBJECTID)
            return r;

        le = le->Flink;
    }

    return NULL;
}

void init_file_cache(_In_ PFILE_OBJECT FileObject, _In_ CC_FILE_SIZES* ccfs) {
    TRACE("(%p, %p)\n", FileObject, ccfs);

    CcInitializeCacheMap(FileObject, ccfs, false, &cache_callbacks, FileObject);

    if (diskacc)
        fCcSetAdditionalCacheAttributesEx(FileObject, CC_ENABLE_DISK_IO_ACCOUNTING);

    CcSetReadAheadGranularity(FileObject, READ_AHEAD_GRANULARITY);
}

uint32_t get_num_of_processors() {
    KAFFINITY p = KeQueryActiveProcessors();
    uint32_t r = 0;

    while (p != 0) {
        if (p & 1)
            r++;

        p >>= 1;
    }

    return r;
}

static NTSTATUS create_calc_threads(_In_ PDEVICE_OBJECT DeviceObject) {
    device_extension* Vcb = DeviceObject->DeviceExtension;
    OBJECT_ATTRIBUTES oa;
    ULONG i;

    Vcb->calcthreads.num_threads = get_num_of_processors();

    Vcb->calcthreads.threads = ExAllocatePoolWithTag(NonPagedPool, sizeof(drv_calc_thread) * Vcb->calcthreads.num_threads, ALLOC_TAG);
    if (!Vcb->calcthreads.threads) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    InitializeListHead(&Vcb->calcthreads.job_list);
    KeInitializeSpinLock(&Vcb->calcthreads.spinlock);
    KeInitializeEvent(&Vcb->calcthreads.event, NotificationEvent, false);

    RtlZeroMemory(Vcb->calcthreads.threads, sizeof(drv_calc_thread) * Vcb->calcthreads.num_threads);

    InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);

    for (i = 0; i < Vcb->calcthreads.num_threads; i++) {
        NTSTATUS Status;

        Vcb->calcthreads.threads[i].DeviceObject = DeviceObject;
        Vcb->calcthreads.threads[i].number = i;
        KeInitializeEvent(&Vcb->calcthreads.threads[i].finished, NotificationEvent, false);

        Status = PsCreateSystemThread(&Vcb->calcthreads.threads[i].handle, 0, &oa, NULL, NULL, calc_thread, &Vcb->calcthreads.threads[i]);
        if (!NT_SUCCESS(Status)) {
            ULONG j;

            ERR("PsCreateSystemThread returned %08lx\n", Status);

            // stop the threads already started, as they have to be gone before the volume is torn down
            for (j = 0; j < i; j++) {
                Vcb->calcthreads.threads[j].quit = true;
            }

            KeSetEvent(&Vcb->calcthreads.event, 0, false);

            for (j = 0; j < i; j++) {
                KeWaitForSingleObject(&Vcb->calcthreads.threads[j].finished, Executive, KernelMode, false, NULL);
                ZwClose(Vcb->calcthreads.threads[j].handle);
            }

            ExFreePool(Vcb->calcthreads.threads);
            Vcb->calcthreads.threads = NULL;
            Vcb->calcthreads.num_threads = 0;

            return Status;
        }
    }

    return STATUS_SUCCESS;
}

static bool is_btrfs_volume(_In_ PDEVICE_OBJECT DeviceObject) {
    NTSTATUS Status;
    MOUNTDEV_NAME mdn, *mdn2;
    ULONG mdnsize;

    Status = dev_ioctl(DeviceObject, IOCTL_MOUNTDEV_QUERY_DEVICE_NAME, NULL, 0, &mdn, sizeof(MOUNTDEV_NAME), true, NULL);
    if (!NT_SUCCESS(Status) && Status != STATUS_BUFFER_OVERFLOW) {
        ERR("IOCTL_MOUNTDEV_QUERY_DEVICE_NAME returned %08lx\n", Status);
        return false;
    }

    mdnsize = (ULONG)offsetof(MOUNTDEV_NAME, Name[0]) + mdn.NameLength;

    mdn2 = ExAllocatePoolWithTag(PagedPool, mdnsize, ALLOC_TAG);
    if (!mdn2) {
        ERR("out of memory\n");
        return false;
    }

    Status = dev_ioctl(DeviceObject, IOCTL_MOUNTDEV_QUERY_DEVICE_NAME, NULL, 0, mdn2, mdnsize, true, NULL);
    if (!NT_SUCCESS(Status)) {
        ERR("IOCTL_MOUNTDEV_QUERY_DEVICE_NAME returned %08lx\n", Status);
        ExFreePool(mdn2);
        return false;
    }

    if (mdn2->NameLength > (sizeof(BTRFS_VOLUME_PREFIX) - sizeof(WCHAR)) &&
        RtlCompareMemory(mdn2->Name, BTRFS_VOLUME_PREFIX, sizeof(BTRFS_VOLUME_PREFIX) - sizeof(WCHAR)) == sizeof(BTRFS_VOLUME_PREFIX) - sizeof(WCHAR)) {
        ExFreePool(mdn2);
        return true;
    }

    ExFreePool(mdn2);

    return false;
}

static NTSTATUS get_device_pnp_name_guid(_In_ PDEVICE_OBJECT DeviceObject, _Out_ PUNICODE_STRING pnp_name, _In_ const GUID* guid) {
    NTSTATUS Status;
    WCHAR *list = NULL, *s;

    Status = IoGetDeviceInterfaces((PVOID)guid, NULL, 0, &list);
    if (!NT_SUCCESS(Status)) {
        ERR("IoGetDeviceInterfaces returned %08lx\n", Status);
        return Status;
    }

    s = list;
    while (s[0] != 0) {
        PFILE_OBJECT FileObject;
        PDEVICE_OBJECT devobj;
        UNICODE_STRING name;

        name.Length = name.MaximumLength = (USHORT)wcslen(s) * sizeof(WCHAR);
        name.Buffer = s;

        if (NT_SUCCESS(IoGetDeviceObjectPointer(&name, FILE_READ_ATTRIBUTES, &FileObject, &devobj))) {
            if (DeviceObject == devobj || DeviceObject == FileObject->DeviceObject) {
                ObDereferenceObject(FileObject);

                pnp_name->Buffer = ExAllocatePoolWithTag(PagedPool, name.Length, ALLOC_TAG);
                if (!pnp_name->Buffer) {
                    ERR("out of memory\n");
                    Status = STATUS_INSUFFICIENT_RESOURCES;
                    goto end;
                }

                RtlCopyMemory(pnp_name->Buffer, name.Buffer, name.Length);
                pnp_name->Length = pnp_name->MaximumLength = name.Length;

                Status = STATUS_SUCCESS;
                goto end;
            }

            ObDereferenceObject(FileObject);
        }

        s = &s[wcslen(s) + 1];
    }

    pnp_name->Length = pnp_name->MaximumLength = 0;
    pnp_name->Buffer = 0;

    Status = STATUS_NOT_FOUND;

end:
    if (list)
        ExFreePool(list);

    return Status;
}

NTSTATUS get_device_pnp_name(_In_ PDEVICE_OBJECT DeviceObject, _Out_ PUNICODE_STRING pnp_name, _Out_ const GUID** guid) {
    NTSTATUS Status;

    Status = get_device_pnp_name_guid(DeviceObject, pnp_name, &GUID_DEVINTERFACE_VOLUME);
    if (NT_SUCCESS(Status)) {
        *guid = &GUID_DEVINTERFACE_VOLUME;
        return Status;
    }

    Status = get_device_pnp_name_guid(DeviceObject, pnp_name, &GUID_DEVINTERFACE_HIDDEN_VOLUME);
    if (NT_SUCCESS(Status)) {
        *guid = &GUID_DEVINTERFACE_HIDDEN_VOLUME;
        return Status;
    }

    Status = get_device_pnp_name_guid(DeviceObject, pnp_name, &GUID_DEVINTERFACE_DISK);
    if (NT_SUCCESS(Status)) {
        *guid = &GUID_DEVINTERFACE_DISK;
        return Status;
    }

    return STATUS_NOT_FOUND;
}

// whether this failed because we're out of memory, in which case it's worth retrying
bool out_of_resources(NTSTATUS Status) {
    return Status == STATUS_INSUFFICIENT_RESOURCES || Status == STATUS_NO_MEMORY || Status == STATUS_WORKING_SET_QUOTA;
}

_Success_(return>=0)
static NTSTATUS check_mount_device(_In_ PDEVICE_OBJECT DeviceObject,
                                   _Out_ bool* direct_mount) {
    NTSTATUS Status;
    ULONG to_read;
    struct btrfs_super_block* sb;
    UNICODE_STRING pnp_name;
    const GUID* guid;

    to_read = DeviceObject->SectorSize == 0 ? sizeof(struct btrfs_super_block) : (ULONG)sector_align(sizeof(struct btrfs_super_block), DeviceObject->SectorSize);

    sb = ExAllocatePoolWithTag(NonPagedPool, to_read, ALLOC_TAG);
    if (!sb) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    Status = sync_read_phys(DeviceObject, NULL, superblock_addrs[0], to_read, (PUCHAR)sb, true);
    if (!NT_SUCCESS(Status)) {
        ERR("sync_read_phys returned %08lx\n", Status);
        goto end;
    }

    if (sb->magic != BTRFS_MAGIC) {
        Status = STATUS_SUCCESS;
        goto end;
    }

    if (!check_or_replace_superblock(DeviceObject, NULL, sb, to_read)) {
        Status = STATUS_SUCCESS;
        goto end;
    }

    if (removable_refused(DeviceObject)) {
        Status = STATUS_SUCCESS;
        goto end;
    }

    DeviceObject->Flags &= ~DO_VERIFY_VOLUME;

    if (should_ignore_volume_arrival(DeviceObject)) {
        *direct_mount = true;
        Status = STATUS_SUCCESS;
        goto end;
    }

    pnp_name.Buffer = NULL;

    Status = get_device_pnp_name(DeviceObject, &pnp_name, &guid);
    if (!NT_SUCCESS(Status)) {
        WARN("get_device_pnp_name returned %08lx\n", Status);

        if (out_of_resources(Status)) // don't treat it as a device without a PnP name, which we'd mount directly
            goto end;

        pnp_name.Length = 0;
    }

    *direct_mount = pnp_name.Length == 0;

    if (pnp_name.Buffer)
        ExFreePool(pnp_name.Buffer);

    Status = STATUS_SUCCESS;

end:
    ExFreePool(sb);

    return Status;
}

static bool still_has_superblock(_In_ PDEVICE_OBJECT device, _In_ PFILE_OBJECT fileobj, _Out_ uint64_t* generation) {
    NTSTATUS Status;
    ULONG to_read;
    struct btrfs_super_block* sb;

    if (!device)
        return false;

    to_read = device->SectorSize == 0 ? sizeof(struct btrfs_super_block) : (ULONG)sector_align(sizeof(struct btrfs_super_block), device->SectorSize);

    sb = ExAllocatePoolWithTag(NonPagedPool, to_read, ALLOC_TAG);
    if (!sb) {
        ERR("out of memory\n");
        return false;
    }

    Status = sync_read_phys(device, fileobj, superblock_addrs[0], to_read, (PUCHAR)sb, true);
    if (!NT_SUCCESS(Status)) {
        ERR("Failed to read superblock: %08lx\n", Status);
        ExFreePool(sb);
        return false;
    }

    if (sb->magic != BTRFS_MAGIC) {
        TRACE("not a BTRFS volume\n");
        ExFreePool(sb);
        return false;
    } else {
        if (!check_or_replace_superblock(device, fileobj, sb, to_read)) {
            ExFreePool(sb);
            return false;
        }
    }

    ObReferenceObject(device);

    while (device) {
        PDEVICE_OBJECT device2 = IoGetLowerDeviceObject(device);

        device->Flags &= ~DO_VERIFY_VOLUME;

        ObDereferenceObject(device);

        device = device2;
    }

    *generation = sb->generation;

    ExFreePool(sb);

    return true;
}

static void calculate_sector_shift(device_extension* Vcb) {
    uint32_t ss = Vcb->superblock.sectorsize;

    Vcb->sector_shift = 0;

    while (!(ss & 1)) {
        Vcb->sector_shift++;
        ss >>= 1;
    }
}

// Devices that have missed commits can have old data. For data without checksums we only know this from the
// error counters, see choose_copy. Our own commits record it, see note_missing_devices, but other drivers might
// not. If a device is behind by only one commit, this could also be because of a power cut while the superblocks
// were being written.
static void note_outdated_devices(device_extension* Vcb) {
    pdo_device_extension* pdode = Vcb->vde->pdode;
    LIST_ENTRY* le;

    ExAcquireResourceSharedLite(&pdode->child_lock, true);

    le = Vcb->devices.Flink;
    while (le != &Vcb->devices) {
        device* dev = CONTAINING_RECORD(le, device, list_entry);
        LIST_ENTRY* le2 = pdode->children.Flink;

        while (le2 != &pdode->children) {
            volume_child* vc = CONTAINING_RECORD(le2, volume_child, list_entry);

            // we've already increased the superblock's generation by one
            if (vc->devobj == dev->devobj && !dev->readonly && vc->generation + 2 < Vcb->superblock.generation) {
                WARN("device %I64x has missed commits (generation %I64x, volume has %I64x)\n", dev->devitem.devid, vc->generation,
                     Vcb->superblock.generation - 1);
                log_device_error(Vcb, dev, BTRFS_DEV_STAT_WRITE_ERRS);
            }

            le2 = le2->Flink;
        }

        le = le->Flink;
    }

    ExReleaseResourceLite(&pdode->child_lock);
}

static NTSTATUS mount_vol(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp) {
    PIO_STACK_LOCATION IrpSp;
    PDEVICE_OBJECT NewDeviceObject = NULL;
    PDEVICE_OBJECT DeviceToMount, readobj;
    PFILE_OBJECT fileobj;
    NTSTATUS Status;
    device_extension* Vcb = NULL;
    LIST_ENTRY *le, batchlist;
    struct btrfs_key searchkey;
    traverse_ptr tp;
    fcb* root_fcb = NULL;
    ccb* root_ccb = NULL;
    bool flush_thread_started = false;
    device* dev;
    volume_device_extension* vde = NULL;
    pdo_device_extension* pdode = NULL;
    volume_child* vc;
    uint64_t readobjsize;
    OBJECT_ATTRIBUTES oa;
    device_extension* real_devext;
    KIRQL irql;
    bool direct_mount = false, mount_begun = false, runs_windows = false;

    TRACE("(%p, %p)\n", DeviceObject, Irp);

    if (DeviceObject != master_devobj)
        return STATUS_INVALID_DEVICE_REQUEST;

    IrpSp = IoGetCurrentIrpStackLocation(Irp);
    DeviceToMount = IrpSp->Parameters.MountVolume.DeviceObject;

    real_devext = IrpSp->Parameters.MountVolume.Vpb->RealDevice->DeviceExtension;

    // Make sure we're not trying to mount the PDO
    if (IrpSp->Parameters.MountVolume.Vpb->RealDevice->DriverObject == drvobj && real_devext->type == VCB_TYPE_PDO)
        return STATUS_UNRECOGNIZED_VOLUME;

    if (!is_btrfs_volume(DeviceToMount)) {
        Status = check_mount_device(DeviceToMount, &direct_mount);
        if (!NT_SUCCESS(Status))
            WARN("check_mount_device returned %08lx\n", Status);

        if (!direct_mount) {
            // Don't return this if we're out of memory. If we say that the volume isn't Btrfs, Windows mounts
            // RAW on it until it's closed, and Explorer offers to format it. Any other failure gets retried
            // at the next open. Other errors still count as unrecognized, as if we can't read the superblock
            // it could well belong to another filesystem.
            if (!out_of_resources(Status))
                Status = STATUS_UNRECOGNIZED_VOLUME;

            goto exit;
        }
    } else {
        PDEVICE_OBJECT pdo;

        pdo = DeviceToMount;

        ObReferenceObject(pdo);

        while (true) {
            PDEVICE_OBJECT pdo2 = IoGetLowerDeviceObject(pdo);

            ObDereferenceObject(pdo);

            if (!pdo2)
                break;
            else
                pdo = pdo2;
        }

        ExAcquireResourceSharedLite(&pdo_list_lock, true);

        le = pdo_list.Flink;
        while (le != &pdo_list) {
            pdo_device_extension* pdode2 = CONTAINING_RECORD(le, pdo_device_extension, list_entry);

            if (pdode2->pdo == pdo) {
                vde = pdode2->vde;
                break;
            }

            le = le->Flink;
        }

        ExReleaseResourceLite(&pdo_list_lock);

        if (!vde || vde->type != VCB_TYPE_VOLUME) {
            vde = NULL;
            Status = STATUS_UNRECOGNIZED_VOLUME;
            goto exit;
        }
    }

    mount_begun = begin_mount();

    if (!mount_begun) { // the next open will try again
        WARN("not mounting a volume while Windows is going to sleep\n");
        Status = STATUS_DEVICE_NOT_READY;
        goto exit;
    }

    if (vde) {
        volume_child* newest = NULL;

        pdode = vde->pdode;

        ExAcquireResourceExclusiveLite(&pdode->child_lock, true);

        le = pdode->children.Flink;
        while (le != &pdode->children) {
            LIST_ENTRY* le2 = le->Flink;
            uint64_t generation;

            vc = CONTAINING_RECORD(le, volume_child, list_entry);

            if (!still_has_superblock(vc->devobj, vc->fileobj, &generation)) {
                remove_volume_child(vde, vc, false);

                if (pdode->num_children == 0) {
                    ERR("error - number of devices is zero\n");
                    Status = STATUS_INTERNAL_ERROR;
                    goto exit;
                }

                Status = STATUS_DEVICE_NOT_READY;
                goto exit;
            }

            vc->generation = generation;

            if (!newest || generation > newest->generation)
                newest = vc;

            le = le2;
        }

        if (pdode->num_children == 0 || pdode->children_loaded == 0) {
            ERR("error - number of devices is zero\n");
            Status = STATUS_INTERNAL_ERROR;
            ExReleaseResourceLite(&pdode->child_lock);
            goto exit;
        }

        // We mount from the first device. If another has a newer superblock, the first one couldn't be written
        // to for a while, and what its superblock refers to might have been overwritten on the others.
        if (newest) {
            RemoveEntryList(&newest->list_entry);
            InsertHeadList(&pdode->children, &newest->list_entry);
        }

        ExConvertExclusiveToSharedLite(&pdode->child_lock);

        vc = CONTAINING_RECORD(pdode->children.Flink, volume_child, list_entry);

        readobj = vc->devobj;
        fileobj = vc->fileobj;
        readobjsize = vc->size;

        vde->device->Characteristics &= ~FILE_DEVICE_SECURE_OPEN;
    } else {
        GET_LENGTH_INFORMATION gli;

        vc = NULL;
        readobj = DeviceToMount;
        fileobj = NULL;

        Status = dev_ioctl(readobj, IOCTL_DISK_GET_LENGTH_INFO, NULL, 0,
                           &gli, sizeof(gli), true, NULL);

        if (!NT_SUCCESS(Status)) {
            ERR("error reading length information: %08lx\n", Status);
            goto exit;
        }

        readobjsize = gli.Length.QuadPart;
    }

    Status = IoCreateDevice(drvobj, sizeof(device_extension), NULL, FILE_DEVICE_DISK_FILE_SYSTEM, 0, false, &NewDeviceObject);
    if (!NT_SUCCESS(Status)) {
        ERR("IoCreateDevice returned %08lx\n", Status);

        if (!out_of_resources(Status)) // see above
            Status = STATUS_UNRECOGNIZED_VOLUME;

        if (pdode)
            ExReleaseResourceLite(&pdode->child_lock);

        goto exit;
    }

    NewDeviceObject->Flags |= DO_DIRECT_IO;

    // Some programs seem to expect that the sector size will be 512, for
    // FILE_NO_INTERMEDIATE_BUFFERING and the like.
    NewDeviceObject->SectorSize = min(DeviceToMount->SectorSize, 512);

    Vcb = (PVOID)NewDeviceObject->DeviceExtension;
    init_volume(Vcb);
    Vcb->vde = vde;

    ExAcquireResourceExclusiveLite(&Vcb->load_lock, true);

    ExAcquireResourceExclusiveLite(&Vcb->tree_lock, true);

    DeviceToMount->Flags |= DO_DIRECT_IO;

    Status = read_superblock(Vcb, readobj, fileobj, readobjsize);
    if (!NT_SUCCESS(Status)) {
        if (!IoIsErrorUserInduced(Status) && !out_of_resources(Status)) // see above
            Status = STATUS_UNRECOGNIZED_VOLUME;
        else if (Irp->Tail.Overlay.Thread)
            IoSetHardErrorOrVerifyDevice(Irp, readobj);

        if (pdode)
            ExReleaseResourceLite(&pdode->child_lock);

        goto exit;
    }

    if (direct_mount && Vcb->superblock.num_devices > 1) {
        ERR("cannot mount multi-device FS when doing direct mount\n");
        Status = STATUS_UNRECOGNIZED_VOLUME;
        goto exit;
    }

    Status = registry_load_volume_options(Vcb);
    if (!NT_SUCCESS(Status)) {
        ERR("registry_load_volume_options returned %08lx\n", Status);

        if (pdode)
            ExReleaseResourceLite(&pdode->child_lock);

        goto exit;
    }

    if (pdode) {
        runs_windows = RtlCompareMemory(&boot_uuid, &pdode->uuid, BTRFS_UUID_SIZE) == BTRFS_UUID_SIZE;

        if (runs_windows && boot_subvol != 0)
            Vcb->options.subvol_id = boot_subvol;

        if (pdode->children_loaded < pdode->num_children && (!Vcb->options.allow_degraded || !finished_probing || degraded_wait)) {
            ERR("could not mount as %I64u device(s) missing\n", pdode->num_children - pdode->children_loaded);
            Status = STATUS_DEVICE_NOT_READY;
            ExReleaseResourceLite(&pdode->child_lock);
            goto exit;
        }

        // Windows holds DeviceObject->DeviceLock, guaranteeing that mount_vol is serialized
        ExReleaseResourceLite(&pdode->child_lock);
    }

    if (Vcb->options.ignore) {
        TRACE("ignoring volume\n");
        Status = STATUS_UNRECOGNIZED_VOLUME;
        goto exit;
    }

    if (Vcb->superblock.incompat_flags & ~INCOMPAT_SUPPORTED) {
        WARN("cannot mount because of unsupported incompat flags (%I64x)\n", Vcb->superblock.incompat_flags & ~INCOMPAT_SUPPORTED);
        Status = STATUS_UNRECOGNIZED_VOLUME;
        goto exit;
    }

    if (!(Vcb->superblock.incompat_flags & BTRFS_FEATURE_INCOMPAT_METADATA_UUID)) {
        memcpy(Vcb->superblock.metadata_uuid, Vcb->superblock.fsid,
               BTRFS_UUID_SIZE);
    }

    Vcb->readonly = false;
    if (Vcb->superblock.compat_ro_flags & ~COMPAT_RO_SUPPORTED) {
        WARN("mounting read-only because of unsupported flags (%I64x)\n", Vcb->superblock.compat_ro_flags & ~COMPAT_RO_SUPPORTED);
        Vcb->readonly = true;
    }

    if (Vcb->options.readonly)
        Vcb->readonly = true;

    if (!Vcb->readonly && !runs_windows && can_hibernate()) { // see power.c
        WARN("mounting read-only because hibernation or fast startup is on (powercfg /h off turns off both)\n");
        Vcb->readonly = true;
    }

    calculate_sector_shift(Vcb);

    Vcb->superblock.generation++;
    Vcb->superblock.incompat_flags |= BTRFS_FEATURE_INCOMPAT_MIXED_BACKREF;

    switch (Vcb->superblock.csum_type) {
        case BTRFS_CSUM_TYPE_CRC32:
            Vcb->csum_size = sizeof(uint32_t);
            break;

        case BTRFS_CSUM_TYPE_XXHASH:
            Vcb->csum_size = sizeof(uint64_t);
            break;

        case BTRFS_CSUM_TYPE_SHA256:
            Vcb->csum_size = SHA256_HASH_SIZE;
            break;

        case BTRFS_CSUM_TYPE_BLAKE2:
            Vcb->csum_size = BLAKE2_HASH_SIZE;
            break;

        default:
            ERR("unrecognized csum type %x\n", Vcb->superblock.csum_type);
            Status = STATUS_UNRECOGNIZED_VOLUME;
            goto exit;
    }

    dev = new_device();
    if (!dev) {
        ERR("out of memory\n");
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto exit;
    }

    dev->devobj = readobj;
    dev->fileobj = fileobj;
    RtlCopyMemory(&dev->devitem, &Vcb->superblock.dev_item, sizeof(struct btrfs_dev_item));

    if (dev->devitem.total_bytes > readobjsize) {
        WARN("device %I64x: btrfs_dev_item says %I64x bytes, but Windows only reports %I64x\n", dev->devitem.devid,
                dev->devitem.total_bytes, readobjsize);

        dev->devitem.total_bytes = readobjsize;
    }

    dev->seeding = Vcb->superblock.flags & BTRFS_SUPER_FLAG_SEEDING ? true : false;

    init_device(Vcb, dev, true);

    InsertTailList(&Vcb->devices, &dev->list_entry);
    Vcb->devices_loaded = 1;

    Vcb->direct_mount = direct_mount;

    if (DeviceToMount->Flags & DO_SYSTEM_BOOT_PARTITION)
        Vcb->disallow_dismount = true;

    TRACE("DeviceToMount = %p\n", DeviceToMount);
    TRACE("IrpSp->Parameters.MountVolume.Vpb = %p\n", IrpSp->Parameters.MountVolume.Vpb);

    NewDeviceObject->StackSize = DeviceToMount->StackSize + 1;
    NewDeviceObject->Flags &= ~DO_DEVICE_INITIALIZING;

    Vcb->log_to_phys_loaded = false;

    Status = add_root(Vcb, BTRFS_CHUNK_TREE_OBJECTID, Vcb->superblock.chunk_root, Vcb->superblock.chunk_root_generation, NULL);

    if (!Vcb->chunk_root) {
        ERR("Could not load chunk root (%08lx).\n", Status);
        Status = NT_SUCCESS(Status) ? STATUS_INTERNAL_ERROR : Status;
        goto exit;
    }

    Status = load_sys_chunks(Vcb);
    if (!NT_SUCCESS(Status)) {
        ERR("load_sys_chunks returned %08lx\n", Status);
        goto exit;
    }

    // raises an exception if out of memory
    try {
        FsRtlNotifyInitializeSync(&Vcb->NotifySync);
    } except (EXCEPTION_EXECUTE_HANDLER) {
        Status = GetExceptionCode();
        goto exit;
    }

    Vcb->Vpb = IrpSp->Parameters.MountVolume.Vpb;

    Status = load_chunk_root(Vcb, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("load_chunk_root returned %08lx\n", Status);
        goto exit;
    }

    if (Vcb->superblock.num_devices > 1) {
        if (Vcb->devices_loaded < Vcb->superblock.num_devices && (!Vcb->options.allow_degraded || !finished_probing)) {
            ERR("could not mount as %I64u device(s) missing\n", Vcb->superblock.num_devices - Vcb->devices_loaded);

            IoRaiseInformationalHardError(IO_ERR_INTERNAL_ERROR, NULL, NULL);

            Status = STATUS_INTERNAL_ERROR;
            goto exit;
        }

        if (dev->readonly && !Vcb->readonly) {
            Vcb->readonly = true;

            le = Vcb->devices.Flink;
            while (le != &Vcb->devices) {
                device* dev2 = CONTAINING_RECORD(le, device, list_entry);

                if (dev2->readonly && !dev2->seeding)
                    break;

                if (!dev2->readonly) {
                    Vcb->readonly = false;
                    break;
                }

                le = le->Flink;
            }

            if (Vcb->readonly)
                WARN("setting volume to readonly\n");
        }

        if (!Vcb->readonly && !can_write_all_chunks(Vcb)) {
            WARN("setting volume to readonly as too many devices are missing\n");
            Vcb->readonly = true;
        }
    } else {
        if (dev->readonly) {
            WARN("setting volume to readonly as device is readonly\n");
            Vcb->readonly = true;
        }
    }

    Status = add_root(Vcb, BTRFS_ROOT_TREE_OBJECTID, Vcb->superblock.root, Vcb->superblock.generation - 1, NULL);

    if (!Vcb->root_root) {
        ERR("Could not load root of roots (%08lx).\n", Status);
        Status = NT_SUCCESS(Status) ? STATUS_INTERNAL_ERROR : Status;
        goto exit;
    }

    Status = look_for_roots(Vcb, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("look_for_roots returned %08lx\n", Status);
        goto exit;
    }

    if (!Vcb->readonly) {
        Status = find_chunk_usage(Vcb, Irp);
        if (!NT_SUCCESS(Status)) {
            ERR("find_chunk_usage returned %08lx\n", Status);
            goto exit;
        }
    }

    InitializeListHead(&batchlist);

    // We've already increased the generation by one
    if (!Vcb->readonly && (
        Vcb->options.clear_cache ||
        (!(Vcb->superblock.compat_ro_flags & BTRFS_FEATURE_COMPAT_RO_FREE_SPACE_TREE) && Vcb->superblock.generation - 1 != Vcb->superblock.cache_generation) ||
        (Vcb->superblock.compat_ro_flags & BTRFS_FEATURE_COMPAT_RO_FREE_SPACE_TREE && !(Vcb->superblock.compat_ro_flags & BTRFS_FEATURE_COMPAT_RO_FREE_SPACE_TREE_VALID)))) {
        if (Vcb->options.clear_cache)
            WARN("ClearCache option was set, clearing cache...\n");
        else if (Vcb->superblock.compat_ro_flags & BTRFS_FEATURE_COMPAT_RO_FREE_SPACE_TREE && !(Vcb->superblock.compat_ro_flags & BTRFS_FEATURE_COMPAT_RO_FREE_SPACE_TREE_VALID))
            WARN("clearing free-space tree created by buggy Linux driver\n");
        else
            WARN("generation was %I64x, free-space cache generation was %I64x; clearing cache...\n", Vcb->superblock.generation - 1, Vcb->superblock.cache_generation);

        Status = clear_free_space_cache(Vcb, &batchlist, Irp);
        if (!NT_SUCCESS(Status)) {
            ERR("clear_free_space_cache returned %08lx\n", Status);
            clear_batch_list(Vcb, &batchlist);
            goto exit;
        }
    }

    Status = commit_batch_list(Vcb, &batchlist, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("commit_batch_list returned %08lx\n", Status);
        goto exit;
    }

    Vcb->volume_fcb = create_fcb(Vcb, NonPagedPool);
    if (!Vcb->volume_fcb) {
        ERR("out of memory\n");
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto exit;
    }

    Vcb->volume_fcb->Vcb = Vcb;
    Vcb->volume_fcb->sd = NULL;

    Vcb->dummy_fcb = create_fcb(Vcb, NonPagedPool);
    if (!Vcb->dummy_fcb) {
        ERR("out of memory\n");
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto exit;
    }

    Vcb->dummy_fcb->Vcb = Vcb;
    Vcb->dummy_fcb->type = BTRFS_FT_DIR;
    Vcb->dummy_fcb->inode = 2;
    Vcb->dummy_fcb->subvol = Vcb->root_root;
    Vcb->dummy_fcb->atts = FILE_ATTRIBUTE_DIRECTORY;
    Vcb->dummy_fcb->inode_item.nlink = 1;
    Vcb->dummy_fcb->inode_item.mode = __S_IFDIR;

    Status = add_dir_hash(Vcb->dummy_fcb);
    if (!NT_SUCCESS(Status))
        goto exit;

    root_fcb = create_fcb(Vcb, NonPagedPool);
    if (!root_fcb) {
        ERR("out of memory\n");
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto exit;
    }

    root_fcb->Vcb = Vcb;
    root_fcb->inode = BTRFS_FIRST_FREE_OBJECTID;
    root_fcb->hash = calc_crc32c(0xffffffff, (uint8_t*)&root_fcb->inode, sizeof(uint64_t));
    root_fcb->type = BTRFS_FT_DIR;

#ifdef DEBUG_FCB_REFCOUNTS
    WARN("volume FCB = %p\n", Vcb->volume_fcb);
    WARN("root FCB = %p\n", root_fcb);
#endif

    root_fcb->subvol = find_default_subvol(Vcb, Irp);

    if (!root_fcb->subvol) {
        ERR("could not find top subvol\n");
        Status = STATUS_INTERNAL_ERROR;
        goto exit;
    }

    Status = load_dir_children(Vcb, root_fcb, true, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("load_dir_children returned %08lx\n", Status);
        goto exit;
    }

    searchkey.objectid = root_fcb->inode;
    searchkey.type = BTRFS_INODE_ITEM_KEY;
    searchkey.offset = 0xffffffffffffffff;

    Status = find_item(Vcb, root_fcb->subvol, &tp, &searchkey, false, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("error - find_item returned %08lx\n", Status);
        goto exit;
    }

    if (tp.item->key.objectid != searchkey.objectid || tp.item->key.type != searchkey.type) {
        ERR("couldn't find INODE_ITEM for root directory\n");
        Status = STATUS_INTERNAL_ERROR;
        goto exit;
    }

    if (tp.item->size > 0)
        RtlCopyMemory(&root_fcb->inode_item, tp.item->data, min(sizeof(struct btrfs_inode_item), tp.item->size));

    Status = fcb_get_sd(root_fcb, NULL, true, Irp);
    if (!NT_SUCCESS(Status)) {
        ERR("fcb_get_sd returned %08lx\n", Status);
        goto exit;
    }

    root_fcb->atts = get_file_attributes(Vcb, root_fcb->subvol, root_fcb->inode, root_fcb->type, false, false, Irp);

    if (root_fcb->subvol->id == BTRFS_FS_TREE_OBJECTID)
        root_fcb->atts &= ~FILE_ATTRIBUTE_HIDDEN;

    Vcb->root_fileref = create_fileref(Vcb);
    if (!Vcb->root_fileref) {
        ERR("out of memory\n");
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto exit;
    }

    Vcb->root_fileref->fcb = root_fcb;
    add_fcb_to_subvol(root_fcb);
    InsertTailList(&Vcb->all_fcbs, &root_fcb->list_entry_all);

    root_fcb->fileref = Vcb->root_fileref;

    root_ccb = ExAllocatePoolWithTag(PagedPool, sizeof(ccb), ALLOC_TAG);
    if (!root_ccb) {
        ERR("out of memory\n");
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto exit;
    }

    // IoCreateStreamFileObject takes a reference to the device's VPB if it has one. It doesn't if the device
    // belongs to a filter such as volsnap, attached to the one we're being mounted on. Closing the file
    // doesn't drop the reference, as its Vpb is NULL, so free_root_file does this. Dropping it without
    // checking that it had been taken caused bugcheck 0x18 in IopIncrementVpbRefCount after a failed mount
    // (harness F24).
    try {
        Vcb->root_file = IoCreateStreamFileObject(NULL, DeviceToMount);
        Vcb->root_file_vpb = DeviceToMount->Vpb;
    } except (EXCEPTION_EXECUTE_HANDLER) {
        Status = GetExceptionCode();
        ERR("IoCreateStreamFileObject raised %08lx\n", Status);
        ExFreePool(root_ccb);
        root_ccb = NULL;
        goto exit;
    }

    // The stream file object is on the volume device's stack. As it has no VPB, its close goes to vol_close,
    // which decrements the open count, so increment it here. Otherwise remove_volume_child could see an
    // open_count of 0 and free the volume device before free_root_file's close gets to it, causing bugcheck
    // 0xA in vol_close on the deleted child_lock (harness B3 under Driver Verifier).
    if (vde) {
        ExAcquireResourceSharedLite(&vde->pdode->child_lock, true);
        InterlockedIncrement(&vde->open_count);
        ExReleaseResourceLite(&vde->pdode->child_lock);
        Vcb->root_file_vde = vde;
    }

    Vcb->root_file->FsContext = root_fcb;
    Vcb->root_file->SectionObjectPointer = &root_fcb->nonpaged->segment_object;
    Vcb->root_file->Vpb = DeviceObject->Vpb;

    RtlZeroMemory(root_ccb, sizeof(ccb));
    root_ccb->NodeType = BTRFS_NODE_TYPE_CCB;
    root_ccb->NodeSize = sizeof(ccb);

    Vcb->root_file->FsContext2 = root_ccb;

    try {
        CcInitializeCacheMap(Vcb->root_file, (PCC_FILE_SIZES)(&root_fcb->Header.AllocationSize), false, &cache_callbacks, Vcb->root_file);
    } except (EXCEPTION_EXECUTE_HANDLER) {
        Status = GetExceptionCode();
        goto exit;
    }

    le = Vcb->devices.Flink;
    while (le != &Vcb->devices) {
        device* dev2 = CONTAINING_RECORD(le, device, list_entry);

        Status = find_disk_holes(Vcb, dev2, Irp);
        if (!NT_SUCCESS(Status)) {
            ERR("find_disk_holes returned %08lx\n", Status);
            goto exit;
        }

        le = le->Flink;
    }

    if (vde && !Vcb->readonly)
        note_outdated_devices(Vcb);

    IoAcquireVpbSpinLock(&irql);

    NewDeviceObject->Vpb = IrpSp->Parameters.MountVolume.Vpb;
    IrpSp->Parameters.MountVolume.Vpb->DeviceObject = NewDeviceObject;
    IrpSp->Parameters.MountVolume.Vpb->Flags |= VPB_MOUNTED;
    NewDeviceObject->Vpb->VolumeLabelLength = 4; // FIXME
    NewDeviceObject->Vpb->VolumeLabel[0] = '?';
    NewDeviceObject->Vpb->VolumeLabel[1] = 0;
    NewDeviceObject->Vpb->ReferenceCount++;

    IoReleaseVpbSpinLock(irql);

    note_commit(Vcb); // recalculate the space available for data, as after a commit

    InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);

    Status = PsCreateSystemThread(&Vcb->flush_thread_handle, 0, &oa, NULL, NULL, flush_thread, NewDeviceObject);
    if (!NT_SUCCESS(Status)) {
        ERR("PsCreateSystemThread returned %08lx\n", Status);
        goto exit;
    }

    flush_thread_started = true;

    Status = create_calc_threads(NewDeviceObject);
    if (!NT_SUCCESS(Status)) {
        ERR("create_calc_threads returned %08lx\n", Status);
        goto exit;
    }

    Status = registry_mark_volume_mounted(Vcb->superblock.fsid);
    if (!NT_SUCCESS(Status))
        WARN("registry_mark_volume_mounted returned %08lx\n", Status);

    Status = look_for_balance_item(Vcb);
    if (!NT_SUCCESS(Status) && Status != STATUS_NOT_FOUND)
        WARN("look_for_balance_item returned %08lx\n", Status);

    Status = STATUS_SUCCESS;

    if (vde)
        vde->mounted_device = NewDeviceObject;

    Vcb->devobj = NewDeviceObject;
    Vcb->mounted_on = DeviceToMount;

    if (!Vcb->readonly)
        repair_superblocks(Vcb);

    // The log contains everything that programs have flushed since the last commit. If we committed without
    // replaying it, that would be lost.
    if (Vcb->superblock.log_root != 0 && !Vcb->readonly)
        replay_log(Vcb, Irp);

exit:
    if (Vcb) {
        ExReleaseResourceLite(&Vcb->tree_lock);
        ExReleaseResourceLite(&Vcb->load_lock);
    }

    if (!NT_SUCCESS(Status)) {
        // Stop the flush thread before the volume goes away. If left running, it would wake up to find a
        // device without a VPB (bugcheck 7E in flush_thread, under Driver Verifier's low resources
        // simulation) or a freed volume. It might not have set its own timer yet, so keep waking it until
        // it's gone.
        if (flush_thread_started) {
            LARGE_INTEGER zero, wait;

            zero.QuadPart = 0;
            wait.QuadPart = -500000; // 50 ms

            Vcb->removing = true;

            do {
                KeSetTimer(&Vcb->flush_thread_timer, zero, NULL);
            } while (KeWaitForSingleObject(&Vcb->flush_thread_finished, Executive, KernelMode, false, &wait) == STATUS_TIMEOUT);

            ZwClose(Vcb->flush_thread_handle);
        }

        if (Vcb) {
            // until this point it's not the root's, nor in the list of fcbs
            if (root_fcb && !Vcb->root_fileref)
                reap_fcb(root_fcb);

            // nor does root_ccb belong to root_file until that has been created
            if (root_ccb && !Vcb->root_file)
                ExFreePool(root_ccb);

            free_volume(Vcb);
        }

        if (NewDeviceObject) {
            if (NewDeviceObject->Vpb) { // not ours to free
                IoAcquireVpbSpinLock(&irql);
                NewDeviceObject->Vpb->Flags &= ~VPB_MOUNTED;
                NewDeviceObject->Vpb->DeviceObject = NULL;
                NewDeviceObject->Vpb->ReferenceCount--;
                NewDeviceObject->Vpb = NULL;
                IoReleaseVpbSpinLock(irql);
            }

            IoDeleteDevice(NewDeviceObject);
        }
    } else {
        add_volume(Vcb);

        FsRtlNotifyVolumeEvent(Vcb->root_file, FSRTL_VOLUME_MOUNT);
    }

    if (mount_begun)
        end_mount();

    TRACE("mount_vol done (status: %lx)\n", Status);

    return Status;
}

static NTSTATUS verify_device(_In_ device_extension* Vcb, _Inout_ device* dev) {
    NTSTATUS Status;
    struct btrfs_super_block* sb;
    ULONG to_read, cc;

    if (!dev->devobj)
        return STATUS_WRONG_VOLUME;

    if (dev->removable) {
        IO_STATUS_BLOCK iosb;

        Status = dev_ioctl(dev->devobj, IOCTL_STORAGE_CHECK_VERIFY, NULL, 0, &cc, sizeof(ULONG), true, &iosb);

        if (IoIsErrorUserInduced(Status)) {
            ERR("IOCTL_STORAGE_CHECK_VERIFY returned %08lx (user-induced)\n", Status);

            if (Vcb->vde) {
                pdo_device_extension* pdode = Vcb->vde->pdode;
                LIST_ENTRY* le2;

                // Somebody is already removing a device, and might be waiting for tree_lock, which we hold.
                if (!ExAcquireResourceExclusiveLite(&pdode->child_lock, false))
                    return STATUS_WRONG_VOLUME;

                le2 = pdode->children.Flink;
                while (le2 != &pdode->children) {
                    volume_child* vc = CONTAINING_RECORD(le2, volume_child, list_entry);

                    if (vc->devobj == dev->devobj) {
                        TRACE("removing device\n");

                        // this drops our reference to the device, so nobody can use it any more
                        change_device(Vcb, dev, NULL, NULL);
                        remove_volume_child(Vcb->vde, vc, true);

                        return STATUS_WRONG_VOLUME;
                    }

                    le2 = le2->Flink;
                }

                ExReleaseResourceLite(&pdode->child_lock);
            }

            cc = dev->change_count;
        } else if (!NT_SUCCESS(Status)) {
            ERR("IOCTL_STORAGE_CHECK_VERIFY returned %08lx\n", Status);
            return Status;
        } else if (iosb.Information < sizeof(ULONG)) {
            ERR("iosb.Information was too short\n");
            return STATUS_INTERNAL_ERROR;
        }

        dev->change_count = cc;
    }

    to_read = dev->devobj->SectorSize == 0 ? sizeof(struct btrfs_super_block) : (ULONG)sector_align(sizeof(struct btrfs_super_block), dev->devobj->SectorSize);

    sb = alloc_patiently(NonPagedPool, to_read);
    if (!sb) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    Status = sync_read_phys(dev->devobj, dev->fileobj, superblock_addrs[0], to_read, (PUCHAR)sb, true);
    if (!NT_SUCCESS(Status)) {
        ERR("Failed to read superblock: %08lx\n", Status);
        ExFreePool(sb);
        return Status;
    }

    if (sb->magic != BTRFS_MAGIC) {
        ERR("not a BTRFS volume\n");
        ExFreePool(sb);
        return STATUS_WRONG_VOLUME;
    }

    if (!check_superblock_checksum(sb)) {
        ExFreePool(sb);
        return STATUS_WRONG_VOLUME;
    }

    if (RtlCompareMemory(&sb->fsid, &Vcb->superblock.fsid, BTRFS_UUID_SIZE) != BTRFS_UUID_SIZE) {
        ERR("different UUIDs\n");
        ExFreePool(sb);
        return STATUS_WRONG_VOLUME;
    }

    // the stick was changed on another computer, so what we have in memory is out of date
    if (dev->sb_known && !is_our_superblock(dev, sb)) {
        ERR("filesystem has been written to by somebody else\n");
        ExFreePool(sb);
        return STATUS_WRONG_VOLUME;
    }

    ExFreePool(sb);

    dev->devobj->Flags &= ~DO_VERIFY_VOLUME;

    return STATUS_SUCCESS;
}

static NTSTATUS verify_volume(_In_ PDEVICE_OBJECT devobj) {
    device_extension* Vcb = devobj->DeviceExtension;
    NTSTATUS Status = STATUS_SUCCESS;
    LIST_ENTRY* le;
    uint64_t failed_devices = 0;
    bool locked = false;

    if (!(Vcb->Vpb->Flags & VPB_MOUNTED) || !hold_volume(Vcb))
        return STATUS_WRONG_VOLUME;

    if (!ExIsResourceAcquiredExclusive(&Vcb->tree_lock)) {
        ExAcquireResourceExclusiveLite(&Vcb->tree_lock, true);
        locked = true;
    }

    if (Vcb->removing) {
        if (locked) ExReleaseResourceLite(&Vcb->tree_lock);
        release_volume(Vcb);
        return STATUS_WRONG_VOLUME;
    }

    le = Vcb->devices.Flink;
    while (le != &Vcb->devices) {
        device* dev = CONTAINING_RECORD(le, device, list_entry);
        NTSTATUS Status2 = verify_device(Vcb, dev);

        if (!NT_SUCCESS(Status2)) {
            Status = Status2;
            failed_devices++;

            if (dev->devobj && Vcb->options.allow_degraded)
                change_device(Vcb, dev, NULL, NULL);
        }

        le = le->Flink;
    }

    if (locked)
        ExReleaseResourceLite(&Vcb->tree_lock);

    if (failed_devices == 0 || (Vcb->options.allow_degraded && failed_devices < Vcb->superblock.num_devices)) {
        Vcb->Vpb->RealDevice->Flags &= ~DO_VERIFY_VOLUME;
        release_volume(Vcb);

        return STATUS_SUCCESS;
    }

    // It's no longer our volume, or its disk is gone, so clean up as a dismount would. If we only mark it as
    // being removed, it refuses every open, including those of a disk driver trying to dismount it, and stays
    // mounted until a restart along with its device and driver. This happened with a WinLUKS volume whose
    // open for the dismount failed under Driver Verifier's low resources simulation (harness F17).
    if (locked) {
        volume_lost(Vcb);
        release_volume(Vcb); // this might free it
    } else {
        release_volume(Vcb);
        Vcb->removing = true; // our caller holds tree_lock, and cleans up itself
    }

    return Status;
}

_Dispatch_type_(IRP_MJ_FILE_SYSTEM_CONTROL)
_Function_class_(DRIVER_DISPATCH)
static NTSTATUS __stdcall drv_file_system_control(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp) {
    PIO_STACK_LOCATION IrpSp;
    NTSTATUS Status;
    device_extension* Vcb = DeviceObject->DeviceExtension;
    bool top_level;

    FsRtlEnterFileSystem();

    TRACE("file system control\n");

    top_level = is_top_level(Irp);

    if (Vcb && Vcb->type == VCB_TYPE_VOLUME) {
        Status = STATUS_INVALID_DEVICE_REQUEST;
        goto end;
    } else if (!Vcb || (Vcb->type != VCB_TYPE_FS && Vcb->type != VCB_TYPE_CONTROL)) {
        Status = STATUS_INVALID_PARAMETER;
        goto end;
    }

    IrpSp = IoGetCurrentIrpStackLocation( Irp );

    // Any user can open the control device. It isn't a volume, so the code below would misinterpret its
    // extension.
    if (Vcb->type == VCB_TYPE_CONTROL && IrpSp->MinorFunction != IRP_MN_MOUNT_VOLUME &&
        (IrpSp->MinorFunction == IRP_MN_VERIFY_VOLUME || IrpSp->Parameters.FileSystemControl.FsControlCode != FSCTL_INVALIDATE_VOLUMES)) {
        Status = STATUS_INVALID_DEVICE_REQUEST;
        goto end;
    }

    Status = STATUS_NOT_IMPLEMENTED;

    Irp->IoStatus.Information = 0;

    switch (IrpSp->MinorFunction) {
        case IRP_MN_MOUNT_VOLUME:
            TRACE("IRP_MN_MOUNT_VOLUME\n");

            Status = mount_vol(DeviceObject, Irp);
            break;

        case IRP_MN_KERNEL_CALL:
            TRACE("IRP_MN_KERNEL_CALL\n");

            Status = fsctl_request(DeviceObject, &Irp, IrpSp->Parameters.FileSystemControl.FsControlCode);
            break;

        case IRP_MN_USER_FS_REQUEST:
            TRACE("IRP_MN_USER_FS_REQUEST\n");

            Status = fsctl_request(DeviceObject, &Irp, IrpSp->Parameters.FileSystemControl.FsControlCode);
            break;

        case IRP_MN_VERIFY_VOLUME:
            TRACE("IRP_MN_VERIFY_VOLUME\n");

            Status = verify_volume(DeviceObject); // this might free Vcb
            break;

        default:
            break;
    }

end:
    TRACE("returning %08lx\n", Status);

    if (Irp) {
        Irp->IoStatus.Status = Status;

        IoCompleteRequest(Irp, IO_NO_INCREMENT);
    }

    if (top_level)
        IoSetTopLevelIrp(NULL);

    FsRtlExitFileSystem();

    return Status;
}

_Dispatch_type_(IRP_MJ_LOCK_CONTROL)
_Function_class_(DRIVER_DISPATCH)
static NTSTATUS __stdcall drv_lock_control(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp) {
    NTSTATUS Status;
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    device_extension* Vcb = DeviceObject->DeviceExtension;
    fcb* fcb;
    bool top_level;

    FsRtlEnterFileSystem();

    top_level = is_top_level(Irp);

    TRACE("lock control\n");

    // if we leave without calling FsRtlProcessFileLock, we have to complete the request ourselves
    if (!Vcb || Vcb->type != VCB_TYPE_FS || !file_of_handle(IrpSp->FileObject)) {
        Status = Vcb && Vcb->type == VCB_TYPE_VOLUME ? STATUS_INVALID_DEVICE_REQUEST : STATUS_INVALID_PARAMETER;

        Irp->IoStatus.Status = Status;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);

        goto exit;
    }

    fcb = IrpSp->FileObject->FsContext;

    Status = wait_for_oplock(fcb, Irp, false);
    if (!NT_SUCCESS(Status)) {
        Irp->IoStatus.Status = Status;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);

        goto exit;
    }

    Status = FsRtlProcessFileLock(&fcb->lock, Irp, NULL);

    fcb->Header.IsFastIoPossible = fast_io_possible(fcb);

exit:
    TRACE("returning %08lx\n", Status);

    if (top_level)
        IoSetTopLevelIrp(NULL);

    FsRtlExitFileSystem();

    return Status;
}

// Dismounts all volumes. If Windows is shutting down, leave the devices in place, as it sends them power
// requests after this. Without the devices it crashed (bugcheck 0xA0) when it got to volsnap's device, which
// is attached to ours.
void do_shutdown(PIRP Irp, bool unloading) {
    device_extension* Vcb;
    bus_device_extension* bde;

    if (unloading)
        uninit_power();

    shutting_down = true;
    KeSetEvent(&mountmgr_thread_event, 0, false);

    Vcb = next_volume(NULL);

    while (Vcb) {
        volume_device_extension* vde = Vcb->vde;
        PDEVICE_OBJECT devobj = vde ? vde->device : NULL;

        TRACE("shutting down Vcb %p\n", Vcb);

        if (vde)
            InterlockedIncrement(&vde->open_count);

        if (devobj)
            ObReferenceObject(devobj);

        dismount_volume(Vcb, true, Irp);
        Vcb = next_volume(Vcb);

        if (vde) {
            NTSTATUS Status;
            UNICODE_STRING mmdevpath;
            PDEVICE_OBJECT mountmgr;
            PFILE_OBJECT mountmgrfo;
            KIRQL irql;
            PVPB newvpb;

            RtlInitUnicodeString(&mmdevpath, MOUNTMGR_DEVICE_NAME);
            Status = IoGetDeviceObjectPointer(&mmdevpath, FILE_READ_ATTRIBUTES, &mountmgrfo, &mountmgr);
            if (!NT_SUCCESS(Status))
                ERR("IoGetDeviceObjectPointer returned %08lx\n", Status);
            else {
                remove_drive_letter(mountmgr, &vde->name);

                ObDereferenceObject(mountmgrfo);
            }

            vde->removing = true;

            newvpb = ExAllocatePoolWithTag(NonPagedPool, sizeof(VPB), ALLOC_TAG);
            if (!newvpb)
                ERR("out of memory\n");
            else {
                RtlZeroMemory(newvpb, sizeof(VPB));

                newvpb->Type = IO_TYPE_VPB;
                newvpb->Size = sizeof(VPB);
                newvpb->RealDevice = newvpb->DeviceObject = vde->device;
                newvpb->Flags = VPB_DIRECT_WRITES_ALLOWED;

                IoAcquireVpbSpinLock(&irql);
                vde->device->Vpb = newvpb;
                IoReleaseVpbSpinLock(irql);
            }

            // otherwise keep our reference, so that no close frees it
            if (unloading && InterlockedDecrement(&vde->open_count) == 0)
                free_vol(vde);
        }

        if (devobj)
            ObDereferenceObject(devobj);
    }

#ifdef _DEBUG
    if (comfo) {
        ObDereferenceObject(comfo);
        comdo = NULL;
        comfo = NULL;
    }
#endif

    IoUnregisterFileSystem(master_devobj);

    if (notification_entry2) {
        if (fIoUnregisterPlugPlayNotificationEx)
            fIoUnregisterPlugPlayNotificationEx(notification_entry2);
        else
            IoUnregisterPlugPlayNotification(notification_entry2);

        notification_entry2 = NULL;
    }

    if (notification_entry3) {
        if (fIoUnregisterPlugPlayNotificationEx)
            fIoUnregisterPlugPlayNotificationEx(notification_entry3);
        else
            IoUnregisterPlugPlayNotification(notification_entry3);

        notification_entry3 = NULL;
    }

    if (notification_entry) {
        if (fIoUnregisterPlugPlayNotificationEx)
            fIoUnregisterPlugPlayNotificationEx(notification_entry);
        else
            IoUnregisterPlugPlayNotification(notification_entry);

        notification_entry = NULL;
    }

    if (!unloading)
        return;

    bde = busobj->DeviceExtension;

    if (bde->attached_device)
        IoDetachDevice(bde->attached_device);

    IoDeleteDevice(busobj);
    IoDeleteDevice(master_devobj);
}

_Dispatch_type_(IRP_MJ_SHUTDOWN)
_Function_class_(DRIVER_DISPATCH)
static NTSTATUS __stdcall drv_shutdown(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp) {
    NTSTATUS Status;
    bool top_level;
    device_extension* Vcb = DeviceObject->DeviceExtension;

    FsRtlEnterFileSystem();

    TRACE("shutdown\n");

    top_level = is_top_level(Irp);

    if (Vcb && Vcb->type == VCB_TYPE_VOLUME) {
        Status = STATUS_INVALID_DEVICE_REQUEST;
        goto end;
    }

    Status = STATUS_SUCCESS;

    do_shutdown(Irp, false);

end:
    Irp->IoStatus.Status = Status;
    Irp->IoStatus.Information = 0;

    IoCompleteRequest( Irp, IO_NO_INCREMENT );

    if (top_level)
        IoSetTopLevelIrp(NULL);

    FsRtlExitFileSystem();

    return Status;
}

static bool device_still_valid(device_extension* Vcb, device* dev, uint64_t expected_generation) {
    NTSTATUS Status;
    unsigned int to_read;
    struct btrfs_super_block* sb;

    to_read = (unsigned int)(dev->devobj->SectorSize == 0 ? sizeof(struct btrfs_super_block) : sector_align(sizeof(struct btrfs_super_block), dev->devobj->SectorSize));

    sb = alloc_patiently(NonPagedPool, to_read); // if this fails the volume is lost
    if (!sb) {
        ERR("out of memory\n");
        return false;
    }

    // Disks with removable media want to be verified after sleep, which is what we're doing here.
    Status = sync_read_phys(dev->devobj, dev->fileobj, superblock_addrs[0], to_read, (PUCHAR)sb, true);
    if (!NT_SUCCESS(Status)) {
        ERR("sync_read_phys returned %08lx\n", Status);
        ExFreePool(sb);
        return false;
    }

    if (sb->magic != BTRFS_MAGIC) {
        ERR("magic not found\n");
        ExFreePool(sb);
        return false;
    }

    if (!check_superblock_checksum(sb)) {
        ExFreePool(sb);
        return false;
    }

    if (RtlCompareMemory(&sb->fsid, &Vcb->superblock.fsid, BTRFS_UUID_SIZE) != BTRFS_UUID_SIZE) {
        ERR("different UUIDs\n");
        ExFreePool(sb);
        return false;
    }

    if (sb->generation > expected_generation) {
        ERR("generation was %I64x, expected %I64x\n", sb->generation, expected_generation);
        ExFreePool(sb);
        return false;
    }

    ExFreePool(sb);

    return true;
}

typedef struct {
    device_extension* Vcb; // reference held by drv_power
    PIO_WORKITEM work_item;
} wakeup_check;

_Function_class_(IO_WORKITEM_ROUTINE)
static void __stdcall check_after_wakeup(PDEVICE_OBJECT DeviceObject, PVOID con) {
    wakeup_check* wc = con;
    device_extension* Vcb = wc->Vcb;
    LIST_ENTRY* le;

    UNUSED(DeviceObject);

    IoFreeWorkItem(wc->work_item);
    ExFreePool(wc);

    ExAcquireResourceExclusiveLite(&Vcb->tree_lock, true);

    if (Vcb->removing) {
        ExReleaseResourceLite(&Vcb->tree_lock);
        release_volume(Vcb);
        return;
    }

    le = Vcb->devices.Flink;

    // FIXME - do reads in parallel?

    while (le != &Vcb->devices) {
        device* dev = CONTAINING_RECORD(le, device, list_entry);

        if (dev->devobj) {
            if (!device_still_valid(Vcb, dev, Vcb->superblock.generation - 1)) {
                PDEVICE_OBJECT voldev = Vcb->Vpb->RealDevice;
                KIRQL irql;
                PVPB newvpb;

                WARN("forcing remount\n");

                newvpb = ExAllocatePoolWithTag(NonPagedPool, sizeof(VPB), ALLOC_TAG);
                if (!newvpb) {
                    ERR("out of memory in check_after_wakeup, going readonly rather than unmounting\n");

                    Vcb->readonly = true;
                    FsRtlNotifyVolumeEvent(Vcb->root_file, FSRTL_VOLUME_FORCED_CLOSED);

                    ExReleaseResourceLite(&Vcb->tree_lock);
                    release_volume(Vcb);
                    return;
                }

                RtlZeroMemory(newvpb, sizeof(VPB));

                newvpb->Type = IO_TYPE_VPB;
                newvpb->Size = sizeof(VPB);
                newvpb->RealDevice = voldev;
                newvpb->Flags = VPB_DIRECT_WRITES_ALLOWED;

                Vcb->removing = true;

                IoAcquireVpbSpinLock(&irql);
                voldev->Vpb = newvpb;
                IoReleaseVpbSpinLock(irql);

                leave_volume_device(Vcb);

                ExReleaseResourceLite(&Vcb->tree_lock);

                release_volume(Vcb); // frees the volume unless there are open files

                return;
            }
        }

        le = le->Flink;
    }

    ExReleaseResourceLite(&Vcb->tree_lock);

    release_volume(Vcb);
}

_Dispatch_type_(IRP_MJ_POWER)
_Function_class_(DRIVER_DISPATCH)
static NTSTATUS __stdcall drv_power(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp) {
    NTSTATUS Status;
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    device_extension* Vcb = DeviceObject->DeviceExtension;
    bool top_level;

    // no need for FsRtlEnterFileSystem, as this only ever gets called in a system thread

    top_level = is_top_level(Irp);

    Irp->IoStatus.Information = 0;

    if (Vcb && Vcb->type == VCB_TYPE_VOLUME) {
        volume_device_extension* vde = DeviceObject->DeviceExtension;

        if (IrpSp->MinorFunction == IRP_MN_QUERY_POWER && IrpSp->Parameters.Power.Type == SystemPowerState &&
            IrpSp->Parameters.Power.State.SystemState != PowerSystemWorking) {
            device_extension* Vcb2 = hold_mounted_volume(vde);

            /* If power state is about to go to sleep or hibernate, do a flush. We do this on IRP_MJ_QUERY_POWER
            * rather than IRP_MJ_SET_POWER because we know that the hard disks are still awake. */

            if (Vcb2) {
                ExAcquireResourceExclusiveLite(&Vcb2->tree_lock, true);

                if (Vcb2->need_write && !Vcb2->readonly && !Vcb2->removing) {
                    TRACE("doing protective flush on power state change\n");
                    Status = do_write(Vcb2, NULL);
                } else
                    Status = STATUS_SUCCESS;

                free_trees(Vcb2);

                if (!NT_SUCCESS(Status))
                    ERR("do_write returned %08lx\n", Status);

                ExReleaseResourceLite(&Vcb2->tree_lock);

                release_volume(Vcb2);
            }
        } else if (IrpSp->MinorFunction == IRP_MN_SET_POWER && IrpSp->Parameters.Power.Type == SystemPowerState &&
            IrpSp->Parameters.Power.State.SystemState == PowerSystemWorking) {
            device_extension* Vcb2 = hold_mounted_volume(vde); // hold a reference until check_after_wakeup is finished

            /* If waking up, make sure that the FS hasn't been changed while we've been out (e.g., by dual-boot Linux) */

            if (Vcb2) {
                wakeup_check* wc = ExAllocatePoolWithTag(NonPagedPool, sizeof(wakeup_check), ALLOC_TAG);

                if (wc) {
                    wc->Vcb = Vcb2;
                    wc->work_item = IoAllocateWorkItem(DeviceObject);

                    if (!wc->work_item) {
                        ExFreePool(wc);
                        wc = NULL;
                    }
                }

                if (!wc) {
                    ERR("out of memory\n");
                    release_volume(Vcb2);
                } else
                    IoQueueWorkItem(wc->work_item, check_after_wakeup, DelayedWorkQueue, wc);
            }
        }

        PoStartNextPowerIrp(Irp);

        if (vde->detached) { // see drv_pnp
            Status = IrpSp->MinorFunction == IRP_MN_SET_POWER ? STATUS_SUCCESS : STATUS_NO_SUCH_DEVICE; // set-power must not fail
            Irp->IoStatus.Status = Status;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            goto exit;
        }

        IoSkipCurrentIrpStackLocation(Irp);
        Status = PoCallDriver(vde->attached_device, Irp);

        goto exit;
    } else if (Vcb && Vcb->type == VCB_TYPE_FS) {
        IoSkipCurrentIrpStackLocation(Irp);

        Status = IoCallDriver(Vcb->Vpb->RealDevice, Irp);

        goto exit;
    } else if (Vcb && Vcb->type == VCB_TYPE_BUS) {
        bus_device_extension* bde = DeviceObject->DeviceExtension;

        PoStartNextPowerIrp(Irp);
        IoSkipCurrentIrpStackLocation(Irp);
        Status = PoCallDriver(bde->attached_device, Irp);

        goto exit;
    }

    if (IrpSp->MinorFunction == IRP_MN_SET_POWER || IrpSp->MinorFunction == IRP_MN_QUERY_POWER)
        Irp->IoStatus.Status = STATUS_SUCCESS;

    Status = Irp->IoStatus.Status;

    PoStartNextPowerIrp(Irp);

    IoCompleteRequest(Irp, IO_NO_INCREMENT);

exit:
    if (top_level)
        IoSetTopLevelIrp(NULL);

    return Status;
}

_Dispatch_type_(IRP_MJ_SYSTEM_CONTROL)
_Function_class_(DRIVER_DISPATCH)
static NTSTATUS __stdcall drv_system_control(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp) {
    NTSTATUS Status;
    device_extension* Vcb = DeviceObject->DeviceExtension;
    bool top_level;

    FsRtlEnterFileSystem();

    top_level = is_top_level(Irp);

    Irp->IoStatus.Information = 0;

    if (Vcb && Vcb->type == VCB_TYPE_VOLUME) {
        volume_device_extension* vde = DeviceObject->DeviceExtension;

        if (vde->detached) { // see drv_pnp
            Status = STATUS_NO_SUCH_DEVICE;
            Irp->IoStatus.Status = Status;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            goto exit;
        }

        IoSkipCurrentIrpStackLocation(Irp);

        Status = IoCallDriver(vde->attached_device, Irp);

        goto exit;
    } else if (Vcb && Vcb->type == VCB_TYPE_FS) {
        IoSkipCurrentIrpStackLocation(Irp);

        Status = IoCallDriver(Vcb->Vpb->RealDevice, Irp);

        goto exit;
    } else if (Vcb && Vcb->type == VCB_TYPE_BUS) {
        bus_device_extension* bde = DeviceObject->DeviceExtension;

        IoSkipCurrentIrpStackLocation(Irp);

        Status = IoCallDriver(bde->attached_device, Irp);

        goto exit;
    }

    Status = Irp->IoStatus.Status;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);

exit:
    if (top_level)
        IoSetTopLevelIrp(NULL);

    FsRtlExitFileSystem();

    return Status;
}

NTSTATUS check_file_name_valid(_In_ PUNICODE_STRING us, _In_ bool posix, _In_ bool stream) {
    ULONG i;

    if (us->Length < sizeof(WCHAR))
        return STATUS_OBJECT_NAME_INVALID;

    if (us->Length > 255 * sizeof(WCHAR))
        return STATUS_OBJECT_NAME_INVALID;

    for (i = 0; i < us->Length / sizeof(WCHAR); i++) {
        if (us->Buffer[i] == '/' || us->Buffer[i] == 0 ||
            (!posix && (us->Buffer[i] == '/' || us->Buffer[i] == ':')) ||
            (!posix && !stream && (us->Buffer[i] == '<' || us->Buffer[i] == '>' || us->Buffer[i] == '"' ||
            us->Buffer[i] == '|' || us->Buffer[i] == '?' || us->Buffer[i] == '*' || (us->Buffer[i] >= 1 && us->Buffer[i] <= 31))))
            return STATUS_OBJECT_NAME_INVALID;

        /* Don't allow unpaired surrogates ("WTF-16") */

        if ((us->Buffer[i] & 0xfc00) == 0xdc00 && (i == 0 || ((us->Buffer[i-1] & 0xfc00) != 0xd800)))
            return STATUS_OBJECT_NAME_INVALID;

        if ((us->Buffer[i] & 0xfc00) == 0xd800 && (i == (us->Length / sizeof(WCHAR)) - 1 || ((us->Buffer[i+1] & 0xfc00) != 0xdc00)))
            return STATUS_OBJECT_NAME_INVALID;
    }

    if (us->Buffer[0] == '.' && (us->Length == sizeof(WCHAR) || (us->Length == 2 * sizeof(WCHAR) && us->Buffer[1] == '.')))
        return STATUS_OBJECT_NAME_INVALID;

    /* The Linux driver expects filenames with a maximum length of 255 bytes - make sure
     * that our UTF-8 length won't be longer than that. */
    if (us->Length >= 85 * sizeof(WCHAR)) {
        NTSTATUS Status;
        ULONG utf8len;

        Status = utf16_to_utf8(NULL, 0, &utf8len, us->Buffer, us->Length);
        if (!NT_SUCCESS(Status))
            return Status;

        if (utf8len > 255)
            return STATUS_OBJECT_NAME_INVALID;
        else if (stream && utf8len > 250) // minus five bytes for "user."
            return STATUS_OBJECT_NAME_INVALID;
    }

    return STATUS_SUCCESS;
}

NTSTATUS chunk_lock_range(_In_ device_extension* Vcb, _In_ chunk* c, _In_ uint64_t start,
                          _In_ uint64_t length) {
    LIST_ENTRY* le;
    bool locked;
    range_lock* rl;

    rl = ExAllocateFromNPagedLookasideList(&Vcb->range_lock_lookaside);
    if (!rl) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    rl->start = start;
    rl->length = length;
    rl->thread = PsGetCurrentThread();

    while (true) {
        locked = false;

        ExAcquireResourceExclusiveLite(&c->range_locks_lock, true);

        le = c->range_locks.Flink;
        while (le != &c->range_locks) {
            range_lock* rl2 = CONTAINING_RECORD(le, range_lock, list_entry);

            if (rl2->start < start + length && rl2->start + rl2->length > start && rl2->thread != PsGetCurrentThread()) {
                locked = true;
                break;
            }

            le = le->Flink;
        }

        if (!locked) {
            InsertTailList(&c->range_locks, &rl->list_entry);

            ExReleaseResourceLite(&c->range_locks_lock);
            return STATUS_SUCCESS;
        }

        KeClearEvent(&c->range_locks_event);

        ExReleaseResourceLite(&c->range_locks_lock);

        KeWaitForSingleObject(&c->range_locks_event, UserRequest, KernelMode, false, NULL);
    }

    return STATUS_SUCCESS;
}

void chunk_unlock_range(_In_ device_extension* Vcb, _In_ chunk* c, _In_ uint64_t start, _In_ uint64_t length) {
    LIST_ENTRY* le;

    ExAcquireResourceExclusiveLite(&c->range_locks_lock, true);

    le = c->range_locks.Flink;
    while (le != &c->range_locks) {
        range_lock* rl = CONTAINING_RECORD(le, range_lock, list_entry);

        if (rl->start == start && rl->length == length) {
            RemoveEntryList(&rl->list_entry);
            ExFreeToNPagedLookasideList(&Vcb->range_lock_lookaside, rl);
            break;
        }

        le = le->Flink;
    }

    KeSetEvent(&c->range_locks_event, 0, false);

    ExReleaseResourceLite(&c->range_locks_lock);
}

void log_device_error(_In_ device_extension* Vcb, _Inout_ device* dev, _In_ int error) {
    if (error == BTRFS_DEV_STAT_WRITE_ERRS || error == BTRFS_DEV_STAT_FLUSH_ERRS)
        dev->missed_writes = true;

    dev->stats[error]++;
    dev->stats_changed = true;
    Vcb->stats_changed = true;
}

#ifdef _DEBUG
_Function_class_(KSTART_ROUTINE)
static void __stdcall serial_thread(void* context) {
    LARGE_INTEGER due_time;
    KTIMER timer;

    UNUSED(context);

    KeInitializeTimer(&timer);

    due_time.QuadPart = (uint64_t)-10000000;

    KeSetTimer(&timer, due_time, NULL);

    while (true) {
        KeWaitForSingleObject(&timer, Executive, KernelMode, false, NULL);

        init_serial(false);

        if (comdo)
            break;

        KeSetTimer(&timer, due_time, NULL);
    }

    KeCancelTimer(&timer);

    PsTerminateSystemThread(STATUS_SUCCESS);

    serial_thread_handle = NULL;
}

static void init_serial(bool first_time) {
    NTSTATUS Status;

    Status = IoGetDeviceObjectPointer(&log_device, FILE_WRITE_DATA, &comfo, &comdo);
    if (!NT_SUCCESS(Status)) {
        ERR("IoGetDeviceObjectPointer returned %08lx\n", Status);

        if (first_time) {
            OBJECT_ATTRIBUTES oa;

            InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);

            Status = PsCreateSystemThread(&serial_thread_handle, 0, &oa, NULL, NULL, serial_thread, NULL);
            if (!NT_SUCCESS(Status)) {
                ERR("PsCreateSystemThread returned %08lx\n", Status);
                return;
            }
        }
    }
}
#endif

#if defined(_X86_) || defined(_AMD64_)
static void check_cpu() {
    bool have_sse2 = false, have_sse42 = false, have_avx2 = false;
    int cpu_info[4];

    __cpuid(cpu_info, 1);
    have_sse42 = cpu_info[2] & (1 << 20);
    have_sse2 = cpu_info[3] & (1 << 26);

    __cpuidex(cpu_info, 7, 0);
    have_avx2 = cpu_info[1] & (1 << 5);

    if (have_avx2) {
        // check Windows has enabled AVX2 - Windows 10 doesn't immediately

        if (__readcr4() & (1 << 18)) {
            uint32_t xcr0;

#ifdef _MSC_VER
            xcr0 = (uint32_t)_xgetbv(0);
#else
            __asm__("xgetbv" : "=a" (xcr0) : "c" (0) : "edx");
#endif

            if ((xcr0 & 6) != 6)
                have_avx2 = false;
        } else
            have_avx2 = false;
    }

    if (have_sse42) {
        TRACE("SSE4.2 is supported\n");
#ifdef _AMD64_
        init_crc32c_parallel();
        calc_crc32c = calc_crc32c_parallel;
#else
        calc_crc32c = calc_crc32c_hw;
#endif
    } else
        TRACE("SSE4.2 not supported\n");

    if (have_sse2) {
        TRACE("SSE2 is supported\n");

        if (!have_avx2)
            do_xor = do_xor_sse2;
    } else
        TRACE("SSE2 is not supported\n");

    if (have_avx2) {
        TRACE("AVX2 is supported\n");
        do_xor = do_xor_avx2;
    } else
        TRACE("AVX2 is not supported\n");
}
#elif defined(_ARM64_)
static void check_cpu() {
    uint64_t reg = _ReadStatusReg(ARM64_ID_AA64ISAR0_EL1);

    if ((reg & 0xf0000) >> 16 == 1)
        calc_crc32c = calc_crc32c_hw;
}
#endif

#ifdef _DEBUG
static void init_logging() {
    ExAcquireResourceExclusiveLite(&log_lock, true);

    if (log_device.Length > 0)
        init_serial(true);
    else if (log_file.Length > 0) {
        NTSTATUS Status;
        OBJECT_ATTRIBUTES oa;
        IO_STATUS_BLOCK iosb;
        char* dateline;
        LARGE_INTEGER time;
        TIME_FIELDS tf;
        HANDLE writer;

        InitializeObjectAttributes(&oa, &log_file, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);

        Status = ZwCreateFile(&log_handle, FILE_WRITE_DATA, &oa, &iosb, NULL, FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ,
                              FILE_OPEN_IF, FILE_NON_DIRECTORY_FILE | FILE_WRITE_THROUGH | FILE_SYNCHRONOUS_IO_ALERT, NULL, 0);

        if (!NT_SUCCESS(Status)) {
            ERR("ZwCreateFile returned %08lx\n", Status);
            goto end;
        }

        if (iosb.Information == FILE_OPENED) { // already exists
            FILE_STANDARD_INFORMATION fsi;
            FILE_POSITION_INFORMATION fpi;

            static const char delim[] = "\n---\n";

            // move to end of file

            Status = ZwQueryInformationFile(log_handle, &iosb, &fsi, sizeof(FILE_STANDARD_INFORMATION), FileStandardInformation);

            if (!NT_SUCCESS(Status)) {
                ERR("ZwQueryInformationFile returned %08lx\n", Status);
                goto end;
            }

            fpi.CurrentByteOffset = fsi.EndOfFile;

            Status = ZwSetInformationFile(log_handle, &iosb, &fpi, sizeof(FILE_POSITION_INFORMATION), FilePositionInformation);

            if (!NT_SUCCESS(Status)) {
                ERR("ZwSetInformationFile returned %08lx\n", Status);
                goto end;
            }

            Status = ZwWriteFile(log_handle, NULL, NULL, NULL, &iosb, (void*)delim, sizeof(delim) - 1, NULL, NULL);

            if (!NT_SUCCESS(Status)) {
                ERR("ZwWriteFile returned %08lx\n", Status);
                goto end;
            }
        }

        dateline = ExAllocatePoolWithTag(PagedPool, 256, ALLOC_TAG);

        if (!dateline) {
            ERR("out of memory\n");
            goto end;
        }

        KeQuerySystemTime(&time);

        RtlTimeToTimeFields(&time, &tf);

        sprintf(dateline, "Starting logging at %04i-%02i-%02i %02i:%02i:%02i\n", tf.Year, tf.Month, tf.Day, tf.Hour, tf.Minute, tf.Second);

        Status = ZwWriteFile(log_handle, NULL, NULL, NULL, &iosb, dateline, (ULONG)strlen(dateline), NULL, NULL);

        ExFreePool(dateline);

        if (!NT_SUCCESS(Status)) {
            ERR("ZwWriteFile returned %08lx\n", Status);
            goto end;
        }

        InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);

        Status = PsCreateSystemThread(&writer, 0, &oa, NULL, NULL, log_writer, NULL);
        if (NT_SUCCESS(Status)) {
            ObReferenceObjectByHandle(writer, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, (void**)&log_writer_thread, NULL);
            ZwClose(writer);
        } else { // nothing would ever write the messages already queued
            DbgPrint("PsCreateSystemThread returned %08lx\n", Status);
            ZwClose(log_handle);
            log_handle = NULL;
        }
    }

end:
    ExReleaseResourceLite(&log_lock);
}
#endif

_Function_class_(KSTART_ROUTINE)
static void __stdcall degraded_wait_thread(_In_ void* context) {
    KTIMER timer;
    LARGE_INTEGER delay;

    UNUSED(context);

    KeInitializeTimer(&timer);

    delay.QuadPart = -30000000; // wait three seconds
    KeSetTimer(&timer, delay, NULL);
    KeWaitForSingleObject(&timer, Executive, KernelMode, false, NULL);

    TRACE("timer expired\n");

    degraded_wait = false;

    ZwClose(degraded_wait_handle);
    degraded_wait_handle = NULL;

    PsTerminateSystemThread(STATUS_SUCCESS);
}

_Function_class_(DRIVER_ADD_DEVICE)
NTSTATUS __stdcall AddDevice(PDRIVER_OBJECT DriverObject, PDEVICE_OBJECT PhysicalDeviceObject) {
    LIST_ENTRY* le;
    NTSTATUS Status;
    UNICODE_STRING volname;
    WCHAR volname_buf[BTRFS_VOLUME_NAME_CHARS];
    ULONG i;
    WCHAR* s;
    pdo_device_extension* pdode = NULL;
    PDEVICE_OBJECT voldev;
    volume_device_extension* vde;
    UNICODE_STRING arc_name_us;
    WCHAR* anp;

    static const WCHAR arc_name_prefix[] = L"\\ArcName\\btrfs(";

    WCHAR arc_name[(sizeof(arc_name_prefix) / sizeof(WCHAR)) - 1 + 37];

    TRACE("(%p, %p)\n", DriverObject, PhysicalDeviceObject);

    UNUSED(DriverObject);

    ExAcquireResourceSharedLite(&pdo_list_lock, true);

    le = pdo_list.Flink;
    while (le != &pdo_list) {
        pdo_device_extension* pdode2 = CONTAINING_RECORD(le, pdo_device_extension, list_entry);

        if (pdode2->pdo == PhysicalDeviceObject) {
            pdode = pdode2;
            break;
        }

        le = le->Flink;
    }

    if (!pdode) {
        WARN("unrecognized PDO %p\n", PhysicalDeviceObject);
        Status = STATUS_NOT_SUPPORTED;
        goto end;
    }

    ExAcquireResourceExclusiveLite(&pdode->child_lock, true);

    if (pdode->vde) { // if already done, return success
        Status = STATUS_SUCCESS;
        goto end2;
    }

    volname.Length = volname.MaximumLength = sizeof(volname_buf);
    volname.Buffer = volname_buf;

    RtlCopyMemory(volname.Buffer, BTRFS_VOLUME_PREFIX, sizeof(BTRFS_VOLUME_PREFIX) - sizeof(WCHAR));
    RtlCopyMemory(arc_name, arc_name_prefix, sizeof(arc_name_prefix) - sizeof(WCHAR));

    anp = &arc_name[(sizeof(arc_name_prefix) / sizeof(WCHAR)) - 1];
    s = &volname.Buffer[(sizeof(BTRFS_VOLUME_PREFIX) / sizeof(WCHAR)) - 1];

    for (i = 0; i < 16; i++) {
        *s = *anp = hex_digit(pdode->uuid[i] >> 4);
        s++;
        anp++;

        *s = *anp = hex_digit(pdode->uuid[i] & 0xf);
        s++;
        anp++;

        if (i == 3 || i == 5 || i == 7 || i == 9) {
            *s = *anp = '-';
            s++;
            anp++;
        }
    }

    *s = '}';
    *anp = ')';

    Status = IoCreateDevice(drvobj, sizeof(volume_device_extension), &volname, FILE_DEVICE_DISK,
                            is_windows_8 ? FILE_DEVICE_ALLOW_APPCONTAINER_TRAVERSAL : 0, false, &voldev);
    if (!NT_SUCCESS(Status)) {
        ERR("IoCreateDevice returned %08lx\n", Status);
        goto end2;
    }

    arc_name_us.Buffer = arc_name;
    arc_name_us.Length = arc_name_us.MaximumLength = sizeof(arc_name);

    Status = IoCreateSymbolicLink(&arc_name_us, &volname);
    if (!NT_SUCCESS(Status))
        WARN("IoCreateSymbolicLink returned %08lx\n", Status);

    voldev->SectorSize = PhysicalDeviceObject->SectorSize;
    voldev->Flags |= DO_DIRECT_IO;

    vde = voldev->DeviceExtension;
    vde->type = VCB_TYPE_VOLUME;
    RtlCopyMemory(vde->name_buf, volname_buf, sizeof(volname_buf));
    vde->name.Length = vde->name.MaximumLength = sizeof(volname_buf);
    vde->name.Buffer = vde->name_buf;
    vde->device = voldev;
    vde->mounted_device = NULL;
    vde->pdo = PhysicalDeviceObject;
    vde->pdode = pdode;
    vde->removing = false;
    vde->dead = false;
    vde->device_deleted = false;
    vde->detached = false;
    vde->open_count = 0;

    Status = IoRegisterDeviceInterface(PhysicalDeviceObject, &GUID_DEVINTERFACE_VOLUME, NULL, &vde->bus_name);
    if (!NT_SUCCESS(Status))
        WARN("IoRegisterDeviceInterface returned %08lx\n", Status);

    vde->attached_device = IoAttachDeviceToDeviceStack(voldev, PhysicalDeviceObject);

    pdode->vde = vde;

    if (pdode->removable)
        voldev->Characteristics |= FILE_REMOVABLE_MEDIA;

    if (RtlCompareMemory(&boot_uuid, &pdode->uuid, BTRFS_UUID_SIZE) == BTRFS_UUID_SIZE) {
        voldev->Flags |= DO_SYSTEM_BOOT_PARTITION;
        PhysicalDeviceObject->Flags |= DO_SYSTEM_BOOT_PARTITION;
    }

    voldev->Flags &= ~DO_DEVICE_INITIALIZING;

    Status = IoSetDeviceInterfaceState(&vde->bus_name, true);
    if (!NT_SUCCESS(Status))
        WARN("IoSetDeviceInterfaceState returned %08lx\n", Status);

    Status = STATUS_SUCCESS;

end2:
    ExReleaseResourceLite(&pdode->child_lock);

end:
    ExReleaseResourceLite(&pdo_list_lock);

    return Status;
}

_Function_class_(DRIVER_INITIALIZE)
NTSTATUS __stdcall DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath) {
    NTSTATUS Status;
    PDEVICE_OBJECT DeviceObject;
    UNICODE_STRING device_nameW;
    UNICODE_STRING dosdevice_nameW;
    control_device_extension* cde;
    bus_device_extension* bde;
    HANDLE regh;
    OBJECT_ATTRIBUTES oa, system_thread_attributes;
    ULONG dispos;
    RTL_OSVERSIONINFOW ver;

    ver.dwOSVersionInfoSize = sizeof(RTL_OSVERSIONINFOW);

    Status = RtlGetVersion(&ver);
    if (!NT_SUCCESS(Status)) {
        ERR("RtlGetVersion returned %08lx\n", Status);
        return Status;
    }

    is_windows_8 = ver.dwMajorVersion > 6 || (ver.dwMajorVersion == 6 && ver.dwMinorVersion >= 2);

    KeInitializeSpinLock(&fve_data_lock);

    InitializeListHead(&uid_map_list);
    InitializeListHead(&gid_map_list);

#ifdef _DEBUG
    ExInitializeResourceLite(&log_lock);
    InitializeListHead(&log_messages);
    KeInitializeSpinLock(&log_messages_lock);
    KeInitializeSemaphore(&log_messages_waiting, 0, MAXLONG);
#endif
    ExInitializeResourceLite(&mapping_lock);

    log_device.Buffer = NULL;
    log_device.Length = log_device.MaximumLength = 0;
    log_file.Buffer = NULL;
    log_file.Length = log_file.MaximumLength = 0;

    registry_path.Length = registry_path.MaximumLength = RegistryPath->Length;
    registry_path.Buffer = ExAllocatePoolWithTag(PagedPool, registry_path.Length, ALLOC_TAG);

    if (!registry_path.Buffer) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlCopyMemory(registry_path.Buffer, RegistryPath->Buffer, registry_path.Length);

    read_registry(&registry_path, false);

#ifdef _DEBUG
    if (debug_log_level > 0)
        init_logging();

    log_started = true;
#endif

    TRACE("DriverEntry\n");

#if defined(_X86_) || defined(_AMD64_) || defined(_ARM64_)
    check_cpu();
#endif

    if (ver.dwMajorVersion > 6 || (ver.dwMajorVersion == 6 && ver.dwMinorVersion >= 2)) { // Windows 8 or above
        UNICODE_STRING name;
        tPsIsDiskCountersEnabled fPsIsDiskCountersEnabled;

        RtlInitUnicodeString(&name, L"PsIsDiskCountersEnabled");
        fPsIsDiskCountersEnabled = (tPsIsDiskCountersEnabled)MmGetSystemRoutineAddress(&name);

        if (fPsIsDiskCountersEnabled) {
            diskacc = fPsIsDiskCountersEnabled();

            RtlInitUnicodeString(&name, L"PsUpdateDiskCounters");
            fPsUpdateDiskCounters = (tPsUpdateDiskCounters)MmGetSystemRoutineAddress(&name);

            if (!fPsUpdateDiskCounters)
                diskacc = false;

            RtlInitUnicodeString(&name, L"FsRtlUpdateDiskCounters");
            fFsRtlUpdateDiskCounters = (tFsRtlUpdateDiskCounters)MmGetSystemRoutineAddress(&name);
        }

        RtlInitUnicodeString(&name, L"CcCopyReadEx");
        fCcCopyReadEx = (tCcCopyReadEx)MmGetSystemRoutineAddress(&name);

        RtlInitUnicodeString(&name, L"CcCopyWriteEx");
        fCcCopyWriteEx = (tCcCopyWriteEx)MmGetSystemRoutineAddress(&name);

        RtlInitUnicodeString(&name, L"CcSetAdditionalCacheAttributesEx");
        fCcSetAdditionalCacheAttributesEx = (tCcSetAdditionalCacheAttributesEx)MmGetSystemRoutineAddress(&name);

        RtlInitUnicodeString(&name, L"FsRtlCheckLockForOplockRequest");
        fFsRtlCheckLockForOplockRequest = (tFsRtlCheckLockForOplockRequest)MmGetSystemRoutineAddress(&name);
    } else {
        fPsUpdateDiskCounters = NULL;
        fCcCopyReadEx = NULL;
        fCcCopyWriteEx = NULL;
        fCcSetAdditionalCacheAttributesEx = NULL;
        fFsRtlUpdateDiskCounters = NULL;
        fFsRtlCheckLockForOplockRequest = NULL;
    }

    if (ver.dwMajorVersion > 6 || (ver.dwMajorVersion == 6 && ver.dwMinorVersion >= 1)) { // Windows 7 or above
        UNICODE_STRING name;

        RtlInitUnicodeString(&name, L"CcGetFileObjectFromSectionPtrsRef");
        fCcGetFileObjectFromSectionPtrsRef = (tCcGetFileObjectFromSectionPtrsRef)MmGetSystemRoutineAddress(&name);

        RtlInitUnicodeString(&name, L"ObDereferenceObjectDeferDelete");
        fObDereferenceObjectDeferDelete = (tObDereferenceObjectDeferDelete)MmGetSystemRoutineAddress(&name);

        RtlInitUnicodeString(&name, L"IoUnregisterPlugPlayNotificationEx");
        fIoUnregisterPlugPlayNotificationEx = (tIoUnregisterPlugPlayNotificationEx)MmGetSystemRoutineAddress(&name);

        RtlInitUnicodeString(&name, L"FsRtlAreThereCurrentOrInProgressFileLocks");
        fFsRtlAreThereCurrentOrInProgressFileLocks = (tFsRtlAreThereCurrentOrInProgressFileLocks)MmGetSystemRoutineAddress(&name);

        RtlInitUnicodeString(&name, L"FsRtlCurrentOplockH");
        fFsRtlCurrentOplockH = (tFsRtlCurrentOplockH)MmGetSystemRoutineAddress(&name);

        RtlInitUnicodeString(&name, L"FsRtlOplockBreakH");
        fFsRtlOplockBreakH = (tFsRtlOplockBreakH)MmGetSystemRoutineAddress(&name);
    } else {
        fIoUnregisterPlugPlayNotificationEx = NULL;
        fFsRtlAreThereCurrentOrInProgressFileLocks = NULL;
        fFsRtlCurrentOplockH = NULL;
        fFsRtlOplockBreakH = NULL;
    }

    if (ver.dwMajorVersion >= 6) { // Windows Vista or above
        UNICODE_STRING name;

        RtlInitUnicodeString(&name, L"FsRtlCancellableWaitForSingleObject");
        fFsRtlCancellableWaitForSingleObject = (tFsRtlCancellableWaitForSingleObject)MmGetSystemRoutineAddress(&name);

        RtlInitUnicodeString(&name, L"FsRtlGetEcpListFromIrp");
        fFsRtlGetEcpListFromIrp = (tFsRtlGetEcpListFromIrp)MmGetSystemRoutineAddress(&name);

        RtlInitUnicodeString(&name, L"FsRtlGetNextExtraCreateParameter");
        fFsRtlGetNextExtraCreateParameter = (tFsRtlGetNextExtraCreateParameter)MmGetSystemRoutineAddress(&name);

        RtlInitUnicodeString(&name, L"FsRtlValidateReparsePointBuffer");
        fFsRtlValidateReparsePointBuffer = (tFsRtlValidateReparsePointBuffer)MmGetSystemRoutineAddress(&name);
    } else {
        fFsRtlGetEcpListFromIrp = NULL;
        fFsRtlCancellableWaitForSingleObject = NULL;
        fFsRtlGetNextExtraCreateParameter = NULL;
        fFsRtlValidateReparsePointBuffer = compat_FsRtlValidateReparsePointBuffer;
    }

    drvobj = DriverObject;

    DriverObject->DriverUnload = DriverUnload;

    DriverObject->DriverExtension->AddDevice = AddDevice;

    DriverObject->MajorFunction[IRP_MJ_CREATE]                   = drv_create;
    DriverObject->MajorFunction[IRP_MJ_CLOSE]                    = drv_close;
    DriverObject->MajorFunction[IRP_MJ_READ]                     = drv_read;
    DriverObject->MajorFunction[IRP_MJ_WRITE]                    = drv_write;
    DriverObject->MajorFunction[IRP_MJ_QUERY_INFORMATION]        = drv_query_information;
    DriverObject->MajorFunction[IRP_MJ_SET_INFORMATION]          = drv_set_information;
    DriverObject->MajorFunction[IRP_MJ_QUERY_EA]                 = drv_query_ea;
    DriverObject->MajorFunction[IRP_MJ_SET_EA]                   = drv_set_ea;
    DriverObject->MajorFunction[IRP_MJ_FLUSH_BUFFERS]            = drv_flush_buffers;
    DriverObject->MajorFunction[IRP_MJ_QUERY_VOLUME_INFORMATION] = drv_query_volume_information;
    DriverObject->MajorFunction[IRP_MJ_SET_VOLUME_INFORMATION]   = drv_set_volume_information;
    DriverObject->MajorFunction[IRP_MJ_DIRECTORY_CONTROL]        = drv_directory_control;
    DriverObject->MajorFunction[IRP_MJ_FILE_SYSTEM_CONTROL]      = drv_file_system_control;
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL]           = drv_device_control;
    DriverObject->MajorFunction[IRP_MJ_SHUTDOWN]                 = drv_shutdown;
    DriverObject->MajorFunction[IRP_MJ_LOCK_CONTROL]             = drv_lock_control;
    DriverObject->MajorFunction[IRP_MJ_CLEANUP]                  = drv_cleanup;
    DriverObject->MajorFunction[IRP_MJ_QUERY_SECURITY]           = drv_query_security;
    DriverObject->MajorFunction[IRP_MJ_SET_SECURITY]             = drv_set_security;
    DriverObject->MajorFunction[IRP_MJ_POWER]                    = drv_power;
    DriverObject->MajorFunction[IRP_MJ_SYSTEM_CONTROL]           = drv_system_control;
    DriverObject->MajorFunction[IRP_MJ_PNP]                      = drv_pnp;

    init_fast_io_dispatch(&DriverObject->FastIoDispatch);

    Status = register_section_callback(DriverObject);
    if (!NT_SUCCESS(Status)) {
        ERR("FsRtlRegisterFileSystemFilterCallbacks returned %08lx\n", Status);
        return Status;
    }

    device_nameW.Buffer = (WCHAR*)device_name;
    device_nameW.Length = device_nameW.MaximumLength = sizeof(device_name) - sizeof(WCHAR);
    dosdevice_nameW.Buffer = (WCHAR*)dosdevice_name;
    dosdevice_nameW.Length = dosdevice_nameW.MaximumLength = sizeof(dosdevice_name) - sizeof(WCHAR);

    Status = IoCreateDevice(DriverObject, sizeof(control_device_extension), &device_nameW, FILE_DEVICE_DISK_FILE_SYSTEM,
                            FILE_DEVICE_SECURE_OPEN, false, &DeviceObject);
    if (!NT_SUCCESS(Status)) {
        ERR("IoCreateDevice returned %08lx\n", Status);
        return Status;
    }

    master_devobj = DeviceObject;
    cde = (control_device_extension*)master_devobj->DeviceExtension;

    RtlZeroMemory(cde, sizeof(control_device_extension));

    cde->type = VCB_TYPE_CONTROL;

    DeviceObject->Flags &= ~DO_DEVICE_INITIALIZING;

    Status = IoCreateSymbolicLink(&dosdevice_nameW, &device_nameW);
    if (!NT_SUCCESS(Status)) {
        ERR("IoCreateSymbolicLink returned %08lx\n", Status);
        return Status;
    }

    init_cache();

    InitializeListHead(&VcbList);
    KeInitializeSpinLock(&VcbList_lock);
    ExInitializeResourceLite(&pdo_list_lock);

    InitializeListHead(&pdo_list);

    InitializeObjectAttributes(&oa, RegistryPath, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    Status = ZwCreateKey(&regh, KEY_QUERY_VALUE | KEY_ENUMERATE_SUB_KEYS | KEY_NOTIFY, &oa, 0, NULL, REG_OPTION_NON_VOLATILE, &dispos);
    if (!NT_SUCCESS(Status)) {
        ERR("ZwCreateKey returned %08lx\n", Status);
        return Status;
    }

    watch_registry(regh);

    Status = IoCreateDevice(DriverObject, sizeof(bus_device_extension), NULL, FILE_DEVICE_UNKNOWN,
                            FILE_DEVICE_SECURE_OPEN, false, &busobj);
    if (!NT_SUCCESS(Status)) {
        ERR("IoCreateDevice returned %08lx\n", Status);
        return Status;
    }

    bde = (bus_device_extension*)busobj->DeviceExtension;

    RtlZeroMemory(bde, sizeof(bus_device_extension));

    bde->type = VCB_TYPE_BUS;

    Status = IoReportDetectedDevice(drvobj, InterfaceTypeUndefined, 0xFFFFFFFF, 0xFFFFFFFF,
                                    NULL, NULL, 0, &bde->buspdo);
    if (!NT_SUCCESS(Status)) {
        ERR("IoReportDetectedDevice returned %08lx\n", Status);
        return Status;
    }

    Status = IoRegisterDeviceInterface(bde->buspdo, &BtrfsBusInterface, NULL, &bde->bus_name);
    if (!NT_SUCCESS(Status))
        WARN("IoRegisterDeviceInterface returned %08lx\n", Status);

    bde->attached_device = IoAttachDeviceToDeviceStack(busobj, bde->buspdo);

    busobj->Flags &= ~DO_DEVICE_INITIALIZING;

    Status = IoSetDeviceInterfaceState(&bde->bus_name, true);
    if (!NT_SUCCESS(Status))
        WARN("IoSetDeviceInterfaceState returned %08lx\n", Status);

    IoInvalidateDeviceRelations(bde->buspdo, BusRelations);

    InitializeObjectAttributes(&system_thread_attributes, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);

    Status = PsCreateSystemThread(&degraded_wait_handle, 0, &system_thread_attributes, NULL, NULL, degraded_wait_thread, NULL);
    if (!NT_SUCCESS(Status))
        WARN("PsCreateSystemThread returned %08lx\n", Status);

    ExInitializeResourceLite(&boot_lock);

    Status = IoRegisterPlugPlayNotification(EventCategoryDeviceInterfaceChange, PNPNOTIFY_DEVICE_INTERFACE_INCLUDE_EXISTING_INTERFACES,
                                            (PVOID)&GUID_DEVINTERFACE_VOLUME, DriverObject, volume_notification, NULL, &notification_entry2);
    if (!NT_SUCCESS(Status))
        ERR("IoRegisterPlugPlayNotification returned %08lx\n", Status);

    Status = IoRegisterPlugPlayNotification(EventCategoryDeviceInterfaceChange, PNPNOTIFY_DEVICE_INTERFACE_INCLUDE_EXISTING_INTERFACES,
                                            (PVOID)&GUID_DEVINTERFACE_HIDDEN_VOLUME, DriverObject, volume_notification, NULL, &notification_entry3);
    if (!NT_SUCCESS(Status))
        ERR("IoRegisterPlugPlayNotification returned %08lx\n", Status);

    Status = IoRegisterPlugPlayNotification(EventCategoryDeviceInterfaceChange, PNPNOTIFY_DEVICE_INTERFACE_INCLUDE_EXISTING_INTERFACES,
                                            (PVOID)&GUID_DEVINTERFACE_DISK, DriverObject, pnp_notification, DriverObject, &notification_entry);
    if (!NT_SUCCESS(Status))
        ERR("IoRegisterPlugPlayNotification returned %08lx\n", Status);

    finished_probing = true;

    KeInitializeEvent(&mountmgr_thread_event, NotificationEvent, false);

    Status = PsCreateSystemThread(&mountmgr_thread_handle, 0, &system_thread_attributes, NULL, NULL, mountmgr_thread, NULL);
    if (!NT_SUCCESS(Status))
        WARN("PsCreateSystemThread returned %08lx\n", Status);

    Status = init_power();
    if (!NT_SUCCESS(Status))
        ERR("init_power returned %08lx\n", Status);

    IoRegisterFileSystem(DeviceObject);

    check_system_root();

    return STATUS_SUCCESS;
}
