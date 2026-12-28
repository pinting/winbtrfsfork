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

extern ERESOURCE pdo_list_lock;
extern LIST_ENTRY pdo_list;

_Function_class_(IO_COMPLETION_ROUTINE)
static NTSTATUS __stdcall pass_down_completion(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID conptr) {
    UNUSED(DeviceObject);
    UNUSED(Irp);

    KeSetEvent((PKEVENT)conptr, 0, false);

    return STATUS_MORE_PROCESSING_REQUIRED;
}

/* A volume mounted directly on a PnP device (a USB disk's partition: no volume device of ours) gets the
 * device's removal IRPs: the device's stack is below the file system, and the IRPs go on to it. (A
 * volume on a volume device of ours vetoes its removal: it goes when its disks do, see pnp_removal.) */
static PDEVICE_OBJECT direct_mount_target(device_extension* Vcb) {
    if (!IsListEmpty(&Vcb->devices)) {
        device* dev = CONTAINING_RECORD(Vcb->devices.Flink, device, list_entry);

        if (dev->devobj)
            return dev->devobj; // the top of the device's stack when it was mounted
    }

    return Vcb->Vpb->RealDevice;
}

static NTSTATUS pass_down_and_wait(device_extension* Vcb, PIRP Irp) {
    KEVENT event;
    NTSTATUS Status;

    KeInitializeEvent(&event, NotificationEvent, false);

    IoCopyCurrentIrpStackLocationToNext(Irp);
    IoSetCompletionRoutine(Irp, pass_down_completion, &event, true, true, true);

    Status = IoCallDriver(direct_mount_target(Vcb), Irp);
    if (Status == STATUS_PENDING)
        KeWaitForSingleObject(&event, Executive, KernelMode, false, NULL);

    return Irp->IoStatus.Status;
}

static void unlock_for_removal(device_extension* Vcb) {
    if (Vcb->locked_for_removal) {
        Vcb->locked_for_removal = false;
        do_unlock_volume(Vcb);
    }
}

/* "Safely remove": the volume must be idle, and it stays locked against new opens, flushed, until the
 * device is removed (pnp_remove_device dismounts it) or the removal is cancelled. */
static NTSTATUS query_remove_direct_mount(device_extension* Vcb, PIRP Irp) {
    NTSTATUS Status = STATUS_SUCCESS;
    KIRQL irql;

    if (Vcb->scrub.thread || Vcb->balance.thread)
        return STATUS_DEVICE_BUSY;

    IoAcquireVpbSpinLock(&irql);

    if (Vcb->Vpb->Flags & VPB_LOCKED || Vcb->locked)
        Status = STATUS_ACCESS_DENIED; // locked by somebody else
    else {
        Vcb->Vpb->Flags |= VPB_LOCKED;
        Vcb->locked = true;
        Vcb->locked_fileobj = NULL;
        Vcb->lock_paused_balance = false;
        Vcb->locked_for_removal = true;
    }

    IoReleaseVpbSpinLock(irql);

    if (!NT_SUCCESS(Status))
        return Status;

    ExAcquireResourceExclusiveLite(&Vcb->fileref_lock, true);

    if (has_open_files(Vcb))
        Status = STATUS_ACCESS_DENIED;

    ExReleaseResourceLite(&Vcb->fileref_lock);

    if (NT_SUCCESS(Status)) {
        ExAcquireResourceExclusiveLite(&Vcb->tree_lock, true);

        flush_fcb_caches(Vcb);

        if (Vcb->need_write && !Vcb->readonly) {
            Status = do_write(Vcb, Irp);
            if (!NT_SUCCESS(Status))
                ERR("do_write returned %08lx\n", Status);
        }

        free_trees(Vcb);

        ExReleaseResourceLite(&Vcb->tree_lock);
    }

    if (NT_SUCCESS(Status)) {
        finish_mapped_orphans(Vcb);
        Status = pass_down_and_wait(Vcb, Irp);
    }

    if (!NT_SUCCESS(Status))
        unlock_for_removal(Vcb);

    return Status;
}

