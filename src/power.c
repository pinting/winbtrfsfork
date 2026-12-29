/* Copyright (c) Dénes Tornyi 2026
 *
 * This file is part of WinBtrfsFork, a fork of Mark Harmstone's WinBtrfs.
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

// Hibernation
//
// When Windows hibernates it saves its memory, and carries on from there later. With fast startup this also
// happens whenever it "shuts down". If Linux changes a mounted volume in the meantime, Windows resumes with
// outdated trees and free space, and its next commit destroys the filesystem.
//
// So we mount volumes readonly whenever Windows is able to hibernate. We don't refuse to mount them, as
// Windows would then offer to format them. The exception is the volume that Windows itself is running from,
// as this has to be writable, and Windows can't put a hibernation file on Btrfs.
//
// Volumes that were mounted before hibernation was turned on, and anything cached from the others, are
// dismounted before Windows leaves the working state. The next access mounts whatever is on disk by then.
// Drivers aren't told whether it's going to be sleep or hibernation, and sleep can turn into hibernation. If
// Windows can't hibernate volumes stay mounted, and check_after_wakeup checks whether they've changed.

#include "btrfs_drv.h"

#define DISMOUNT_TIMEOUT    120     // in seconds
#define MOUNT_TIMEOUT       10000   // in ms

extern PDEVICE_OBJECT master_devobj;

static PCALLBACK_OBJECT power_state;
static PVOID power_registration;
static PIO_WORKITEM dismount_item;
static KEVENT dismount_finished;
static FAST_MUTEX dismount_mutex;   // protects the two below and dismount_finished
static bool dismount_running;
static bool dismount_again;         // Windows is leaving the working state again, and dismount_running was already set
static LONG leaving;                // set until Windows is back in the working state
static LONG mounts_running;

// SYSTEM_POWER_CAPABILITIES, which isn't in the driver headers. We only need the first few fields.
typedef struct {
    BOOLEAN buttons[3];
    BOOLEAN s1_to_s3[3];
    BOOLEAN s4;
    BOOLEAN s5;
    BOOLEAN hiberfile_present;
    UCHAR others[67];
} power_capabilities;

_Static_assert(sizeof(power_capabilities) == 76, "SYSTEM_POWER_CAPABILITIES has 76 bytes");

static void sleep_ms(ULONG ms) {
    LARGE_INTEGER time;

    time.QuadPart = -10000 * (LONGLONG)ms;
    KeDelayExecutionThread(KernelMode, false, &time);
}

// Checks what was set through powercfg /h. The hibernation file itself doesn't exist yet when the first
// volumes are mounted during boot.
static bool hibernation_enabled() {
    NTSTATUS Status;
    UNICODE_STRING us;
    OBJECT_ATTRIBUTES oa;
    HANDLE h;
    ULONG len;
    bool enabled = false;
    union {
        KEY_VALUE_PARTIAL_INFORMATION info;
        uint8_t data[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(uint32_t)];
    } value;

    RtlInitUnicodeString(&us, L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Control\\Power");
    InitializeObjectAttributes(&oa, &us, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);

    Status = ZwOpenKey(&h, KEY_QUERY_VALUE, &oa);
    if (!NT_SUCCESS(Status))
        return false;

    RtlInitUnicodeString(&us, L"HibernateEnabled");

    Status = ZwQueryValueKey(h, &us, KeyValuePartialInformation, &value, sizeof(value), &len);

    if (NT_SUCCESS(Status) && value.info.Type == REG_DWORD && value.info.DataLength == sizeof(uint32_t))
        enabled = *(uint32_t*)value.info.Data != 0;

    ZwClose(h);

    return enabled;
}

// Whether Windows can hibernate, which is also needed for fast startup. Returns true if we can't tell.
bool can_hibernate() {
    power_capabilities caps;
    NTSTATUS Status;
    unsigned int i;

    for (i = 0; ; i++) {
        RtlZeroMemory(&caps, sizeof(caps));

        Status = ZwPowerInformation(SystemPowerCapabilities, NULL, 0, &caps, sizeof(caps));

        // retry if out of memory, as that shouldn't make a volume readonly
        if (!out_of_resources(Status) || i == 10)
            break;

        sleep_ms(10);
    }

    if (!NT_SUCCESS(Status)) {
        WARN("ZwPowerInformation returned %08lx, assuming that Windows can hibernate\n", Status);
        return true;
    }

    return caps.s4 && (caps.hiberfile_present || hibernation_enabled());
}

// Stops anything from being mounted while Windows is leaving the working state, as it would be in memory
// again. If this returns true, end_mount has to be called afterwards.
bool begin_mount() {
    InterlockedIncrement(&mounts_running);

    if (!InterlockedCompareExchange(&leaving, 0, 0))
        return true;

    InterlockedDecrement(&mounts_running);

    return false;
}

void end_mount() {
    InterlockedDecrement(&mounts_running);
}

static void dismount_all() {
    unsigned int num = 0;
    unsigned int ms;

    // wait for those already in progress
    for (ms = 0; InterlockedCompareExchange(&mounts_running, 0, 0) != 0 && ms < MOUNT_TIMEOUT; ms += 10) {
        sleep_ms(10);
    }

    FsRtlEnterFileSystem();
    IoSetTopLevelIrp((PIRP)FSRTL_FSP_TOP_LEVEL_IRP); // writes from the cache aren't separate requests

    for (device_extension* Vcb = next_volume(NULL); Vcb; Vcb = next_volume(Vcb)) {
        NTSTATUS Status;

        if (Vcb->removing)
            continue;

        Status = dismount_volume(Vcb, false, NULL);

        if (NT_SUCCESS(Status))
            num++;
        else // Windows is running from it, or it contains a pagefile
            WARN("dismount_volume returned %08lx\n", Status);
    }

    IoSetTopLevelIrp(NULL);
    FsRtlExitFileSystem();

    WARN("dismounted %u volume(s), as Windows may be going to hibernate\n", num);
}

_Function_class_(IO_WORKITEM_ROUTINE)
static void __stdcall dismount_routine(PDEVICE_OBJECT DeviceObject, PVOID con) {
    bool again;

    UNUSED(DeviceObject);
    UNUSED(con);

    do {
        dismount_all();

        ExAcquireFastMutex(&dismount_mutex);

        again = dismount_again;
        dismount_again = false;

        if (!again) {
            dismount_running = false;
            KeSetEvent(&dismount_finished, 0, false);
        }

        ExReleaseFastMutex(&dismount_mutex);
    } while (again);
}

// Windows calls this before notifying any devices, while the disks are still running, and waits for it to
// return. We use a separate thread for dismounting, so that a volume which hangs can't stop the machine from
// going to sleep.
_Function_class_(CALLBACK_FUNCTION)
static void __stdcall power_state_changed(PVOID con, PVOID arg1, PVOID arg2) {
    LARGE_INTEGER timeout;

    UNUSED(con);

    if ((ULONG_PTR)arg1 != PO_CB_SYSTEM_STATE_LOCK)
        return;

    if (arg2) { // back in the working state
        InterlockedExchange(&leaving, 0);
        return;
    }

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        ERR("called at IRQL %u\n", KeGetCurrentIrql());
        return;
    }

    if (!can_hibernate())
        return;

    InterlockedExchange(&leaving, 1);

    ExAcquireFastMutex(&dismount_mutex);

    KeClearEvent(&dismount_finished);

    if (dismount_running)
        dismount_again = true;
    else {
        dismount_running = true;
        IoQueueWorkItem(dismount_item, dismount_routine, DelayedWorkQueue, NULL);
    }

    ExReleaseFastMutex(&dismount_mutex);

    timeout.QuadPart = -10000000 * (LONGLONG)DISMOUNT_TIMEOUT;

    if (KeWaitForSingleObject(&dismount_finished, Executive, KernelMode, false, &timeout) == STATUS_TIMEOUT)
        ERR("volumes still not dismounted after %u seconds\n", DISMOUNT_TIMEOUT);
}

NTSTATUS init_power() {
    NTSTATUS Status;
    UNICODE_STRING us;
    OBJECT_ATTRIBUTES oa;

    KeInitializeEvent(&dismount_finished, NotificationEvent, true);
    ExInitializeFastMutex(&dismount_mutex);

    dismount_item = IoAllocateWorkItem(master_devobj);
    if (!dismount_item) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlInitUnicodeString(&us, L"\\Callback\\PowerState");
    InitializeObjectAttributes(&oa, &us, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);

    Status = ExCreateCallback(&power_state, &oa, false, true);
    if (!NT_SUCCESS(Status)) {
        ERR("ExCreateCallback returned %08lx\n", Status);
        goto fail;
    }

    power_registration = ExRegisterCallback(power_state, power_state_changed, NULL);
    if (!power_registration) {
        ERR("ExRegisterCallback failed\n");
        ObDereferenceObject(power_state);
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto fail;
    }

    return STATUS_SUCCESS;

fail:
    IoFreeWorkItem(dismount_item);
    dismount_item = NULL;

    return Status;
}

void uninit_power() {
    if (!dismount_item)
        return;

    ExUnregisterCallback(power_registration);
    ObDereferenceObject(power_state);

    // it might have taken longer than the timeout
    KeWaitForSingleObject(&dismount_finished, Executive, KernelMode, false, NULL);

    IoFreeWorkItem(dismount_item);
    dismount_item = NULL;
}
