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

enum read_data_status {
    ReadDataStatus_Pending,
    ReadDataStatus_Success,
    ReadDataStatus_Error,
    ReadDataStatus_MissingDevice,
    ReadDataStatus_Skip
};

struct read_data_context;

typedef struct {
    struct read_data_context* context;
    uint16_t stripenum;
    bool rewrite;
    PIRP Irp;
    IO_STATUS_BLOCK iosb;
    enum read_data_status status;
    PMDL mdl;
    uint64_t stripestart;
    uint64_t stripeend;
} read_data_stripe;

typedef struct {
    KEVENT Event;
    NTSTATUS Status; // error from a device that couldn't be read
    chunk* c;
    uint64_t address;
    uint32_t buflen;
    LONG num_stripes, stripes_left;
    uint64_t type;
    uint32_t sector_size;
    uint16_t firstoff, startoffstripe, sectors_per_stripe;
    void* csum;
    bool tree;
    read_data_stripe* stripes;
    uint8_t* va;
    ULONG* unread; // bitmap of sectors that couldn't be read from any disk, or NULL
    RTL_BITMAP unread_bmp;
} read_data_context;

extern bool diskacc;
extern tPsUpdateDiskCounters fPsUpdateDiskCounters;
extern tCcCopyReadEx fCcCopyReadEx;
extern tFsRtlUpdateDiskCounters fFsRtlUpdateDiskCounters;

#define LZO_PAGE_SIZE 4096

_Function_class_(IO_COMPLETION_ROUTINE)
static NTSTATUS __stdcall read_data_completion(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID conptr) {
    read_data_stripe* stripe = conptr;
    read_data_context* context = (read_data_context*)stripe->context;

    UNUSED(DeviceObject);

    stripe->iosb = Irp->IoStatus;

    if (NT_SUCCESS(Irp->IoStatus.Status))
        stripe->status = ReadDataStatus_Success;
    else
        stripe->status = ReadDataStatus_Error;

    if (InterlockedDecrement(&context->stripes_left) == 0)
        KeSetEvent(&context->Event, 0, false);

    return STATUS_MORE_PROCESSING_REQUIRED;
}

NTSTATUS check_csum(device_extension* Vcb, uint8_t* data, uint32_t sectors, void* csum) {
    uint8_t buf[512];
    void* csum2;
    bool do_allocation = Vcb->csum_size * sectors > sizeof(buf);

    if (do_allocation) {
        csum2 = alloc_patiently(PagedPool, Vcb->csum_size * sectors);
        if (!csum2) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    } else
        csum2 = buf;

    do_calc_job(Vcb, data, sectors, csum2);

    if (RtlCompareMemory(csum2, csum, sectors * Vcb->csum_size) != sectors * Vcb->csum_size) {
        if (do_allocation)
            ExFreePool(csum2);

        return STATUS_CRC_ERROR;
    }

    if (do_allocation)
        ExFreePool(csum2);

    return STATUS_SUCCESS;
}

void get_tree_checksum(device_extension* Vcb, struct btrfs_header* th, void* csum) {
    switch (Vcb->superblock.csum_type) {
        case BTRFS_CSUM_TYPE_CRC32:
            *(uint32_t*)csum = ~calc_crc32c(0xffffffff, (uint8_t*)&th->fsid, Vcb->superblock.nodesize - sizeof(th->csum));
        break;

        case BTRFS_CSUM_TYPE_XXHASH:
            *(uint64_t*)csum = XXH64((uint8_t*)&th->fsid, Vcb->superblock.nodesize - sizeof(th->csum), 0);
        break;

        case BTRFS_CSUM_TYPE_SHA256:
            calc_sha256(csum, &th->fsid, Vcb->superblock.nodesize - sizeof(th->csum));
        break;

        case BTRFS_CSUM_TYPE_BLAKE2:
            blake2b(csum, BLAKE2_HASH_SIZE, (uint8_t*)&th->fsid, Vcb->superblock.nodesize - sizeof(th->csum));
        break;
    }
}

bool check_tree_checksum(device_extension* Vcb, struct btrfs_header* th) {
    switch (Vcb->superblock.csum_type) {
        case BTRFS_CSUM_TYPE_CRC32: {
            uint32_t crc32 = ~calc_crc32c(0xffffffff, (uint8_t*)&th->fsid, Vcb->superblock.nodesize - sizeof(th->csum));

            if (crc32 == *((uint32_t*)th->csum))
                return true;

            WARN("hash was %08x, expected %08x\n", crc32, *((uint32_t*)th->csum));

            break;
        }

        case BTRFS_CSUM_TYPE_XXHASH: {
            uint64_t hash = XXH64((uint8_t*)&th->fsid, Vcb->superblock.nodesize - sizeof(th->csum), 0);

            if (hash == *((uint64_t*)th->csum))
                return true;

            WARN("hash was %I64x, expected %I64x\n", hash, *((uint64_t*)th->csum));

            break;
        }

        case BTRFS_CSUM_TYPE_SHA256: {
            uint8_t hash[SHA256_HASH_SIZE];

            calc_sha256(hash, (uint8_t*)&th->fsid, Vcb->superblock.nodesize - sizeof(th->csum));

            if (RtlCompareMemory(hash, th, SHA256_HASH_SIZE) == SHA256_HASH_SIZE)
                return true;

            WARN("hash was invalid\n");

            break;
        }

        case BTRFS_CSUM_TYPE_BLAKE2: {
            uint8_t hash[BLAKE2_HASH_SIZE];

            blake2b(hash, sizeof(hash), (uint8_t*)&th->fsid, Vcb->superblock.nodesize - sizeof(th->csum));

            if (RtlCompareMemory(hash, th, BLAKE2_HASH_SIZE) == BLAKE2_HASH_SIZE)
                return true;

            WARN("hash was invalid\n");

            break;
        }
    }

    return false;
}

void get_sector_csum(device_extension* Vcb, void* buf, void* csum) {
    switch (Vcb->superblock.csum_type) {
        case BTRFS_CSUM_TYPE_CRC32:
            *(uint32_t*)csum = ~calc_crc32c(0xffffffff, buf, Vcb->superblock.sectorsize);
        break;

        case BTRFS_CSUM_TYPE_XXHASH:
            *(uint64_t*)csum = XXH64(buf, Vcb->superblock.sectorsize, 0);
        break;

        case BTRFS_CSUM_TYPE_SHA256:
            calc_sha256(csum, buf, Vcb->superblock.sectorsize);
        break;

        case BTRFS_CSUM_TYPE_BLAKE2:
            blake2b(csum, BLAKE2_HASH_SIZE, buf, Vcb->superblock.sectorsize);
        break;
    }
}

bool check_sector_csum(device_extension* Vcb, void* buf, void* csum) {
    switch (Vcb->superblock.csum_type) {
        case BTRFS_CSUM_TYPE_CRC32: {
            uint32_t crc32 = ~calc_crc32c(0xffffffff, buf, Vcb->superblock.sectorsize);

            return *(uint32_t*)csum == crc32;
        }

        case BTRFS_CSUM_TYPE_XXHASH: {
            uint64_t hash = XXH64(buf, Vcb->superblock.sectorsize, 0);

            return *(uint64_t*)csum == hash;
        }

        case BTRFS_CSUM_TYPE_SHA256: {
            uint8_t hash[SHA256_HASH_SIZE];

            calc_sha256(hash, buf, Vcb->superblock.sectorsize);

            return RtlCompareMemory(hash, csum, SHA256_HASH_SIZE) == SHA256_HASH_SIZE;
        }

        case BTRFS_CSUM_TYPE_BLAKE2: {
            uint8_t hash[BLAKE2_HASH_SIZE];

            blake2b(hash, sizeof(hash), buf, Vcb->superblock.sectorsize);

            return RtlCompareMemory(hash, csum, BLAKE2_HASH_SIZE) == BLAKE2_HASH_SIZE;
        }
    }

    return false;
}

// Marks the sectors of failed reads and missing devices. Without checksums there's no other way of telling
// that they're bad.
static NTSTATUS find_unread_sectors(device_extension* Vcb, uint64_t reladdr, uint32_t length, read_data_context* context, struct btrfs_chunk* ci,
                                    device** devices) {
    ULONG sectors = length >> Vcb->sector_shift;

    context->unread = alloc_patiently(NonPagedPool, sector_align(sectors, sizeof(ULONG) * 8) / 8);
    if (!context->unread) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlInitializeBitMap(&context->unread_bmp, context->unread, sectors);
    RtlClearAllBits(&context->unread_bmp);

    for (ULONG i = 0; i < sectors; i++) {
        uint64_t sectaddr = reladdr + ((uint64_t)i << Vcb->sector_shift), off;
        uint16_t stripe, first = 0, copies = 1;
        uint16_t j;

        if (context->type == BTRFS_BLOCK_GROUP_RAID5 || context->type == BTRFS_BLOCK_GROUP_RAID6) {
            uint16_t data_stripes = ci->num_stripes - (context->type == BTRFS_BLOCK_GROUP_RAID6 ? 2 : 1);
            uint16_t parity = ((sectaddr / (data_stripes * ci->stripe_len)) + data_stripes) % ci->num_stripes;

            get_raid0_offset(sectaddr, ci->stripe_len, data_stripes, &off, &stripe);
            first = (parity + ci->num_stripes - data_stripes + stripe) % ci->num_stripes;
        } else if (context->type == BTRFS_BLOCK_GROUP_RAID10) {
            get_raid0_offset(sectaddr, ci->stripe_len, ci->num_stripes / ci->sub_stripes, &off, &stripe);
            first = stripe * ci->sub_stripes;
            copies = ci->sub_stripes;
        } else // DUP, where only one copy was requested
            copies = ci->num_stripes;

        for (j = first; j < first + copies; j++) {
            if (context->stripes[j].status == ReadDataStatus_Error || (copies == 1 && (!devices[j] || !devices[j]->devobj))) {
                RtlSetBits(&context->unread_bmp, i, 1);
                break;
            }
        }
    }

    return STATUS_SUCCESS;
}

static __inline bool sector_unread(read_data_context* context, ULONG i) {
    return context->unread && RtlCheckBit(&context->unread_bmp, i);
}

static bool sector_bad(device_extension* Vcb, read_data_context* context, uint8_t* buf, ULONG i, void* csum) {
    if (csum) // if this matches it doesn't matter where the data came from
        return !check_sector_csum(Vcb, buf + (i << Vcb->sector_shift), csum);

    return sector_unread(context, i);
}

// Returns the error to use for data that couldn't be recovered.
static __inline NTSTATUS unrecovered_status(read_data_context* context) {
    return NT_SUCCESS(context->Status) ? STATUS_CRC_ERROR : context->Status;
}

// The read from this device failed, but this particular sector might still be readable.
static bool reread_sector(device_extension* Vcb, read_data_context* context, struct btrfs_chunk* ci, device** devices, uint16_t stripe,
                          uint64_t off, uint8_t* sector, void* csum) {
    NTSTATUS Status;

    if (context->stripes[stripe].status != ReadDataStatus_Error)
        return false;

    Status = sync_read_phys(devices[stripe]->devobj, devices[stripe]->fileobj, ci->stripe[stripe].offset + off, Vcb->superblock.sectorsize,
                            sector, false);

    return NT_SUCCESS(Status) && (!csum || check_sector_csum(Vcb, sector, csum));
}

static NTSTATUS read_data_dup(device_extension* Vcb, uint8_t* buf, uint64_t addr, read_data_context* context, struct btrfs_chunk* ci,
                              device** devices, uint64_t generation) {
    bool checksum_error = false;
    uint16_t j, stripe = 0;
    NTSTATUS Status;

    for (j = 0; j < ci->num_stripes; j++) {
        if (context->stripes[j].status == ReadDataStatus_Success || context->stripes[j].status == ReadDataStatus_Error) {
            stripe = j;
            break;
        }
    }

    if (j == ci->num_stripes)
        return STATUS_INTERNAL_ERROR;

    if (context->stripes[stripe].status == ReadDataStatus_Error)
        checksum_error = true;
    else if (context->tree) {
        struct btrfs_header* th = (struct btrfs_header*)buf;

        if (th->bytenr != context->address || !check_tree_checksum(Vcb, th)) {
            checksum_error = true;
            log_device_error(Vcb, devices[stripe], BTRFS_DEV_STAT_CORRUPTION_ERRS);
        } else if (generation != 0 && th->generation != generation) {
            checksum_error = true;
            log_device_error(Vcb, devices[stripe], BTRFS_DEV_STAT_GENERATION_ERRS);
        }
    } else if (context->csum) {
        Status = check_csum(Vcb, buf, context->buflen >> Vcb->sector_shift, context->csum);

        if (Status == STATUS_CRC_ERROR) {
            checksum_error = true;
            log_device_error(Vcb, devices[stripe], BTRFS_DEV_STAT_CORRUPTION_ERRS);
        } else if (!NT_SUCCESS(Status)) {
            ERR("check_csum returned %08lx\n", Status);
            return Status;
        }
    }

    if (!checksum_error)
        return STATUS_SUCCESS;

    if (ci->num_stripes == 1)
        return unrecovered_status(context);

    if (context->tree) {
        struct btrfs_header* t2;
        bool recovered = false;

        t2 = alloc_patiently(NonPagedPool, Vcb->superblock.nodesize);
        if (!t2) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        for (j = 0; j < ci->num_stripes; j++) {
            if (j != stripe && devices[j] && devices[j]->devobj) {
                Status = sync_read_phys(devices[j]->devobj, devices[j]->fileobj, ci->stripe[j].offset + context->stripes[stripe].stripestart,
                                        Vcb->superblock.nodesize, (uint8_t*)t2, false);
                if (!NT_SUCCESS(Status)) {
                    WARN("sync_read_phys returned %08lx\n", Status);
                    log_device_error(Vcb, devices[j], BTRFS_DEV_STAT_READ_ERRS);
                } else {
                    bool checksum_error = !check_tree_checksum(Vcb, t2);

                    if (t2->bytenr == addr && !checksum_error && (generation == 0 || t2->generation == generation)) {
                        RtlCopyMemory(buf, t2, Vcb->superblock.nodesize);
                        ERR("recovering from checksum error at %I64x, device %I64x\n", addr, devices[stripe]->devitem.devid);
                        recovered = true;

                        if (!Vcb->readonly && !devices[stripe]->readonly) { // write good data over bad
                            Status = write_data_phys(devices[stripe]->devobj, devices[stripe]->fileobj, ci->stripe[stripe].offset + context->stripes[stripe].stripestart,
                                                     t2, Vcb->superblock.nodesize);
                            if (!NT_SUCCESS(Status)) {
                                WARN("write_data_phys returned %08lx\n", Status);
                                log_device_error(Vcb, devices[stripe], BTRFS_DEV_STAT_WRITE_ERRS);
                            }
                        }

                        break;
                    } else if (t2->bytenr != addr || checksum_error)
                        log_device_error(Vcb, devices[j], BTRFS_DEV_STAT_CORRUPTION_ERRS);
                    else
                        log_device_error(Vcb, devices[j], BTRFS_DEV_STAT_GENERATION_ERRS);
                }
            }
        }

        if (!recovered) {
            ERR("unrecoverable checksum error at %I64x\n", addr);
            ExFreePool(t2);
            return unrecovered_status(context);
        }

        ExFreePool(t2);
    } else {
        ULONG sectors = context->buflen >> Vcb->sector_shift;
        uint8_t* sector;
        void* ptr = context->csum;
        bool rewrite = !Vcb->readonly && !devices[stripe]->readonly;

        sector = alloc_patiently(NonPagedPool, Vcb->superblock.sectorsize);
        if (!sector) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        for (ULONG i = 0; i < sectors; i++) {
            if (sector_bad(Vcb, context, buf, i, ptr)) {
                bool recovered = false;

                for (j = 0; j < ci->num_stripes; j++) {
                    if (j != stripe && devices[j] && devices[j]->devobj) {
                        Status = sync_read_phys(devices[j]->devobj, devices[j]->fileobj,
                                                ci->stripe[j].offset + context->stripes[stripe].stripestart + ((uint64_t)i << Vcb->sector_shift),
                                                Vcb->superblock.sectorsize, sector, false);
                        if (!NT_SUCCESS(Status)) {
                            WARN("sync_read_phys returned %08lx\n", Status);
                            log_device_error(Vcb, devices[j], BTRFS_DEV_STAT_READ_ERRS);
                        } else {
                            if (!ptr || check_sector_csum(Vcb, sector, ptr)) {
                                RtlCopyMemory(buf + (i << Vcb->sector_shift), sector, Vcb->superblock.sectorsize);
                                ERR("recovering from checksum error at %I64x, device %I64x\n", addr + ((uint64_t)i << Vcb->sector_shift), devices[stripe]->devitem.devid);
                                recovered = true;

                                if (rewrite) { // write good data over bad
                                    Status = write_data_phys(devices[stripe]->devobj, devices[stripe]->fileobj,
                                                             ci->stripe[stripe].offset + context->stripes[stripe].stripestart + ((uint64_t)i << Vcb->sector_shift),
                                                             sector, Vcb->superblock.sectorsize);
                                    if (!NT_SUCCESS(Status)) {
                                        WARN("write_data_phys returned %08lx\n", Status);
                                        log_device_error(Vcb, devices[stripe], BTRFS_DEV_STAT_WRITE_ERRS);
                                        rewrite = false;
                                    }
                                }

                                break;
                            } else
                                log_device_error(Vcb, devices[j], BTRFS_DEV_STAT_CORRUPTION_ERRS);
                        }
                    }
                }

                if (!recovered) {
                    if (!reread_sector(Vcb, context, ci, devices, stripe, context->stripes[stripe].stripestart + ((uint64_t)i << Vcb->sector_shift),
                                       sector, ptr)) {
                        ERR("unrecoverable error at %I64x\n", addr + ((uint64_t)i << Vcb->sector_shift));
                        ExFreePool(sector);
                        return unrecovered_status(context);
                    }

                    RtlCopyMemory(buf + (i << Vcb->sector_shift), sector, Vcb->superblock.sectorsize);
                }
            }

            if (ptr)
                ptr = (uint8_t*)ptr + Vcb->csum_size;
        }

        ExFreePool(sector);
    }

    return STATUS_SUCCESS;
}

static NTSTATUS read_data_raid0(device_extension* Vcb, uint8_t* buf, uint64_t addr, uint32_t length, read_data_context* context,
                                struct btrfs_chunk* ci, device** devices, uint64_t generation, uint64_t offset) {
    if (!NT_SUCCESS(context->Status))
        return context->Status;

    if (context->tree) { // shouldn't happen, as trees shouldn't cross stripe boundaries
        struct btrfs_header* th = (struct btrfs_header*)buf;
        bool checksum_error = !check_tree_checksum(Vcb, th);

        if (checksum_error || addr != th->bytenr || (generation != 0 && generation != th->generation)) {
            uint64_t off;
            uint16_t stripe;

            get_raid0_offset(addr - offset, ci->stripe_len, ci->num_stripes, &off, &stripe);

            ERR("unrecoverable checksum error at %I64x, device %I64x\n", addr, devices[stripe]->devitem.devid);

            if (checksum_error) {
                log_device_error(Vcb, devices[stripe], BTRFS_DEV_STAT_CORRUPTION_ERRS);
                return STATUS_CRC_ERROR;
            } else if (addr != th->bytenr) {
                WARN("address of tree was %I64x, not %I64x as expected\n", th->bytenr, addr);
                log_device_error(Vcb, devices[stripe], BTRFS_DEV_STAT_CORRUPTION_ERRS);
                return STATUS_CRC_ERROR;
            } else if (generation != 0 && generation != th->generation) {
                WARN("generation of tree was %I64x, not %I64x as expected\n", th->generation, generation);
                log_device_error(Vcb, devices[stripe], BTRFS_DEV_STAT_GENERATION_ERRS);
                return STATUS_CRC_ERROR;
            }
        }
    } else if (context->csum) {
        NTSTATUS Status;

        Status = check_csum(Vcb, buf, length >> Vcb->sector_shift, context->csum);

        if (Status == STATUS_CRC_ERROR) {
            void* ptr = context->csum;

            for (uint32_t i = 0; i < length >> Vcb->sector_shift; i++) {
                if (!check_sector_csum(Vcb, buf + (i << Vcb->sector_shift), ptr)) {
                    uint64_t off;
                    uint16_t stripe;

                    get_raid0_offset(addr - offset + ((uint64_t)i << Vcb->sector_shift), ci->stripe_len, ci->num_stripes, &off, &stripe);

                    ERR("unrecoverable checksum error at %I64x, device %I64x\n", addr, devices[stripe]->devitem.devid);

                    log_device_error(Vcb, devices[stripe], BTRFS_DEV_STAT_CORRUPTION_ERRS);

                    return Status;
                }

                ptr = (uint8_t*)ptr + Vcb->csum_size;
            }

            return Status;
        } else if (!NT_SUCCESS(Status)) {
            ERR("check_csum returned %08lx\n", Status);
            return Status;
        }
    }

    return STATUS_SUCCESS;
}