NTSTATUS pnp_query_remove_device(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
    device_extension* Vcb = DeviceObject->DeviceExtension;
    NTSTATUS Status;

    if (Vcb->direct_mount && !Vcb->vde && Irp)
        return query_remove_direct_mount(Vcb, Irp);

    // We might be going away imminently - do a flush so we're not caught out

    ExAcquireResourceExclusiveLite(&Vcb->tree_lock, true);

    if (has_open_files(Vcb)) {
        ExReleaseResourceLite(&Vcb->tree_lock);
        return STATUS_ACCESS_DENIED;
    }

    if (Vcb->need_write && !Vcb->readonly) {
        Status = do_write(Vcb, Irp);

        free_trees(Vcb);

        if (!NT_SUCCESS(Status)) {
            ERR("do_write returned %08lx\n", Status);
            ExReleaseResourceLite(&Vcb->tree_lock);
            return Status;
        }
    }

    ExReleaseResourceLite(&Vcb->tree_lock);

    return STATUS_UNSUCCESSFUL;
}

static NTSTATUS pnp_remove_device(PDEVICE_OBJECT DeviceObject) {
    device_extension* Vcb = DeviceObject->DeviceExtension;
    NTSTATUS Status;

    if (DeviceObject->Vpb && DeviceObject->Vpb->Flags & VPB_MOUNTED) {
        Status = FsRtlNotifyVolumeEvent(Vcb->root_file, FSRTL_VOLUME_DISMOUNT);
        if (!NT_SUCCESS(Status)) {
            WARN("FsRtlNotifyVolumeEvent returned %08lx\n", Status);
        }

        ExAcquireResourceExclusiveLite(&Vcb->tree_lock, true);

        leave_volume_device(Vcb);

        // our own count, so that no close can free the volume before we're done with it
        InterlockedIncrement(&Vcb->open_files);
        Vcb->removing = true;
        ExReleaseResourceLite(&Vcb->tree_lock);

        purge_fcb_caches(Vcb);

        release_volume(Vcb);
    }

    return STATUS_SUCCESS;
}

NTSTATUS pnp_surprise_removal(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
    device_extension* Vcb = DeviceObject->DeviceExtension;

    TRACE("(%p, %p)\n", DeviceObject, Irp);

    UNUSED(Irp);

    if (DeviceObject->Vpb && DeviceObject->Vpb->Flags & VPB_MOUNTED) {
        ExAcquireResourceExclusiveLite(&Vcb->tree_lock, true);

        leave_volume_device(Vcb);

        // our own count, so that no close can free the volume before we're done with it
        InterlockedIncrement(&Vcb->open_files);
        Vcb->removing = true;

        ExReleaseResourceLite(&Vcb->tree_lock);

        purge_fcb_caches(Vcb);

        release_volume(Vcb);
    }

    return STATUS_SUCCESS;
}

static NTSTATUS bus_query_capabilities(PIRP Irp) {
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    PDEVICE_CAPABILITIES dc = IrpSp->Parameters.DeviceCapabilities.Capabilities;

    dc->UniqueID = true;
    dc->SilentInstall = true;

    return STATUS_SUCCESS;
}

static NTSTATUS bus_query_device_relations(PIRP Irp) {
    NTSTATUS Status;
    ULONG num_children;
    LIST_ENTRY* le;
    ULONG drsize, i;
    DEVICE_RELATIONS* dr;

    ExAcquireResourceSharedLite(&pdo_list_lock, true);

    num_children = 0;

    le = pdo_list.Flink;
    while (le != &pdo_list) {
        pdo_device_extension* pdode = CONTAINING_RECORD(le, pdo_device_extension, list_entry);

        if (!pdode->dont_report)
            num_children++;

        le = le->Flink;
    }

    drsize = offsetof(DEVICE_RELATIONS, Objects[0]) + (num_children * sizeof(PDEVICE_OBJECT));
    dr = ExAllocatePoolWithTag(PagedPool, drsize, ALLOC_TAG);

    if (!dr) {
        ERR("out of memory\n");
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto end;
    }

    dr->Count = num_children;

    i = 0;
    le = pdo_list.Flink;
    while (le != &pdo_list) {
        pdo_device_extension* pdode = CONTAINING_RECORD(le, pdo_device_extension, list_entry);

        if (!pdode->dont_report) {
            ObReferenceObject(pdode->pdo);
            dr->Objects[i] = pdode->pdo;
            pdode->reported = true;
            i++;
        }

        le = le->Flink;
    }

    Irp->IoStatus.Information = (ULONG_PTR)dr;

    Status = STATUS_SUCCESS;

end:
    ExReleaseResourceLite(&pdo_list_lock);

    return Status;
}

static NTSTATUS bus_query_hardware_ids(PIRP Irp) {
    WCHAR* out;

    static const WCHAR ids[] = L"ROOT\\btrfs\0";

    out = ExAllocatePoolWithTag(PagedPool, sizeof(ids), ALLOC_TAG);
    if (!out) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlCopyMemory(out, ids, sizeof(ids));

    Irp->IoStatus.Information = (ULONG_PTR)out;

    return STATUS_SUCCESS;
}

static NTSTATUS bus_pnp(bus_device_extension* bde, PIRP Irp) {
    NTSTATUS Status = Irp->IoStatus.Status;
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    bool handled = false;

    switch (IrpSp->MinorFunction) {
        case IRP_MN_START_DEVICE:
        case IRP_MN_CANCEL_REMOVE_DEVICE:
        case IRP_MN_SURPRISE_REMOVAL:
        case IRP_MN_REMOVE_DEVICE:
            Status = STATUS_SUCCESS;
            handled = true;
            break;

        case IRP_MN_QUERY_REMOVE_DEVICE:
            Status = STATUS_UNSUCCESSFUL;
            handled = true;
            break;

        case IRP_MN_QUERY_CAPABILITIES:
            Status = bus_query_capabilities(Irp);
            handled = true;
            break;

        case IRP_MN_QUERY_DEVICE_RELATIONS:
            if (IrpSp->Parameters.QueryDeviceRelations.Type != BusRelations || no_pnp)
                break;

            Status = bus_query_device_relations(Irp);
            handled = true;
            break;

        case IRP_MN_QUERY_ID:
            if (IrpSp->Parameters.QueryId.IdType != BusQueryHardwareIDs)
                break;

            Status = bus_query_hardware_ids(Irp);
            handled = true;
            break;
    }

    if (!NT_SUCCESS(Status) && handled) {
        Irp->IoStatus.Status = Status;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);

        return Status;
    }

    Irp->IoStatus.Status = Status;

    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(bde->attached_device, Irp);
}

static NTSTATUS pdo_query_device_id(pdo_device_extension* pdode, PIRP Irp) {
    WCHAR name[100], *noff, *out;
    int i;

    static const WCHAR pref[] = L"Btrfs\\";

    RtlCopyMemory(name, pref, sizeof(pref) - sizeof(WCHAR));

    noff = &name[(sizeof(pref) / sizeof(WCHAR)) - 1];
    for (i = 0; i < 16; i++) {
        *noff = hex_digit(pdode->uuid[i] >> 4); noff++;
        *noff = hex_digit(pdode->uuid[i] & 0xf); noff++;

        if (i == 3 || i == 5 || i == 7 || i == 9) {
            *noff = '-';
            noff++;
        }
    }
    *noff = 0;

    out = ExAllocatePoolWithTag(PagedPool, (wcslen(name) + 1) * sizeof(WCHAR), ALLOC_TAG);
    if (!out) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlCopyMemory(out, name, (wcslen(name) + 1) * sizeof(WCHAR));

    Irp->IoStatus.Information = (ULONG_PTR)out;

    return STATUS_SUCCESS;
}

static NTSTATUS pdo_query_hardware_ids(PIRP Irp) {
    WCHAR* out;

    static const WCHAR ids[] = L"BtrfsVolume\0";

    out = ExAllocatePoolWithTag(PagedPool, sizeof(ids), ALLOC_TAG);
    if (!out) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlCopyMemory(out, ids, sizeof(ids));

    Irp->IoStatus.Information = (ULONG_PTR)out;

    return STATUS_SUCCESS;
}