static NTSTATUS read_data_raid10(device_extension* Vcb, uint8_t* buf, uint64_t addr, uint32_t length, read_data_context* context,
                                 struct btrfs_chunk* ci, device** devices, uint64_t generation, uint64_t offset) {
    uint16_t stripe = 0;
    NTSTATUS Status;
    bool checksum_error = false;

    for (uint16_t j = 0; j < ci->num_stripes; j++) {
        if (context->stripes[j].status == ReadDataStatus_Success || context->stripes[j].status == ReadDataStatus_Error)
            stripe = j;
    }

    if (context->tree) {
        struct btrfs_header* th = (struct btrfs_header*)buf;

        if (!check_tree_checksum(Vcb, th)) {
            checksum_error = true;
            log_device_error(Vcb, devices[stripe], BTRFS_DEV_STAT_CORRUPTION_ERRS);
        } else if (addr != th->bytenr) {
            WARN("address of tree was %I64x, not %I64x as expected\n", th->bytenr, addr);
            checksum_error = true;
            log_device_error(Vcb, devices[stripe], BTRFS_DEV_STAT_CORRUPTION_ERRS);
        } else if (generation != 0 && generation != th->generation) {
            WARN("generation of tree was %I64x, not %I64x as expected\n", th->generation, generation);
            checksum_error = true;
            log_device_error(Vcb, devices[stripe], BTRFS_DEV_STAT_GENERATION_ERRS);
        }
    } else if (context->csum) {
        Status = check_csum(Vcb, buf, length >> Vcb->sector_shift, context->csum);

        if (Status == STATUS_CRC_ERROR)
            checksum_error = true;
        else if (!NT_SUCCESS(Status)) {
            ERR("check_csum returned %08lx\n", Status);
            return Status;
        }
    } else if (context->unread)
        checksum_error = true;

    if (!checksum_error)
        return STATUS_SUCCESS;

    if (context->tree) {
        struct btrfs_header* t2;
        uint64_t off;
        uint16_t badsubstripe = 0;
        bool recovered = false;

        t2 = alloc_patiently(NonPagedPool, Vcb->superblock.nodesize);
        if (!t2) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        get_raid0_offset(addr - offset, ci->stripe_len, ci->num_stripes / ci->sub_stripes, &off, &stripe);

        stripe *= ci->sub_stripes;

        for (uint16_t j = 0; j < ci->sub_stripes; j++) {
            if (context->stripes[stripe + j].status == ReadDataStatus_Success || context->stripes[stripe + j].status == ReadDataStatus_Error) {
                badsubstripe = j;
                break;
            }
        }

        for (uint16_t j = 0; j < ci->sub_stripes; j++) {
            if (j != badsubstripe && devices[stripe + j] && devices[stripe + j]->devobj) {
                Status = sync_read_phys(devices[stripe + j]->devobj, devices[stripe + j]->fileobj, ci->stripe[stripe + j].offset + off,
                                        Vcb->superblock.nodesize, (uint8_t*)t2, false);
                if (!NT_SUCCESS(Status)) {
                    WARN("sync_read_phys returned %08lx\n", Status);
                    log_device_error(Vcb, devices[stripe + j], BTRFS_DEV_STAT_READ_ERRS);
                } else {
                    bool checksum_error = !check_tree_checksum(Vcb, t2);

                    if (t2->bytenr == addr && !checksum_error && (generation == 0 || t2->generation == generation)) {
                        RtlCopyMemory(buf, t2, Vcb->superblock.nodesize);
                        ERR("recovering from checksum error at %I64x, device %I64x\n", addr, devices[stripe + j]->devitem.devid);
                        recovered = true;

                        if (!Vcb->readonly && !devices[stripe + badsubstripe]->readonly && devices[stripe + badsubstripe]->devobj) { // write good data over bad
                            Status = write_data_phys(devices[stripe + badsubstripe]->devobj, devices[stripe + badsubstripe]->fileobj,
                                                     ci->stripe[stripe + badsubstripe].offset + off, t2, Vcb->superblock.nodesize);
                            if (!NT_SUCCESS(Status)) {
                                WARN("write_data_phys returned %08lx\n", Status);
                                log_device_error(Vcb, devices[stripe + badsubstripe], BTRFS_DEV_STAT_WRITE_ERRS);
                            }
                        }

                        break;
                    } else if (t2->bytenr != addr || checksum_error)
                        log_device_error(Vcb, devices[stripe + j], BTRFS_DEV_STAT_CORRUPTION_ERRS);
                    else
                        log_device_error(Vcb, devices[stripe + j], BTRFS_DEV_STAT_GENERATION_ERRS);
                }
            }
        }

        if (!recovered) {
            ERR("unrecoverable checksum error at %I64x\n", addr);
            ExFreePool(t2);
            return unrecovered_status(context);
        }

        ExFreePool(t2);
    } else {
        ULONG sectors = length >> Vcb->sector_shift;
        uint8_t* sector;
        void* ptr = context->csum;
        bool rewrite = !Vcb->readonly; // cleared if a write fails, as the disk might be beyond repair

        sector = alloc_patiently(NonPagedPool, Vcb->superblock.sectorsize);
        if (!sector) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        for (ULONG i = 0; i < sectors; i++) {
            if (sector_bad(Vcb, context, buf, i, ptr)) {
                uint64_t off;
                uint16_t stripe2, badsubstripe = 0;
                bool recovered = false;

                get_raid0_offset(addr - offset + ((uint64_t)i << Vcb->sector_shift), ci->stripe_len,
                                 ci->num_stripes / ci->sub_stripes, &off, &stripe2);

                stripe2 *= ci->sub_stripes;

                for (uint16_t j = 0; j < ci->sub_stripes; j++) {
                    if (context->stripes[stripe2 + j].status == ReadDataStatus_Success || context->stripes[stripe2 + j].status == ReadDataStatus_Error) {
                        badsubstripe = j;
                        break;
                    }
                }

                if (!sector_unread(context, i))
                    log_device_error(Vcb, devices[stripe2 + badsubstripe], BTRFS_DEV_STAT_CORRUPTION_ERRS);

                for (uint16_t j = 0; j < ci->sub_stripes; j++) {
                    if (j != badsubstripe && devices[stripe2 + j] && devices[stripe2 + j]->devobj) {
                        Status = sync_read_phys(devices[stripe2 + j]->devobj, devices[stripe2 + j]->fileobj, ci->stripe[stripe2 + j].offset + off,
                                                Vcb->superblock.sectorsize, sector, false);
                        if (!NT_SUCCESS(Status)) {
                            WARN("sync_read_phys returned %08lx\n", Status);
                            log_device_error(Vcb, devices[stripe2 + j], BTRFS_DEV_STAT_READ_ERRS);
                        } else {
                            if (!ptr || check_sector_csum(Vcb, sector, ptr)) {
                                RtlCopyMemory(buf + (i << Vcb->sector_shift), sector, Vcb->superblock.sectorsize);
                                ERR("recovering from checksum error at %I64x, device %I64x\n", addr + ((uint64_t)i << Vcb->sector_shift), devices[stripe2 + j]->devitem.devid);
                                recovered = true;

                                if (rewrite && !devices[stripe2 + badsubstripe]->readonly && devices[stripe2 + badsubstripe]->devobj) { // write good data over bad
                                    Status = write_data_phys(devices[stripe2 + badsubstripe]->devobj, devices[stripe2 + badsubstripe]->fileobj,
                                                             ci->stripe[stripe2 + badsubstripe].offset + off, sector, Vcb->superblock.sectorsize);
                                    if (!NT_SUCCESS(Status)) {
                                        WARN("write_data_phys returned %08lx\n", Status);
                                        log_device_error(Vcb, devices[stripe2 + badsubstripe], BTRFS_DEV_STAT_WRITE_ERRS);
                                        rewrite = false;
                                    }
                                }

                                break;
                            } else
                                log_device_error(Vcb, devices[stripe2 + j], BTRFS_DEV_STAT_CORRUPTION_ERRS);
                        }
                    }
                }

                if (!recovered) {
                    if (!reread_sector(Vcb, context, ci, devices, stripe2 + badsubstripe, off, sector, ptr)) {
                        ERR("unrecoverable error at %I64x\n", addr + ((uint64_t)i << Vcb->sector_shift));
                        ExFreePool(sector);
                        return unrecovered_status(context);
                    }

                    RtlCopyMemory(buf + (i << Vcb->sector_shift), sector, Vcb->superblock.sectorsize);
                }
            }

            if (ptr)
                ptr = (uint8_t*)ptr + Vcb->csum_size;
        }

        ExFreePool(sector);
    }

    return STATUS_SUCCESS;
}

static NTSTATUS read_data_raid5(device_extension* Vcb, uint8_t* buf, uint64_t addr, uint32_t length, read_data_context* context, struct btrfs_chunk* ci,
                                device** devices, uint64_t offset, uint64_t generation, chunk* c, bool degraded) {
    NTSTATUS Status;
    bool checksum_error = false;
    uint16_t j, stripe = 0;
    bool no_success = true;

    for (j = 0; j < ci->num_stripes; j++) {
        if (context->stripes[j].status == ReadDataStatus_Success) {
            stripe = j;
            no_success = false;
        }
    }

    if (c) {    // check partial stripes
        LIST_ENTRY* le;
        uint64_t ps_length = (ci->num_stripes - 1) * ci->stripe_len;

        ExAcquireResourceSharedLite(&c->partial_stripes_lock, true);

        le = c->partial_stripes.Flink;
        while (le != &c->partial_stripes) {
            partial_stripe* ps = CONTAINING_RECORD(le, partial_stripe, list_entry);

            if (ps->address + ps_length > addr && ps->address < addr + length) {
                ULONG runlength, index;

                runlength = RtlFindFirstRunClear(&ps->bmp, &index);

                while (runlength != 0) {
                    if (index >= ps->bmplen)
                        break;

                    if (index + runlength >= ps->bmplen) {
                        runlength = ps->bmplen - index;

                        if (runlength == 0)
                            break;
                    }

                    uint64_t runstart = ps->address + (index << Vcb->sector_shift);
                    uint64_t runend = runstart + (runlength << Vcb->sector_shift);
                    uint64_t start = max(runstart, addr);
                    uint64_t end = min(runend, addr + length);

                    if (end > start) {
                        RtlCopyMemory(buf + start - addr, &ps->data[start - ps->address], (ULONG)(end - start));

                        if (context->unread)
                            RtlClearBits(&context->unread_bmp, (ULONG)((start - addr) >> Vcb->sector_shift), (ULONG)((end - start) >> Vcb->sector_shift));
                    }

                    runlength = RtlFindNextForwardRunClear(&ps->bmp, index + runlength, &index);
                }
            } else if (ps->address >= addr + length)
                break;

            le = le->Flink;
        }

        ExReleaseResourceLite(&c->partial_stripes_lock);
    }

    if (context->tree) {
        struct btrfs_header* th = (struct btrfs_header*)buf;

        if (addr != th->bytenr || !check_tree_checksum(Vcb, th)) {
            checksum_error = true;
            if (!no_success && !degraded)
                log_device_error(Vcb, devices[stripe], BTRFS_DEV_STAT_CORRUPTION_ERRS);
        } else if (generation != 0 && generation != th->generation) {
            checksum_error = true;
            if (!no_success && !degraded)
                log_device_error(Vcb, devices[stripe], BTRFS_DEV_STAT_GENERATION_ERRS);
        }
    } else if (context->csum) {
        Status = check_csum(Vcb, buf, length >> Vcb->sector_shift, context->csum);

        if (Status == STATUS_CRC_ERROR) {
            if (!degraded)
                WARN("checksum error\n");
            checksum_error = true;
        } else if (!NT_SUCCESS(Status)) {
            ERR("check_csum returned %08lx\n", Status);
            return Status;
        }
    } else if (context->unread)
        checksum_error = true;

    if (!checksum_error)
        return STATUS_SUCCESS;

    if (context->tree) {
        uint16_t parity;
        uint64_t off;
        bool recovered = false, first = true, failed = false;
        uint8_t* t2;

        t2 = alloc_patiently(NonPagedPool, Vcb->superblock.nodesize * 2);
        if (!t2) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        get_raid0_offset(addr - offset, ci->stripe_len, ci->num_stripes - 1, &off, &stripe);

        parity = (((addr - offset) / ((ci->num_stripes - 1) * ci->stripe_len)) + ci->num_stripes - 1) % ci->num_stripes;

        stripe = (parity + stripe + 1) % ci->num_stripes;

        for (j = 0; j < ci->num_stripes; j++) {
            if (j != stripe) {
                if (devices[j] && devices[j]->devobj) {
                    if (first) {
                        Status = sync_read_phys(devices[j]->devobj, devices[j]->fileobj, ci->stripe[j].offset + off, Vcb->superblock.nodesize, t2, false);
                        if (!NT_SUCCESS(Status)) {
                            ERR("sync_read_phys returned %08lx\n", Status);
                            log_device_error(Vcb, devices[j], BTRFS_DEV_STAT_READ_ERRS);
                            failed = true;
                            break;
                        }

                        first = false;
                    } else {
                        Status = sync_read_phys(devices[j]->devobj, devices[j]->fileobj, ci->stripe[j].offset + off, Vcb->superblock.nodesize, t2 + Vcb->superblock.nodesize, false);
                        if (!NT_SUCCESS(Status)) {
                            ERR("sync_read_phys returned %08lx\n", Status);
                            log_device_error(Vcb, devices[j], BTRFS_DEV_STAT_READ_ERRS);
                            failed = true;
                            break;
                        }

                        do_xor(t2, t2 + Vcb->superblock.nodesize, Vcb->superblock.nodesize);
                    }
                } else {
                    failed = true;
                    break;
                }
            }
        }

        if (!failed) {
            struct btrfs_header* t3 = (struct btrfs_header*)t2;

            if (t3->bytenr == addr && check_tree_checksum(Vcb, t3) && (generation == 0 || t3->generation == generation)) {
                RtlCopyMemory(buf, t2, Vcb->superblock.nodesize);

                if (!degraded)
                    ERR("recovering from checksum error at %I64x, device %I64x\n", addr, devices[stripe]->devitem.devid);

                recovered = true;

                if (!Vcb->readonly && devices[stripe] && !devices[stripe]->readonly && devices[stripe]->devobj) { // write good data over bad
                    Status = write_data_phys(devices[stripe]->devobj, devices[stripe]->fileobj, ci->stripe[stripe].offset + off, t2, Vcb->superblock.nodesize);
                    if (!NT_SUCCESS(Status)) {
                        WARN("write_data_phys returned %08lx\n", Status);
                        log_device_error(Vcb, devices[stripe], BTRFS_DEV_STAT_WRITE_ERRS);
                    }
                }
            }
        }

        if (!recovered) {
            ERR("unrecoverable checksum error at %I64x\n", addr);
            ExFreePool(t2);
            return unrecovered_status(context);
        }

        ExFreePool(t2);
    } else {
        ULONG sectors = length >> Vcb->sector_shift;
        uint8_t* sector;
        void* ptr = context->csum;
        bool rewrite = !Vcb->readonly; // cleared if a write fails, as the disk might be beyond repair

        sector = alloc_patiently(NonPagedPool, Vcb->superblock.sectorsize * 2);
        if (!sector) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        for (ULONG i = 0; i < sectors; i++) {
            uint16_t parity;
            uint64_t off;

            get_raid0_offset(addr - offset + ((uint64_t)i << Vcb->sector_shift), ci->stripe_len,
                             ci->num_stripes - 1, &off, &stripe);

            parity = (((addr - offset + ((uint64_t)i << Vcb->sector_shift)) / ((ci->num_stripes - 1) * ci->stripe_len)) + ci->num_stripes - 1) % ci->num_stripes;

            stripe = (parity + stripe + 1) % ci->num_stripes;

            if (sector_bad(Vcb, context, buf, i, ptr)) {
                bool recovered = false, first = true, failed = false;

                if (!sector_unread(context, i) && devices[stripe] && devices[stripe]->devobj)
                    log_device_error(Vcb, devices[stripe], BTRFS_DEV_STAT_READ_ERRS);

                for (j = 0; j < ci->num_stripes; j++) {
                    if (j != stripe) {
                        if (devices[j] && devices[j]->devobj) {
                            if (first) {
                                Status = sync_read_phys(devices[j]->devobj, devices[j]->fileobj, ci->stripe[j].offset + off, Vcb->superblock.sectorsize, sector, false);
                                if (!NT_SUCCESS(Status)) {
                                    ERR("sync_read_phys returned %08lx\n", Status);
                                    failed = true;
                                    log_device_error(Vcb, devices[j], BTRFS_DEV_STAT_READ_ERRS);
                                    break;
                                }

                                first = false;
                            } else {
                                Status = sync_read_phys(devices[j]->devobj, devices[j]->fileobj, ci->stripe[j].offset + off, Vcb->superblock.sectorsize,
                                                        sector + Vcb->superblock.sectorsize, false);
                                if (!NT_SUCCESS(Status)) {
                                    ERR("sync_read_phys returned %08lx\n", Status);
                                    failed = true;
                                    log_device_error(Vcb, devices[j], BTRFS_DEV_STAT_READ_ERRS);
                                    break;
                                }

                                do_xor(sector, sector + Vcb->superblock.sectorsize, Vcb->superblock.sectorsize);
                            }
                        } else {
                            failed = true;
                            break;
                        }
                    }
                }

                if (!failed) {
                    if (!ptr || check_sector_csum(Vcb, sector, ptr)) {
                        RtlCopyMemory(buf + (i << Vcb->sector_shift), sector, Vcb->superblock.sectorsize);

                        if (!degraded)
                            ERR("recovering from checksum error at %I64x, device %I64x\n", addr + ((uint64_t)i << Vcb->sector_shift), devices[stripe]->devitem.devid);

                        recovered = true;

                        if (rewrite && devices[stripe] && !devices[stripe]->readonly && devices[stripe]->devobj) { // write good data over bad
                            Status = write_data_phys(devices[stripe]->devobj, devices[stripe]->fileobj, ci->stripe[stripe].offset + off,
                                                     sector, Vcb->superblock.sectorsize);
                            if (!NT_SUCCESS(Status)) {
                                WARN("write_data_phys returned %08lx\n", Status);
                                log_device_error(Vcb, devices[stripe], BTRFS_DEV_STAT_WRITE_ERRS);
                                rewrite = false;
                            }
                        }
                    }
                }

                if (!recovered) {
                    if (!reread_sector(Vcb, context, ci, devices, stripe, off, sector, ptr)) {
                        ERR("unrecoverable error at %I64x\n", addr + ((uint64_t)i << Vcb->sector_shift));
                        ExFreePool(sector);
                        return unrecovered_status(context);
                    }

                    RtlCopyMemory(buf + (i << Vcb->sector_shift), sector, Vcb->superblock.sectorsize);
                }
            }

            if (ptr)
                ptr = (uint8_t*)ptr + Vcb->csum_size;
        }

        ExFreePool(sector);
    }

    return STATUS_SUCCESS;
}

void raid6_recover2(uint8_t* sectors, uint16_t num_stripes, ULONG sector_size, uint16_t missing1, uint16_t missing2, uint8_t* out) {
    if (missing1 == num_stripes - 2 || missing2 == num_stripes - 2) { // reconstruct from q and data
        uint16_t missing = missing1 == (num_stripes - 2) ? missing2 : missing1;
        uint16_t stripe;

        stripe = num_stripes - 3;

        if (stripe == missing)
            RtlZeroMemory(out, sector_size);
        else
            RtlCopyMemory(out, sectors + (stripe * sector_size), sector_size);

        while (stripe > 0) { // with three disks there's only one stripe of data
            stripe--;

            galois_double(out, sector_size);

            if (stripe != missing)
                do_xor(out, sectors + (stripe * sector_size), sector_size);
        }

        do_xor(out, sectors + ((num_stripes - 1) * sector_size), sector_size);

        if (missing != 0)
            galois_divpower(out, (uint8_t)missing, sector_size);
    } else { // reconstruct from p and q
        uint16_t x = missing1, y = missing2, stripe;
        uint8_t gyx, gx, denom, a, b, *p, *q, *pxy, *qxy;
        uint32_t j;

        stripe = num_stripes - 3;

        pxy = out + sector_size;
        qxy = out;

        if (stripe == missing1 || stripe == missing2) {
            RtlZeroMemory(qxy, sector_size);
            RtlZeroMemory(pxy, sector_size);
        } else {
            RtlCopyMemory(qxy, sectors + (stripe * sector_size), sector_size);
            RtlCopyMemory(pxy, sectors + (stripe * sector_size), sector_size);
        }

        do {
            stripe--;

            galois_double(qxy, sector_size);

            if (stripe != missing1 && stripe != missing2) {
                do_xor(qxy, sectors + (stripe * sector_size), sector_size);
                do_xor(pxy, sectors + (stripe * sector_size), sector_size);
            }
        } while (stripe > 0);

        gyx = gpow2(y > x ? (y-x) : (255-x+y));
        gx = gpow2(255-x);

        denom = gdiv(1, gyx ^ 1);
        a = gmul(gyx, denom);
        b = gmul(gx, denom);

        p = sectors + ((num_stripes - 2) * sector_size);
        q = sectors + ((num_stripes - 1) * sector_size);

        for (j = 0; j < sector_size; j++) {
            *qxy = gmul(a, *p ^ *pxy) ^ gmul(b, *q ^ *qxy);

            p++;
            q++;
            pxy++;
            qxy++;
        }

        do_xor(out + sector_size, out, sector_size);
        do_xor(out + sector_size, sectors + ((num_stripes - 2) * sector_size), sector_size);
    }
}

static NTSTATUS read_data_raid6(device_extension* Vcb, uint8_t* buf, uint64_t addr, uint32_t length, read_data_context* context, struct btrfs_chunk* ci,
                                device** devices, uint64_t offset, uint64_t generation, chunk* c, bool degraded) {
    NTSTATUS Status;
    bool checksum_error = false;
    uint16_t stripe = 0, j;
    bool no_success = true;

    for (j = 0; j < ci->num_stripes; j++) {
        if (context->stripes[j].status == ReadDataStatus_Success) {
            stripe = j;
            no_success = false;
        }
    }

    if (c) {    // check partial stripes
        LIST_ENTRY* le;
        uint64_t ps_length = (ci->num_stripes - 2) * ci->stripe_len;

        ExAcquireResourceSharedLite(&c->partial_stripes_lock, true);

        le = c->partial_stripes.Flink;
        while (le != &c->partial_stripes) {
            partial_stripe* ps = CONTAINING_RECORD(le, partial_stripe, list_entry);

            if (ps->address + ps_length > addr && ps->address < addr + length) {
                ULONG runlength, index;

                runlength = RtlFindFirstRunClear(&ps->bmp, &index);

                while (runlength != 0) {
                    if (index >= ps->bmplen)
                        break;

                    if (index + runlength >= ps->bmplen) {
                        runlength = ps->bmplen - index;

                        if (runlength == 0)
                            break;
                    }

                    uint64_t runstart = ps->address + (index << Vcb->sector_shift);
                    uint64_t runend = runstart + (runlength << Vcb->sector_shift);
                    uint64_t start = max(runstart, addr);
                    uint64_t end = min(runend, addr + length);

                    if (end > start) {
                        RtlCopyMemory(buf + start - addr, &ps->data[start - ps->address], (ULONG)(end - start));

                        if (context->unread)
                            RtlClearBits(&context->unread_bmp, (ULONG)((start - addr) >> Vcb->sector_shift), (ULONG)((end - start) >> Vcb->sector_shift));
                    }

                    runlength = RtlFindNextForwardRunClear(&ps->bmp, index + runlength, &index);
                }
            } else if (ps->address >= addr + length)
                break;

            le = le->Flink;
        }

        ExReleaseResourceLite(&c->partial_stripes_lock);
    }

    if (context->tree) {
        struct btrfs_header* th = (struct btrfs_header*)buf;

        if (addr != th->bytenr || !check_tree_checksum(Vcb, th)) {
            checksum_error = true;
            if (!no_success && !degraded && devices[stripe])
                log_device_error(Vcb, devices[stripe], BTRFS_DEV_STAT_CORRUPTION_ERRS);
        } else if (generation != 0 && generation != th->generation) {
            checksum_error = true;
            if (!no_success && !degraded && devices[stripe])
                log_device_error(Vcb, devices[stripe], BTRFS_DEV_STAT_GENERATION_ERRS);
        }
    } else if (context->csum) {
        Status = check_csum(Vcb, buf, length >> Vcb->sector_shift, context->csum);

        if (Status == STATUS_CRC_ERROR) {
            if (!degraded)
                WARN("checksum error\n");
            checksum_error = true;
        } else if (!NT_SUCCESS(Status)) {
            ERR("check_csum returned %08lx\n", Status);
            return Status;
        }
    } else if (context->unread)
        checksum_error = true;

    if (!checksum_error)
        return STATUS_SUCCESS;

    if (context->tree) {
        uint8_t* sector;
        uint16_t k, physstripe, parity1, parity2, error_stripe = 0;
        uint64_t off;
        bool recovered = false, failed = false;
        ULONG num_errors = 0;

        sector = alloc_patiently(NonPagedPool, Vcb->superblock.nodesize * (ci->num_stripes + 2));
        if (!sector) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        get_raid0_offset(addr - offset, ci->stripe_len, ci->num_stripes - 2, &off, &stripe);

        parity1 = (((addr - offset) / ((ci->num_stripes - 2) * ci->stripe_len)) + ci->num_stripes - 2) % ci->num_stripes;
        parity2 = (parity1 + 1) % ci->num_stripes;

        physstripe = (parity2 + stripe + 1) % ci->num_stripes;

        j = (parity2 + 1) % ci->num_stripes;

        for (k = 0; k < ci->num_stripes - 1; k++) {
            if (j != physstripe) {
                if (devices[j] && devices[j]->devobj) {
                    Status = sync_read_phys(devices[j]->devobj, devices[j]->fileobj, ci->stripe[j].offset + off, Vcb->superblock.nodesize,
                                            sector + (k * Vcb->superblock.nodesize), false);
                    if (!NT_SUCCESS(Status)) {
                        ERR("sync_read_phys returned %08lx\n", Status);
                        log_device_error(Vcb, devices[j], BTRFS_DEV_STAT_READ_ERRS);
                        num_errors++;
                        error_stripe = k;

                        if (num_errors > 1) {
                            failed = true;
                            break;
                        }
                    }
                } else {
                    num_errors++;
                    error_stripe = k;

                    if (num_errors > 1) {
                        failed = true;
                        break;
                    }
                }
            }

            j = (j + 1) % ci->num_stripes;
        }

        if (!failed) {
            if (num_errors == 0) {
                struct btrfs_header* th = (struct btrfs_header*)(sector + (stripe * Vcb->superblock.nodesize));

                RtlCopyMemory(sector + (stripe * Vcb->superblock.nodesize), sector + ((ci->num_stripes - 2) * Vcb->superblock.nodesize),
                              Vcb->superblock.nodesize);

                for (j = 0; j < ci->num_stripes - 2; j++) {
                    if (j != stripe)
                        do_xor(sector + (stripe * Vcb->superblock.nodesize), sector + (j * Vcb->superblock.nodesize), Vcb->superblock.nodesize);
                }

                if (th->bytenr == addr && check_tree_checksum(Vcb, th) && (generation == 0 || th->generation == generation)) {
                    RtlCopyMemory(buf, sector + (stripe * Vcb->superblock.nodesize), Vcb->superblock.nodesize);

                    if (devices[physstripe] && devices[physstripe]->devobj)
                        ERR("recovering from checksum error at %I64x, device %I64x\n", addr, devices[physstripe]->devitem.devid);

                    recovered = true;

                    if (!Vcb->readonly && devices[physstripe] && devices[physstripe]->devobj && !devices[physstripe]->readonly) { // write good data over bad
                        Status = write_data_phys(devices[physstripe]->devobj, devices[physstripe]->fileobj, ci->stripe[physstripe].offset + off,
                                                 sector + (stripe * Vcb->superblock.nodesize), Vcb->superblock.nodesize);
                        if (!NT_SUCCESS(Status)) {
                            WARN("write_data_phys returned %08lx\n", Status);
                            log_device_error(Vcb, devices[physstripe], BTRFS_DEV_STAT_WRITE_ERRS);
                        }
                    }
                }
            }

            if (!recovered) {
                struct btrfs_header* th = (struct btrfs_header*)(sector + (ci->num_stripes * Vcb->superblock.nodesize));
                bool read_q = false;

                if (devices[parity2] && devices[parity2]->devobj) {
                    Status = sync_read_phys(devices[parity2]->devobj, devices[parity2]->fileobj, ci->stripe[parity2].offset + off,
                                            Vcb->superblock.nodesize, sector + ((ci->num_stripes - 1) * Vcb->superblock.nodesize), false);
                    if (!NT_SUCCESS(Status)) {
                        ERR("sync_read_phys returned %08lx\n", Status);
                        log_device_error(Vcb, devices[parity2], BTRFS_DEV_STAT_READ_ERRS);
                    } else
                        read_q = true;
                }

                if (read_q) {
                    if (num_errors == 1) {
                        raid6_recover2(sector, ci->num_stripes, Vcb->superblock.nodesize, stripe, error_stripe, sector + (ci->num_stripes * Vcb->superblock.nodesize));

                        if (th->bytenr == addr && check_tree_checksum(Vcb, th) && (generation == 0 || th->generation == generation))
                            recovered = true;
                    } else {
                        for (j = 0; j < ci->num_stripes - 1; j++) {
                            if (j != stripe) {
                                raid6_recover2(sector, ci->num_stripes, Vcb->superblock.nodesize, stripe, j, sector + (ci->num_stripes * Vcb->superblock.nodesize));

                                if (th->bytenr == addr && check_tree_checksum(Vcb, th) && (generation == 0 || th->generation == generation)) {
                                    recovered = true;
                                    error_stripe = j;
                                    break;
                                }
                            }
                        }
                    }
                }

                if (recovered) {
                    uint16_t error_stripe_phys = (parity2 + error_stripe + 1) % ci->num_stripes;

                    if (devices[physstripe] && devices[physstripe]->devobj)
                        ERR("recovering from checksum error at %I64x, device %I64x\n", addr, devices[physstripe]->devitem.devid);

                    RtlCopyMemory(buf, sector + (ci->num_stripes * Vcb->superblock.nodesize), Vcb->superblock.nodesize);

                    if (!Vcb->readonly && devices[physstripe] && devices[physstripe]->devobj && !devices[physstripe]->readonly) { // write good data over bad
                        Status = write_data_phys(devices[physstripe]->devobj, devices[physstripe]->fileobj, ci->stripe[physstripe].offset + off,
                                                 sector + (ci->num_stripes * Vcb->superblock.nodesize), Vcb->superblock.nodesize);
                        if (!NT_SUCCESS(Status)) {
                            WARN("write_data_phys returned %08lx\n", Status);
                            log_device_error(Vcb, devices[physstripe], BTRFS_DEV_STAT_WRITE_ERRS);
                        }
                    }

                    if (devices[error_stripe_phys] && devices[error_stripe_phys]->devobj) {
                        if (error_stripe == ci->num_stripes - 2) {
                            ERR("recovering from parity error at %I64x, device %I64x\n", addr, devices[error_stripe_phys]->devitem.devid);

                            log_device_error(Vcb, devices[error_stripe_phys], BTRFS_DEV_STAT_CORRUPTION_ERRS);

                            RtlZeroMemory(sector + ((ci->num_stripes - 2) * Vcb->superblock.nodesize), Vcb->superblock.nodesize);

                            for (j = 0; j < ci->num_stripes - 2; j++) {
                                if (j == stripe) {
                                    do_xor(sector + ((ci->num_stripes - 2) * Vcb->superblock.nodesize), sector + (ci->num_stripes * Vcb->superblock.nodesize),
                                           Vcb->superblock.nodesize);
                                } else {
                                    do_xor(sector + ((ci->num_stripes - 2) * Vcb->superblock.nodesize), sector + (j * Vcb->superblock.nodesize),
                                            Vcb->superblock.nodesize);
                                }
                            }
                        } else {
                            ERR("recovering from checksum error at %I64x, device %I64x\n", addr + ((error_stripe - stripe) * ci->stripe_len),
                                devices[error_stripe_phys]->devitem.devid);

                            log_device_error(Vcb, devices[error_stripe_phys], BTRFS_DEV_STAT_CORRUPTION_ERRS);

                            RtlCopyMemory(sector + (error_stripe * Vcb->superblock.nodesize),
                                          sector + ((ci->num_stripes + 1) * Vcb->superblock.nodesize), Vcb->superblock.nodesize);
                        }
                    }

                    if (!Vcb->readonly && devices[error_stripe_phys] && devices[error_stripe_phys]->devobj && !devices[error_stripe_phys]->readonly) { // write good data over bad
                        Status = write_data_phys(devices[error_stripe_phys]->devobj, devices[error_stripe_phys]->fileobj, ci->stripe[error_stripe_phys].offset + off,
                                                 sector + (error_stripe * Vcb->superblock.nodesize), Vcb->superblock.nodesize);
                        if (!NT_SUCCESS(Status)) {
                            WARN("write_data_phys returned %08lx\n", Status);
                            log_device_error(Vcb, devices[error_stripe_phys], BTRFS_DEV_STAT_WRITE_ERRS);
                        }
                    }
                }
            }
        }

        if (!recovered) {
            ERR("unrecoverable checksum error at %I64x\n", addr);
            ExFreePool(sector);
            return unrecovered_status(context);
        }

        ExFreePool(sector);
    } else {
        ULONG sectors = length >> Vcb->sector_shift;
        uint8_t* sector;
        void* ptr = context->csum;
        bool rewrite = !Vcb->readonly; // cleared if a write fails, as the disk might be beyond repair
        ULONG i;

        sector = alloc_patiently(NonPagedPool, (ci->num_stripes + 2) << Vcb->sector_shift);
        if (!sector) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        for (i = 0; i < sectors; i++) {
            uint64_t off;
            uint16_t physstripe, parity1, parity2;

            get_raid0_offset(addr - offset + ((uint64_t)i << Vcb->sector_shift), ci->stripe_len,
                             ci->num_stripes - 2, &off, &stripe);

            parity1 = (((addr - offset + ((uint64_t)i << Vcb->sector_shift)) / ((ci->num_stripes - 2) * ci->stripe_len)) + ci->num_stripes - 2) % ci->num_stripes;
            parity2 = (parity1 + 1) % ci->num_stripes;

            physstripe = (parity2 + stripe + 1) % ci->num_stripes;

            if (sector_bad(Vcb, context, buf, i, ptr)) {
                uint16_t error_stripe = 0;
                bool recovered = false, failed = false;
                ULONG num_errors = 0;

                if (!sector_unread(context, i) && devices[physstripe] && devices[physstripe]->devobj)
                    log_device_error(Vcb, devices[physstripe], BTRFS_DEV_STAT_READ_ERRS);

                j = (parity2 + 1) % ci->num_stripes;

                for (uint16_t k = 0; k < ci->num_stripes - 1; k++) {
                    if (j != physstripe) {
                        if (devices[j] && devices[j]->devobj) {
                            Status = sync_read_phys(devices[j]->devobj, devices[j]->fileobj, ci->stripe[j].offset + off, Vcb->superblock.sectorsize,
                                                    sector + ((ULONG)k << Vcb->sector_shift), false);
                            if (!NT_SUCCESS(Status)) {
                                ERR("sync_read_phys returned %08lx\n", Status);
                                log_device_error(Vcb, devices[j], BTRFS_DEV_STAT_READ_ERRS);
                                num_errors++;
                                error_stripe = k;

                                if (num_errors > 1) {
                                    failed = true;
                                    break;
                                }
                            }
                        } else {
                            num_errors++;
                            error_stripe = k;

                            if (num_errors > 1) {
                                failed = true;
                                break;
                            }
                        }
                    }

                    j = (j + 1) % ci->num_stripes;
                }

                if (!failed) {
                    if (num_errors == 0) {
                        RtlCopyMemory(sector + ((unsigned int)stripe << Vcb->sector_shift), sector + ((unsigned int)(ci->num_stripes - 2) << Vcb->sector_shift), Vcb->superblock.sectorsize);

                        for (j = 0; j < ci->num_stripes - 2; j++) {
                            if (j != stripe)
                                do_xor(sector + ((unsigned int)stripe << Vcb->sector_shift), sector + ((unsigned int)j << Vcb->sector_shift), Vcb->superblock.sectorsize);
                        }

                        if (!ptr || check_sector_csum(Vcb, sector + ((unsigned int)stripe << Vcb->sector_shift), ptr)) {
                            RtlCopyMemory(buf + (i << Vcb->sector_shift), sector + ((unsigned int)stripe << Vcb->sector_shift), Vcb->superblock.sectorsize);

                            if (devices[physstripe] && devices[physstripe]->devobj)
                                ERR("recovering from checksum error at %I64x, device %I64x\n", addr + ((uint64_t)i << Vcb->sector_shift),
                                    devices[physstripe]->devitem.devid);

                            recovered = true;

                            if (rewrite && devices[physstripe] && devices[physstripe]->devobj && !devices[physstripe]->readonly) { // write good data over bad
                                Status = write_data_phys(devices[physstripe]->devobj, devices[physstripe]->fileobj, ci->stripe[physstripe].offset + off,
                                                         sector + ((unsigned int)stripe << Vcb->sector_shift), Vcb->superblock.sectorsize);
                                if (!NT_SUCCESS(Status)) {
                                    WARN("write_data_phys returned %08lx\n", Status);
                                    log_device_error(Vcb, devices[physstripe], BTRFS_DEV_STAT_WRITE_ERRS);
                                    rewrite = false;
                                }
                            }
                        }
                    }

                    if (!recovered) {
                        bool read_q = false;

                        if (devices[parity2] && devices[parity2]->devobj) {
                            Status = sync_read_phys(devices[parity2]->devobj, devices[parity2]->fileobj, ci->stripe[parity2].offset + off,
                                                    Vcb->superblock.sectorsize, sector + ((unsigned int)(ci->num_stripes - 1) << Vcb->sector_shift), false);
                            if (!NT_SUCCESS(Status)) {
                                ERR("sync_read_phys returned %08lx\n", Status);
                                log_device_error(Vcb, devices[parity2], BTRFS_DEV_STAT_READ_ERRS);
                            } else
                                read_q = true;
                        }

                        if (read_q) {
                            if (num_errors == 1) {
                                raid6_recover2(sector, ci->num_stripes, Vcb->superblock.sectorsize, stripe, error_stripe, sector + ((unsigned int)ci->num_stripes << Vcb->sector_shift));

                                recovered = !ptr || check_sector_csum(Vcb, sector + ((unsigned int)ci->num_stripes << Vcb->sector_shift), ptr);
                            } else {
                                for (j = 0; j < ci->num_stripes - 1; j++) {
                                    if (j != stripe) {
                                        raid6_recover2(sector, ci->num_stripes, Vcb->superblock.sectorsize, stripe, j, sector + ((unsigned int)ci->num_stripes << Vcb->sector_shift));

                                        if (check_sector_csum(Vcb, sector + ((unsigned int)ci->num_stripes << Vcb->sector_shift), ptr)) {
                                            recovered = true;
                                            error_stripe = j;
                                            break;
                                        }
                                    }
                                }
                            }
                        }

                        if (recovered) {
                            uint16_t error_stripe_phys = (parity2 + error_stripe + 1) % ci->num_stripes;

                            if (devices[physstripe] && devices[physstripe]->devobj)
                                ERR("recovering from checksum error at %I64x, device %I64x\n",
                                    addr + ((uint64_t)i << Vcb->sector_shift), devices[physstripe]->devitem.devid);

                            RtlCopyMemory(buf + (i << Vcb->sector_shift), sector + ((unsigned int)ci->num_stripes << Vcb->sector_shift), Vcb->superblock.sectorsize);

                            if (rewrite && devices[physstripe] && devices[physstripe]->devobj && !devices[physstripe]->readonly) { // write good data over bad
                                Status = write_data_phys(devices[physstripe]->devobj, devices[physstripe]->fileobj, ci->stripe[physstripe].offset + off,
                                                         sector + ((unsigned int)ci->num_stripes << Vcb->sector_shift), Vcb->superblock.sectorsize);
                                if (!NT_SUCCESS(Status)) {
                                    WARN("write_data_phys returned %08lx\n", Status);
                                    log_device_error(Vcb, devices[physstripe], BTRFS_DEV_STAT_WRITE_ERRS);
                                    rewrite = false;
                                }
                            }

                            if (devices[error_stripe_phys] && devices[error_stripe_phys]->devobj) {
                                if (error_stripe == ci->num_stripes - 2) {
                                    ERR("recovering from parity error at %I64x, device %I64x\n", addr + ((uint64_t)i << Vcb->sector_shift),
                                        devices[error_stripe_phys]->devitem.devid);

                                    log_device_error(Vcb, devices[error_stripe_phys], BTRFS_DEV_STAT_CORRUPTION_ERRS);

                                    RtlZeroMemory(sector + ((unsigned int)(ci->num_stripes - 2) << Vcb->sector_shift), Vcb->superblock.sectorsize);

                                    for (j = 0; j < ci->num_stripes - 2; j++) {
                                        if (j == stripe) {
                                            do_xor(sector + ((unsigned int)(ci->num_stripes - 2) << Vcb->sector_shift), sector + ((unsigned int)ci->num_stripes << Vcb->sector_shift),
                                                   Vcb->superblock.sectorsize);
                                        } else {
                                            do_xor(sector + ((unsigned int)(ci->num_stripes - 2) << Vcb->sector_shift), sector + ((unsigned int)j << Vcb->sector_shift),
                                                   Vcb->superblock.sectorsize);
                                        }
                                    }
                                } else {
                                    ERR("recovering from checksum error at %I64x, device %I64x\n",
                                        addr + ((uint64_t)i << Vcb->sector_shift) + ((error_stripe - stripe) * ci->stripe_len),
                                        devices[error_stripe_phys]->devitem.devid);

                                    log_device_error(Vcb, devices[error_stripe_phys], BTRFS_DEV_STAT_CORRUPTION_ERRS);

                                    RtlCopyMemory(sector + ((unsigned int)error_stripe << Vcb->sector_shift),
                                                  sector + ((unsigned int)(ci->num_stripes + 1) << Vcb->sector_shift), Vcb->superblock.sectorsize);
                                }
                            }

                            if (rewrite && devices[error_stripe_phys] && devices[error_stripe_phys]->devobj && !devices[error_stripe_phys]->readonly) { // write good data over bad
                                Status = write_data_phys(devices[error_stripe_phys]->devobj, devices[error_stripe_phys]->fileobj, ci->stripe[error_stripe_phys].offset + off,
                                                         sector + ((unsigned int)error_stripe << Vcb->sector_shift), Vcb->superblock.sectorsize);
                                if (!NT_SUCCESS(Status)) {
                                    WARN("write_data_phys returned %08lx\n", Status);
                                    log_device_error(Vcb, devices[error_stripe_phys], BTRFS_DEV_STAT_WRITE_ERRS);
                                    rewrite = false;
                                }
                            }
                        }
                    }
                }

                if (!recovered) {
                    if (!reread_sector(Vcb, context, ci, devices, physstripe, off, sector, ptr)) {
                        ERR("unrecoverable error at %I64x\n", addr + ((uint64_t)i << Vcb->sector_shift));
                        ExFreePool(sector);
                        return unrecovered_status(context);
                    }

                    RtlCopyMemory(buf + (i << Vcb->sector_shift), sector, Vcb->superblock.sectorsize);
                }
            }

            if (ptr)
                ptr = (uint8_t*)ptr + Vcb->csum_size;
        }

        ExFreePool(sector);
    }

    return STATUS_SUCCESS;
}