static NTSTATUS pdo_query_id(pdo_device_extension* pdode, PIRP Irp) {
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);

    switch (IrpSp->Parameters.QueryId.IdType) {
        case BusQueryDeviceID:
            TRACE("BusQueryDeviceID\n");
            return pdo_query_device_id(pdode, Irp);

        case BusQueryHardwareIDs:
            TRACE("BusQueryHardwareIDs\n");
            return pdo_query_hardware_ids(Irp);

        default:
            break;
    }

    return Irp->IoStatus.Status;
}

typedef struct {
    IO_STATUS_BLOCK iosb;
    KEVENT Event;
    NTSTATUS Status;
} device_usage_context;

_Function_class_(IO_COMPLETION_ROUTINE)
static NTSTATUS __stdcall device_usage_completion(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID conptr) {
    device_usage_context* context = conptr;

    UNUSED(DeviceObject);

    context->Status = Irp->IoStatus.Status;

    KeSetEvent(&context->Event, 0, false);

    return STATUS_MORE_PROCESSING_REQUIRED;
}

static NTSTATUS pdo_device_usage_notification(pdo_device_extension* pdode, PIRP Irp) {
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    LIST_ENTRY* le;

    TRACE("(%p, %p)\n", pdode, Irp);

    ExAcquireResourceSharedLite(&pdode->child_lock, true);

    le = pdode->children.Flink;

    while (le != &pdode->children) {
        volume_child* vc = CONTAINING_RECORD(le, volume_child, list_entry);

        if (vc->devobj) {
            PIRP Irp2;
            PIO_STACK_LOCATION IrpSp2;
            device_usage_context context;

            Irp2 = IoAllocateIrp(vc->devobj->StackSize, false);
            if (!Irp2) {
                ERR("out of memory\n");
                ExReleaseResourceLite(&pdode->child_lock);
                return STATUS_INSUFFICIENT_RESOURCES;
            }

            IrpSp2 = IoGetNextIrpStackLocation(Irp2);
            IrpSp2->MajorFunction = IRP_MJ_PNP;
            IrpSp2->MinorFunction = IRP_MN_DEVICE_USAGE_NOTIFICATION;
            IrpSp2->Parameters.UsageNotification = IrpSp->Parameters.UsageNotification;
            IrpSp2->FileObject = vc->fileobj;

            context.iosb.Status = STATUS_SUCCESS;
            Irp2->UserIosb = &context.iosb;

            KeInitializeEvent(&context.Event, NotificationEvent, false);
            Irp2->UserEvent = &context.Event;

            IoSetCompletionRoutine(Irp2, device_usage_completion, &context, true, true, true);

            context.Status = IoCallDriver(vc->devobj, Irp2);

            if (context.Status == STATUS_PENDING)
                KeWaitForSingleObject(&context.Event, Executive, KernelMode, false, NULL);

            if (!NT_SUCCESS(context.Status)) {
                ERR("IoCallDriver returned %08lx\n", context.Status);
                ExReleaseResourceLite(&pdode->child_lock);
                return context.Status;
            }
        }

        le = le->Flink;
    }

    ExReleaseResourceLite(&pdode->child_lock);

    return STATUS_SUCCESS;
}

static NTSTATUS pdo_query_device_relations(PDEVICE_OBJECT pdo, PIRP Irp) {
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    PDEVICE_RELATIONS device_relations;

    if (IrpSp->Parameters.QueryDeviceRelations.Type != TargetDeviceRelation)
        return Irp->IoStatus.Status;

    device_relations = ExAllocatePoolWithTag(PagedPool, sizeof(DEVICE_RELATIONS), ALLOC_TAG);
    if (!device_relations) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    device_relations->Count = 1;
    device_relations->Objects[0] = pdo;

    ObReferenceObject(pdo);

    Irp->IoStatus.Information = (ULONG_PTR)device_relations;

    return STATUS_SUCCESS;
}