// If buf points into a request's buffer, returns an MDL for that part of it. This only works for buffers that
// nobody else uses at the same time. For paging reads the memory manager can use a dummy page several times
// over, even for different requests, in place of pages it already has.
static PMDL get_part_of_request(PIRP Irp, uint8_t* buf, uint32_t length) {
    uint8_t* start;
    uint8_t* va;
    PMDL mdl;

    if (!Irp || !Irp->MdlAddress || Irp->Flags & IRP_PAGING_IO)
        return NULL;

    start = MmGetSystemAddressForMdlSafe(Irp->MdlAddress, NormalPagePriority);

    if (!start || buf < start || (size_t)(buf - start) + length > MmGetMdlByteCount(Irp->MdlAddress))
        return NULL;

    va = (uint8_t*)MmGetMdlVirtualAddress(Irp->MdlAddress) + (buf - start);

    mdl = alloc_mdl_patiently(va, length);
    if (mdl)
        IoBuildPartialMdl(Irp->MdlAddress, mdl, va, length);

    return mdl;
}

// Returns which of count copies to read, starting with first, or count if all of their devices are missing.
// Without a checksum we can't tell if a copy is out of date. In that case prefer devices that have never
// missed a write.
static uint16_t choose_copy(device* const* devices, uint16_t count, uint16_t first, bool checked) {
    uint16_t n, found = count;

    for (n = 0; n < count; n++) {
        uint16_t i = (first + n) % count;

        if (!devices[i] || !devices[i]->devobj)
            continue;

        if (checked || (devices[i]->stats[BTRFS_DEV_STAT_WRITE_ERRS] == 0 && devices[i]->stats[BTRFS_DEV_STAT_FLUSH_ERRS] == 0))
            return i;

        if (found == count)
            found = i;
    }

    return found;
}