static NTSTATUS pdo_pnp(PDEVICE_OBJECT pdo, PIRP Irp) {
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    pdo_device_extension* pdode = pdo->DeviceExtension;

    switch (IrpSp->MinorFunction) {
        case IRP_MN_QUERY_ID:
            return pdo_query_id(pdode, Irp);

        case IRP_MN_REMOVE_DEVICE:
            if (pdode->gone) { // see remove_child_of_bare_pdo: nothing else frees it
                ExDeleteResourceLite(&pdode->child_lock);
                IoDeleteDevice(pdo);
            }
            return STATUS_SUCCESS;

        case IRP_MN_START_DEVICE:
        case IRP_MN_CANCEL_REMOVE_DEVICE:
        case IRP_MN_SURPRISE_REMOVAL:
            return STATUS_SUCCESS;

        case IRP_MN_QUERY_REMOVE_DEVICE:
            return STATUS_UNSUCCESSFUL;

        case IRP_MN_DEVICE_USAGE_NOTIFICATION:
            return pdo_device_usage_notification(pdode, Irp);

        case IRP_MN_QUERY_DEVICE_RELATIONS:
            return pdo_query_device_relations(pdo, Irp);
    }

    return Irp->IoStatus.Status;
}

static NTSTATUS pnp_device_usage_notification(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    device_extension* Vcb = DeviceObject->DeviceExtension;

    if (IrpSp->Parameters.UsageNotification.InPath) {
        switch (IrpSp->Parameters.UsageNotification.Type) {
            case DeviceUsageTypePaging:
            case DeviceUsageTypeHibernation:
            case DeviceUsageTypeDumpFile:
                IoAdjustPagingPathCount(&Vcb->page_file_count, IrpSp->Parameters.UsageNotification.InPath);
                break;

            default:
                break;
        }
    }

    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(Vcb->Vpb->RealDevice, Irp);
}

/* Which device is a file of ours on? Windows asks this for a program that wants to hear of the device's removal
 * (RegisterDeviceNotification with a handle, as Explorer does for each folder it shows). A volume mounted on our own
 * volume device would name that device's PDO, which isn't part of any disk: the program never heard that the disk
 * was to be removed, kept its handles, and "Safely remove" was refused for them. So it's the device that the
 * volume is stored on; of several, the first.
 * Returns false if there's no such answer. */
static bool query_target_device(device_extension* Vcb, PIRP Irp) {
    PIO_STACK_LOCATION IrpSp;
    PFILE_OBJECT fileobj = NULL;
    PDEVICE_OBJECT devobj;
    PIRP Irp2;
    KEVENT event;
    IO_STATUS_BLOCK iosb;
    NTSTATUS Status;

    ExAcquireResourceSharedLite(&Vcb->tree_lock, true);

    if (!Vcb->removing) {
        for (LIST_ENTRY* le = Vcb->devices.Flink; le != &Vcb->devices; le = le->Flink) {
            device* dev = CONTAINING_RECORD(le, device, list_entry);

            if (dev->devobj && dev->fileobj) {
                fileobj = dev->fileobj;
                ObReferenceObject(fileobj);
                break;
            }
        }
    }

    ExReleaseResourceLite(&Vcb->tree_lock);

    if (!fileobj)
        return false;

    devobj = IoGetRelatedDeviceObject(fileobj);

    KeInitializeEvent(&event, NotificationEvent, false);

    Irp2 = IoBuildSynchronousFsdRequest(IRP_MJ_PNP, devobj, NULL, 0, NULL, &event, &iosb);
    if (!Irp2) {
        ObDereferenceObject(fileobj);
        return false;
    }

    Irp2->IoStatus.Status = STATUS_NOT_SUPPORTED;
    Irp2->IoStatus.Information = 0;

    IrpSp = IoGetNextIrpStackLocation(Irp2);
    IrpSp->MinorFunction = IRP_MN_QUERY_DEVICE_RELATIONS;
    IrpSp->Parameters.QueryDeviceRelations.Type = TargetDeviceRelation;
    IrpSp->FileObject = fileobj;

    Status = IoCallDriver(devobj, Irp2);

    if (Status == STATUS_PENDING) {
        KeWaitForSingleObject(&event, Executive, KernelMode, false, NULL);
        Status = iosb.Status;
    }

    ObDereferenceObject(fileobj);

    if (!NT_SUCCESS(Status) || iosb.Information == 0)
        return false;

    Irp->IoStatus.Information = iosb.Information; // the list, and its reference to the PDO, are the caller's

    return true;
}