NTSTATUS read_data(_In_ device_extension* Vcb, _In_ uint64_t addr, _In_ uint32_t length, _In_reads_bytes_opt_(length*sizeof(uint32_t)/Vcb->superblock.sectorsize) void* csum,
                   _In_ bool is_tree, _Out_writes_bytes_(length) uint8_t* buf, _In_opt_ chunk* c, _Out_opt_ chunk** pc, _In_opt_ PIRP Irp, _In_ uint64_t generation, _In_ bool file_read,
                   _In_ ULONG priority) {
    struct btrfs_chunk* ci;
    read_data_context context;
    uint64_t type, offset, total_reading = 0;
    NTSTATUS Status;
    device** devices = NULL;
    uint16_t i, startoffstripe, allowed_missing, missing_devices = 0;
    uint8_t* dummypage = NULL;
    PMDL dummy_mdl = NULL, master_mdl = NULL;
    read_data_stripe** raid10_stripes = NULL;
    bool need_to_wait, straight, again = false;
    uint64_t lockaddr, locklen;

    if (!is_tree)
        wait_for_side_writes(Vcb, addr, length);

    if (Vcb->log_to_phys_loaded) {
        if (!c) {
            c = get_chunk_from_address(Vcb, addr);

            if (!c) {
                ERR("get_chunk_from_address failed\n");
                return STATUS_INTERNAL_ERROR;
            }
        }

        ci = c->chunk_item;
        offset = c->offset;
        devices = c->devices;

        if (pc)
            *pc = c;
    } else {
        LIST_ENTRY* le = Vcb->sys_chunks.Flink;

        ci = NULL;

        c = NULL;
        while (le != &Vcb->sys_chunks) {
            sys_chunk* sc = CONTAINING_RECORD(le, sys_chunk, list_entry);

            if (sc->key.objectid == 0x100 && sc->key.type == BTRFS_CHUNK_ITEM_KEY && sc->key.offset <= addr) {
                struct btrfs_chunk* chunk_item = sc->data;

                if ((addr - sc->key.offset) < chunk_item->length && chunk_item->num_stripes > 0) {
                    ci = chunk_item;
                    offset = sc->key.offset;

                    devices = alloc_patiently(NonPagedPool, sizeof(device*) * ci->num_stripes);
                    if (!devices) {
                        ERR("out of memory\n");
                        return STATUS_INSUFFICIENT_RESOURCES;
                    }

                    for (i = 0; i < ci->num_stripes; i++) {
                        devices[i] = find_device_from_uuid(Vcb, chunk_item->stripe[i].dev_uuid);
                    }

                    break;
                }
            }

            le = le->Flink;
        }

        if (!ci) {
            ERR("could not find chunk for %I64x in bootstrap\n", addr);
            return STATUS_INTERNAL_ERROR;
        }

        if (pc)
            *pc = NULL;
    }

    if (ci->type & BTRFS_BLOCK_GROUP_DUP) {
        type = BTRFS_BLOCK_GROUP_DUP;
        allowed_missing = ci->num_stripes - 1;
    } else if (ci->type & BTRFS_BLOCK_GROUP_RAID0) {
        type = BTRFS_BLOCK_GROUP_RAID0;
        allowed_missing = 0;
    } else if (ci->type & BTRFS_BLOCK_GROUP_RAID1) {
        type = BTRFS_BLOCK_GROUP_DUP;
        allowed_missing = 1;
    } else if (ci->type & BTRFS_BLOCK_GROUP_RAID10) {
        type = BTRFS_BLOCK_GROUP_RAID10;
        allowed_missing = 1;
    } else if (ci->type & BTRFS_BLOCK_GROUP_RAID5) {
        type = BTRFS_BLOCK_GROUP_RAID5;
        allowed_missing = 1;
    } else if (ci->type & BTRFS_BLOCK_GROUP_RAID6) {
        type = BTRFS_BLOCK_GROUP_RAID6;
        allowed_missing = 2;
    } else if (ci->type & BTRFS_BLOCK_GROUP_RAID1C3) {
        type = BTRFS_BLOCK_GROUP_DUP;
        allowed_missing = 2;
    } else if (ci->type & BTRFS_BLOCK_GROUP_RAID1C4) {
        type = BTRFS_BLOCK_GROUP_DUP;
        allowed_missing = 3;
    } else { // SINGLE
        type = BTRFS_BLOCK_GROUP_DUP;
        allowed_missing = 0;
    }

    // Stripes have to be assembled from whole pages, as in prepare_raid0_write.
    if (type != BTRFS_BLOCK_GROUP_DUP && (ULONG_PTR)buf % PAGE_SIZE != 0)
        file_read = true;

    RtlZeroMemory(&context, sizeof(read_data_context));
    KeInitializeEvent(&context.Event, NotificationEvent, false);

    context.stripes = alloc_patiently(NonPagedPool, sizeof(read_data_stripe) * ci->num_stripes);
    if (!context.stripes) {
        ERR("out of memory\n");

        if (!Vcb->log_to_phys_loaded)
            ExFreePool(devices);

        return STATUS_INSUFFICIENT_RESOURCES;
    }

    if (c && (type == BTRFS_BLOCK_GROUP_RAID5 || type == BTRFS_BLOCK_GROUP_RAID6)) {
        get_raid56_lock_range(c, addr, length, &lockaddr, &locklen);

        Status = chunk_lock_range(Vcb, c, lockaddr, locklen);
        if (!NT_SUCCESS(Status)) {
            ExFreePool(context.stripes);
            return Status;
        }
    }

    RtlZeroMemory(context.stripes, sizeof(read_data_stripe) * ci->num_stripes);

    context.buflen = length;
    context.num_stripes = ci->num_stripes;
    context.stripes_left = context.num_stripes;
    context.sector_size = Vcb->superblock.sectorsize;
    context.csum = csum;
    context.tree = is_tree;
    context.type = type;

    if (type == BTRFS_BLOCK_GROUP_RAID0) {
        uint64_t startoff, endoff;
        uint16_t endoffstripe, stripe;
        uint32_t *stripeoff, pos;
        PFN_NUMBER* pfns;

        // FIXME - test this still works if page size isn't the same as sector size

        // This relies on the fact that MDLs are followed in memory by the page file numbers,
        // so with a bit of jiggery-pokery you can trick your disks into deinterlacing your RAID0
        // data for you without doing a memcpy yourself.
        // MDLs are officially opaque, so this might very well break in future versions of Windows.

        get_raid0_offset(addr - offset, ci->stripe_len, ci->num_stripes, &startoff, &startoffstripe);
        get_raid0_offset(addr + length - offset - 1, ci->stripe_len, ci->num_stripes, &endoff, &endoffstripe);

        if (file_read) {
            // Unfortunately we can't avoid doing at least one memcpy, as Windows can give us an MDL
            // with duplicated dummy PFNs, which confuse check_csum. Ah well.
            // See https://msdn.microsoft.com/en-us/library/windows/hardware/Dn614012.aspx if you're interested.

            context.va = alloc_patiently(NonPagedPool, length);

            if (!context.va) {
                ERR("out of memory\n");
                Status = STATUS_INSUFFICIENT_RESOURCES;
                goto exit;
            }
        } else
            context.va = buf;

        master_mdl = alloc_mdl_patiently(context.va, length);
        if (!master_mdl) {
            ERR("out of memory\n");
            Status = STATUS_INSUFFICIENT_RESOURCES;
            goto exit;
        }

        Status = lock_pages_patiently(master_mdl, IoWriteAccess);
        if (!NT_SUCCESS(Status)) {
            ERR("lock_pages_patiently returned %08lx\n", Status);
            goto exit;
        }

        pfns = (PFN_NUMBER*)(master_mdl + 1);

        for (i = 0; i < ci->num_stripes; i++) {
            if (startoffstripe > i)
                context.stripes[i].stripestart = startoff - (startoff % ci->stripe_len) + ci->stripe_len;
            else if (startoffstripe == i)
                context.stripes[i].stripestart = startoff;
            else
                context.stripes[i].stripestart = startoff - (startoff % ci->stripe_len);

            if (endoffstripe > i)
                context.stripes[i].stripeend = endoff - (endoff % ci->stripe_len) + ci->stripe_len;
            else if (endoffstripe == i)
                context.stripes[i].stripeend = endoff + 1;
            else
                context.stripes[i].stripeend = endoff - (endoff % ci->stripe_len);

            if (context.stripes[i].stripestart != context.stripes[i].stripeend) {
                context.stripes[i].mdl = alloc_mdl_patiently(context.va, (ULONG)(context.stripes[i].stripeend - context.stripes[i].stripestart));

                if (!context.stripes[i].mdl) {
                    ERR("IoAllocateMdl failed\n");
                    Status = STATUS_INSUFFICIENT_RESOURCES;
                    goto exit;
                }
            }
        }

        stripeoff = alloc_patiently(NonPagedPool, sizeof(uint32_t) * ci->num_stripes);
        if (!stripeoff) {
            ERR("out of memory\n");
            Status = STATUS_INSUFFICIENT_RESOURCES;
            goto exit;
        }

        RtlZeroMemory(stripeoff, sizeof(uint32_t) * ci->num_stripes);

        pos = 0;
        stripe = startoffstripe;
        while (pos < length) {
            PFN_NUMBER* stripe_pfns = (PFN_NUMBER*)(context.stripes[stripe].mdl + 1);

            if (pos == 0) {
                uint32_t readlen = (uint32_t)min(context.stripes[stripe].stripeend - context.stripes[stripe].stripestart, ci->stripe_len - (context.stripes[stripe].stripestart % ci->stripe_len));

                RtlCopyMemory(stripe_pfns, pfns, readlen * sizeof(PFN_NUMBER) >> PAGE_SHIFT);

                stripeoff[stripe] += readlen;
                pos += readlen;
            } else if (length - pos < ci->stripe_len) {
                RtlCopyMemory(&stripe_pfns[stripeoff[stripe] >> PAGE_SHIFT], &pfns[pos >> PAGE_SHIFT], (length - pos) * sizeof(PFN_NUMBER) >> PAGE_SHIFT);

                pos = length;
            } else {
                RtlCopyMemory(&stripe_pfns[stripeoff[stripe] >> PAGE_SHIFT], &pfns[pos >> PAGE_SHIFT], (ULONG)(ci->stripe_len * sizeof(PFN_NUMBER) >> PAGE_SHIFT));

                stripeoff[stripe] += (uint32_t)ci->stripe_len;
                pos += (uint32_t)ci->stripe_len;
            }

            stripe = (stripe + 1) % ci->num_stripes;
        }

        ExFreePool(stripeoff);
    } else if (type == BTRFS_BLOCK_GROUP_RAID10) {
        uint64_t startoff, endoff;
        uint16_t endoffstripe, j, stripe;
        ULONG orig_ls;
        PFN_NUMBER* pfns;
        uint32_t* stripeoff, pos;
        read_data_stripe** stripes;

        if (c)
            orig_ls = c->last_stripe;
        else
            orig_ls = 0;

        get_raid0_offset(addr - offset, ci->stripe_len, ci->num_stripes / ci->sub_stripes, &startoff, &startoffstripe);
        get_raid0_offset(addr + length - offset - 1, ci->stripe_len, ci->num_stripes / ci->sub_stripes, &endoff, &endoffstripe);

        if ((ci->num_stripes % ci->sub_stripes) != 0) {
            ERR("chunk %I64x: num_stripes %x was not a multiple of sub_stripes %x!\n", offset, ci->num_stripes, ci->sub_stripes);
            Status = STATUS_INTERNAL_ERROR;
            goto exit;
        }

        if (file_read) {
            context.va = alloc_patiently(NonPagedPool, length);

            if (!context.va) {
                ERR("out of memory\n");
                Status = STATUS_INSUFFICIENT_RESOURCES;
                goto exit;
            }
        } else
            context.va = buf;

        context.firstoff = (uint16_t)((startoff % ci->stripe_len) >> Vcb->sector_shift);
        context.startoffstripe = startoffstripe;
        context.sectors_per_stripe = (uint16_t)(ci->stripe_len >> Vcb->sector_shift);

        startoffstripe *= ci->sub_stripes;
        endoffstripe *= ci->sub_stripes;

        if (c)
            c->last_stripe = (orig_ls + 1) % ci->sub_stripes;

        master_mdl = alloc_mdl_patiently(context.va, length);
        if (!master_mdl) {
            ERR("out of memory\n");
            Status = STATUS_INSUFFICIENT_RESOURCES;
            goto exit;
        }

        Status = lock_pages_patiently(master_mdl, IoWriteAccess);
        if (!NT_SUCCESS(Status)) {
            ERR("lock_pages_patiently returned %08lx\n", Status);
            goto exit;
        }

        pfns = (PFN_NUMBER*)(master_mdl + 1);

        stripes = raid10_stripes = alloc_patiently(NonPagedPool, sizeof(read_data_stripe*) * ci->num_stripes / ci->sub_stripes);
        if (!stripes) {
            ERR("out of memory\n");
            Status = STATUS_INSUFFICIENT_RESOURCES;
            goto exit;
        }

        RtlZeroMemory(stripes, sizeof(read_data_stripe*) * ci->num_stripes / ci->sub_stripes);

        for (i = 0; i < ci->num_stripes; i += ci->sub_stripes) {
            uint64_t sstart, send;
            uint16_t copy = choose_copy(&devices[i], ci->sub_stripes, (uint16_t)orig_ls, csum || is_tree);

            if (copy == ci->sub_stripes) {
                ERR("could not find stripe to read\n");
                Status = STATUS_DEVICE_NOT_READY;
                goto exit;
            }

            if (startoffstripe > i)
                sstart = startoff - (startoff % ci->stripe_len) + ci->stripe_len;
            else if (startoffstripe == i)
                sstart = startoff;
            else
                sstart = startoff - (startoff % ci->stripe_len);

            if (endoffstripe > i)
                send = endoff - (endoff % ci->stripe_len) + ci->stripe_len;
            else if (endoffstripe == i)
                send = endoff + 1;
            else
                send = endoff - (endoff % ci->stripe_len);

            for (j = 0; j < ci->sub_stripes; j++) {
                if (j == copy) {
                    context.stripes[i+j].stripestart = sstart;
                    context.stripes[i+j].stripeend = send;
                    stripes[i / ci->sub_stripes] = &context.stripes[i+j];

                    if (sstart != send) {
                        context.stripes[i+j].mdl = alloc_mdl_patiently(context.va, (ULONG)(send - sstart));

                        if (!context.stripes[i+j].mdl) {
                            ERR("IoAllocateMdl failed\n");
                            Status = STATUS_INSUFFICIENT_RESOURCES;
                            goto exit;
                        }
                    }
                } else
                    context.stripes[i+j].status = ReadDataStatus_Skip;
            }
        }

        stripeoff = alloc_patiently(NonPagedPool, sizeof(uint32_t) * ci->num_stripes / ci->sub_stripes);
        if (!stripeoff) {
            ERR("out of memory\n");
            Status = STATUS_INSUFFICIENT_RESOURCES;
            goto exit;
        }

        RtlZeroMemory(stripeoff, sizeof(uint32_t) * ci->num_stripes / ci->sub_stripes);

        pos = 0;
        stripe = startoffstripe / ci->sub_stripes;
        while (pos < length) {
            PFN_NUMBER* stripe_pfns = (PFN_NUMBER*)(stripes[stripe]->mdl + 1);

            if (pos == 0) {
                uint32_t readlen = (uint32_t)min(stripes[stripe]->stripeend - stripes[stripe]->stripestart,
                                             ci->stripe_len - (stripes[stripe]->stripestart % ci->stripe_len));

                RtlCopyMemory(stripe_pfns, pfns, readlen * sizeof(PFN_NUMBER) >> PAGE_SHIFT);

                stripeoff[stripe] += readlen;
                pos += readlen;
            } else if (length - pos < ci->stripe_len) {
                RtlCopyMemory(&stripe_pfns[stripeoff[stripe] >> PAGE_SHIFT], &pfns[pos >> PAGE_SHIFT], (length - pos) * sizeof(PFN_NUMBER) >> PAGE_SHIFT);

                pos = length;
            } else {
                RtlCopyMemory(&stripe_pfns[stripeoff[stripe] >> PAGE_SHIFT], &pfns[pos >> PAGE_SHIFT], (ULONG)(ci->stripe_len * sizeof(PFN_NUMBER) >> PAGE_SHIFT));

                stripeoff[stripe] += (ULONG)ci->stripe_len;
                pos += (ULONG)ci->stripe_len;
            }

            stripe = (stripe + 1) % (ci->num_stripes / ci->sub_stripes);
        }

        ExFreePool(stripeoff);
    } else if (type == BTRFS_BLOCK_GROUP_DUP) {
        bool take_turns = c && !(ci->type & BTRFS_BLOCK_GROUP_DUP); // these copies are on the same disk, which would have to seek

        i = choose_copy(devices, ci->num_stripes, take_turns ? c->last_stripe : 0, csum || is_tree);

        if (i == ci->num_stripes) {
            ERR("no devices available to service request\n");
            Status = STATUS_DEVICE_NOT_READY;
            goto exit;
        }

        if (take_turns)
            c->last_stripe = (i + 1) % ci->num_stripes;

        context.stripes[i].stripestart = addr - offset;
        context.stripes[i].stripeend = context.stripes[i].stripestart + length;

        if (file_read) {
            context.stripes[i].mdl = get_part_of_request(Irp, buf, length);

            if (context.stripes[i].mdl)
                file_read = false;
        }

        if (context.stripes[i].mdl)
            TRACE("reading into the request's own pages\n");
        else if (file_read) {
            context.va = alloc_patiently(NonPagedPool, length);

            if (!context.va) {
                ERR("out of memory\n");
                Status = STATUS_INSUFFICIENT_RESOURCES;
                goto exit;
            }

            context.stripes[i].mdl = alloc_mdl_patiently(context.va, length);
            if (!context.stripes[i].mdl) {
                ERR("IoAllocateMdl failed\n");
                Status = STATUS_INSUFFICIENT_RESOURCES;
                goto exit;
            }

            MmBuildMdlForNonPagedPool(context.stripes[i].mdl);
        } else {
            context.stripes[i].mdl = alloc_mdl_patiently(buf, length);

            if (!context.stripes[i].mdl) {
                ERR("IoAllocateMdl failed\n");
                Status = STATUS_INSUFFICIENT_RESOURCES;
                goto exit;
            }

            Status = lock_pages_patiently(context.stripes[i].mdl, IoWriteAccess);
            if (!NT_SUCCESS(Status)) {
                ERR("lock_pages_patiently returned %08lx\n", Status);
                goto exit;
            }
        }
    } else if (type == BTRFS_BLOCK_GROUP_RAID5) {
        uint64_t startoff, endoff;
        uint16_t endoffstripe, parity;
        uint32_t *stripeoff, pos;
        PFN_NUMBER *pfns, dummy = 0;
        bool need_dummy = false;

        get_raid0_offset(addr - offset, ci->stripe_len, ci->num_stripes - 1, &startoff, &startoffstripe);
        get_raid0_offset(addr + length - offset - 1, ci->stripe_len, ci->num_stripes - 1, &endoff, &endoffstripe);

        if (file_read) {
            context.va = alloc_patiently(NonPagedPool, length);

            if (!context.va) {
                ERR("out of memory\n");
                Status = STATUS_INSUFFICIENT_RESOURCES;
                goto exit;
            }
        } else
            context.va = buf;

        master_mdl = alloc_mdl_patiently(context.va, length);
        if (!master_mdl) {
            ERR("out of memory\n");
            Status = STATUS_INSUFFICIENT_RESOURCES;
            goto exit;
        }

        Status = lock_pages_patiently(master_mdl, IoWriteAccess);
        if (!NT_SUCCESS(Status)) {
            ERR("lock_pages_patiently returned %08lx\n", Status);
            goto exit;
        }

        pfns = (PFN_NUMBER*)(master_mdl + 1);

        pos = 0;
        while (pos < length) {
            parity = (((addr - offset + pos) / ((ci->num_stripes - 1) * ci->stripe_len)) + ci->num_stripes - 1) % ci->num_stripes;

            if (pos == 0) {
                uint16_t stripe = (parity + startoffstripe + 1) % ci->num_stripes;
                ULONG skip, readlen;

                i = startoffstripe;
                while (stripe != parity) {
                    if (i == startoffstripe) {
                        readlen = min(length, (ULONG)(ci->stripe_len - (startoff % ci->stripe_len)));

                        context.stripes[stripe].stripestart = startoff;
                        context.stripes[stripe].stripeend = startoff + readlen;

                        pos += readlen;

                        if (pos == length)
                            break;
                    } else {
                        readlen = min(length - pos, (ULONG)ci->stripe_len);

                        context.stripes[stripe].stripestart = startoff - (startoff % ci->stripe_len);
                        context.stripes[stripe].stripeend = context.stripes[stripe].stripestart + readlen;

                        pos += readlen;

                        if (pos == length)
                            break;
                    }

                    i++;
                    stripe = (stripe + 1) % ci->num_stripes;
                }

                if (pos == length)
                    break;

                for (i = 0; i < startoffstripe; i++) {
                    uint16_t stripe2 = (parity + i + 1) % ci->num_stripes;

                    context.stripes[stripe2].stripestart = context.stripes[stripe2].stripeend = startoff - (startoff % ci->stripe_len) + ci->stripe_len;
                }

                context.stripes[parity].stripestart = context.stripes[parity].stripeend = startoff - (startoff % ci->stripe_len) + ci->stripe_len;

                if (length - pos > ci->num_stripes * (ci->num_stripes - 1) * ci->stripe_len) {
                    skip = (ULONG)(((length - pos) / (ci->num_stripes * (ci->num_stripes - 1) * ci->stripe_len)) - 1);

                    for (i = 0; i < ci->num_stripes; i++) {
                        context.stripes[i].stripeend += skip * ci->num_stripes * ci->stripe_len;
                    }

                    pos += (uint32_t)(skip * (ci->num_stripes - 1) * ci->num_stripes * ci->stripe_len);
                    need_dummy = true;
                }
            } else if (length - pos >= ci->stripe_len * (ci->num_stripes - 1)) {
                for (i = 0; i < ci->num_stripes; i++) {
                    context.stripes[i].stripeend += ci->stripe_len;
                }

                pos += (uint32_t)(ci->stripe_len * (ci->num_stripes - 1));
                need_dummy = true;
            } else {
                uint16_t stripe = (parity + 1) % ci->num_stripes;

                i = 0;
                while (stripe != parity) {
                    if (endoffstripe == i) {
                        context.stripes[stripe].stripeend = endoff + 1;
                        break;
                    } else if (endoffstripe > i)
                        context.stripes[stripe].stripeend = endoff - (endoff % ci->stripe_len) + ci->stripe_len;

                    i++;
                    stripe = (stripe + 1) % ci->num_stripes;
                }

                break;
            }
        }

        for (i = 0; i < ci->num_stripes; i++) {
            if (context.stripes[i].stripestart != context.stripes[i].stripeend) {
                context.stripes[i].mdl = alloc_mdl_patiently(context.va, (ULONG)(context.stripes[i].stripeend - context.stripes[i].stripestart));

                if (!context.stripes[i].mdl) {
                    ERR("IoAllocateMdl failed\n");
                    Status = STATUS_INSUFFICIENT_RESOURCES;
                    goto exit;
                }
            }
        }

        if (need_dummy) {
            dummypage = alloc_patiently(NonPagedPool, PAGE_SIZE);
            if (!dummypage) {
                ERR("out of memory\n");
                Status = STATUS_INSUFFICIENT_RESOURCES;
                goto exit;
            }

            dummy_mdl = alloc_mdl_patiently(dummypage, PAGE_SIZE);
            if (!dummy_mdl) {
                ERR("IoAllocateMdl failed\n");
                Status = STATUS_INSUFFICIENT_RESOURCES;
                goto exit;
            }

            MmBuildMdlForNonPagedPool(dummy_mdl);

            dummy = *(PFN_NUMBER*)(dummy_mdl + 1);
        }

        stripeoff = alloc_patiently(NonPagedPool, sizeof(uint32_t) * ci->num_stripes);
        if (!stripeoff) {
            ERR("out of memory\n");
            Status = STATUS_INSUFFICIENT_RESOURCES;
            goto exit;
        }

        RtlZeroMemory(stripeoff, sizeof(uint32_t) * ci->num_stripes);

        pos = 0;

        while (pos < length) {
            PFN_NUMBER* stripe_pfns;

            parity = (((addr - offset + pos) / ((ci->num_stripes - 1) * ci->stripe_len)) + ci->num_stripes - 1) % ci->num_stripes;

            if (pos == 0) {
                uint16_t stripe = (parity + startoffstripe + 1) % ci->num_stripes;
                uint32_t readlen = min(length - pos, (uint32_t)min(context.stripes[stripe].stripeend - context.stripes[stripe].stripestart,
                                                       ci->stripe_len - (context.stripes[stripe].stripestart % ci->stripe_len)));

                stripe_pfns = (PFN_NUMBER*)(context.stripes[stripe].mdl + 1);

                RtlCopyMemory(stripe_pfns, pfns, readlen * sizeof(PFN_NUMBER) >> PAGE_SHIFT);

                stripeoff[stripe] = readlen;
                pos += readlen;

                stripe = (stripe + 1) % ci->num_stripes;

                while (stripe != parity) {
                    stripe_pfns = (PFN_NUMBER*)(context.stripes[stripe].mdl + 1);
                    readlen = min(length - pos, (uint32_t)min(context.stripes[stripe].stripeend - context.stripes[stripe].stripestart, ci->stripe_len));

                    if (readlen == 0)
                        break;

                    RtlCopyMemory(stripe_pfns, &pfns[pos >> PAGE_SHIFT], readlen * sizeof(PFN_NUMBER) >> PAGE_SHIFT);

                    stripeoff[stripe] = readlen;
                    pos += readlen;

                    stripe = (stripe + 1) % ci->num_stripes;
                }
            } else if (length - pos >= ci->stripe_len * (ci->num_stripes - 1)) {
                uint16_t stripe = (parity + 1) % ci->num_stripes;
                ULONG k;

                while (stripe != parity) {
                    stripe_pfns = (PFN_NUMBER*)(context.stripes[stripe].mdl + 1);

                    RtlCopyMemory(&stripe_pfns[stripeoff[stripe] >> PAGE_SHIFT], &pfns[pos >> PAGE_SHIFT], (ULONG)(ci->stripe_len * sizeof(PFN_NUMBER) >> PAGE_SHIFT));

                    stripeoff[stripe] += (uint32_t)ci->stripe_len;
                    pos += (uint32_t)ci->stripe_len;

                    stripe = (stripe + 1) % ci->num_stripes;
                }

                stripe_pfns = (PFN_NUMBER*)(context.stripes[parity].mdl + 1);

                for (k = 0; k < ci->stripe_len >> PAGE_SHIFT; k++) {
                    stripe_pfns[stripeoff[parity] >> PAGE_SHIFT] = dummy;
                    stripeoff[parity] += PAGE_SIZE;
                }
            } else {
                uint16_t stripe = (parity + 1) % ci->num_stripes;
                uint32_t readlen;

                while (pos < length) {
                    stripe_pfns = (PFN_NUMBER*)(context.stripes[stripe].mdl + 1);
                    readlen = min(length - pos, (ULONG)min(context.stripes[stripe].stripeend - context.stripes[stripe].stripestart, ci->stripe_len));

                    if (readlen == 0)
                        break;

                    RtlCopyMemory(&stripe_pfns[stripeoff[stripe] >> PAGE_SHIFT], &pfns[pos >> PAGE_SHIFT], readlen * sizeof(PFN_NUMBER) >> PAGE_SHIFT);

                    stripeoff[stripe] += readlen;
                    pos += readlen;

                    stripe = (stripe + 1) % ci->num_stripes;
                }
            }
        }

        ExFreePool(stripeoff);
    } else if (type == BTRFS_BLOCK_GROUP_RAID6) {
        uint64_t startoff, endoff;
        uint16_t endoffstripe, parity1;
        uint32_t *stripeoff, pos;
        PFN_NUMBER *pfns, dummy = 0;
        bool need_dummy = false;

        get_raid0_offset(addr - offset, ci->stripe_len, ci->num_stripes - 2, &startoff, &startoffstripe);
        get_raid0_offset(addr + length - offset - 1, ci->stripe_len, ci->num_stripes - 2, &endoff, &endoffstripe);

        if (file_read) {
            context.va = alloc_patiently(NonPagedPool, length);

            if (!context.va) {
                ERR("out of memory\n");
                Status = STATUS_INSUFFICIENT_RESOURCES;
                goto exit;
            }
        } else
            context.va = buf;

        master_mdl = alloc_mdl_patiently(context.va, length);
        if (!master_mdl) {
            ERR("out of memory\n");
            Status = STATUS_INSUFFICIENT_RESOURCES;
            goto exit;
        }

        Status = lock_pages_patiently(master_mdl, IoWriteAccess);
        if (!NT_SUCCESS(Status)) {
            ERR("lock_pages_patiently returned %08lx\n", Status);
            goto exit;
        }

        pfns = (PFN_NUMBER*)(master_mdl + 1);

        pos = 0;
        while (pos < length) {
            parity1 = (((addr - offset + pos) / ((ci->num_stripes - 2) * ci->stripe_len)) + ci->num_stripes - 2) % ci->num_stripes;

            if (pos == 0) {
                uint16_t stripe = (parity1 + startoffstripe + 2) % ci->num_stripes, parity2;
                ULONG skip, readlen;

                i = startoffstripe;
                while (stripe != parity1) {
                    if (i == startoffstripe) {
                        readlen = (ULONG)min(length, ci->stripe_len - (startoff % ci->stripe_len));

                        context.stripes[stripe].stripestart = startoff;
                        context.stripes[stripe].stripeend = startoff + readlen;

                        pos += readlen;

                        if (pos == length)
                            break;
                    } else {
                        readlen = min(length - pos, (ULONG)ci->stripe_len);

                        context.stripes[stripe].stripestart = startoff - (startoff % ci->stripe_len);
                        context.stripes[stripe].stripeend = context.stripes[stripe].stripestart + readlen;

                        pos += readlen;

                        if (pos == length)
                            break;
                    }

                    i++;
                    stripe = (stripe + 1) % ci->num_stripes;
                }

                if (pos == length)
                    break;

                for (i = 0; i < startoffstripe; i++) {
                    uint16_t stripe2 = (parity1 + i + 2) % ci->num_stripes;

                    context.stripes[stripe2].stripestart = context.stripes[stripe2].stripeend = startoff - (startoff % ci->stripe_len) + ci->stripe_len;
                }

                context.stripes[parity1].stripestart = context.stripes[parity1].stripeend = startoff - (startoff % ci->stripe_len) + ci->stripe_len;

                parity2 = (parity1 + 1) % ci->num_stripes;
                context.stripes[parity2].stripestart = context.stripes[parity2].stripeend = startoff - (startoff % ci->stripe_len) + ci->stripe_len;

                if (length - pos > ci->num_stripes * (ci->num_stripes - 2) * ci->stripe_len) {
                    skip = (ULONG)(((length - pos) / (ci->num_stripes * (ci->num_stripes - 2) * ci->stripe_len)) - 1);

                    for (i = 0; i < ci->num_stripes; i++) {
                        context.stripes[i].stripeend += skip * ci->num_stripes * ci->stripe_len;
                    }

                    pos += (uint32_t)(skip * (ci->num_stripes - 2) * ci->num_stripes * ci->stripe_len);
                    need_dummy = true;
                }
            } else if (length - pos >= ci->stripe_len * (ci->num_stripes - 2)) {
                for (i = 0; i < ci->num_stripes; i++) {
                    context.stripes[i].stripeend += ci->stripe_len;
                }

                pos += (uint32_t)(ci->stripe_len * (ci->num_stripes - 2));
                need_dummy = true;
            } else {
                uint16_t stripe = (parity1 + 2) % ci->num_stripes;

                i = 0;
                while (stripe != parity1) {
                    if (endoffstripe == i) {
                        context.stripes[stripe].stripeend = endoff + 1;
                        break;
                    } else if (endoffstripe > i)
                        context.stripes[stripe].stripeend = endoff - (endoff % ci->stripe_len) + ci->stripe_len;

                    i++;
                    stripe = (stripe + 1) % ci->num_stripes;
                }

                break;
            }
        }

        for (i = 0; i < ci->num_stripes; i++) {
            if (context.stripes[i].stripestart != context.stripes[i].stripeend) {
                context.stripes[i].mdl = alloc_mdl_patiently(context.va, (ULONG)(context.stripes[i].stripeend - context.stripes[i].stripestart));

                if (!context.stripes[i].mdl) {
                    ERR("IoAllocateMdl failed\n");
                    Status = STATUS_INSUFFICIENT_RESOURCES;
                    goto exit;
                }
            }
        }

        if (need_dummy) {
            dummypage = alloc_patiently(NonPagedPool, PAGE_SIZE);
            if (!dummypage) {
                ERR("out of memory\n");
                Status = STATUS_INSUFFICIENT_RESOURCES;
                goto exit;
            }

            dummy_mdl = alloc_mdl_patiently(dummypage, PAGE_SIZE);
            if (!dummy_mdl) {
                ERR("IoAllocateMdl failed\n");
                Status = STATUS_INSUFFICIENT_RESOURCES;
                goto exit;
            }

            MmBuildMdlForNonPagedPool(dummy_mdl);

            dummy = *(PFN_NUMBER*)(dummy_mdl + 1);
        }

        stripeoff = alloc_patiently(NonPagedPool, sizeof(uint32_t) * ci->num_stripes);
        if (!stripeoff) {
            ERR("out of memory\n");
            Status = STATUS_INSUFFICIENT_RESOURCES;
            goto exit;
        }

        RtlZeroMemory(stripeoff, sizeof(uint32_t) * ci->num_stripes);

        pos = 0;

        while (pos < length) {
            PFN_NUMBER* stripe_pfns;

            parity1 = (((addr - offset + pos) / ((ci->num_stripes - 2) * ci->stripe_len)) + ci->num_stripes - 2) % ci->num_stripes;

            if (pos == 0) {
                uint16_t stripe = (parity1 + startoffstripe + 2) % ci->num_stripes;
                uint32_t readlen = min(length - pos, (uint32_t)min(context.stripes[stripe].stripeend - context.stripes[stripe].stripestart,
                                                       ci->stripe_len - (context.stripes[stripe].stripestart % ci->stripe_len)));

                stripe_pfns = (PFN_NUMBER*)(context.stripes[stripe].mdl + 1);

                RtlCopyMemory(stripe_pfns, pfns, readlen * sizeof(PFN_NUMBER) >> PAGE_SHIFT);

                stripeoff[stripe] = readlen;
                pos += readlen;

                stripe = (stripe + 1) % ci->num_stripes;

                while (stripe != parity1) {
                    stripe_pfns = (PFN_NUMBER*)(context.stripes[stripe].mdl + 1);
                    readlen = (uint32_t)min(length - pos, min(context.stripes[stripe].stripeend - context.stripes[stripe].stripestart, ci->stripe_len));

                    if (readlen == 0)
                        break;

                    RtlCopyMemory(stripe_pfns, &pfns[pos >> PAGE_SHIFT], readlen * sizeof(PFN_NUMBER) >> PAGE_SHIFT);

                    stripeoff[stripe] = readlen;
                    pos += readlen;

                    stripe = (stripe + 1) % ci->num_stripes;
                }
            } else if (length - pos >= ci->stripe_len * (ci->num_stripes - 2)) {
                uint16_t stripe = (parity1 + 2) % ci->num_stripes;
                uint16_t parity2 = (parity1 + 1) % ci->num_stripes;
                ULONG k;

                while (stripe != parity1) {
                    stripe_pfns = (PFN_NUMBER*)(context.stripes[stripe].mdl + 1);

                    RtlCopyMemory(&stripe_pfns[stripeoff[stripe] >> PAGE_SHIFT], &pfns[pos >> PAGE_SHIFT], (ULONG)(ci->stripe_len * sizeof(PFN_NUMBER) >> PAGE_SHIFT));

                    stripeoff[stripe] += (uint32_t)ci->stripe_len;
                    pos += (uint32_t)ci->stripe_len;

                    stripe = (stripe + 1) % ci->num_stripes;
                }

                stripe_pfns = (PFN_NUMBER*)(context.stripes[parity1].mdl + 1);

                for (k = 0; k < ci->stripe_len >> PAGE_SHIFT; k++) {
                    stripe_pfns[stripeoff[parity1] >> PAGE_SHIFT] = dummy;
                    stripeoff[parity1] += PAGE_SIZE;
                }

                stripe_pfns = (PFN_NUMBER*)(context.stripes[parity2].mdl + 1);

                for (k = 0; k < ci->stripe_len >> PAGE_SHIFT; k++) {
                    stripe_pfns[stripeoff[parity2] >> PAGE_SHIFT] = dummy;
                    stripeoff[parity2] += PAGE_SIZE;
                }
            } else {
                uint16_t stripe = (parity1 + 2) % ci->num_stripes;
                uint32_t readlen;

                while (pos < length) {
                    stripe_pfns = (PFN_NUMBER*)(context.stripes[stripe].mdl + 1);
                    readlen = (uint32_t)min(length - pos, min(context.stripes[stripe].stripeend - context.stripes[stripe].stripestart, ci->stripe_len));

                    if (readlen == 0)
                        break;

                    RtlCopyMemory(&stripe_pfns[stripeoff[stripe] >> PAGE_SHIFT], &pfns[pos >> PAGE_SHIFT], readlen * sizeof(PFN_NUMBER) >> PAGE_SHIFT);

                    stripeoff[stripe] += readlen;
                    pos += readlen;

                    stripe = (stripe + 1) % ci->num_stripes;
                }
            }
        }

        ExFreePool(stripeoff);
    }

    context.address = addr;

    // whether to read directly into the program's buffer
    straight = Irp && !(Irp->Flags & IRP_PAGING_IO) && !file_read && !is_tree && csum;

    if (type != BTRFS_BLOCK_GROUP_DUP) {
        for (i = 0; i < ci->num_stripes; i++) {
            if (context.stripes[i].mdl)
                context.stripes[i].mdl->MdlFlags |= MDL_PARTIAL; // if the device mapped it, IoFreeMdl unmaps it
        }
    }

    for (i = 0; i < ci->num_stripes; i++) {
        if (!devices[i] || !devices[i]->devobj || context.stripes[i].stripestart == context.stripes[i].stripeend) {
            context.stripes[i].status = ReadDataStatus_MissingDevice;
            context.stripes_left--;

            if (!devices[i] || !devices[i]->devobj)
                missing_devices++;
        }
    }

    if (missing_devices > allowed_missing) {
        ERR("not enough devices to service request (%u missing)\n", missing_devices);
        Status = STATUS_UNEXPECTED_IO_ERROR;
        goto exit;
    }

    for (i = 0; i < ci->num_stripes; i++) {
        PIO_STACK_LOCATION IrpSp;

        if (devices[i] && devices[i]->devobj && context.stripes[i].stripestart != context.stripes[i].stripeend && context.stripes[i].status != ReadDataStatus_Skip) {
            context.stripes[i].context = (struct read_data_context*)&context;

            if (type == BTRFS_BLOCK_GROUP_RAID10) {
                context.stripes[i].stripenum = i / ci->sub_stripes;
            }

            if (!Irp) {
                context.stripes[i].Irp = alloc_irp_patiently(devices[i]->devobj->StackSize);

                if (!context.stripes[i].Irp) {
                    ERR("IoAllocateIrp failed\n");
                    Status = STATUS_INSUFFICIENT_RESOURCES;
                    goto exit;
                }
            } else {
                context.stripes[i].Irp = IoMakeAssociatedIrp(Irp, devices[i]->devobj->StackSize);

                if (!context.stripes[i].Irp) {
                    ERR("IoMakeAssociatedIrp failed\n");
                    Status = STATUS_INSUFFICIENT_RESOURCES;
                    goto exit;
                }
            }

            IrpSp = IoGetNextIrpStackLocation(context.stripes[i].Irp);
            IrpSp->MajorFunction = IRP_MJ_READ;
            IrpSp->MinorFunction = IRP_MN_NORMAL;
            IrpSp->FileObject = devices[i]->fileobj;

            if (!(devices[i]->devobj->Flags & DO_DIRECT_IO)) {
                context.stripes[i].Irp->UserBuffer = MmGetSystemAddressForMdlSafe(context.stripes[i].mdl, priority);

                if (!context.stripes[i].Irp->UserBuffer) {
                    ERR("MmGetSystemAddressForMdlSafe failed\n");
                    Status = STATUS_INSUFFICIENT_RESOURCES;
                    goto exit;
                }
            }

            if (devices[i]->devobj->Flags & DO_BUFFERED_IO) {
                // The device writes directly to the pages. read_data_completion stops the I/O manager from
                // copying anything.
                context.stripes[i].Irp->AssociatedIrp.SystemBuffer = context.stripes[i].Irp->UserBuffer;
                context.stripes[i].Irp->Flags |= IRP_BUFFERED_IO | IRP_INPUT_OPERATION;
            } else if (devices[i]->devobj->Flags & DO_DIRECT_IO)
                context.stripes[i].Irp->MdlAddress = context.stripes[i].mdl;

            IrpSp->Parameters.Read.Length = (ULONG)(context.stripes[i].stripeend - context.stripes[i].stripestart);
            IrpSp->Parameters.Read.ByteOffset.QuadPart = context.stripes[i].stripestart + ci->stripe[i].offset;

            total_reading += IrpSp->Parameters.Read.Length;

            context.stripes[i].Irp->UserIosb = &context.stripes[i].iosb;

            IoSetCompletionRoutine(context.stripes[i].Irp, read_data_completion, &context.stripes[i], true, true, true);

            context.stripes[i].status = ReadDataStatus_Pending;
        }
    }

    need_to_wait = false;
    for (i = 0; i < ci->num_stripes; i++) {
        if (context.stripes[i].status != ReadDataStatus_MissingDevice && context.stripes[i].status != ReadDataStatus_Skip) {
            call_device(devices[i], context.stripes[i].Irp);
            need_to_wait = true;
        }
    }

    if (need_to_wait)
        KeWaitForSingleObject(&context.Event, Executive, KernelMode, false, NULL);

    if (diskacc)
        fFsRtlUpdateDiskCounters(total_reading, 0);

    for (i = 0; i < ci->num_stripes; i++) {
        read_data_stripe* stripe = &context.stripes[i];

        if (stripe->status == ReadDataStatus_Error) {
            stripe->iosb.Status = repeat_if_no_memory(devices[i], stripe->Irp, IRP_MJ_READ, 0,
                                                      stripe->stripestart + ci->stripe[i].offset,
                                                      (uint32_t)(stripe->stripeend - stripe->stripestart), stripe->iosb.Status);

            if (NT_SUCCESS(stripe->iosb.Status))
                stripe->status = ReadDataStatus_Success;
        }
    }

    // If there's no other disk with this data, check if any of the devices returned a "user-induced" error, such
    // as when there's no medium.

    if (allowed_missing == 0 || ci->type & BTRFS_BLOCK_GROUP_DUP) {
        for (i = 0; i < ci->num_stripes; i++) {
            if (context.stripes[i].status == ReadDataStatus_Error && IoIsErrorUserInduced(context.stripes[i].iosb.Status)) {
                Status = context.stripes[i].iosb.Status;
                goto exit;
            }
        }
    }

    // For any other error, try the other copies or the parity.

    for (i = 0; i < ci->num_stripes; i++) {
        if (context.stripes[i].status == ReadDataStatus_Error) {
            WARN("stripe %u returned error %08lx\n", i, context.stripes[i].iosb.Status);
            log_device_error(Vcb, devices[i], BTRFS_DEV_STAT_READ_ERRS);
            context.Status = context.stripes[i].iosb.Status;
        }
    }

    if (!is_tree && (missing_devices > 0 || !NT_SUCCESS(context.Status))) {
        Status = find_unread_sectors(Vcb, addr - offset, length, &context, ci, devices);
        if (!NT_SUCCESS(Status))
            goto exit;
    }

    // If the checksum is wrong, the program might have changed its buffer or read something else into it in
    // the meantime, so this doesn't tell us anything about the disk. Read the data again into our own buffer
    // before treating it as damaged and trying to repair it.
    if (straight) {
        Status = check_csum(Vcb, buf, length >> Vcb->sector_shift, csum);

        if (Status == STATUS_CRC_ERROR)
            again = true;

        goto exit;
    }

    if (type == BTRFS_BLOCK_GROUP_RAID0) {
        Status = read_data_raid0(Vcb, file_read ? context.va : buf, addr, length, &context, ci, devices, generation, offset);
        if (!NT_SUCCESS(Status)) {
            ERR("read_data_raid0 returned %08lx\n", Status);
            goto exit;
        }

        if (file_read)
            RtlCopyMemory(buf, context.va, length);
    } else if (type == BTRFS_BLOCK_GROUP_RAID10) {
        Status = read_data_raid10(Vcb, file_read ? context.va : buf, addr, length, &context, ci, devices, generation, offset);

        if (!NT_SUCCESS(Status)) {
            ERR("read_data_raid10 returned %08lx\n", Status);
            goto exit;
        }

        if (file_read)
            RtlCopyMemory(buf, context.va, length);
    } else if (type == BTRFS_BLOCK_GROUP_DUP) {
        Status = read_data_dup(Vcb, file_read ? context.va : buf, addr, &context, ci, devices, generation);
        if (!NT_SUCCESS(Status)) {
            ERR("read_data_dup returned %08lx\n", Status);
            goto exit;
        }

        if (file_read)
            RtlCopyMemory(buf, context.va, length);
    } else if (type == BTRFS_BLOCK_GROUP_RAID5) {
        Status = read_data_raid5(Vcb, file_read ? context.va : buf, addr, length, &context, ci, devices, offset, generation, c, missing_devices > 0 ? true : false);
        if (!NT_SUCCESS(Status)) {
            ERR("read_data_raid5 returned %08lx\n", Status);
            goto exit;
        }

        if (file_read)
            RtlCopyMemory(buf, context.va, length);
    } else if (type == BTRFS_BLOCK_GROUP_RAID6) {
        Status = read_data_raid6(Vcb, file_read ? context.va : buf, addr, length, &context, ci, devices, offset, generation, c, missing_devices > 0 ? true : false);
        if (!NT_SUCCESS(Status)) {
            ERR("read_data_raid6 returned %08lx\n", Status);
            goto exit;
        }

        if (file_read)
            RtlCopyMemory(buf, context.va, length);
    }

exit:
    if (c && (type == BTRFS_BLOCK_GROUP_RAID5 || type == BTRFS_BLOCK_GROUP_RAID6))
        chunk_unlock_range(Vcb, c, lockaddr, locklen);

    if (dummy_mdl)
        IoFreeMdl(dummy_mdl);

    if (dummypage)
        ExFreePool(dummypage);

    for (i = 0; i < ci->num_stripes; i++) {
        if (context.stripes[i].mdl) {
            if (context.stripes[i].mdl->MdlFlags & MDL_PAGES_LOCKED)
                MmUnlockPages(context.stripes[i].mdl);

            IoFreeMdl(context.stripes[i].mdl);
        }

        if (context.stripes[i].Irp)
            IoFreeIrp(context.stripes[i].Irp);
    }

    if (master_mdl) { // Do this after the devices have finished, as they write to the pages directly and buf might be pageable.
        if (master_mdl->MdlFlags & MDL_PAGES_LOCKED)
            MmUnlockPages(master_mdl);

        IoFreeMdl(master_mdl);
    }

    if (raid10_stripes)
        ExFreePool(raid10_stripes);

    if (file_read && context.va)
        ExFreePool(context.va);

    if (context.unread)
        ExFreePool(context.unread);

    ExFreePool(context.stripes);

    if (!Vcb->log_to_phys_loaded)
        ExFreePool(devices);

    if (again)
        return read_data(Vcb, addr, length, csum, false, buf, c, pc, NULL, generation, true, priority);

    return Status;
}