_Dispatch_type_(IRP_MJ_PNP)
_Function_class_(DRIVER_DISPATCH)
NTSTATUS __stdcall drv_pnp(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    device_extension* Vcb = DeviceObject->DeviceExtension;
    NTSTATUS Status;
    bool top_level;

    FsRtlEnterFileSystem();

    top_level = is_top_level(Irp);

    if (Vcb && Vcb->type == VCB_TYPE_BUS) {
        Status = bus_pnp(DeviceObject->DeviceExtension, Irp);
        goto exit;
    } else if (Vcb && Vcb->type == VCB_TYPE_VOLUME) {
        volume_device_extension* vde = DeviceObject->DeviceExtension;

        /* A volume device detached from its stack - deleted while still open, by remove_volume_child - has
         * nothing below it: what it was attached to may be gone (bugcheck 0x3B in IofCallDriver, an
         * IRP_MN_QUERY_DEVICE_RELATIONS for such a volume's handle, harness F15 in WinLUKS). */
        if (vde->detached) {
            Status = STATUS_NO_SUCH_DEVICE;
            goto end;
        }

        IoSkipCurrentIrpStackLocation(Irp);
        Status = IoCallDriver(vde->attached_device, Irp);
        goto exit;
    } else if (Vcb && Vcb->type == VCB_TYPE_PDO) {
        Status = pdo_pnp(DeviceObject, Irp);
        goto end;
    } else if (!Vcb || Vcb->type != VCB_TYPE_FS) {
        Status = STATUS_INVALID_PARAMETER;
        goto end;
    }

    Status = STATUS_NOT_IMPLEMENTED;

    switch (IrpSp->MinorFunction) {
        case IRP_MN_CANCEL_REMOVE_DEVICE:
            if (Vcb->direct_mount && !Vcb->vde) {
                unlock_for_removal(Vcb);
                Status = pass_down_and_wait(Vcb, Irp);
            } else
                Status = STATUS_SUCCESS;
            break;

        case IRP_MN_QUERY_REMOVE_DEVICE:
            Status = pnp_query_remove_device(DeviceObject, Irp);
            break;

        case IRP_MN_REMOVE_DEVICE:
            if (Vcb->direct_mount && !Vcb->vde) {
                Status = pass_down_and_wait(Vcb, Irp);
                pnp_remove_device(DeviceObject); // (may free Vcb)
            } else
                Status = pnp_remove_device(DeviceObject);
            break;

        case IRP_MN_SURPRISE_REMOVAL:
            if (Vcb->direct_mount && !Vcb->vde) {
                Status = pass_down_and_wait(Vcb, Irp);
                pnp_surprise_removal(DeviceObject, Irp); // (may free Vcb)
            } else
                Status = pnp_surprise_removal(DeviceObject, Irp);
            break;

        case IRP_MN_DEVICE_USAGE_NOTIFICATION:
            Status = pnp_device_usage_notification(DeviceObject, Irp);
            goto exit;

        default:
            // (without a file, it isn't a program that asks: the volume device itself is right for that)
            if (IrpSp->MinorFunction == IRP_MN_QUERY_DEVICE_RELATIONS && IrpSp->Parameters.QueryDeviceRelations.Type == TargetDeviceRelation &&
                IrpSp->FileObject && Vcb->vde && query_target_device(Vcb, Irp)) {
                Status = STATUS_SUCCESS;
                break;
            }

            TRACE("passing minor function 0x%x on\n", IrpSp->MinorFunction);

            IoSkipCurrentIrpStackLocation(Irp);
            Status = IoCallDriver(Vcb->Vpb->RealDevice, Irp);
            goto exit;
    }

end:
    Irp->IoStatus.Status = Status;

    IoCompleteRequest(Irp, IO_NO_INCREMENT);

exit:
    TRACE("returning %08lx\n", Status);

    if (top_level)
        IoSetTopLevelIrp(NULL);

    FsRtlExitFileSystem();

    return Status;
}