__attribute__((nonnull(1, 2)))
NTSTATUS read_stream(fcb* fcb, uint8_t* data, uint64_t start, ULONG length, ULONG* pbr) {
    ULONG readlen;

    TRACE("(%p, %p, %I64x, %lx, %p)\n", fcb, data, start, length, pbr);

    if (pbr) *pbr = 0;

    if (start >= fcb->adsdata.Length) {
        TRACE("tried to read beyond end of stream\n");
        return STATUS_END_OF_FILE;
    }

    if (length == 0) {
        WARN("tried to read zero bytes\n");
        return STATUS_SUCCESS;
    }

    if (start + length < fcb->adsdata.Length)
        readlen = length;
    else
        readlen = fcb->adsdata.Length - (ULONG)start;

    if (readlen > 0)
        RtlCopyMemory(data, fcb->adsdata.Buffer + start, readlen);

    if (pbr) *pbr = readlen;

    return STATUS_SUCCESS;
}

typedef struct {
    uint64_t off;
    uint64_t ed_size;
    uint64_t ed_offset;
    uint64_t ed_num_bytes;
} read_part_extent;

typedef struct {
    LIST_ENTRY list_entry;
    uint64_t addr;
    chunk* c;
    uint32_t read;
    uint32_t to_read;
    void* csum;
    bool csum_free;
    uint8_t* buf;
    bool buf_free;
    uint32_t bumpoff;
    bool mdl;
    void* data;
    uint8_t compression;
    bool done; // already read by read_parts_at_once
    unsigned int num_extents;
    read_part_extent extents[1];
} read_part;

typedef struct {
    LIST_ENTRY list_entry;
    calc_job* cj;
    void* decomp;
    void* data;
    unsigned int offset;
    size_t length;
} comp_calc_job;

#define MAX_READS_AT_ONCE 64
#define MAX_READ_AT_ONCE 0x40000 // per part. Longer ones keep the disk busy by themselves.

typedef struct {
    LONG left;
    KEVENT event;
} reads_at_once;

typedef struct {
    read_part* rp;
    PIRP Irp;
    PMDL mdl;
    uint8_t* buf;
    device* dev;
} read_at_once;

_Function_class_(IO_COMPLETION_ROUTINE)
static NTSTATUS __stdcall read_at_once_completion(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID conptr) {
    reads_at_once* all = conptr;

    UNUSED(DeviceObject);
    UNUSED(Irp);

    if (InterlockedDecrement(&all->left) == 0)
        KeSetEvent(&all->event, 0, false);

    return STATUS_MORE_PROCESSING_REQUIRED;
}

// For a chunk with one or more complete copies, returns the stripe to read next, as in read_data. Otherwise
// returns -1.
static int choose_stripe(chunk* c, bool checked) {
    const struct btrfs_chunk* ci = c->chunk_item;
    uint16_t i;

    if (ci->type & (BTRFS_BLOCK_GROUP_RAID0 | BTRFS_BLOCK_GROUP_RAID10 | BTRFS_BLOCK_GROUP_RAID5 | BTRFS_BLOCK_GROUP_RAID6))
        return -1;

    i = choose_copy(c->devices, ci->num_stripes, ci->type & BTRFS_BLOCK_GROUP_DUP ? 0 : c->last_stripe, checked); // see read_data

    if (i == ci->num_stripes)
        return -1;

    c->last_stripe = (i + 1) % ci->num_stripes;

    return i;
}

static bool prepare_read_at_once(read_at_once* rao, read_part* rp, uint8_t* buf, reads_at_once* all) {
    int stripe = choose_stripe(rp->c, rp->csum);
    PIO_STACK_LOCATION IrpSp;

    if (stripe < 0)
        return false;

    rao->rp = rp;
    rao->buf = buf;
    rao->dev = rp->c->devices[stripe];
    rao->Irp = IoAllocateIrp(rao->dev->devobj->StackSize, false);
    rao->mdl = IoAllocateMdl(buf, rp->to_read, false, false, NULL);

    if (!rao->Irp || !rao->mdl) {
        if (rao->Irp)
            IoFreeIrp(rao->Irp);

        if (rao->mdl)
            IoFreeMdl(rao->mdl);

        return false;
    }

    MmBuildMdlForNonPagedPool(rao->mdl);

    IrpSp = IoGetNextIrpStackLocation(rao->Irp);
    IrpSp->MajorFunction = IRP_MJ_READ;
    IrpSp->MinorFunction = IRP_MN_NORMAL;
    IrpSp->FileObject = rao->dev->fileobj;
    IrpSp->Parameters.Read.Length = rp->to_read;
    IrpSp->Parameters.Read.ByteOffset.QuadPart = rp->addr - rp->c->offset + rp->c->chunk_item->stripe[stripe].offset;

    if (rao->dev->devobj->Flags & DO_DIRECT_IO)
        rao->Irp->MdlAddress = rao->mdl;
    else {
        rao->Irp->UserBuffer = buf;

        if (rao->dev->devobj->Flags & DO_BUFFERED_IO) {
            rao->Irp->AssociatedIrp.SystemBuffer = buf;
            rao->Irp->Flags |= IRP_BUFFERED_IO | IRP_INPUT_OPERATION;
        }
    }

    IoSetCompletionRoutine(rao->Irp, read_at_once_completion, all, true, true, true);

    return true;
}

// Reads the pieces of a fragmented file in parallel rather than one at a time. We're only finished with those
// pieces that could be read and have the right checksum. Everything else is left to read_data, which can use
// other copies and do repairs. This includes disk errors, wrong checksums, chunks with parity, and anything
// we were out of memory for.
static void read_parts_at_once(fcb* fcb, LIST_ENTRY* read_parts) {
    device_extension* Vcb = fcb->Vcb;
    read_at_once* raos = NULL;
    LIST_ENTRY* le = read_parts->Flink;

    if (!Vcb->log_to_phys_loaded || fcb->Header.Flags2 & FSRTL_FLAG2_IS_PAGING_FILE)
        return;

    while (le != read_parts) {
        LIST_ENTRY* first = le;
        unsigned int num = 0, prepared = 0;
        uint32_t length = 0, pos = 0;
        reads_at_once all;
        uint8_t* buf;
        LIST_ENTRY* le2;
        unsigned int i;

        for (; le != read_parts && num < MAX_READS_AT_ONCE; le = le->Flink) {
            read_part* rp = CONTAINING_RECORD(le, read_part, list_entry);

            if (rp->to_read <= MAX_READ_AT_ONCE) {
                num++;
                length += rp->to_read;
            }
        }

        if (num < 2)
            break;

        if (!raos)
            raos = ExAllocatePoolWithTag(NonPagedPool, sizeof(read_at_once) * MAX_READS_AT_ONCE, ALLOC_TAG);

        buf = raos ? ExAllocatePoolWithTag(NonPagedPool, length, ALLOC_TAG) : NULL;
        if (!buf)
            break;

        hold_devices(Vcb);

        le2 = first;
        while (le2 != le) {
            read_part* rp = CONTAINING_RECORD(le2, read_part, list_entry);

            if (rp->to_read <= MAX_READ_AT_ONCE) {
                if (prepare_read_at_once(&raos[prepared], rp, buf + pos, &all))
                    prepared++;

                pos += rp->to_read;
            }

            le2 = le2->Flink;
        }

        if (prepared > 0) {
            KeInitializeEvent(&all.event, NotificationEvent, false);
            all.left = prepared;

            for (i = 0; i < prepared; i++) {
                call_device(raos[i].dev, raos[i].Irp);
            }

            KeWaitForSingleObject(&all.event, Executive, KernelMode, false, NULL);
        }

        release_devices(Vcb);

        length = 0;

        for (i = 0; i < prepared; i++) {
            read_part* rp = raos[i].rp;

            if (NT_SUCCESS(raos[i].Irp->IoStatus.Status) && raos[i].Irp->IoStatus.Information == rp->to_read &&
                (!rp->csum || NT_SUCCESS(check_csum(Vcb, raos[i].buf, rp->to_read >> Vcb->sector_shift, rp->csum)))) {
                RtlCopyMemory(rp->buf, raos[i].buf, rp->to_read);
                rp->done = true;
            }

            length += rp->to_read;
            IoFreeMdl(raos[i].mdl);
            IoFreeIrp(raos[i].Irp);
        }

        if (diskacc)
            fFsRtlUpdateDiskCounters(length, 0);

        ExFreePool(buf);
    }

    if (raos)
        ExFreePool(raos);
}

__attribute__((nonnull(1, 2)))
NTSTATUS read_file(fcb* fcb, uint8_t* data, uint64_t start, uint64_t length, ULONG* pbr, PIRP Irp) {
    NTSTATUS Status;
    uint32_t bytes_read = 0;
    uint64_t last_end;
    LIST_ENTRY* le;
    POOL_TYPE pool_type;
    LIST_ENTRY read_parts, calc_jobs;

    TRACE("(%p, %p, %I64x, %I64x, %p)\n", fcb, data, start, length, pbr);

    if (pbr)
        *pbr = 0;

    if (fcb->subvol->dropped) // its extents might belong to another file by now
        return STATUS_FILE_DELETED;

    if (start >= fcb->inode_item.size) {
        WARN("Tried to read beyond end of file\n");
        return STATUS_END_OF_FILE;
    }

    InitializeListHead(&read_parts);
    InitializeListHead(&calc_jobs);

    pool_type = fcb->Header.Flags2 & FSRTL_FLAG2_IS_PAGING_FILE ? NonPagedPool : PagedPool;

    le = first_extent_for(fcb, start);

    last_end = start;

    while (le != &fcb->extents) {
        extent* ext = CONTAINING_RECORD(le, extent, list_entry);

        if (!ext->ignore) {
            struct btrfs_file_extent_item* ed = &ext->extent_data;
            uint64_t len;

            if (ed->type == BTRFS_FILE_EXTENT_REG || ed->type == BTRFS_FILE_EXTENT_PREALLOC)
                len = ed->num_bytes;
            else
                len = ed->ram_bytes;

            if (ext->offset + len <= start) {
                last_end = ext->offset + len;
                goto nextitem;
            }

            if (ext->offset > last_end && ext->offset > start + bytes_read) {
                uint32_t read = (uint32_t)min(length, ext->offset - max(start, last_end));

                RtlZeroMemory(data + bytes_read, read);
                bytes_read += read;
                length -= read;
            }

            if (length == 0 || ext->offset > start + bytes_read + length)
                break;

            if (ed->encryption != 0) {
                WARN("Encryption not supported\n");
                Status = STATUS_NOT_IMPLEMENTED;
                goto exit;
            }

            if (ed->other_encoding != 0) {
                WARN("Other encodings not supported\n");
                Status = STATUS_NOT_IMPLEMENTED;
                goto exit;
            }

            switch (ed->type) {
                case BTRFS_FILE_EXTENT_INLINE:
                {
                    uint64_t off = start + bytes_read - ext->offset;
                    uint32_t read;

                    if (ed->compression == BTRFS_COMPRESS_NONE) {
                        read = (uint32_t)min(min(len, ext->datalen) - off, length);

                        RtlCopyMemory(data + bytes_read, (uint8_t*)&ed->disk_bytenr + off, read);
                    } else if (ed->compression == BTRFS_COMPRESS_ZLIB || ed->compression == BTRFS_COMPRESS_LZO || ed->compression == BTRFS_COMPRESS_ZSTD) {
                        uint8_t* decomp;
                        bool decomp_alloc;
                        uint16_t inlen = ext->datalen - (uint16_t)offsetof(struct btrfs_file_extent_item, disk_bytenr);

                        if (ed->ram_bytes == 0 || ed->ram_bytes > 0xffffffff) {
                            ERR("ed->ram_bytes was invalid (%I64x)\n", ed->ram_bytes);
                            Status = STATUS_INTERNAL_ERROR;
                            goto exit;
                        }

                        read = (uint32_t)min(ed->ram_bytes - off, length);

                        if (off > 0) {
                            decomp = alloc_patiently(NonPagedPool, (uint32_t)ed->ram_bytes);
                            if (!decomp) {
                                ERR("out of memory\n");
                                Status = STATUS_INSUFFICIENT_RESOURCES;
                                goto exit;
                            }

                            decomp_alloc = true;
                        } else {
                            decomp = data + bytes_read;
                            decomp_alloc = false;
                        }

                        if (ed->compression == BTRFS_COMPRESS_ZLIB) {
                            Status = zlib_decompress((uint8_t*)&ed->disk_bytenr, inlen, decomp, (uint32_t)(read + off));
                            if (!NT_SUCCESS(Status)) {
                                ERR("zlib_decompress returned %08lx\n", Status);
                                if (decomp_alloc) ExFreePool(decomp);
                                goto exit;
                            }
                        } else if (ed->compression == BTRFS_COMPRESS_LZO) {
                            if (inlen < sizeof(uint32_t)) {
                                ERR("extent data was truncated\n");
                                Status = STATUS_INTERNAL_ERROR;
                                if (decomp_alloc) ExFreePool(decomp);
                                goto exit;
                            } else
                                inlen -= sizeof(uint32_t);

                            Status = lzo_decompress((uint8_t*)&ed->disk_bytenr + sizeof(uint32_t), inlen, decomp, (uint32_t)(read + off), sizeof(uint32_t));
                            if (!NT_SUCCESS(Status)) {
                                ERR("lzo_decompress returned %08lx\n", Status);
                                if (decomp_alloc) ExFreePool(decomp);
                                goto exit;
                            }
                        } else if (ed->compression == BTRFS_COMPRESS_ZSTD) {
                            Status = zstd_decompress((uint8_t*)&ed->disk_bytenr, inlen, decomp, (uint32_t)(read + off));
                            if (!NT_SUCCESS(Status)) {
                                ERR("zstd_decompress returned %08lx\n", Status);
                                if (decomp_alloc) ExFreePool(decomp);
                                goto exit;
                            }
                        }

                        if (decomp_alloc) {
                            RtlCopyMemory(data + bytes_read, decomp + off, read);
                            ExFreePool(decomp);
                        }
                    } else {
                        ERR("unhandled compression type %x\n", ed->compression);
                        Status = STATUS_NOT_IMPLEMENTED;
                        goto exit;
                    }

                    bytes_read += read;
                    length -= read;

                    break;
                }

                case BTRFS_FILE_EXTENT_REG:
                {
                    read_part* rp;

                    rp = alloc_patiently(pool_type, sizeof(read_part));
                    if (!rp) {
                        ERR("out of memory\n");
                        Status = STATUS_INSUFFICIENT_RESOURCES;
                        goto exit;
                    }

                    rp->mdl = (Irp && Irp->MdlAddress) ? true : false;
                    rp->extents[0].off = start + bytes_read - ext->offset;
                    rp->bumpoff = 0;
                    rp->num_extents = 1;
                    rp->csum_free = false;
                    rp->done = false;

                    rp->read = (uint32_t)(len - rp->extents[0].off);
                    if (rp->read > length) rp->read = (uint32_t)length;

                    if (ed->compression == BTRFS_COMPRESS_NONE) {
                        rp->addr = ed->disk_bytenr + ed->offset + rp->extents[0].off;
                        rp->to_read = (uint32_t)sector_align(rp->read, fcb->Vcb->superblock.sectorsize);

                        if (rp->addr & (fcb->Vcb->superblock.sectorsize - 1)) {
                            rp->bumpoff = rp->addr & (fcb->Vcb->superblock.sectorsize - 1);
                            rp->addr -= rp->bumpoff;
                            rp->to_read = (uint32_t)sector_align(rp->read + rp->bumpoff, fcb->Vcb->superblock.sectorsize);
                        }
                    } else {
                        rp->addr = ed->disk_bytenr;
                        rp->to_read = (uint32_t)sector_align(ed->disk_num_bytes, fcb->Vcb->superblock.sectorsize);
                    }

                    if (ed->compression == BTRFS_COMPRESS_NONE && (start & (fcb->Vcb->superblock.sectorsize - 1)) == 0 &&
                        (length & (fcb->Vcb->superblock.sectorsize - 1)) == 0) {
                        rp->buf = data + bytes_read;
                        rp->buf_free = false;
                    } else {
                        rp->buf = alloc_patiently(pool_type, rp->to_read);
                        rp->buf_free = true;

                        if (!rp->buf) {
                            ERR("out of memory\n");
                            Status = STATUS_INSUFFICIENT_RESOURCES;
                            ExFreePool(rp);
                            goto exit;
                        }

                        rp->mdl = false;
                    }

                    rp->c = get_chunk_from_address(fcb->Vcb, rp->addr);

                    if (!rp->c) {
                        ERR("get_chunk_from_address(%I64x) failed\n", rp->addr);

                        if (rp->buf_free)
                            ExFreePool(rp->buf);

                        ExFreePool(rp);

                        Status = STATUS_INTERNAL_ERROR;
                        goto exit;
                    }

                    if (ext->csum) {
                        if (ed->compression == BTRFS_COMPRESS_NONE) {
                            rp->csum = (uint8_t*)ext->csum + (fcb->Vcb->csum_size * (rp->extents[0].off >> fcb->Vcb->sector_shift));
                        } else
                            rp->csum = ext->csum;
                    } else
                        rp->csum = NULL;

                    rp->data = data + bytes_read;
                    rp->compression = ed->compression;
                    rp->extents[0].ed_offset = ed->offset;
                    rp->extents[0].ed_size = ed->disk_num_bytes;
                    rp->extents[0].ed_num_bytes = ed->num_bytes;

                    InsertTailList(&read_parts, &rp->list_entry);

                    bytes_read += rp->read;
                    length -= rp->read;

                    break;
                }

                case BTRFS_FILE_EXTENT_PREALLOC:
                {
                    uint64_t off = start + bytes_read - ext->offset;
                    uint32_t read = (uint32_t)(len - off);

                    if (read > length) read = (uint32_t)length;

                    RtlZeroMemory(data + bytes_read, read);

                    bytes_read += read;
                    length -= read;

                    break;
                }

                default:
                    WARN("Unsupported extent data type %u\n", ed->type);
                    Status = STATUS_NOT_IMPLEMENTED;
                    goto exit;
            }

            last_end = ext->offset + len;

            if (length == 0)
                break;
        }

nextitem:
        le = le->Flink;
    }

    if (!IsListEmpty(&read_parts) && read_parts.Flink->Flink != &read_parts) { // at least two entries in list
        read_part* last_rp = CONTAINING_RECORD(read_parts.Flink, read_part, list_entry);

        le = read_parts.Flink->Flink;
        while (le != &read_parts) {
            LIST_ENTRY* le2 = le->Flink;
            read_part* rp = CONTAINING_RECORD(le, read_part, list_entry);

            // merge together runs
            if (rp->compression != BTRFS_COMPRESS_NONE && rp->compression == last_rp->compression && rp->addr == last_rp->addr + last_rp->to_read &&
                rp->data == (uint8_t*)last_rp->data + last_rp->read && rp->c == last_rp->c && ((rp->csum && last_rp->csum) || (!rp->csum && !last_rp->csum))) {
                read_part* rp2;

                rp2 = alloc_patiently(pool_type, offsetof(read_part, extents) + (sizeof(read_part_extent) * (last_rp->num_extents + 1)));
                if (!rp2) {
                    ERR("out of memory\n");
                    Status = STATUS_INSUFFICIENT_RESOURCES;
                    goto exit;
                }

                rp2->addr = last_rp->addr;
                rp2->c = last_rp->c;
                rp2->read = last_rp->read + rp->read;
                rp2->to_read = last_rp->to_read + rp->to_read;
                rp2->csum_free = false;
                rp2->done = false;

                if (last_rp->csum) {
                    uint32_t sectors = (last_rp->to_read + rp->to_read) >> fcb->Vcb->sector_shift;

                    rp2->csum = alloc_patiently(pool_type, sectors * fcb->Vcb->csum_size);
                    if (!rp2->csum) {
                        ERR("out of memory\n");
                        ExFreePool(rp2);
                        Status = STATUS_INSUFFICIENT_RESOURCES;
                        goto exit;
                    }

                    RtlCopyMemory(rp2->csum, last_rp->csum, (last_rp->to_read * fcb->Vcb->csum_size) >> fcb->Vcb->sector_shift);
                    RtlCopyMemory((uint8_t*)rp2->csum + ((last_rp->to_read * fcb->Vcb->csum_size) >> fcb->Vcb->sector_shift), rp->csum,
                                  (rp->to_read * fcb->Vcb->csum_size) >> fcb->Vcb->sector_shift);

                    rp2->csum_free = true;
                } else
                    rp2->csum = NULL;

                rp2->buf = alloc_patiently(pool_type, rp2->to_read);
                if (!rp2->buf) {
                    ERR("out of memory\n");

                    if (rp2->csum)
                        ExFreePool(rp2->csum);

                    ExFreePool(rp2);
                    Status = STATUS_INSUFFICIENT_RESOURCES;
                    goto exit;
                }

                rp2->buf_free = true;
                rp2->bumpoff = 0;
                rp2->mdl = false;
                rp2->data = last_rp->data;
                rp2->compression = last_rp->compression;
                rp2->num_extents = last_rp->num_extents + 1;

                RtlCopyMemory(rp2->extents, last_rp->extents, last_rp->num_extents * sizeof(read_part_extent));
                RtlCopyMemory(&rp2->extents[last_rp->num_extents], rp->extents, sizeof(read_part_extent));

                InsertHeadList(le->Blink, &rp2->list_entry);

                if (rp->buf_free)
                    ExFreePool(rp->buf);

                if (rp->csum_free)
                    ExFreePool(rp->csum);

                RemoveEntryList(&rp->list_entry);

                ExFreePool(rp);

                if (last_rp->buf_free)
                    ExFreePool(last_rp->buf);

                if (last_rp->csum_free)
                    ExFreePool(last_rp->csum);

                RemoveEntryList(&last_rp->list_entry);

                ExFreePool(last_rp);

                last_rp = rp2;
            } else
                last_rp = rp;

            le = le2;
        }
    }

    read_parts_at_once(fcb, &read_parts);

    le = read_parts.Flink;
    while (le != &read_parts) {
        read_part* rp = CONTAINING_RECORD(le, read_part, list_entry);

        if (!rp->done) {
            hold_devices(fcb->Vcb);

            Status = read_data(fcb->Vcb, rp->addr, rp->to_read, rp->csum, false, rp->buf, rp->c, NULL, Irp, 0, rp->mdl,
                               fcb->Header.Flags2 & FSRTL_FLAG2_IS_PAGING_FILE ? HighPagePriority : NormalPagePriority);

            release_devices(fcb->Vcb);

            if (!NT_SUCCESS(Status)) {
                ERR("read_data returned %08lx\n", Status);
                goto exit;
            }
        }

        if (rp->compression == BTRFS_COMPRESS_NONE) {
            if (rp->buf_free)
                RtlCopyMemory(rp->data, rp->buf + rp->bumpoff, rp->read);
        } else {
            uint8_t* buf = rp->buf;

            for (unsigned int i = 0; i < rp->num_extents; i++) {
                uint8_t *decomp = NULL, *buf2;
                ULONG outlen, inlen, off2;
                uint32_t inpageoff = 0;
                comp_calc_job* ccj;

                off2 = (ULONG)(rp->extents[i].ed_offset + rp->extents[i].off);
                buf2 = buf;
                inlen = (ULONG)rp->extents[i].ed_size;

                if (rp->compression == BTRFS_COMPRESS_LZO) {
                    ULONG inoff = sizeof(uint32_t);

                    // If reading a few sectors in, skip to the interesting bit
                    while (off2 > LZO_PAGE_SIZE) {
                        uint32_t partlen;

                        if (inoff > inlen || inlen - inoff < sizeof(uint32_t))
                            break;

                        partlen = *(uint32_t*)(buf2 + inoff);

                        if (partlen > inlen - inoff - sizeof(uint32_t))
                            break;

                        off2 -= LZO_PAGE_SIZE;
                        inoff += partlen + sizeof(uint32_t);

                        if (LZO_PAGE_SIZE - (inoff % LZO_PAGE_SIZE) < sizeof(uint32_t))
                            inoff = ((inoff / LZO_PAGE_SIZE) + 1) * LZO_PAGE_SIZE;
                    }

                    // lzo_decompress fails on truncated data
                    inoff = min(inoff, inlen);
                    inlen -= inoff;
                    buf2 = &buf2[inoff];
                    inpageoff = inoff % LZO_PAGE_SIZE;
                }

                /* Previous versions of this code decompressed directly into the destination buffer,
                 * but unfortunately that can't be relied on - Windows likes to use dummy pages sometimes
                 * when mmap-ing, which breaks the backtracking used by e.g. zstd. */

                if (off2 != 0)
                    outlen = off2 + min(rp->read, (uint32_t)(rp->extents[i].ed_num_bytes - rp->extents[i].off));
                else
                    outlen = min(rp->read, (uint32_t)(rp->extents[i].ed_num_bytes - rp->extents[i].off));

                decomp = alloc_patiently(pool_type, outlen);
                if (!decomp) {
                    ERR("out of memory\n");
                    Status = STATUS_INSUFFICIENT_RESOURCES;
                    goto exit;
                }

                ccj = (comp_calc_job*)alloc_patiently(pool_type, sizeof(comp_calc_job));
                if (!ccj) {
                    ERR("out of memory\n");

                    ExFreePool(decomp);

                    Status = STATUS_INSUFFICIENT_RESOURCES;
                    goto exit;
                }

                ccj->data = rp->data;
                ccj->decomp = decomp;

                ccj->offset = off2;
                ccj->length = (size_t)min(rp->read, rp->extents[i].ed_num_bytes - rp->extents[i].off);

                Status = add_calc_job_decomp(fcb->Vcb, rp->compression, buf2, inlen, decomp, outlen,
                                             inpageoff, &ccj->cj);
                if (!NT_SUCCESS(Status)) {
                    ERR("add_calc_job_decomp returned %08lx\n", Status);

                    ExFreePool(decomp);
                    ExFreePool(ccj);

                    goto exit;
                }

                InsertTailList(&calc_jobs, &ccj->list_entry);

                buf += rp->extents[i].ed_size;
                rp->data = (uint8_t*)rp->data + rp->extents[i].ed_num_bytes - rp->extents[i].off;
                rp->read -= (uint32_t)(rp->extents[i].ed_num_bytes - rp->extents[i].off);
            }
        }

        le = le->Flink;
    }

    if (length > 0 && start + bytes_read < fcb->inode_item.size) {
        uint32_t read = (uint32_t)min(fcb->inode_item.size - start - bytes_read, length);

        RtlZeroMemory(data + bytes_read, read);

        bytes_read += read;
        length -= read;
    }

    Status = STATUS_SUCCESS;

    while (!IsListEmpty(&calc_jobs)) {
        comp_calc_job* ccj = CONTAINING_RECORD(RemoveTailList(&calc_jobs), comp_calc_job, list_entry);

        calc_thread_main(fcb->Vcb, ccj->cj);

        KeWaitForSingleObject(&ccj->cj->event, Executive, KernelMode, false, NULL);

        // the buffer isn't fully written if decompressing it fails, don't give old kernel memory to the caller
        if (NT_SUCCESS(ccj->cj->Status))
            RtlCopyMemory(ccj->data, (uint8_t*)ccj->decomp + ccj->offset, ccj->length);
        else
            Status = ccj->cj->Status;

        ExFreePool(ccj->decomp);

        ExFreePool(ccj->cj);

        ExFreePool(ccj);
    }

    if (pbr && NT_SUCCESS(Status))
        *pbr = bytes_read;

exit:
    // do this before freeing the buffers that these read from
    while (!IsListEmpty(&calc_jobs)) {
        comp_calc_job* ccj = CONTAINING_RECORD(RemoveHeadList(&calc_jobs), comp_calc_job, list_entry);

        // in case no thread has picked it up
        calc_thread_main(fcb->Vcb, ccj->cj);

        KeWaitForSingleObject(&ccj->cj->event, Executive, KernelMode, false, NULL);

        if (ccj->decomp)
            ExFreePool(ccj->decomp);

        ExFreePool(ccj->cj);

        ExFreePool(ccj);
    }

    while (!IsListEmpty(&read_parts)) {
        read_part* rp = CONTAINING_RECORD(RemoveHeadList(&read_parts), read_part, list_entry);

        if (rp->buf_free)
            ExFreePool(rp->buf);

        if (rp->csum_free)
            ExFreePool(rp->csum);

        ExFreePool(rp);
    }

    return Status;
}

// Task Manager's numbers for the program that sent the request.
static void tell_disk_counters(PIRP Irp, ULONG bytes_read) {
    PETHREAD thread = NULL;

    if (!diskacc)
        return;

    if (Irp->Tail.Overlay.Thread && !IoIsSystemThread(Irp->Tail.Overlay.Thread))
        thread = Irp->Tail.Overlay.Thread;
    else if (!IoIsSystemThread(PsGetCurrentThread()))
        thread = PsGetCurrentThread();
    else if (IoIsSystemThread(PsGetCurrentThread()) && IoGetTopLevelIrp() == Irp)
        thread = PsGetCurrentThread();

    if (thread)
        fPsUpdateDiskCounters(PsGetThreadProcess(thread), bytes_read, 0, 1, 0, 0);
}

NTSTATUS do_read(PIRP Irp, bool wait, ULONG* bytes_read) {
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    PFILE_OBJECT FileObject = IrpSp->FileObject;
    fcb* fcb = FileObject->FsContext;
    uint8_t* data = NULL;
    ULONG length = IrpSp->Parameters.Read.Length, addon = 0;
    uint64_t start = IrpSp->Parameters.Read.ByteOffset.QuadPart;

    *bytes_read = 0;

    if (!fcb || !fcb->Vcb || !fcb->subvol)
        return STATUS_INTERNAL_ERROR;

    TRACE("fcb = %p\n", fcb);
    TRACE("offset = %I64x, length = %lx\n", start, length);
    TRACE("paging_io = %s, no cache = %s\n", Irp->Flags & IRP_PAGING_IO ? "true" : "false", Irp->Flags & IRP_NOCACHE ? "true" : "false");

    if (!fcb->ads && fcb->type == BTRFS_FT_DIR)
        return STATUS_INVALID_DEVICE_REQUEST;

    if (!(Irp->Flags & IRP_PAGING_IO) && !FsRtlCheckLockForReadAccess(&fcb->lock, Irp)) {
        WARN("tried to read locked region\n");
        return STATUS_FILE_LOCK_CONFLICT;
    }

    if (length == 0) {
        TRACE("tried to read zero bytes\n");
        return STATUS_SUCCESS;
    }

    if (start >= (uint64_t)fcb->Header.FileSize.QuadPart) {
        TRACE("tried to read with offset after file end (%I64x >= %I64x)\n", start, fcb->Header.FileSize.QuadPart);
        return STATUS_END_OF_FILE;
    }

    TRACE("FileObject %p fcb %p FileSize = %I64x size = %I64x (%p)\n", FileObject, fcb, fcb->Header.FileSize.QuadPart, fcb->inode_item.size, &fcb->inode_item.size);

    if (!(Irp->Flags & IRP_NOCACHE) && IrpSp->MinorFunction & IRP_MN_MDL) {
        NTSTATUS Status = STATUS_SUCCESS;

        try {
            if (!FileObject->PrivateCacheMap) {
                CC_FILE_SIZES ccfs;

                ccfs.AllocationSize = fcb->Header.AllocationSize;
                ccfs.FileSize = fcb->Header.FileSize;
                ccfs.ValidDataLength = fcb->Header.ValidDataLength;

                init_file_cache(FileObject, &ccfs);
            }

            CcMdlRead(FileObject, &IrpSp->Parameters.Read.ByteOffset, length, &Irp->MdlAddress, &Irp->IoStatus);
        } except (EXCEPTION_EXECUTE_HANDLER) {
            Status = GetExceptionCode();
        }

        if (NT_SUCCESS(Status)) {
            Status = Irp->IoStatus.Status;
            Irp->IoStatus.Information += addon;
            *bytes_read = (ULONG)Irp->IoStatus.Information;
        } else
            ERR("EXCEPTION - %08lx\n", Status);

        return Status;
    }

    data = map_user_buffer(Irp, fcb->Header.Flags2 & FSRTL_FLAG2_IS_PAGING_FILE ? HighPagePriority : NormalPagePriority);

    if (Irp->MdlAddress && !data) {
        ERR("MmGetSystemAddressForMdlSafe returned NULL\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    if (start >= (uint64_t)fcb->Header.ValidDataLength.QuadPart) {
        length = (ULONG)min(length, (uint64_t)fcb->Header.FileSize.QuadPart - start);
        RtlZeroMemory(data, length);
        Irp->IoStatus.Information = *bytes_read = length;
        return STATUS_SUCCESS;
    }

    if (length + start > (uint64_t)fcb->Header.ValidDataLength.QuadPart) {
        addon = (ULONG)(min(start + length, (uint64_t)fcb->Header.FileSize.QuadPart) - fcb->Header.ValidDataLength.QuadPart);
        RtlZeroMemory(data + (fcb->Header.ValidDataLength.QuadPart - start), addon);
        length = (ULONG)(fcb->Header.ValidDataLength.QuadPart - start);
    }

    if (!(Irp->Flags & IRP_NOCACHE)) {
        NTSTATUS Status = STATUS_SUCCESS;

        try {
            if (!FileObject->PrivateCacheMap) {
                CC_FILE_SIZES ccfs;

                ccfs.AllocationSize = fcb->Header.AllocationSize;
                ccfs.FileSize = fcb->Header.FileSize;
                ccfs.ValidDataLength = fcb->Header.ValidDataLength;

                init_file_cache(FileObject, &ccfs);
            }

            if (fCcCopyReadEx) {
                TRACE("CcCopyReadEx(%p, %I64x, %lx, %u, %p, %p, %p)\n", FileObject, IrpSp->Parameters.Read.ByteOffset.QuadPart,
                        length, wait, data, &Irp->IoStatus, Irp->Tail.Overlay.Thread);
                TRACE("sizes = %I64x, %I64x, %I64x\n", fcb->Header.AllocationSize.QuadPart, fcb->Header.FileSize.QuadPart, fcb->Header.ValidDataLength.QuadPart);
                if (!fCcCopyReadEx(FileObject, &IrpSp->Parameters.Read.ByteOffset, length, wait, data, &Irp->IoStatus, Irp->Tail.Overlay.Thread)) {
                    TRACE("CcCopyReadEx could not wait\n");

                    return STATUS_PENDING;
                }
                TRACE("CcCopyReadEx finished\n");
            } else {
                TRACE("CcCopyRead(%p, %I64x, %lx, %u, %p, %p)\n", FileObject, IrpSp->Parameters.Read.ByteOffset.QuadPart, length, wait, data, &Irp->IoStatus);
                TRACE("sizes = %I64x, %I64x, %I64x\n", fcb->Header.AllocationSize.QuadPart, fcb->Header.FileSize.QuadPart, fcb->Header.ValidDataLength.QuadPart);
                if (!CcCopyRead(FileObject, &IrpSp->Parameters.Read.ByteOffset, length, wait, data, &Irp->IoStatus)) {
                    TRACE("CcCopyRead could not wait\n");

                    return STATUS_PENDING;
                }
                TRACE("CcCopyRead finished\n");
            }
        } except (EXCEPTION_EXECUTE_HANDLER) {
            Status = GetExceptionCode();
        }

        if (NT_SUCCESS(Status)) {
            Status = Irp->IoStatus.Status;
            Irp->IoStatus.Information += addon;
            *bytes_read = (ULONG)Irp->IoStatus.Information;
        } else
            ERR("EXCEPTION - %08lx\n", Status);

        return Status;
    } else {
        NTSTATUS Status;

        if (!wait) {
            return STATUS_PENDING;
        }

        if (fcb->ads) {
            Status = read_stream(fcb, data, start, length, bytes_read);

            if (!NT_SUCCESS(Status))
                ERR("read_stream returned %08lx\n", Status);
        } else {
            Status = read_file(fcb, data, start, length, bytes_read, Irp);

            if (!NT_SUCCESS(Status))
                ERR("read_file returned %08lx\n", Status);
        }

        *bytes_read += addon;
        TRACE("read %lu bytes\n", *bytes_read);

        Irp->IoStatus.Information = *bytes_read;

        if (NT_SUCCESS(Status))
            count_disk_io(fcb->Vcb, false, *bytes_read);

        if (Status != STATUS_PENDING)
            tell_disk_counters(Irp, *bytes_read);

        return Status;
    }
}

// Small non-cached reads that the caller doesn't wait for. A worker thread takes longer than a fast disk to read 4 KB,
// so we do without one. The disk reads straight into the program's buffer, and the request is completed once the
// checksums have been verified, which takes a microsecond.
//
// Only the simple case is handled here. For anything else, including data that couldn't be read or has the wrong
// checksum, a worker thread does the whole request the normal way, which can use other copies and do repairs.
//
// The file's lock is held until the data is there, by the direct_read rather than by the caller's thread.
//
// Sending a request to a disk takes a few microseconds. If a program sends many at once, a single processor would do
// all of this work. So if there are others in progress the worker threads do it, but without waiting for the disk.

#define MAX_DIRECT_SECTORS 8 // do_calc_job doesn't wait for other threads up to here

typedef struct {
    device_extension* Vcb;
    ERESOURCE* lock; // of the file. The fcb itself is pageable, so the completion routine can't use it.
    PIRP Irp;
    PIRP Irp2;
    uint8_t* data;
    ULONG length;
    bool checked;
    WORK_QUEUE_ITEM item;
    uint8_t csum[MAX_DIRECT_SECTORS * MAX_HASH_SIZE];
} direct_read;

#define direct_read_owner(dr) ((ULONG_PTR)(dr) | 3) // the lowest bits tell it from a thread

_Function_class_(WORKER_THREAD_ROUTINE)
static void __stdcall direct_read_failed(void* context) {
    direct_read* dr = context;

    FsRtlEnterFileSystem();
    do_read_job(dr->Irp);
    FsRtlExitFileSystem();

    ExFreePool(dr);
}

_Function_class_(IO_COMPLETION_ROUTINE)
static NTSTATUS __stdcall direct_read_completion(PDEVICE_OBJECT DeviceObject, PIRP Irp2, PVOID conptr) {
    direct_read* dr = conptr;
    device_extension* Vcb = dr->Vcb;
    PIRP Irp = dr->Irp;
    ULONG length = dr->length;
    bool good;

    UNUSED(DeviceObject);

    good = NT_SUCCESS(Irp2->IoStatus.Status) && Irp2->IoStatus.Information == length &&
           (!dr->checked || NT_SUCCESS(check_csum(Vcb, dr->data, length >> Vcb->sector_shift, dr->csum)));

    Irp2->MdlAddress = NULL; // belongs to the program's request
    IoFreeIrp(Irp2);

    InterlockedDecrement(&Vcb->direct_reads);
    release_devices(Vcb);
    ExReleaseResourceForThreadLite(dr->lock, direct_read_owner(dr));

    if (!good) {
        ExInitializeWorkItem(&dr->item, direct_read_failed, dr);
        ExQueueWorkItem(&dr->item, DelayedWorkQueue);
        return STATUS_MORE_PROCESSING_REQUIRED;
    }

    ExFreePool(dr);

    Irp->IoStatus.Information = length;
    Irp->IoStatus.Status = STATUS_SUCCESS;

    IoCompleteRequest(Irp, IO_DISK_INCREMENT); // the volume can go away after this

    return STATUS_MORE_PROCESSING_REQUIRED;
}

// Returns the extent that has all of this range, if it can be read as it is on the disk.
static extent* find_plain_extent(fcb* fcb, uint64_t start, ULONG length) {
    LIST_ENTRY* le = first_extent_for(fcb, start);

    while (le != &fcb->extents) {
        extent* ext = CONTAINING_RECORD(le, extent, list_entry);
        const struct btrfs_file_extent_item* ed = &ext->extent_data;
        uint64_t end = ext->offset + (ed->type == BTRFS_FILE_EXTENT_INLINE ? ed->ram_bytes : ed->num_bytes);

        if (ext->offset > start)
            break;

        if (!ext->ignore && end > start) {
            if (end < start + length || ed->type != BTRFS_FILE_EXTENT_REG || ed->compression != BTRFS_COMPRESS_NONE ||
                ed->encryption != 0 || ed->other_encoding != 0 || ed->disk_bytenr == 0)
                return NULL;

            return ext;
        }

        le = le->Flink;
    }

    return NULL;
}

// Returns false if nothing has changed, and the request has to be done by a worker thread. Otherwise the request is
// pending, and might already have been completed.
bool start_direct_read(device_extension* Vcb, PIRP Irp) {
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    fcb* fcb = IrpSp->FileObject->FsContext;
    uint64_t start = IrpSp->Parameters.Read.ByteOffset.QuadPart, address, offset;
    ULONG length = IrpSp->Parameters.Read.Length;
    direct_read* dr;
    extent* ext;
    chunk* c;
    device* dev;
    uint8_t* data;
    int stripe;

    if (!(Irp->Flags & IRP_NOCACHE) || Irp->Flags & IRP_PAGING_IO || IrpSp->MinorFunction & IRP_MN_MDL || !Irp->MdlAddress ||
        !(Irp->MdlAddress->MdlFlags & (MDL_PAGES_LOCKED | MDL_PARTIAL | MDL_SOURCE_IS_NONPAGED_POOL)) || length == 0 ||
        length >> Vcb->sector_shift > MAX_DIRECT_SECTORS || (start | length) & (Vcb->superblock.sectorsize - 1) ||
        IrpSp->Parameters.Read.ByteOffset.QuadPart < 0 || !Vcb->log_to_phys_loaded || !fcb->subvol || fcb->ads ||
        fcb->type != BTRFS_FT_REG_FILE || fcb->Header.Flags2 & FSRTL_FLAG2_IS_PAGING_FILE ||
        ExIsResourceAcquiredSharedLite(fcb->Header.Resource) || !FsRtlCheckLockForReadAccess(&fcb->lock, Irp))
        return false;

    data = map_user_buffer(Irp, NormalPagePriority);
    if (!data)
        return false;

    dr = ExAllocatePoolWithTag(NonPagedPool, sizeof(direct_read), ALLOC_TAG);
    if (!dr)
        return false;

    if (!ExAcquireResourceSharedLite(fcb->Header.Resource, false))
        goto fail;

    if (fcb->subvol->dropped || start + length > min(fcb->inode_item.size, (uint64_t)fcb->Header.ValidDataLength.QuadPart))
        goto fail2;

    ext = find_plain_extent(fcb, start, length);
    if (!ext)
        goto fail2;

    offset = start - ext->offset;
    address = ext->extent_data.disk_bytenr + ext->extent_data.offset + offset;

    if (address & (Vcb->superblock.sectorsize - 1) || is_side_write(Vcb, address, length))
        goto fail2;

    c = get_chunk_from_address(Vcb, address);
    if (!c)
        goto fail2;

    hold_devices(Vcb);

    stripe = choose_stripe(c, ext->csum);
    if (stripe < 0)
        goto fail3;

    dev = c->devices[stripe];

    if (!(dev->devobj->Flags & DO_DIRECT_IO))
        goto fail3;

    dr->Irp2 = IoAllocateIrp(dev->devobj->StackSize, false);
    if (!dr->Irp2)
        goto fail3;

    dr->Vcb = Vcb;
    dr->lock = fcb->Header.Resource;
    dr->Irp = Irp;
    dr->data = data;
    dr->length = length;
    dr->checked = ext->csum;

    if (dr->checked) {
        RtlCopyMemory(dr->csum, (uint8_t*)ext->csum + ((offset >> Vcb->sector_shift) * Vcb->csum_size),
                      (length >> Vcb->sector_shift) * Vcb->csum_size);
    }

    IrpSp = IoGetNextIrpStackLocation(dr->Irp2);
    IrpSp->MajorFunction = IRP_MJ_READ;
    IrpSp->MinorFunction = IRP_MN_NORMAL;
    IrpSp->FileObject = dev->fileobj;
    IrpSp->Parameters.Read.Length = length;
    IrpSp->Parameters.Read.ByteOffset.QuadPart = address - c->offset + c->chunk_item->stripe[stripe].offset;

    dr->Irp2->MdlAddress = Irp->MdlAddress;

    IoSetCompletionRoutine(dr->Irp2, direct_read_completion, dr, true, true, true);

    count_disk_io(Vcb, false, length);
    tell_disk_counters(Irp, length);

    if (diskacc)
        fFsRtlUpdateDiskCounters(length, 0);

    IoMarkIrpPending(Irp);
    ExSetResourceOwnerPointer(fcb->Header.Resource, (void*)direct_read_owner(dr));
    InterlockedIncrement(&Vcb->direct_reads);

    call_device(dev, dr->Irp2); // the file and the volume can go away after this

    return true;

fail3:
    release_devices(Vcb);

fail2:
    ExReleaseResourceLite(fcb->Header.Resource);

fail:
    ExFreePool(dr);

    return false;
}

_Dispatch_type_(IRP_MJ_READ)
_Function_class_(DRIVER_DISPATCH)
NTSTATUS __stdcall drv_read(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
    device_extension* Vcb = DeviceObject->DeviceExtension;
    PIO_STACK_LOCATION IrpSp = IoGetCurrentIrpStackLocation(Irp);
    PFILE_OBJECT FileObject = IrpSp->FileObject;
    ULONG bytes_read = 0;
    NTSTATUS Status;
    bool top_level;
    fcb* fcb;
    ccb* ccb;
    bool acquired_fcb_lock = false, wait;

    FsRtlEnterFileSystem();

    top_level = is_top_level(Irp);

    TRACE("read\n");

    if (Vcb && Vcb->type == VCB_TYPE_VOLUME) {
        Status = vol_read(DeviceObject, Irp);
        goto exit2;
    } else if (!Vcb || Vcb->type != VCB_TYPE_FS) {
        Status = STATUS_INVALID_PARAMETER;
        goto end;
    }

    Irp->IoStatus.Information = 0;

    if (IrpSp->MinorFunction & IRP_MN_COMPLETE) {
        CcMdlReadComplete(IrpSp->FileObject, Irp->MdlAddress);

        Irp->MdlAddress = NULL;
        Status = STATUS_SUCCESS;

        goto exit;
    }

    fcb = FileObject->FsContext;

    if (!fcb) {
        ERR("fcb was NULL\n");
        Status = STATUS_INVALID_PARAMETER;
        goto exit;
    }

    ccb = FileObject->FsContext2;

    if (!ccb) {
        ERR("ccb was NULL\n");
        Status = STATUS_INVALID_PARAMETER;
        goto exit;
    }

    if (Irp->RequestorMode == UserMode && !(ccb->access & FILE_READ_DATA)) {
        WARN("insufficient privileges\n");
        Status = STATUS_ACCESS_DENIED;
        goto exit;
    }

    if (fcb == Vcb->volume_fcb) {
        TRACE("reading volume FCB\n");

        IoSkipCurrentIrpStackLocation(Irp);

        Status = IoCallDriver(Vcb->Vpb->RealDevice, Irp);

        goto exit2;
    }

    // The volume has been dismounted or lost its disk, and its files' caches have been purged. Reading
    // through a handle that's still open would set the cache up again, and keep the volume alive.
    if (Vcb->removing && !(Irp->Flags & IRP_PAGING_IO)) {
        Status = STATUS_VOLUME_DISMOUNTED;
        goto end;
    }

    if (!(Irp->Flags & IRP_PAGING_IO)) {
        Status = wait_for_oplock(fcb, Irp, false);
        if (!NT_SUCCESS(Status))
            goto end;
    }

    wait = IoIsOperationSynchronous(Irp);

    // Don't offload jobs when doing paging IO - otherwise this can lead to
    // deadlocks in CcCopyRead.
    if (Irp->Flags & IRP_PAGING_IO)
        wait = true;

    // a non-cached read needs the cached data to be on disk
    if (!(Irp->Flags & IRP_PAGING_IO) && Irp->Flags & IRP_NOCACHE && FileObject->SectionObjectPointer && FileObject->SectionObjectPointer->DataSectionObject) {
        Status = flush_for_direct_io(fcb, IrpSp->Parameters.Read.ByteOffset.QuadPart, IrpSp->Parameters.Read.Length);

        if (!NT_SUCCESS(Status)) {
            ERR("flush_for_direct_io returned %08lx\n", Status);
            goto exit;
        }
    }

    if (!wait && Vcb->direct_reads == 0 && start_direct_read(Vcb, Irp)) {
        Status = STATUS_PENDING;
        goto exit2;
    }

    if (!ExIsResourceAcquiredSharedLite(fcb->Header.Resource)) {
        if (!ExAcquireResourceSharedLite(fcb->Header.Resource, wait)) {
            Status = STATUS_PENDING;
            goto exit;
        }

        acquired_fcb_lock = true;
    }

    Status = do_read(Irp, wait, &bytes_read);

    if (acquired_fcb_lock)
        ExReleaseResourceLite(fcb->Header.Resource);

exit:
    if (FileObject->Flags & FO_SYNCHRONOUS_IO && !(Irp->Flags & IRP_PAGING_IO))
        FileObject->CurrentByteOffset.QuadPart = IrpSp->Parameters.Read.ByteOffset.QuadPart + (NT_SUCCESS(Status) ? bytes_read : 0);

end:
    Irp->IoStatus.Status = Status;

    TRACE("Irp->IoStatus.Status = %08lx\n", Irp->IoStatus.Status);
    TRACE("Irp->IoStatus.Information = %Iu\n", Irp->IoStatus.Information);
    TRACE("returning %08lx\n", Status);

    if (Status != STATUS_PENDING)
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
    else
        Status = post_request(Vcb, Irp);

exit2:
    if (top_level)
        IoSetTopLevelIrp(NULL);

    FsRtlExitFileSystem();

    return Status;
}
