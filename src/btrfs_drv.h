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

#pragma once

#undef _WIN32_WINNT
#undef NTDDI_VERSION

#define _WIN32_WINNT 0x0601
#define NTDDI_VERSION 0x06020000 // Win 8
#define _CRT_SECURE_NO_WARNINGS
#define _NO_CRT_STDIO_INLINE

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable:4163)
#pragma warning(disable:4311)
#pragma warning(disable:4312)
#else
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wsign-conversion"
#endif

#include <ntifs.h>
#include <ntddk.h>
#include <mountmgr.h>
#include <windef.h>
#include <wdm.h>

#ifdef _MSC_VER
#pragma warning(pop)
#else
#pragma GCC diagnostic pop
#endif

#include <stdio.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "btrfs.h"
#include "btrfsioctl.h"

#ifdef _DEBUG
// #define DEBUG_FCB_REFCOUNTS
// #define DEBUG_LONG_MESSAGES
// #define DEBUG_FLUSH_TIMES
// #define DEBUG_CHUNK_LOCKS
// #define DEBUG_TRIM_EMULATION
#define DEBUG_PARANOID
#endif

#define UNUSED(x) (void)(x)

#define BTRFS_NODE_TYPE_CCB 0x2295
#define BTRFS_NODE_TYPE_FCB 0x2296

#define ALLOC_TAG 0x7442484D //'MHBt'
#define ALLOC_TAG_ZLIB 0x7A42484D //'MHBz'

#define UID_NOBODY 65534
#define GID_NOBODY 65534

#define EA_NTACL "security.NTACL"
#define EA_NTACL_HASH 0x45922146

#define EA_DOSATTRIB "user.DOSATTRIB"
#define EA_DOSATTRIB_HASH 0x914f9939

#define EA_REPARSE "user.reparse"
#define EA_REPARSE_HASH 0xfabad1fe

#define EA_EA "user.EA"
#define EA_EA_HASH 0x8270dd43

#define EA_CASE_SENSITIVE "user.casesensitive"
#define EA_CASE_SENSITIVE_HASH 0x1a9d97d4

#define EA_PROP_COMPRESSION "btrfs.compression"
#define EA_PROP_COMPRESSION_HASH 0x20ccdf69

#define MAX_EXTENT_SIZE 0x8000000 // 128 MB
#define COMPRESSED_EXTENT_SIZE 0x20000 // 128 KB

#define READ_AHEAD_GRANULARITY COMPRESSED_EXTENT_SIZE // really ought to be a multiple of COMPRESSED_EXTENT_SIZE

#ifndef IO_REPARSE_TAG_LX_SYMLINK

#define IO_REPARSE_TAG_LX_SYMLINK 0xa000001d

#define IO_REPARSE_TAG_AF_UNIX          0x80000023
#define IO_REPARSE_TAG_LX_FIFO          0x80000024
#define IO_REPARSE_TAG_LX_CHR           0x80000025
#define IO_REPARSE_TAG_LX_BLK           0x80000026

#endif

#define BTRFS_VOLUME_PREFIX L"\\Device\\Btrfs{"
#define BTRFS_VOLUME_NAME_CHARS ((sizeof(BTRFS_VOLUME_PREFIX) / sizeof(WCHAR)) - 1 + 36 + 1) // ... UUID and closing brace

#if defined(_MSC_VER) || defined(__clang__)
#define try __try
#define except __except
#define finally __finally
#define leave __leave
#else
#define try if (1)
#define except(x) if (0 && (x))
#define finally if (1)
#define leave
#endif

#ifndef InterlockedIncrement64
#define InterlockedIncrement64(a) __sync_add_and_fetch(a, 1)
#endif

#ifndef FILE_SUPPORTS_BLOCK_REFCOUNTING
#define FILE_SUPPORTS_BLOCK_REFCOUNTING 0x08000000
#endif

#ifndef FILE_SUPPORTS_POSIX_UNLINK_RENAME
#define FILE_SUPPORTS_POSIX_UNLINK_RENAME 0x00000400
#endif

#ifndef FILE_DEVICE_ALLOW_APPCONTAINER_TRAVERSAL
#define FILE_DEVICE_ALLOW_APPCONTAINER_TRAVERSAL 0x00020000
#endif

#ifndef _MSC_VER
typedef struct _FILE_ID_128 {
    UCHAR Identifier[16];
} FILE_ID_128, *PFILE_ID_128;

#define FILE_CS_FLAG_CASE_SENSITIVE_DIR                 1
#endif

typedef struct _DUPLICATE_EXTENTS_DATA {
    HANDLE FileHandle;
    LARGE_INTEGER SourceFileOffset;
    LARGE_INTEGER TargetFileOffset;
    LARGE_INTEGER ByteCount;
} DUPLICATE_EXTENTS_DATA, *PDUPLICATE_EXTENTS_DATA;

typedef struct _DUPLICATE_EXTENTS_DATA32 {
    UINT32 FileHandle;
    LARGE_INTEGER SourceFileOffset;
    LARGE_INTEGER TargetFileOffset;
    LARGE_INTEGER ByteCount;
} DUPLICATE_EXTENTS_DATA32, *PDUPLICATE_EXTENTS_DATA32;

#define FSCTL_DUPLICATE_EXTENTS_TO_FILE CTL_CODE(FILE_DEVICE_FILE_SYSTEM, 209, METHOD_BUFFERED, FILE_WRITE_ACCESS)

typedef struct _FSCTL_GET_INTEGRITY_INFORMATION_BUFFER {
    WORD ChecksumAlgorithm;
    WORD Reserved;
    DWORD Flags;
    DWORD ChecksumChunkSizeInBytes;
    DWORD ClusterSizeInBytes;
} FSCTL_GET_INTEGRITY_INFORMATION_BUFFER, *PFSCTL_GET_INTEGRITY_INFORMATION_BUFFER;

typedef struct _FSCTL_SET_INTEGRITY_INFORMATION_BUFFER {
    WORD ChecksumAlgorithm;
    WORD Reserved;
    DWORD Flags;
} FSCTL_SET_INTEGRITY_INFORMATION_BUFFER, *PFSCTL_SET_INTEGRITY_INFORMATION_BUFFER;

#define FSCTL_GET_INTEGRITY_INFORMATION CTL_CODE(FILE_DEVICE_FILE_SYSTEM, 159, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define FSCTL_SET_INTEGRITY_INFORMATION CTL_CODE(FILE_DEVICE_FILE_SYSTEM, 160, METHOD_BUFFERED, FILE_READ_DATA | FILE_WRITE_DATA)

#ifndef _MSC_VER
#define __drv_aliasesMem
#define _Dispatch_type_(a)
#define _Lock_level_order_(a,b)
#endif

_Create_lock_level_(tree_lock)
_Create_lock_level_(fcb_lock)
_Lock_level_order_(tree_lock, fcb_lock)

#define MAX_HASH_SIZE 32

struct _device_extension;

typedef struct _fcb_nonpaged {
    FAST_MUTEX HeaderMutex;
    SECTION_OBJECT_POINTERS segment_object;
    ERESOURCE resource;
    ERESOURCE paging_resource;
    ERESOURCE dir_children_lock;
} fcb_nonpaged;

struct _root;

typedef struct { // checksums shared by several extents, see share_csum
    LONG refcount;
    void* data;
} shared_csum;

typedef struct {
    uint64_t offset;
    uint16_t datalen;
    bool unique;
    bool ignore;
    bool inserted;
    void* csum;
    shared_csum* csum_owner; // owner of csum, or NULL if it belongs to this extent only

    LIST_ENTRY list_entry;

    struct btrfs_file_extent_item extent_data;
} extent;

// Index for an fcb's list of extents, so that we don't have to search it from the beginning. See
// first_extent_for.
typedef struct {
    uint32_t num;
    uint8_t shift;
    uint32_t steps; // number of extents that searches have gone through
    uint32_t max_steps; // when to look whether the file needs a larger index
    extent* ext[1]; // one per 2^shift bytes of the file: an extent beginning there or earlier, or NULL
} extent_index;

typedef struct {
    uint64_t parent;
    uint64_t index;
    UNICODE_STRING name;
    ANSI_STRING utf8;
    LIST_ENTRY list_entry;
} hardlink;

struct _file_ref;

typedef struct {
    struct btrfs_key key;
    uint64_t index;
    uint8_t type;
    ANSI_STRING utf8;
    uint32_t hash;
    UNICODE_STRING name;
    uint32_t hash_uc;
    UNICODE_STRING name_uc;
    ULONG size;
    struct _file_ref* fileref;
    bool root_dir;
    LIST_ENTRY list_entry_index;
    LIST_ENTRY list_entry_hash;
    LIST_ENTRY list_entry_hash_uc;
} dir_child;

enum prop_compression_type {
    PropCompression_None,
    PropCompression_Zlib,
    PropCompression_LZO,
    PropCompression_ZSTD
};

typedef struct {
    LIST_ENTRY list_entry;
    USHORT namelen;
    USHORT valuelen;
    bool dirty;
    char data[1];
} xattr;

typedef struct {
    uint64_t start;
    uint64_t end;
} log_range_t;

// Sorted, non-overlapping parts of a file which have been written to since it was last logged or committed.
typedef struct {
    log_range_t* range;
    uint32_t num;
    uint32_t max;
} log_ranges;

typedef struct _space {
    uint64_t address;
    uint64_t size;
    LIST_ENTRY list_entry;
    ULONG rank;

    struct {
        struct _space* lower;
        struct _space* higher;
    } node[2]; // one for each tree
} space;

typedef struct { // see space.c
    LIST_ENTRY list;
    space* root[2]; // by address and by size
    ULONG random;
    ULONG num;
} space_list;

typedef struct _fcb {
    FSRTL_ADVANCED_FCB_HEADER Header;
    struct _fcb_nonpaged* nonpaged;
    LONG refcount;
    POOL_TYPE pool_type;
    struct _device_extension* Vcb;
    struct _root* subvol;
    uint64_t inode;
    uint32_t hash;
    uint8_t type;
    struct btrfs_inode_item inode_item;
    SECURITY_DESCRIPTOR* sd;
    FILE_LOCK lock;
    bool deleted;
    PKTHREAD lazy_writer_thread;
    space_list reserved; // ranges of cached data that have space reserved, see reserve_data_space
    uint64_t stale_from; // from here on the cache might have old data from before the file was truncated, or UINT64_MAX
    PKTHREAD flushing_thread; // for flush_cached_data
    ULONG failed_flushes; // number of places in a row that flushing_thread couldn't write
    bool loss_told; // see flush_fcb_caches
    uint64_t failed_at; // the last of them
    uint64_t grown_from; // where the file ended before SetEndOfFile extended it, or UINT64_MAX. See alloc_grown_part.
    struct {
        uint64_t length, start, end;
    } unwritten; // cached data on a disk with the quick removal policy, see write_promptly. Protected by Header.FastMutex.
    bool written_unlocked; // somebody has been given cache pages to write to later on, as file servers do
    bool mapped_for_writing; // has been mapped by a program at some point, not counting the cache manager's own mapping
    bool purge_failed; // somebody has the file mapped, so cached pages can't be discarded
    LONG cache_writes; // goes up before each change to the cached data, see cache_may_be_dirty
    LONG clean_at; // value of cache_writes when everything was last written out
    LONG direct_writes_seen, direct_requests; // see flush_for_direct_io
    ULONG atts;
    SHARE_ACCESS share_access;
    bool csum_loaded;
    LIST_ENTRY extents;
    extent_index* extent_index;
    ANSI_STRING reparse_xattr;
    ANSI_STRING ea_xattr;
    ULONG ealen;
    LIST_ENTRY hardlinks;
    struct _file_ref* fileref;
    bool inode_item_changed;
    enum prop_compression_type prop_compression;
    LIST_ENTRY xattrs;
    bool marked_as_orphan;
    bool mapped_orphan; // see keep_while_mapped
    bool discard_writes; // paging writes succeed without writing anything, see forget_cached_data
    bool unused; // in Vcb->unused_fcbs, protected by unused_mutex
    LONG open_count; // handles through any of the file's names, whereas file_ref only counts its own
    bool replaced; // the inode has a new fcb, so don't write this one
    bool case_sensitive;
    bool case_sensitive_set;
    OPLOCK oplock;

    LIST_ENTRY dir_children_index;
    LIST_ENTRY* dir_hash; // for a directory, dir_hash_size lists of names by hash, followed by the same number by hash_uc. See add_dir_hash.
    uint32_t dir_hash_size;
    uint32_t dir_hash_num;

    bool dirty;
    bool sd_dirty, sd_deleted;
    bool atts_changed, atts_deleted;
    bool extents_changed;
    bool reparse_xattr_changed;
    bool ea_changed;
    bool prop_compression_changed;
    bool xattrs_changed;
    bool created;
    PKTHREAD plain_writer; // thread currently changing the file through a normal write, which can be logged. See logtree.c.
    bool log_full; // changed by something that can't be logged since the last commit, so needs a commit
    bool log_changed; // changed since the last commit or since it was last logged
    bool logged; // the log has its INODE_ITEM and xattrs
    log_ranges log_ranges;

    bool ads;
    uint32_t adshash;
    ULONG adsmaxlen;
    ANSI_STRING adsxattr;
    ANSI_STRING adsdata;

    LIST_ENTRY list_entry;
    LIST_ENTRY list_entry_hash; // in subvol->fcb_hash
    LIST_ENTRY list_entry_all;
    LIST_ENTRY list_entry_dirty;
    LIST_ENTRY list_entry_unused;
} fcb;

typedef struct _file_ref {
    fcb* fcb;
    ANSI_STRING oldutf8;
    uint64_t oldindex;
    bool delete_on_close;
    bool posix_delete;
    bool deleted;
    bool created;
    LIST_ENTRY children;
    LONG refcount;
    LONG open_count;
    struct _file_ref* parent;
    dir_child* dc;
    dir_child* dead_dc; // previous value of dc, see retire_dir_child
    char* dead_utf8;

    LONG write_to_tell; // a program wrote to the cache, and we haven't sent the change notification yet
    LONG changes_to_tell; // FILE_NOTIFY_CHANGE_ flags which a queued work item is about to report, see queue_notification_fcb

    bool dirty;
    bool unused; // in Vcb->unused_filerefs, protected by unused_mutex

    LIST_ENTRY list_entry;
    LIST_ENTRY list_entry_dirty;
    LIST_ENTRY list_entry_unused;
} file_ref;

typedef struct {
    HANDLE thread;
    struct _ccb* ccb;
    void* context;
    KEVENT cleared_event;
    bool cancelling;
    bool finished; // the thread won't produce any more data, and buffer_event stays set
    LIST_ENTRY list_entry;
} send_info;

typedef struct _ccb {
    USHORT NodeType;
    CSHORT NodeSize;
    ULONG disposition;
    ULONG options;
    KMUTEX query_dir_mutex; // protects the next four, as several threads can list a directory through the same asynchronous handle
    uint64_t query_dir_offset;
    uint32_t query_dir_hash; // hash of the previous name
    bool name_cut; // the last call's buffer was too small for even one name
    UNICODE_STRING query_string;
    bool has_wildcard;
    bool specific_file;
    bool manage_volume_privilege;
    bool may_access_device; // for a volume handle, whether the user can read or write the device
    bool allow_extended_dasd_io;
    bool reserving;
    ACCESS_MASK access;
    file_ref* fileref;
    UNICODE_STRING filename;
    ULONG ea_index;
    bool case_sensitive;
    bool user_set_creation_time;
    bool user_set_access_time;
    bool user_set_write_time;
    bool user_set_change_time;
    bool lxss;
    send_info* send;
    NTSTATUS send_status;
    bool closed; // set under the fcb's lock when the last handle has gone
} ccb;

struct _device_extension;

typedef struct {
    uint64_t address;
    uint64_t generation;
    struct _tree* tree;
} tree_holder;

typedef struct _tree_data {
    struct btrfs_key key;
    LIST_ENTRY list_entry;
    bool ignore;
    bool inserted;

    union {
        tree_holder treeholder;

        struct {
            uint16_t size;
            uint8_t* data;
        };
    };
} tree_data;

typedef struct {
    FAST_MUTEX mutex;
} tree_nonpaged;

typedef struct _tree {
    tree_nonpaged* nonpaged;
    struct btrfs_header header;
    bool has_address;
    uint32_t size;
    struct _device_extension* Vcb;
    struct _tree* parent;
    tree_data* paritem;
    struct _root* root;
    LIST_ENTRY itemlist;
    LIST_ENTRY list_entry;
    LIST_ENTRY list_entry_dirty; // in Vcb->dirty_trees, if write is set
    LIST_ENTRY list_entry_hash;
    uint64_t new_address;
    bool has_new_address;
    bool updated_extents;
    bool write;
    bool is_unique;
    bool uniqueness_determined;
    bool used; // accessed since trim_memory last looked
    bool own_data; // no item of this leaf has its data in buf, even if that's still allocated
    uint8_t* buf;
    struct _tree_data** marks; // for a long leaf, pointers to some of its items in order. See find_item_in_tree.
    uint32_t num_marks;
    uint32_t max_marks;
} tree;

typedef struct {
    ERESOURCE load_tree_lock;
} root_nonpaged;

#define FIRST_FCB_HASH_SIZE 64

typedef struct _root {
    uint64_t id;
    LONGLONG lastinode; // signed so we can use InterlockedIncrement64
    bool lastinode_unknown; // the end of the tree couldn't be read, so nothing new can be created
    tree_holder treeholder;
    uint64_t committed_address; // address of this tree's root in the last commit, or 0 if it's not in there. See roll_back.
    uint64_t committed_generation;
    root_nonpaged* nonpaged;
    struct btrfs_root_item root_item;
    bool dirty;
    bool received;
    PEPROCESS reserved;
    uint64_t parent;
    LONG send_ops;
    uint64_t fcbs_version;
    bool checked_for_orphans;
    bool dropped; // deleted and committed. The trees and extents are gone, but there are still open files.
    LIST_ENTRY fcbs;
    LIST_ENTRY* fcb_hash; // fcbs by inode, with fcb_hash_size lists. See fcb_hash_list.
    uint32_t fcb_hash_size;
    uint32_t num_fcbs;
    LIST_ENTRY first_fcb_hash[FIRST_FCB_HASH_SIZE];
    LIST_ENTRY list_entry;
    LIST_ENTRY list_entry_dirty;
} root;

enum batch_operation {
    Batch_Delete,
    Batch_DeleteInode,
    Batch_DeleteDirItem,
    Batch_DeleteInodeRef,
    Batch_DeleteInodeExtRef,
    Batch_DeleteXattr,
    Batch_DeleteExtentData,
    Batch_DeleteFreeSpace,
    Batch_Insert,
    Batch_SetXattr,
    Batch_DirItem,
    Batch_InodeRef,
    Batch_InodeExtRef,
};

typedef struct {
    struct btrfs_key key;
    void* data;
    uint16_t datalen;
    enum batch_operation operation;
    LIST_ENTRY list_entry;
} batch_item;

typedef struct {
    root* r;
    LIST_ENTRY items;
    bool unsorted; // see sort_batch_items
    LIST_ENTRY list_entry;
} batch_root;

typedef struct {
    tree* tree;
    tree_data* item;
} traverse_ptr;

typedef struct _root_cache {
    root* root;
    struct _root_cache* next;
} root_cache;

typedef struct _chunk_place {
    uint64_t start;
    uint64_t end;
    struct _chunk* c;
} chunk_place;

typedef struct {
    PDEVICE_OBJECT devobj;
    PFILE_OBJECT fileobj;
    struct btrfs_dev_item devitem;
    bool removable;
    bool sb_known; // whether sb_csum is valid, for devices with removable media
    uint8_t sb_csum[2][32]; // checksums of the last superblock written and the one before, see same_medium
    bool seeding;
    bool readonly;
    bool reloc;
    bool trim;
    ULONG change_count;
    ULONG disk_num;
    ULONG part_num;
    uint64_t stats[5];
    bool stats_changed;
    bool missed_writes; // since the last commit, see can_do_without
    uint64_t unallocated; // see data_space_available
    space_list space;
    LIST_ENTRY list_entry;
    ULONG num_trim_entries;
    LIST_ENTRY trim_list;
    bool committed; // this was included in the last commit's superblock
    struct btrfs_dev_item committed_devitem;
} device;

typedef struct {
    uint64_t start;
    uint64_t length;
    PETHREAD thread;
    LIST_ENTRY list_entry;
} range_lock;

typedef struct {
    uint64_t address;
    ULONG* bmparr;
    ULONG bmplen;
    RTL_BITMAP bmp;
    LIST_ENTRY list_entry;
    uint8_t data[1];
} partial_stripe;

typedef struct _chunk {
    struct btrfs_chunk* chunk_item;
    uint16_t size;
    uint64_t offset;
    uint64_t used;
    uint64_t oldused;
    device** devices;
    fcb* cache;
    space_list space;
    space_list deleting;
    space_list untrimmed; // space freed by commits since the last trim_freed_space, some of which might be in use again
    LIST_ENTRY changed_extents;
    uint32_t num_changed_extents;
    LIST_ENTRY* changed_index; // by address, used once there are many of them. See add_changed_extent.
    uint32_t changed_index_size; // a power of two
    LIST_ENTRY range_locks;
    ERESOURCE range_locks_lock;
    KEVENT range_locks_event;
    ERESOURCE lock;
    ERESOURCE changed_extents_lock;
    bool created;
    bool readonly;
    bool reloc;
    bool last_alloc_set;
    bool cache_loaded;
    bool changed;
    bool space_changed;
    bool cache_outdated; // the free space cache on disk is out of date
    bool using_fst_bitmaps;
    bool space_given_back; // for a dropped chunk, see release_dropped_chunks
    uint64_t last_alloc;
    uint16_t last_stripe;
    LIST_ENTRY partial_stripes;
    ERESOURCE partial_stripes_lock;
    ULONG balance_num;

    LIST_ENTRY list_entry;
    LIST_ENTRY list_entry_balance;
} chunk;

typedef struct {
    uint64_t address;
    uint64_t size;
    uint64_t old_size;
    uint64_t count;
    uint64_t old_count;
    bool no_csum;
    bool superseded;
    LIST_ENTRY refs;
    LIST_ENTRY old_refs;
    LIST_ENTRY list_entry;
    LIST_ENTRY index_entry;
} changed_extent;

typedef struct {
    uint8_t type;

    union {
        struct btrfs_extent_data_ref edr;

        struct {
            uint64_t offset;
            struct btrfs_shared_data_ref sdr;
        };
    };

    LIST_ENTRY list_entry;
} changed_extent_ref;

typedef struct {
    struct btrfs_key key;
    void* data;
    USHORT size;
    LIST_ENTRY list_entry;
} sys_chunk;

enum calc_thread_type {
    calc_thread_crc32c,
    calc_thread_xxhash,
    calc_thread_sha256,
    calc_thread_blake2,
    calc_thread_decomp_zlib,
    calc_thread_decomp_lzo,
    calc_thread_decomp_zstd,
    calc_thread_comp_zlib,
    calc_thread_comp_lzo,
    calc_thread_comp_zstd,
};

typedef struct {
    LIST_ENTRY list_entry;
    void* in;
    void* out;
    unsigned int inlen, outlen, off, space_left;
    LONG left, not_started; // in sectors, or 1
    LONG piece; // how much a thread takes at a time
    KEVENT event;
    enum calc_thread_type type;
    NTSTATUS Status;
} calc_job;

typedef struct {
    PDEVICE_OBJECT DeviceObject;
    HANDLE handle;
    KEVENT finished;
    unsigned int number;
    bool quit;
} drv_calc_thread;

typedef struct {
    ULONG num_threads;
    LIST_ENTRY job_list;
    KSPIN_LOCK spinlock;
    drv_calc_thread* threads;
    KEVENT event;
} drv_calc_threads;

typedef struct {
    bool ignore;
    bool compress;
    bool compress_force;
    uint8_t compress_type;
    bool readonly;
    uint32_t zlib_level;
    uint32_t zstd_level;
    uint32_t flush_interval;
    uint32_t max_inline;
    uint64_t subvol_id;
    bool skip_balance;
    bool no_barrier;
    bool no_trim;
    bool clear_cache;
    bool allow_degraded;
    bool no_root_dir;
    bool nodatacow;
    bool no_log;
    uint32_t file_mode; // mode of new files and directories
    uint32_t dir_mode;
} mount_options;

#define MODE_INHERIT 0xffffffff // inherit permissions from the parent directory

#define VCB_TYPE_FS         1
#define VCB_TYPE_CONTROL    2
#define VCB_TYPE_VOLUME     3
#define VCB_TYPE_PDO        4
#define VCB_TYPE_BUS        5

#define BALANCE_OPTS_DATA       0
#define BALANCE_OPTS_METADATA   1
#define BALANCE_OPTS_SYSTEM     2

typedef struct {
    HANDLE thread;
    uint64_t total_chunks;
    uint64_t chunks_left;
    btrfs_balance_opts opts[3];
    bool paused;
    bool stopping;
    bool removing;
    bool shrinking;
    bool dev_readonly;
    ULONG balance_num;
    NTSTATUS status;
    KEVENT event;
    KEVENT finished;
} balance_info;

typedef struct {
    uint64_t address;
    uint64_t device;
    bool recovered;
    bool is_metadata;
    bool parity;
    LIST_ENTRY list_entry;

    union {
        struct {
            uint64_t subvol;
            uint64_t offset;
            uint16_t filename_length;
            WCHAR filename[1];
        } data;

        struct {
            uint64_t root;
            uint8_t level;
            struct btrfs_key firstitem;
        } metadata;
    };
} scrub_error;

typedef struct {
    HANDLE thread;
    ERESOURCE stats_lock;
    KEVENT event;
    KEVENT finished;
    bool stopping;
    bool paused;
    LARGE_INTEGER start_time;
    LARGE_INTEGER finish_time;
    LARGE_INTEGER resume_time;
    LARGE_INTEGER duration;
    uint64_t total_chunks;
    uint64_t chunks_left;
    uint64_t data_scrubbed;
    NTSTATUS error;
    ULONG num_errors;
    uint32_t errors_size[2]; // what the list takes up, for uncorrectable and corrected errors
    LIST_ENTRY errors;
} scrub_info;

struct _volume_device_extension;

#define TREES_HASH_SIZE 1024

typedef struct _device_extension {
    uint32_t type;
    mount_options options;
    PVPB Vpb;
    PDEVICE_OBJECT devobj;
    struct _volume_device_extension* vde;
    LIST_ENTRY devices;
#ifdef DEBUG_CHUNK_LOCKS
    LONG chunk_locks_held;
#endif
    uint64_t devices_loaded;
    struct btrfs_super_block superblock;
    unsigned int sector_shift;
    unsigned int csum_size;
    bool readonly;
    bool removing;
    bool tree_load_failed; // set if a tree block can't be read, as some lookups can't distinguish that from "not found"
    bool locked;
    bool locked_for_removal; // set by IRP_MN_QUERY_REMOVE_DEVICE until the device is removed or the removal is cancelled
    bool lock_paused_balance;
    bool disallow_dismount;
    bool direct_mount;
    LONG page_file_count;
    bool trim;
    PFILE_OBJECT locked_fileobj;
    fcb* volume_fcb;
    fcb* dummy_fcb;
    file_ref* root_fileref;
    LONG open_files; // reference count, including open files. See release_volume.
    bool gone;       // the last reference was dropped after a dismount or removal
    _Has_lock_level_(fcb_lock) ERESOURCE fcb_lock;
    ERESOURCE fileref_lock;
    // Protects everything that makes up a file's full name, i.e. each fileref's parent and dc, and the dc's
    // name. This has to be held when changing any of these, in addition to fileref_lock unless nobody else
    // knows about the fileref yet. fileref_get_filename needs only this lock. Don't take any other lock while
    // holding it, as filters ask for names while holding a file's locks.
    ERESOURCE name_lock;
    ERESOURCE load_lock;
    _Has_lock_level_(tree_lock) ERESOURCE tree_lock;
    PNOTIFY_SYNC NotifySync;
    LIST_ENTRY DirNotifyList;
    SLIST_HEADER copy_buffers; // see copy_changing_data
    EX_RUNDOWN_REF devices_used; // see hold_devices
    KEVENT devices_settled;
    LONG direct_reads; // number in progress, see start_direct_read
    LIST_ENTRY side_writes; // see start_side_write
    KSPIN_LOCK side_writes_lock;
    KEVENT side_write_done;
    SLIST_HEADER kept_side_writes;
    bool need_write;
    bool stats_changed;
    uint64_t data_flags;
    uint64_t metadata_flags;
    uint64_t system_flags;
    LIST_ENTRY roots;
    LIST_ENTRY drop_roots;
    root* chunk_root;
    root* root_root;
    root* extent_root;
    root* checksum_root;
    root* dev_root;
    root* uuid_root;
    root* data_reloc_root;
    root* space_root;
    root* block_group_root;
    bool log_to_phys_loaded;
    bool chunk_usage_found;
    LIST_ENTRY sys_chunks;
    LIST_ENTRY chunks;
    struct _chunk_place* chunk_index; // chunks by address, not used if chunk_index_ok isn't set
    ULONG chunk_index_num;
    ULONG chunk_index_size;
    bool chunk_index_ok;
    LIST_ENTRY dropped_chunks; // dropped by the current commit
    LONG failed_writes; // paging writes that failed since the last one that didn't, see check_failing_device
    bool rolled_back; // a commit failed, so the trees are those of the previous one. See roll_back.
    LIST_ENTRY trees;
    ULONG num_untrimmed; // 0 if all chunks' lists are empty
    LIST_ENTRY dirty_trees; // trees that the next commit will write
    LIST_ENTRY trees_hash[TREES_HASH_SIZE]; // by the address they were loaded from, see tree_hash_list
    FAST_MUTEX trees_list_mutex;
    LIST_ENTRY all_fcbs;
    LIST_ENTRY unused_fcbs; // fcbs whose last reference was dropped, though they might have been referenced again since. See reap_fcbs.
    LIST_ENTRY unused_filerefs;
    FAST_MUTEX unused_mutex;
    LIST_ENTRY dirty_fcbs;
    ERESOURCE dirty_fcbs_lock;
    LIST_ENTRY dirty_filerefs;
    ERESOURCE dirty_filerefs_lock;
    LIST_ENTRY dirty_subvols;
    ERESOURCE dirty_subvols_lock;
    ERESOURCE chunk_lock;
    FAST_MUTEX reserve_mutex;
    uint64_t data_reserved;
    uint64_t data_avail;
    uint64_t data_avail_time;
    PDEVICE_OBJECT mounted_on;
    HANDLE flush_thread_handle;
    KTIMER flush_thread_timer;
    bool quick_removal; // Windows' policy for the device, i.e. it might be pulled out at any time
    volatile LONG commit_soon; // one of the COMMIT_IN_A_ values, or 0
    LONG num_fcbs;
    LONG mapped_orphans; // set if there might be fcbs with mapped_orphan set
    KEVENT flush_thread_finished;
    drv_calc_threads calcthreads;
    balance_info balance;
    scrub_info scrub;
    ERESOURCE send_load_lock;
    LONG running_sends;
    LIST_ENTRY send_ops;
    PFILE_OBJECT root_file;
    PVPB root_file_vpb; // VPB with a reference from root_file, if any. See mount_vol.
    struct _volume_device_extension* root_file_vde; // volume device whose open count includes root_file, see vol_close
    PAGED_LOOKASIDE_LIST tree_data_lookaside;
    PAGED_LOOKASIDE_LIST traverse_ptr_lookaside;
    PAGED_LOOKASIDE_LIST batch_item_lookaside;
    PAGED_LOOKASIDE_LIST fileref_lookaside;
    PAGED_LOOKASIDE_LIST fcb_lookaside;
    PAGED_LOOKASIDE_LIST name_bit_lookaside;
    NPAGED_LOOKASIDE_LIST range_lock_lookaside;
    NPAGED_LOOKASIDE_LIST fcb_np_lookaside;
    LIST_ENTRY list_entry;
    FILESYSTEM_STATISTICS stats; // counters for FSCTL_FILESYSTEM_GET_STATISTICS, only changed by interlocked operations
    LONG64 data_since_commit; // allocated since the last commit, see note_data_allocation
    LONG num_commits; // since the volume was mounted
    LONG64 data_to_free; // to be freed by the next commit, see note_extent_count
    uint64_t data_free_at_commit; // space available for data after the last commit
    LONG unreserved_since_commit; // set if a paging write had no reservation, i.e. came from a mapped view
    LONG commit_wanted;

    struct { // see logtree.c. Protected by tree_lock.
        bool possible; // whether superblock is that of the last commit
        bool broken; // nothing more can be logged until there's been a commit
        struct btrfs_super_block superblock;
        uint8_t chunk_tree_uuid[BTRFS_UUID_SIZE];
        LIST_ENTRY trees;
        struct _log_block* top; // root of the tree containing the other trees' roots
        LIST_ENTRY space; // space used by the log's blocks
        uint32_t num_blocks;
        uint64_t extra; // written to the log since the last commit, beyond what a short log would have needed
        uint64_t commit_size; // metadata written by the last commit
    } log;

    ERESOURCE log_lock; // held while something is written to the log. Acquired before tree_lock.
    LIST_ENTRY log_requests;
    FAST_MUTEX log_requests_lock;
} device_extension;

// Several threads can do this at the same time, so |= could lose a flag. The field isn't aligned to 8 bytes, but
// all flags we set are in its lower half.
static __inline void set_incompat_flag(device_extension* Vcb, ULONG flag) {
    InterlockedOr((LONG*)&Vcb->superblock.incompat_flags, (LONG)flag);
}

// Marks a node to be written by the next commit. Called with tree_lock held exclusively.
static __inline void set_tree_dirty(tree* t) {
    if (!t->write) {
        t->write = true;
        InsertTailList(&t->Vcb->dirty_trees, &t->list_entry_dirty);
    }
}

typedef struct {
    uint32_t type;
} control_device_extension;

typedef struct {
    uint32_t type;
    PDEVICE_OBJECT buspdo;
    PDEVICE_OBJECT attached_device;
    UNICODE_STRING bus_name;
} bus_device_extension;

typedef struct {
    uint8_t uuid[BTRFS_UUID_SIZE];
    uint64_t devid;
    uint64_t generation;
    PDEVICE_OBJECT devobj;
    PFILE_OBJECT fileobj;
    UNICODE_STRING pnp_name;
    uint64_t size;
    bool seeding;
    bool had_drive_letter;
    void* notification_entry;
    PFILE_OBJECT notify_fileobj; // file object named in its removal notifications. Only used for comparisons, as it might have been closed.
    bool removal_pending; // fileobj has been closed for a removal that could still be cancelled, so we hold a reference to devobj instead
    bool locked_for_removal; // ... and the volume mounted on it is locked
    ULONG disk_num;
    ULONG part_num;
    bool boot_volume;
    LIST_ENTRY list_entry;
} volume_child;

struct pdo_device_extension;

typedef struct _volume_device_extension {
    uint32_t type;
    UNICODE_STRING name; // points to name_buf, and can be read without a lock for as long as the device exists
    PDEVICE_OBJECT device;
    PDEVICE_OBJECT mounted_device;
    PDEVICE_OBJECT pdo;
    struct pdo_device_extension* pdode;
    UNICODE_STRING bus_name;
    PDEVICE_OBJECT attached_device;
    bool removing;
    bool dead;
    bool device_deleted;
    bool detached;
    LONG open_count;
    WCHAR name_buf[BTRFS_VOLUME_NAME_CHARS];
} volume_device_extension;

typedef struct pdo_device_extension {
    uint32_t type;
    uint8_t uuid[BTRFS_UUID_SIZE];
    volume_device_extension* vde;
    PDEVICE_OBJECT pdo;
    bool removable;
    bool dont_report;
    bool reported; // the bus has reported this to PnP
    bool gone; // removed from pdo_list without ever having had a volume device, so pdo_pnp has to delete it

    uint64_t num_children;
    uint64_t children_loaded;
    ERESOURCE child_lock;
    LIST_ENTRY children;

    LIST_ENTRY list_entry;
} pdo_device_extension;

typedef struct {
    LIST_ENTRY listentry;
    PSID sid;
    uint32_t uid;
} uid_map;

typedef struct {
    LIST_ENTRY listentry;
    PSID sid;
    uint32_t gid;
} gid_map;

enum write_data_status {
    WriteDataStatus_Pending,
    WriteDataStatus_Success,
    WriteDataStatus_Error,
    WriteDataStatus_Ignore
};

struct _write_data_context;

typedef struct {
    struct _write_data_context* context;
    uint8_t* buf;
    PMDL mdl;
    device* device;
    PIRP Irp;
    uint64_t address;
    uint32_t length;
    IO_STATUS_BLOCK iosb;
    enum write_data_status status;
    LIST_ENTRY list_entry;
} write_data_stripe;

typedef struct _write_data_context {
    KEVENT Event;
    LIST_ENTRY stripes;
    LONG stripes_left;
    bool need_wait;
    uint8_t *parity1, *parity2, *scratch;
    PMDL mdl, parity1_mdl, parity2_mdl;
    void (*when_done)(struct _write_data_context* wtc); // called instead of setting Event, at up to DISPATCH_LEVEL
} write_data_context;

// Parts of a single write to a file, see write_part.
typedef struct {
    LIST_ENTRY writes;
    unsigned int num;
    NTSTATUS Status; // of the parts already finished
} write_batch;

typedef struct {
    uint64_t address;
    uint32_t length;
    uint8_t* data;
    chunk* c;
    bool allocated;
    LIST_ENTRY list_entry;
} tree_write;

typedef struct {
    UNICODE_STRING us;
    LIST_ENTRY list_entry;
} name_bit;

_Requires_lock_not_held_(Vcb->fcb_lock)
_Acquires_shared_lock_(Vcb->fcb_lock)
static __inline void acquire_fcb_lock_shared(device_extension* Vcb) {
    ExAcquireResourceSharedLite(&Vcb->fcb_lock, true);
}

_Requires_lock_not_held_(Vcb->fcb_lock)
_Acquires_exclusive_lock_(Vcb->fcb_lock)
static __inline void acquire_fcb_lock_exclusive(device_extension* Vcb) {
    ExAcquireResourceExclusiveLite(&Vcb->fcb_lock, true);
}

_Requires_lock_held_(Vcb->fcb_lock)
_Releases_lock_(Vcb->fcb_lock)
static __inline void release_fcb_lock(device_extension* Vcb) {
    ExReleaseResourceLite(&Vcb->fcb_lock);
}

static __inline void* map_user_buffer(PIRP Irp, ULONG priority) {
    if (!Irp->MdlAddress) {
        return Irp->UserBuffer;
    } else {
        return MmGetSystemAddressForMdlSafe(Irp->MdlAddress, priority);
    }
}

// Returns the file, directory or stream that a handle is for, or NULL if it's for the volume or the control
// device. Any user can open a volume without any access rights. These have no inode, subvolume or name, and
// treating them as a file causes a bugcheck. The dispatch routines check this, so that the functions they
// call don't have to.
static __inline fcb* file_of_handle(PFILE_OBJECT FileObject) {
    fcb* f = FileObject ? FileObject->FsContext : NULL;
    ccb* c = FileObject ? FileObject->FsContext2 : NULL;

    return f && c && c->fileref && f != f->Vcb->volume_fcb ? f : NULL;
}

// Whether programs can change this fcb's data and size. Not true for directories, as their size comes from
// the names they contain. The right to write to a file is the same as the right to add files to a directory,
// so anybody with that right would otherwise be able to set the directory's size.
static __inline bool has_data(fcb* fcb) {
    return fcb->ads || fcb->type == BTRFS_FT_REG_FILE || fcb->type == BTRFS_FT_SYMLINK;
}

// Checks that a control code using a direct method has been given an output buffer. If this succeeds
// map_user_buffer only returns NULL if the output length is zero.
static __inline NTSTATUS check_output_buffer(PIRP Irp, ULONG code, ULONG length) {
    ULONG method = METHOD_FROM_CTL_CODE(code);

    if (length == 0 || (method != METHOD_IN_DIRECT && method != METHOD_OUT_DIRECT))
        return STATUS_SUCCESS;

    if (!Irp->MdlAddress)
        return STATUS_INVALID_USER_BUFFER;

    return MmGetSystemAddressForMdlSafe(Irp->MdlAddress, NormalPagePriority) ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}

static __inline uint64_t unix_time_to_win(struct btrfs_timespec* t) {
    return (t->sec * 10000000) + (t->nsec / 100) + 116444736000000000;
}

static __inline void win_time_to_unix(LARGE_INTEGER t, struct btrfs_timespec* out) {
    ULONGLONG l = (ULONGLONG)t.QuadPart - 116444736000000000;

    out->sec = l / 10000000;
    out->nsec = (uint32_t)((l % 10000000) * 100);
}

_Post_satisfies_(*stripe>=0&&*stripe<num_stripes)
static __inline void get_raid0_offset(_In_ uint64_t off, _In_ uint64_t stripe_length, _In_ uint16_t num_stripes, _Out_ uint64_t* stripeoff, _Out_ uint16_t* stripe) {
    uint64_t initoff, startoff;

    startoff = off % (num_stripes * stripe_length);
    initoff = (off / (num_stripes * stripe_length)) * stripe_length;

    *stripe = (uint16_t)(startoff / stripe_length);
    *stripeoff = initoff + startoff - (*stripe * stripe_length);
}

/* We only have 64 bits for a file ID, which isn't technically enough to be
 * unique on Btrfs. We fudge it by having three bytes for the subvol and
 * five for the inode, which should be good enough.
 * Inodes are also 64 bits on Linux, but the Linux driver seems to get round
 * this by tricking it into thinking subvols are separate volumes. */
static __inline uint64_t make_file_id(root* r, uint64_t inode) {
    return (r->id << 40) | (inode & 0xffffffffff);
}

// Returns the maximum length of an xattr's value given the length of its name, as the item has to fit into a
// node.
static __inline uint32_t max_xattr_value(device_extension* Vcb, uint32_t namelen) {
    return Vcb->superblock.nodesize - sizeof(struct btrfs_header) - sizeof(struct btrfs_item) - sizeof(struct btrfs_dir_item) - namelen;
}

#define keycmp(key1, key2)\
    ((key1.objectid < key2.objectid) ? -1 :\
    ((key1.objectid > key2.objectid) ? 1 :\
    ((key1.type < key2.type) ? -1 :\
    ((key1.type > key2.type) ? 1 :\
    ((key1.offset < key2.offset) ? -1 :\
    ((key1.offset > key2.offset) ? 1 :\
    0))))))

_Post_satisfies_(return>=n)
__inline static uint64_t sector_align(_In_ uint64_t n, _In_ uint64_t a) {
    if (n & (a - 1))
        n = (n + a) & ~(a - 1);

    return n;
}

__inline static bool is_subvol_readonly(root* r, PIRP Irp) {
    if (r->dropped || r->lastinode_unknown)
        return true;

    if (!(r->root_item.flags & BTRFS_ROOT_SUBVOL_RDONLY))
        return false;

    if (!r->reserved)
        return true;

    return (!Irp || Irp->RequestorMode == UserMode) && PsGetCurrentProcess() != r->reserved ? true : false;
}

// A volume or subvolume can become readonly while there are handles with write access. Called with tree_lock held.
__inline static NTSTATUS check_writable(fcb* fcb, PIRP Irp) {
    if (fcb->Vcb->readonly)
        return STATUS_MEDIA_WRITE_PROTECTED;

    return is_subvol_readonly(fcb->subvol, Irp) ? STATUS_ACCESS_DENIED : STATUS_SUCCESS;
}

// A name belongs to the subvolume containing it, so the name of a subvolume's root isn't part of that
// subvolume.
__inline static bool is_name_readonly(file_ref* fileref, PIRP Irp) {
    file_ref* parent = fileref->parent;

    return parent && parent->fcb != parent->fcb->Vcb->dummy_fcb && is_subvol_readonly(parent->fcb->subvol, Irp);
}

// in xor-gas.S
#if defined(_X86_) || defined(_AMD64_)
void __stdcall do_xor_sse2(uint8_t* buf1, uint8_t* buf2, uint32_t len);
void __stdcall do_xor_avx2(uint8_t* buf1, uint8_t* buf2, uint32_t len);
#endif

// in btrfs.c
_Ret_maybenull_
device* find_device_from_uuid(_In_ device_extension* Vcb, _In_ uint8_t* uuid);

// What commit_for_flush has to make safe. Everything but Flush_File and Flush_Names always needs a commit.
typedef enum {
    Flush_Names, // all names, but not the contents of any file
    Flush_File, // the file, and all names
    Flush_Metadata, // everything apart from data that's still in the cache
    Flush_Volume
} flush_scope;

NTSTATUS commit_for_flush(device_extension* Vcb, fcb* fcb, flush_scope scope, PIRP Irp);

_Success_(return)
bool get_file_attributes_from_xattr(_In_reads_bytes_(len) char* val, _In_ uint16_t len, _Out_ ULONG* atts);

ULONG get_file_attributes(_In_ _Requires_lock_held_(_Curr_->tree_lock) device_extension* Vcb, _In_ root* r, _In_ uint64_t inode,
                          _In_ uint8_t type, _In_ bool dotfile, _In_ bool ignore_xa, _In_opt_ PIRP Irp);

_Success_(return)
bool get_xattr(_In_ _Requires_lock_held_(_Curr_->tree_lock) device_extension* Vcb, _In_ root* subvol, _In_ uint64_t inode, _In_z_ char* name, _In_ uint32_t crc32,
               _Out_ uint8_t** data, _Out_ uint16_t* datalen, _In_opt_ PIRP Irp);

#ifndef DEBUG_FCB_REFCOUNTS
void free_fcb(_Inout_ fcb* fcb);
#endif
void free_fileref(_Inout_ file_ref* fr);
NTSTATUS protect_superblocks(_Inout_ chunk* c);
bool is_top_level(_In_ PIRP Irp);
NTSTATUS create_root(_In_ _Requires_exclusive_lock_held_(_Curr_->tree_lock) device_extension* Vcb, _In_ uint64_t id,
                     _Out_ root** rootptr, _In_ bool no_tree, _In_ uint64_t offset, _In_opt_ PIRP Irp);
void free_chunk(_In_ _Post_ptr_invalid_ chunk* c) __attribute__((nonnull(1)));
void set_inode_deleted(_In_ fcb* fcb);
void retire_dir_child(_In_ file_ref* fileref);
bool hold_volume(_In_ device_extension* Vcb);
void release_volume(_In_ device_extension* Vcb);
void add_volume(_In_ device_extension* Vcb);
device_extension* next_volume(_In_opt_ device_extension* Vcb);
NTSTATUS dev_ioctl(_In_ PDEVICE_OBJECT DeviceObject, _In_ ULONG ControlCode, _In_reads_bytes_opt_(InputBufferSize) PVOID InputBuffer, _In_ ULONG InputBufferSize,
                   _Out_writes_bytes_opt_(OutputBufferSize) PVOID OutputBuffer, _In_ ULONG OutputBufferSize, _In_ bool Override, _Out_opt_ IO_STATUS_BLOCK* iosb);
NTSTATUS check_file_name_valid(_In_ PUNICODE_STRING us, _In_ bool posix, _In_ bool stream);
void send_notification_fileref(_In_ file_ref* fileref, _In_ ULONG filter_match, _In_ ULONG action, _In_opt_ PUNICODE_STRING stream);
void queue_notification_fcb(_In_ file_ref* fileref, _In_ ULONG filter_match, _In_ ULONG action, _In_opt_ PUNICODE_STRING stream);

typedef void (__stdcall *xor_func)(uint8_t* buf1, uint8_t* buf2, uint32_t len);

extern xor_func do_xor;

#ifdef DEBUG_CHUNK_LOCKS
#define acquire_chunk_lock(c, Vcb) { ExAcquireResourceExclusiveLite(&c->lock, true); InterlockedIncrement(&Vcb->chunk_locks_held); }
#define release_chunk_lock(c, Vcb) { InterlockedDecrement(&Vcb->chunk_locks_held); ExReleaseResourceLite(&c->lock); }
#else
#define acquire_chunk_lock(c, Vcb) ExAcquireResourceExclusiveLite(&(c)->lock, true)
#define release_chunk_lock(c, Vcb) ExReleaseResourceLite(&(c)->lock)
#endif

void mark_fcb_dirty(_In_ fcb* fcb);
void mark_renamed_fcb_dirty(_In_ fcb* fcb);
void mark_fileref_dirty(_In_ file_ref* fileref);
// Returns how much an EA adds to EaSize (FILE_EA_INFORMATION and directory entries). As on NTFS, this is its
// size as a FILE_FULL_EA_INFORMATION, i.e. the size of the buffer needed to read it, padded to 4 bytes.
static __inline ULONG ea_entry_size(ULONG namelen, ULONG valuelen) {
    return ((ULONG)offsetof(FILE_FULL_EA_INFORMATION, EaName[0]) + namelen + 1 + valuelen + 3) & ~3u;
}

uint64_t fcb_extents_end(fcb* fcb);

// File object type for ObReferenceObjectByHandle. The mingw-w64 headers declare IoFileObjectType as
// dllimport, which makes it ntoskrnl's variable itself, i.e. the type. The WDK doesn't use dllimport here,
// which makes it a pointer to that variable. With mingw-w64 *IoFileObjectType would be the type's list of
// objects. This only happens to work while the list is empty. When Windows does use it, such as under Driver
// Verifier, every reference by handle fails.
#ifdef __MINGW32__
#define file_object_type ((POBJECT_TYPE)IoFileObjectType)
#else
#define file_object_type (*IoFileObjectType)
#endif

// Counters for FSCTL_FILESYSTEM_GET_STATISTICS. As on NTFS, reads and writes of file data are only counted if
// they go to disk, i.e. for paging or non-cached I/O. Metadata writes are counted separately.
static __inline void add_stat(ULONG* counter, ULONG n) {
    InterlockedExchangeAdd((LONG*)counter, (LONG)n);
}

static __inline void count_disk_io(device_extension* Vcb, bool write, ULONG bytes) {
    if (write) {
        add_stat(&Vcb->stats.UserFileWrites, 1);
        add_stat(&Vcb->stats.UserFileWriteBytes, bytes);
        add_stat(&Vcb->stats.UserDiskWrites, 1);
    } else {
        add_stat(&Vcb->stats.UserFileReads, 1);
        add_stat(&Vcb->stats.UserFileReadBytes, bytes);
        add_stat(&Vcb->stats.UserDiskReads, 1);
    }
}
NTSTATUS delete_fileref(_In_ file_ref* fileref, _In_opt_ PFILE_OBJECT FileObject, _In_opt_ PIRP Irp, _In_ LIST_ENTRY* rollback);
NTSTATUS chunk_lock_range(_In_ device_extension* Vcb, _In_ chunk* c, _In_ uint64_t start,
                          _In_ uint64_t length);
void chunk_unlock_range(_In_ device_extension* Vcb, _In_ chunk* c, _In_ uint64_t start, _In_ uint64_t length);
void call_device(_In_ device* dev, _In_ PIRP Irp);
NTSTATUS repeat_if_no_memory(_In_ device* dev, _In_ PIRP Irp, _In_ UCHAR major, _In_ UCHAR flags, _In_ uint64_t address,
                             _In_ uint32_t length, _In_ NTSTATUS Status);
void hold_devices(_In_ device_extension* Vcb);
void release_devices(_In_ device_extension* Vcb);
void change_device(_In_ _Requires_exclusive_lock_held_(_Curr_->tree_lock) device_extension* Vcb, _Inout_ device* dev,
                   _In_opt_ PDEVICE_OBJECT devobj, _In_opt_ PFILE_OBJECT fileobj);
device* new_device(void) __attribute__((warn_unused_result));
void init_device(_In_ device_extension* Vcb, _Inout_ device* dev, _In_ bool get_nums);
void init_file_cache(_In_ PFILE_OBJECT FileObject, _In_ CC_FILE_SIZES* ccfs);
void* alloc_patiently(_In_ POOL_TYPE type, _In_ SIZE_T size);
void* alloc_item_patiently(_Inout_ PPAGED_LOOKASIDE_LIST list);
PIRP alloc_irp_patiently(_In_ CCHAR stack_size);
PIRP build_flush_irp_patiently(_In_ PDEVICE_OBJECT DeviceObject, _Out_ IO_STATUS_BLOCK* iosb);
PMDL alloc_mdl_patiently(_In_opt_ void* va, _In_ ULONG length);
NTSTATUS lock_pages_patiently(_Inout_ PMDL mdl, _In_ LOCK_OPERATION op);
NTSTATUS sync_read_phys(_In_ PDEVICE_OBJECT DeviceObject, _In_ PFILE_OBJECT FileObject, _In_ uint64_t StartingOffset, _In_ ULONG Length,
                        _Out_writes_bytes_(Length) PUCHAR Buffer, _In_ bool override);
NTSTATUS get_device_pnp_name(_In_ PDEVICE_OBJECT DeviceObject, _Out_ PUNICODE_STRING pnp_name, _Out_ const GUID** guid);
void log_device_error(_In_ device_extension* Vcb, _Inout_ device* dev, _In_ int error);
NTSTATUS find_chunk_usage(_In_ _Requires_lock_held_(_Curr_->tree_lock) device_extension* Vcb, _In_opt_ PIRP Irp);

_Function_class_(DRIVER_ADD_DEVICE)
NTSTATUS __stdcall AddDevice(PDRIVER_OBJECT DriverObject, PDEVICE_OBJECT PhysicalDeviceObject);

void reap_fcb(fcb* fcb);
void reap_fcbs(device_extension* Vcb);
void reap_fileref(device_extension* Vcb, file_ref* fr);
void reap_filerefs(device_extension* Vcb);
NTSTATUS utf8_to_utf16(WCHAR* dest, ULONG dest_max, ULONG* dest_len, char* src, ULONG src_len);
NTSTATUS utf16_to_utf8(char* dest, ULONG dest_max, ULONG* dest_len, WCHAR* src, ULONG src_len);
uint32_t get_num_of_processors();

_Ret_maybenull_
root* find_default_subvol(_In_ _Requires_lock_held_(_Curr_->tree_lock) device_extension* Vcb, _In_opt_ PIRP Irp);

void do_shutdown(PIRP Irp, bool unloading);
bool check_superblock_checksum(struct btrfs_super_block* sb);
bool check_or_replace_superblock(_In_ PDEVICE_OBJECT device, _In_opt_ PFILE_OBJECT fileobj, _Inout_ struct btrfs_super_block* sb, _In_ ULONG size);

#ifdef _MSC_VER
#define funcname __FUNCTION__
#else
#define funcname __func__
#endif

extern uint32_t mount_compress;
extern uint32_t mount_compress_force;
extern uint32_t mount_compress_type;
extern uint32_t mount_zlib_level;
extern uint32_t mount_zstd_level;
extern uint32_t mount_flush_interval;
extern uint32_t mount_max_inline;
extern uint32_t mount_skip_balance;
extern uint32_t mount_no_barrier;
extern uint32_t mount_no_trim;
extern uint32_t mount_clear_cache;
extern uint32_t mount_allow_degraded;
extern uint32_t mount_readonly;
extern uint32_t mount_no_root_dir;
extern uint32_t mount_nodatacow;
extern uint32_t mount_no_log_tree;
extern uint32_t mount_allow_removable;
extern uint32_t mount_file_mode;
extern uint32_t mount_dir_mode;
extern uint32_t no_pnp;

#ifndef __GNUC__
#define __attribute__(x)
#endif

#ifdef _DEBUG

extern bool log_started;
extern uint32_t debug_log_level;

#ifdef DEBUG_LONG_MESSAGES

#define MSG(fn, file, line, s, level, ...) (!log_started || level <= debug_log_level) ? _debug_message(fn, file, line, s, ##__VA_ARGS__) : (void)0

#define TRACE(s, ...) MSG(funcname, __FILE__, __LINE__, s, 3, ##__VA_ARGS__)
#define WARN(s, ...) MSG(funcname, __FILE__, __LINE__, s, 2, ##__VA_ARGS__)
#define FIXME(s, ...) MSG(funcname, __FILE__, __LINE__, s, 1, ##__VA_ARGS__)
#define ERR(s, ...) MSG(funcname, __FILE__, __LINE__, s, 1, ##__VA_ARGS__)

void _debug_message(_In_ const char* func, _In_ const char* file, _In_ unsigned int line, _In_ char* s, ...) __attribute__((format(printf, 4, 5)));

#else

#define MSG(fn, s, level, ...) (!log_started || level <= debug_log_level) ? _debug_message(fn, s, ##__VA_ARGS__) : (void)0

#define TRACE(s, ...) MSG(funcname, s, 3, ##__VA_ARGS__)
#define WARN(s, ...) MSG(funcname, s, 2, ##__VA_ARGS__)
#define FIXME(s, ...) MSG(funcname, s, 1, ##__VA_ARGS__)
#define ERR(s, ...) MSG(funcname, s, 1, ##__VA_ARGS__)

void _debug_message(_In_ const char* func, _In_ char* s, ...) __attribute__((format(printf, 2, 3)));

#endif

#else

#define TRACE(s, ...) do { if (0) _debug_message(s, ##__VA_ARGS__); } while (0)
#define WARN(s, ...) do { if (0) _debug_message(s, ##__VA_ARGS__); } while (0)
#define FIXME(s, ...) DbgPrint("Btrfs FIXME : %s : " s, funcname, ##__VA_ARGS__)
#define ERR(s, ...) DbgPrint("Btrfs ERR : %s : " s, funcname, ##__VA_ARGS__)

void _debug_message(_In_ char* s, ...) __attribute__((format(printf, 1, 2)));

#endif

#ifdef DEBUG_FCB_REFCOUNTS
void _free_fcb(_Inout_ fcb* fcb, _In_ const char* func);
#define free_fcb(fcb) _free_fcb(fcb, funcname)
#endif

// in fastio.c
void init_fast_io_dispatch(FAST_IO_DISPATCH** fiod);
NTSTATUS register_section_callback(PDRIVER_OBJECT DriverObject);

// in sha256.c
void calc_sha256(uint8_t* hash, const void* input, size_t len);
#define SHA256_HASH_SIZE 32

// in blake2b-ref.c
void blake2b(void *out, size_t outlen, const void* in, size_t inlen);
#define BLAKE2_HASH_SIZE 32

enum rollback_type {
    ROLLBACK_INSERT_EXTENT,
    ROLLBACK_DELETE_EXTENT,
    ROLLBACK_ADD_SPACE,
    ROLLBACK_SUBTRACT_SPACE,
    ROLLBACK_UPDATE_CHANGED_EXTENT_REF,
    ROLLBACK_ADD_DIR_CHILD,
};

typedef struct {
    LIST_ENTRY list_entry;
    enum rollback_type type;

    union {
        struct {
            space_list* list;
            uint64_t address;
            uint64_t length;
            chunk* chunk;
        } space;

        struct {
            fcb* fcb;
            extent* ext;
        } extent;

        struct {
            uint64_t address;
            uint64_t size;
            uint64_t root;
            uint64_t objid;
            uint64_t offset;
            int32_t count;
        } changed_extent_ref;

        struct {
            fcb* parent;
            dir_child* dc;
        } dir_child;
    };
} rollback_item;

typedef struct {
    ANSI_STRING name;
    ANSI_STRING value;
    UCHAR flags;
    LIST_ENTRY list_entry;
} ea_item;

static const char lxuid[] = "$LXUID";
static const char lxgid[] = "$LXGID";
static const char lxmod[] = "$LXMOD";
static const char lxdev[] = "$LXDEV";

// in treefuncs.c
NTSTATUS find_item(_In_ _Requires_lock_held_(_Curr_->tree_lock) device_extension* Vcb, _In_ root* r, _Out_ traverse_ptr* tp,
                   _In_ const struct btrfs_key* searchkey, _In_ bool ignore, _In_opt_ PIRP Irp) __attribute__((nonnull(1,2,3,4)));
NTSTATUS find_item_to_level(device_extension* Vcb, root* r, traverse_ptr* tp, const struct btrfs_key* searchkey, bool ignore,
                            uint8_t level, PIRP Irp) __attribute__((nonnull(1,2,3,4)));
bool find_next_item(_Requires_lock_held_(_Curr_->tree_lock) device_extension* Vcb, const traverse_ptr* tp,
                    traverse_ptr* next_tp, bool ignore, PIRP Irp) __attribute__((nonnull(1,2,3)));
NTSTATUS get_next_item(_Requires_lock_held_(_Curr_->tree_lock) device_extension* Vcb, const traverse_ptr* tp,
                       traverse_ptr* next_tp, bool ignore, PIRP Irp) __attribute__((nonnull(1,2,3)));
NTSTATUS get_prev_item(_Requires_lock_held_(_Curr_->tree_lock) device_extension* Vcb, const traverse_ptr* tp,
                       traverse_ptr* prev_tp, PIRP Irp) __attribute__((nonnull(1,2,3)));
NTSTATUS advance_item(_Requires_lock_held_(_Curr_->tree_lock) device_extension* Vcb, traverse_ptr* tp, bool* end,
                      PIRP Irp) __attribute__((nonnull(1,2,3)));
void free_loaded_trees(device_extension* Vcb) __attribute__((nonnull(1)));
void free_trees(device_extension* Vcb) __attribute__((nonnull(1)));
NTSTATUS insert_tree_item(_In_ _Requires_exclusive_lock_held_(_Curr_->tree_lock) device_extension* Vcb, _In_ root* r, _In_ uint64_t objectid,
                          _In_ uint8_t type, _In_ uint64_t offset, _In_reads_bytes_opt_(size) _When_(return >= 0, __drv_aliasesMem) void* data,
                          _In_ uint16_t size, _Out_opt_ traverse_ptr* ptp, _In_opt_ PIRP Irp) __attribute__((nonnull(1,2)));
NTSTATUS delete_tree_item(_In_ _Requires_exclusive_lock_held_(_Curr_->tree_lock) device_extension* Vcb,
                          _Inout_ traverse_ptr* tp) __attribute__((nonnull(1,2)));
void free_tree(tree* t) __attribute__((nonnull(1)));
LIST_ENTRY* tree_hash_list(device_extension* Vcb, uint64_t address);
NTSTATUS load_tree(device_extension* Vcb, uint64_t addr, uint8_t* buf, root* r, tree** pt) __attribute__((nonnull(1,3,4,5)));
NTSTATUS do_load_tree(device_extension* Vcb, tree_holder* th, root* r, tree* t, tree_data* td, PIRP Irp) __attribute__((nonnull(1,2,3)));
void clear_rollback(LIST_ENTRY* rollback) __attribute__((nonnull(1)));
void do_rollback(device_extension* Vcb, LIST_ENTRY* rollback) __attribute__((nonnull(1,2)));
void free_trees_root(device_extension* Vcb, root* r) __attribute__((nonnull(1,2)));
void trim_memory(_In_ _Requires_exclusive_lock_held_(_Curr_->tree_lock) device_extension* Vcb);
void drop_ignored_items(_In_ tree* t);
int compare_batch_items(_In_ const batch_item* a, _In_ const batch_item* b);
NTSTATUS commit_batch_list(_Requires_exclusive_lock_held_(_Curr_->tree_lock) device_extension* Vcb,
                           LIST_ENTRY* batchlist, PIRP Irp) __attribute__((nonnull(1,2)));
void clear_batch_list(device_extension* Vcb, LIST_ENTRY* batchlist) __attribute__((nonnull(1,2)));
NTSTATUS skip_to_difference(device_extension* Vcb, traverse_ptr* tp, traverse_ptr* tp2, bool* ended1, bool* ended2) __attribute__((nonnull(1,2,3,4,5)));

// in search.c
NTSTATUS remove_drive_letter(PDEVICE_OBJECT mountmgr, PUNICODE_STRING devpath);

_Function_class_(KSTART_ROUTINE)
void __stdcall mountmgr_thread(_In_ void* context);

_Function_class_(DRIVER_NOTIFICATION_CALLBACK_ROUTINE)
NTSTATUS __stdcall pnp_notification(PVOID NotificationStructure, PVOID Context);

void disk_arrival(PUNICODE_STRING devpath);
bool volume_arrival(PUNICODE_STRING devpath, bool fve_callback);
void volume_removal(PUNICODE_STRING devpath);

_Function_class_(DRIVER_NOTIFICATION_CALLBACK_ROUTINE)
NTSTATUS __stdcall volume_notification(PVOID NotificationStructure, PVOID Context);

void remove_volume_child(_Inout_ _Requires_exclusive_lock_held_(_Curr_->child_lock) _Releases_exclusive_lock_(_Curr_->child_lock) _In_ volume_device_extension* vde,
                         _In_ volume_child* vc, _In_ bool skip_dev);
bool should_ignore_volume_arrival(_In_ PDEVICE_OBJECT devobj);
bool removable_refused(_In_ PDEVICE_OBJECT devobj);
extern KSPIN_LOCK fve_data_lock;

// in cache.c
void init_cache();
extern CACHE_MANAGER_CALLBACKS cache_callbacks;

// in write.c
NTSTATUS write_file(device_extension* Vcb, PIRP Irp, bool wait, bool deferred_write) __attribute__((nonnull(1,2)));
void init_side_writes(device_extension* Vcb);
void wait_for_side_writes(device_extension* Vcb, uint64_t address, uint64_t length);
bool is_side_write(device_extension* Vcb, uint64_t address, uint64_t length);
NTSTATUS write_file2(device_extension* Vcb, PIRP Irp, LARGE_INTEGER offset, void* buf, ULONG* length, bool paging_io, bool no_cache,
                     bool wait, bool deferred_write, bool write_irp, LIST_ENTRY* rollback) __attribute__((nonnull(1,2,4,5,11)));
void note_write_time(fcb* fcb, ccb* ccb) __attribute__((nonnull(1)));
NTSTATUS write_promptly(PFILE_OBJECT FileObject, uint64_t start, uint64_t end) __attribute__((nonnull(1)));
void hurry_lazy_writer(ULONG length);
NTSTATUS truncate_file(fcb* fcb, uint64_t end, PIRP Irp, LIST_ENTRY* rollback) __attribute__((nonnull(1,4)));
NTSTATUS reserve_data_space(fcb* fcb, uint64_t start, uint64_t end, bool may_recalc) __attribute__((nonnull(1)));
bool commit_to_make_room(device_extension* Vcb, fcb* fcb, PIRP Irp) __attribute__((nonnull(1,2)));
void make_room_for_mapping(fcb* fcb) __attribute__((nonnull(1)));
NTSTATUS alloc_grown_part(fcb* fcb, PIRP Irp) __attribute__((nonnull(1)));
void note_data_allocation(device_extension* Vcb, uint64_t length) __attribute__((nonnull(1)));
void note_commit(device_extension* Vcb) __attribute__((nonnull(1)));
LIST_ENTRY* first_extent_for(fcb* fcb, uint64_t offset) __attribute__((nonnull(1)));
void free_csum(extent* ext);
void drop_extent_index(fcb* fcb) __attribute__((nonnull(1)));
void drop_tree_marks(tree* t) __attribute__((nonnull(1)));
uint64_t data_space_to_use(device_extension* Vcb) __attribute__((nonnull(1)));
void note_unreserved_write(device_extension* Vcb, bool failed) __attribute__((nonnull(1)));
void release_data_space(fcb* fcb, uint64_t start, uint64_t end) __attribute__((nonnull(1)));
bool may_be_inline(fcb* fcb, uint64_t size) __attribute__((nonnull(1)));
NTSTATUS give_proper_extents(fcb* fcb, PIRP Irp, LIST_ENTRY* rollback) __attribute__((nonnull(1,3)));
NTSTATUS extend_file(fcb* fcb, file_ref* fileref, uint64_t end, bool prealloc, PIRP Irp, LIST_ENTRY* rollback) __attribute__((nonnull(1,6)));
NTSTATUS excise_extents(device_extension* Vcb, fcb* fcb, uint64_t start_data, uint64_t end_data, PIRP Irp, LIST_ENTRY* rollback) __attribute__((nonnull(1,2)));
void index_chunks(device_extension* Vcb);
bool chunk_may_have_room(const chunk* c, uint64_t type, uint64_t length);
uint16_t max_missing_devices(const chunk* c);
bool can_write_all_chunks(device_extension* Vcb);
chunk* get_chunk_from_address(device_extension* Vcb, uint64_t address) __attribute__((nonnull(1)));
NTSTATUS alloc_chunk(device_extension* Vcb, uint64_t flags, chunk** pc, bool full_size) __attribute__((nonnull(1,3)));
NTSTATUS write_data(_In_ device_extension* Vcb, _In_ uint64_t address, _In_reads_bytes_(length) void* data, _In_ uint32_t length, _In_ write_data_context* wtc,
                    _In_opt_ PIRP Irp, _In_opt_ chunk* c, _In_ bool file_write, _In_ uint64_t irp_offset, _In_ ULONG priority) __attribute__((nonnull(1,3,5)));
void init_write_batch(write_batch* batch);
NTSTATUS write_part(device_extension* Vcb, uint64_t address, void* data, uint32_t length, PIRP Irp, bool file_write, uint64_t irp_offset,
                    ULONG priority, write_batch* batch) __attribute__((nonnull(1,3,9)));
NTSTATUS finish_write_batch(device_extension* Vcb, write_batch* batch);
NTSTATUS write_data_complete(device_extension* Vcb, uint64_t address, void* data, uint32_t length, PIRP Irp, chunk* c, bool file_write,
                             uint64_t irp_offset, ULONG priority) __attribute__((nonnull(1,3)));
void free_write_data_stripes(write_data_context* wtc) __attribute__((nonnull(1)));

_Dispatch_type_(IRP_MJ_WRITE)
_Function_class_(DRIVER_DISPATCH)
NTSTATUS __stdcall drv_write(IN PDEVICE_OBJECT DeviceObject, IN PIRP Irp) __attribute__((nonnull(1,2)));

_Requires_lock_held_(c->lock)
_When_(return == STATUS_SUCCESS, _Releases_lock_(c->lock))
NTSTATUS insert_extent_chunk(_In_ device_extension* Vcb, _In_ fcb* fcb, _In_ chunk* c,
                             _In_ uint64_t start_data, _In_ uint64_t length, _In_ bool prealloc,
                             _In_opt_ void* data, _In_opt_ PIRP Irp, _In_ LIST_ENTRY* rollback,
                             _In_ uint8_t compression, _In_ uint64_t ram_bytes,
                             _In_ bool file_write, _In_ uint64_t irp_offset, _In_opt_ write_batch* batch) __attribute__((nonnull(1,2,3)));

void free_copy_buffers(device_extension* Vcb);
NTSTATUS flush_cached_data(fcb* fcb, uint64_t start, uint64_t length) __attribute__((nonnull(1)));
NTSTATUS flush_for_direct_io(fcb* fcb, uint64_t start, uint64_t length) __attribute__((nonnull(1)));
void drop_stale_pages(fcb* fcb, uint64_t new_size) __attribute__((nonnull(1)));
NTSTATUS do_write_file(fcb* fcb, uint64_t start_data, uint64_t end_data, void* data, PIRP Irp, bool file_write, uint32_t irp_offset, LIST_ENTRY* rollback) __attribute__((nonnull(1, 4)));
bool find_data_address_in_chunk(device_extension* Vcb, chunk* c, uint64_t length, uint64_t* address) __attribute__((nonnull(1, 2, 4)));
void get_raid56_lock_range(chunk* c, uint64_t address, uint64_t length, uint64_t* lockaddr, uint64_t* locklen) __attribute__((nonnull(1,4,5)));
NTSTATUS add_extent_to_fcb(_In_ fcb* fcb, _In_ uint64_t offset, _In_reads_bytes_(edsize) struct btrfs_file_extent_item* ed, _In_ uint16_t edsize,
                           _In_ bool unique, _In_opt_ _When_(return >= 0, __drv_aliasesMem) void* csum, _In_ LIST_ENTRY* rollback) __attribute__((nonnull(1,3)));
void add_extent(_In_ fcb* fcb, _In_ LIST_ENTRY* prevextle, _In_ __drv_aliasesMem extent* newext) __attribute__((nonnull(1,2,3)));
NTSTATUS compress_inline(fcb* fcb, uint8_t* buf, unsigned int length,
                         uint8_t* compress_type, unsigned int* inline_len);

// in dirctrl.c

_Dispatch_type_(IRP_MJ_DIRECTORY_CONTROL)
_Function_class_(DRIVER_DISPATCH)
NTSTATUS __stdcall drv_directory_control(IN PDEVICE_OBJECT DeviceObject, IN PIRP Irp);

ULONG get_reparse_tag(device_extension* Vcb, root* subvol, uint64_t inode, uint8_t type, ULONG atts, bool lxss, PIRP Irp);
ULONG get_reparse_tag_fcb(fcb* fcb);

// in security.c
bool check_file_access(fcb* fcb, struct _fcb* parent, PSECURITY_SUBJECT_CONTEXT subjcont, ACCESS_MASK desired, ACCESS_MASK previous,
                       KPROCESSOR_MODE mode, ACCESS_MASK* granted, NTSTATUS* Status) __attribute__((nonnull(1,3,7,8)));

_Dispatch_type_(IRP_MJ_QUERY_SECURITY)
_Function_class_(DRIVER_DISPATCH)
NTSTATUS __stdcall drv_query_security(IN PDEVICE_OBJECT DeviceObject, IN PIRP Irp);

_Dispatch_type_(IRP_MJ_SET_SECURITY)
_Function_class_(DRIVER_DISPATCH)
NTSTATUS __stdcall drv_set_security(IN PDEVICE_OBJECT DeviceObject, IN PIRP Irp);

NTSTATUS fcb_get_sd(fcb* fcb, struct _fcb* parent, bool look_for_xattr, PIRP Irp);
void add_user_mapping(WCHAR* sidstring, ULONG sidstringlength, uint32_t uid);
void add_group_mapping(WCHAR* sidstring, ULONG sidstringlength, uint32_t gid);
uint32_t sid_to_uid(PSID sid);
NTSTATUS uid_to_sid(uint32_t uid, PSID* sid);
NTSTATUS fcb_get_new_sd(fcb* fcb, file_ref* parfileref, ACCESS_STATE* as);
void find_gid(struct _fcb* fcb, struct _fcb* parfcb, PSECURITY_SUBJECT_CONTEXT subjcont);

// in fileinfo.c

_Dispatch_type_(IRP_MJ_SET_INFORMATION)
_Function_class_(DRIVER_DISPATCH)
NTSTATUS __stdcall drv_set_information(IN PDEVICE_OBJECT DeviceObject, IN PIRP Irp);

_Dispatch_type_(IRP_MJ_QUERY_INFORMATION)
_Function_class_(DRIVER_DISPATCH)
NTSTATUS __stdcall drv_query_information(IN PDEVICE_OBJECT DeviceObject, IN PIRP Irp);

_Dispatch_type_(IRP_MJ_QUERY_EA)
_Function_class_(DRIVER_DISPATCH)
NTSTATUS __stdcall drv_query_ea(IN PDEVICE_OBJECT DeviceObject, IN PIRP Irp);

_Dispatch_type_(IRP_MJ_SET_EA)
_Function_class_(DRIVER_DISPATCH)
NTSTATUS __stdcall drv_set_ea(IN PDEVICE_OBJECT DeviceObject, IN PIRP Irp);

bool has_open_children(file_ref* fileref);
bool has_open_files(device_extension* Vcb);
NTSTATUS fill_in_file_network_open_information(FILE_NETWORK_OPEN_INFORMATION* fnoi, fcb* fcb, file_ref* fileref, LONG* length);
NTSTATUS stream_set_end_of_file_information(device_extension* Vcb, uint16_t end, fcb* fcb, file_ref* fileref);
NTSTATUS fileref_get_filename(file_ref* fileref, PUNICODE_STRING fn, USHORT* name_offset, ULONG* preqlen);
void insert_dir_child_into_hash_lists(fcb* fcb, dir_child* dc);
void remove_dir_child_from_hash_lists(fcb* fcb, dir_child* dc);
NTSTATUS add_dir_hash(fcb* fcb);
bool has_room_for_name(fcb* dir, const ANSI_STRING* utf8);
bool is_stream_hash_free(fcb* fcb, const ANSI_STRING* xattr, const dir_child* except);
dir_child* find_dir_child(fcb* fcb, const UNICODE_STRING* name, uint32_t hash, bool case_sensitive);
void add_fcb_to_subvol(_In_ _Requires_exclusive_lock_held_(_Curr_->Vcb->fcb_lock) fcb* fcb);
void add_fcb_to_subvol_first(_In_ _Requires_exclusive_lock_held_(_Curr_->Vcb->fcb_lock) fcb* fcb);
LIST_ENTRY* fcb_hash_list(root* r, uint32_t hash);
void init_fcb_lists(root* r);
void free_fcb_hash(root* r);
void remove_fcb_from_subvol(_In_ _Requires_exclusive_lock_held_(_Curr_->Vcb->fcb_lock) fcb* fcb);

// in reparse.c
NTSTATUS get_reparse_point(PFILE_OBJECT FileObject, void* buffer, DWORD buflen, ULONG_PTR* retlen);
void symlink_to_file(fcb* fcb, file_ref* fileref, ccb* ccb);
void detach_vol(volume_device_extension* vde);
NTSTATUS set_reparse_point2(fcb* fcb, REPARSE_DATA_BUFFER* rdb, ULONG buflen, ccb* ccb, file_ref* fileref, PIRP Irp, LIST_ENTRY* rollback);
NTSTATUS set_reparse_point(PIRP Irp);
NTSTATUS delete_reparse_point(PIRP Irp);

// in create.c

bool ends_with_data_suffix(const UNICODE_STRING* name) __attribute__((nonnull(1)));
NTSTATUS wait_for_oplock(fcb* fcb, PIRP Irp, bool handle) __attribute__((nonnull(1, 2)));

_Dispatch_type_(IRP_MJ_CREATE)
_Function_class_(DRIVER_DISPATCH)
NTSTATUS __stdcall drv_create(IN PDEVICE_OBJECT DeviceObject, IN PIRP Irp);

NTSTATUS open_fileref(_Requires_lock_held_(_Curr_->tree_lock) _Requires_exclusive_lock_held_(_Curr_->fcb_lock) _In_ device_extension* Vcb, _Out_ file_ref** pfr,
                      _In_ PUNICODE_STRING fnus, _In_opt_ file_ref* related, _In_ bool parent, _Out_opt_ USHORT* parsed, _Out_opt_ ULONG* fn_offset, _In_ POOL_TYPE pooltype,
                      _In_ bool case_sensitive, _In_opt_ PIRP Irp);
NTSTATUS open_fcb(_Requires_lock_held_(_Curr_->tree_lock) _Requires_exclusive_lock_held_(_Curr_->fcb_lock) device_extension* Vcb,
                  root* subvol, uint64_t inode, uint8_t type, PANSI_STRING utf8, bool always_add_hl, fcb* parent, fcb** pfcb, POOL_TYPE pooltype, PIRP Irp);
NTSTATUS load_csum(_Requires_lock_held_(_Curr_->tree_lock) device_extension* Vcb, void* csum, uint64_t start, uint64_t length, PIRP Irp);
NTSTATUS load_dir_children(_Requires_lock_held_(_Curr_->tree_lock) device_extension* Vcb, fcb* fcb, bool ignore_size, PIRP Irp);
NTSTATUS add_dir_child(fcb* fcb, uint64_t inode, bool subvol, PANSI_STRING utf8,
                       PUNICODE_STRING name, uint8_t type, dir_child** pdc,
                       LIST_ENTRY* rollback);
NTSTATUS open_fileref_child(_Requires_lock_held_(_Curr_->tree_lock) _Requires_exclusive_lock_held_(_Curr_->fcb_lock) _In_ device_extension* Vcb,
                            _In_ file_ref* sf, _In_ PUNICODE_STRING name, _In_ bool case_sensitive, _In_ bool lastpart, _In_ bool streampart,
                            _In_ POOL_TYPE pooltype, _Out_ file_ref** psf2, _In_opt_ PIRP Irp);
BOOLEAN __stdcall fast_io_query_open(PIRP Irp, FILE_NETWORK_OPEN_INFORMATION* info, PDEVICE_OBJECT DeviceObject);
fcb* create_fcb(device_extension* Vcb, POOL_TYPE pool_type);
NTSTATUS find_file_in_dir(PUNICODE_STRING filename, fcb* fcb, root** subvol, uint64_t* inode, dir_child** pdc, bool case_sensitive);
uint32_t inherit_mode(fcb* parfcb, bool is_dir);
uint32_t new_mode(fcb* parfcb, bool is_dir);
file_ref* create_fileref(device_extension* Vcb);
NTSTATUS open_fileref_by_inode(_Requires_exclusive_lock_held_(_Curr_->fcb_lock) device_extension* Vcb, root* subvol, uint64_t inode, file_ref** pfr, PIRP Irp);

// in fsctl.c
NTSTATUS fsctl_request(PDEVICE_OBJECT DeviceObject, PIRP* Pirp, uint32_t type);
void do_unlock_volume(device_extension* Vcb);
void trim_whole_device(device* dev);
NTSTATUS flush_subvol_fcbs(root* subvol);
bool same_mount(PFILE_OBJECT fo1, PFILE_OBJECT fo2);
bool fcb_is_inline(fcb* fcb);
void stop_balance_and_scrub(device_extension* Vcb);
NTSTATUS dismount_volume(device_extension* Vcb, bool shutdown, PIRP Irp);
NTSTATUS flush_fcb_caches(device_extension* Vcb, bool tell_once);
NTSTATUS write_before_removal(device_extension* Vcb, PIRP Irp);
void write_unwritten(device_extension* Vcb);
void purge_fcb_caches(device_extension* Vcb);
void volume_lost(device_extension* Vcb);

// Returns the address of the first sector that an extent's checksums are for.
static __inline uint64_t csum_address(const extent* ext) {
    const struct btrfs_file_extent_item* ed = &ext->extent_data;

    return ed->compression == BTRFS_COMPRESS_NONE ? ed->disk_bytenr + ed->offset : ed->disk_bytenr;
}

static __inline uint64_t csum_sectors(const fcb* fcb, const extent* ext) {
    const struct btrfs_file_extent_item* ed = &ext->extent_data;

    return (ed->compression == BTRFS_COMPRESS_NONE ? ed->num_bytes : ed->disk_num_bytes) >> fcb->Vcb->sector_shift;
}

static __inline bool has_new_checksums(const extent* ext) {
    return ext->inserted && ext->csum && ext->extent_data.type == BTRFS_FILE_EXTENT_REG &&
           ext->extent_data.disk_num_bytes > 0; // not sparse
}

// in logtree.c
void init_log(device_extension* Vcb);
void free_log(device_extension* Vcb);
NTSTATUS end_log(device_extension* Vcb);
typedef struct {
    LIST_ENTRY list_entry;
    fcb* fcb; // NULL if this is only about the names
    bool done;
    NTSTATUS Status;
} log_request;

NTSTATUS log_writes(device_extension* Vcb, LIST_ENTRY* requests);
void add_log_range(fcb* fcb, uint64_t start, uint64_t end);
void forget_log_ranges(fcb* fcb);
void replay_log(device_extension* Vcb, PIRP Irp);

// in flushthread.c

_Function_class_(KSTART_ROUTINE)
#define COMMIT_IN_A_SECOND 1
#define COMMIT_IN_A_MOMENT 2
void finish_volume(device_extension* Vcb);
void commit_soon(device_extension* Vcb, bool closed);
bool keep_while_mapped(fcb* fcb);
bool is_unused_orphan(_In_ fcb* fcb);
void delete_unused_orphan(_In_ file_ref* fileref, _In_opt_ PIRP Irp);
#define MAX_CACHED_ORPHANS 16 // maximum per call
#define MAX_FCBS_FOR_CACHE 50000 // see worth_keeping
#define SMALL_FILE_SIZE 0x100000

// 64 TiB. Btrfs allows 2^63 bytes, but Windows can't cope with that. When the cache manager closes a file it
// goes through it in steps of 256 KiB while we hold our locks, which took 40 s for a file of 2^53 bytes, and
// near 2^63 its arithmetic overflows (bugcheck 0x34). It uses the file's nominal size, so sparse files are
// affected too.
#define MAX_FILE_SIZE (1ull << 46)

#define MAX_DIR_DEPTH 0x10000 // more than this can only be a loop

// in bytes of UTF-16, as a REPARSE_DATA_BUFFER contains the target of a symlink twice and has 16-bit lengths
#define MAX_LINK_LENGTH ((UINT16_MAX - offsetof(REPARSE_DATA_BUFFER, SymbolicLinkReparseBuffer.PathBuffer)) / 2)
unsigned int free_mapped_orphans(device_extension* Vcb, fcb** cached);
void purge_mapped_orphans(fcb** cached, unsigned int num_cached);
void __stdcall flush_thread(void* context);

NTSTATUS do_write(device_extension* Vcb, PIRP Irp);
void roll_back_roots(LIST_ENTRY* roots);
NTSTATUS get_tree_new_address(device_extension* Vcb, tree* t, PIRP Irp);
NTSTATUS flush_fcb(fcb* fcb, bool cache, LIST_ENTRY* batchlist, PIRP Irp);
NTSTATUS write_data_phys(_In_ PDEVICE_OBJECT device, _In_ PFILE_OBJECT fileobj, _In_ uint64_t address,
                         _In_reads_bytes_(length) void* data, _In_ uint32_t length);
bool is_tree_unique(device_extension* Vcb, tree* t, PIRP Irp);
NTSTATUS check_write(device_extension* Vcb, chunk* c, write_data_context* wtc);
NTSTATUS do_tree_writes(device_extension* Vcb, LIST_ENTRY* tree_writes, bool no_free);
void repair_superblocks(device_extension* Vcb);
NTSTATUS write_log_superblocks(device_extension* Vcb, uint64_t log_root, uint8_t level);
NTSTATUS add_checksum_entry(device_extension* Vcb, uint64_t address, ULONG length,
                            void* csum, PIRP Irp);
bool find_metadata_address_in_chunk(device_extension* Vcb, chunk* c, uint64_t* address);
_Requires_exclusive_lock_held_(Vcb->chunk_lock)
bool reuse_dropped_chunks(device_extension* Vcb, bool last_resort) __attribute__((nonnull(1)));

void add_trim_entry_avoid_sb(device_extension* Vcb, device* dev, uint64_t address, uint64_t size);
NTSTATUS flush_partial_stripe(device_extension* Vcb, chunk* c, partial_stripe* ps);
NTSTATUS update_dev_item(device_extension* Vcb, device* device, PIRP Irp);
void calc_tree_checksum(device_extension* Vcb, struct btrfs_header* th);

// in read.c

_Dispatch_type_(IRP_MJ_READ)
_Function_class_(DRIVER_DISPATCH)
NTSTATUS __stdcall drv_read(PDEVICE_OBJECT DeviceObject, PIRP Irp);

NTSTATUS read_data(_In_ device_extension* Vcb, _In_ uint64_t addr, _In_ uint32_t length, _In_reads_bytes_opt_(length*sizeof(uint32_t)/Vcb->superblock.sectorsize) void* csum,
                   _In_ bool is_tree, _Out_writes_bytes_(length) uint8_t* buf, _In_opt_ chunk* c, _Out_opt_ chunk** pc, _In_opt_ PIRP Irp, _In_ uint64_t generation, _In_ bool file_read,
                   _In_ ULONG priority);
NTSTATUS read_file(fcb* fcb, uint8_t* data, uint64_t start, uint64_t length, ULONG* pbr, PIRP Irp) __attribute__((nonnull(1, 2)));
NTSTATUS read_stream(fcb* fcb, uint8_t* data, uint64_t start, ULONG length, ULONG* pbr) __attribute__((nonnull(1, 2)));
NTSTATUS do_read(PIRP Irp, bool wait, ULONG* bytes_read);
NTSTATUS check_csum(device_extension* Vcb, uint8_t* data, uint32_t sectors, void* csum);
void raid6_recover2(uint8_t* sectors, uint16_t num_stripes, ULONG sector_size, uint16_t missing1, uint16_t missing2, uint8_t* out);
void get_tree_checksum(device_extension* Vcb, struct btrfs_header* th, void* csum);
bool check_tree_checksum(device_extension* Vcb, struct btrfs_header* th);
void get_sector_csum(device_extension* Vcb, void* buf, void* csum);
bool check_sector_csum(device_extension* Vcb, void* buf, void* csum);

// in pnp.c

_Dispatch_type_(IRP_MJ_PNP)
_Function_class_(DRIVER_DISPATCH)
NTSTATUS __stdcall drv_pnp(PDEVICE_OBJECT DeviceObject, PIRP Irp);

NTSTATUS pnp_surprise_removal(PDEVICE_OBJECT DeviceObject, PIRP Irp);
NTSTATUS pnp_query_remove_device(PDEVICE_OBJECT DeviceObject, PIRP Irp);

// in space.c
void init_space_list(space_list* list);
void clear_space_list(space_list* list);
space* find_space(space_list* list, uint64_t address);
space* find_space_of_size(space_list* list, uint64_t size);
space* find_largest_space(space_list* list);
space* next_space(space_list* list, space* s);
NTSTATUS space_list_add(chunk* c, uint64_t address, uint64_t length, LIST_ENTRY* rollback);
NTSTATUS space_list_add2(space_list* list, uint64_t address, uint64_t length, chunk* c, LIST_ENTRY* rollback);
NTSTATUS space_list_subtract(chunk* c, uint64_t address, uint64_t length, LIST_ENTRY* rollback);
NTSTATUS space_list_subtract2(space_list* list, uint64_t address, uint64_t length, chunk* c, LIST_ENTRY* rollback);
NTSTATUS space_list_merge(space_list* list, space_list* other);

// in free-space.c
NTSTATUS load_cache_chunk(device_extension* Vcb, chunk* c, PIRP Irp);
NTSTATUS clear_free_space_cache(device_extension* Vcb, LIST_ENTRY* batchlist, PIRP Irp);
NTSTATUS allocate_cache(device_extension* Vcb, bool* changed, PIRP Irp);
NTSTATUS update_chunk_caches(device_extension* Vcb, PIRP Irp);
NTSTATUS update_chunk_caches_tree(device_extension* Vcb, PIRP Irp);
NTSTATUS load_stored_free_space_cache(device_extension* Vcb, chunk* c, bool load_only, PIRP Irp);

// in extent-tree.c
NTSTATUS increase_extent_refcount_data(device_extension* Vcb, uint64_t address, uint64_t size, uint64_t root, uint64_t inode, uint64_t offset, uint32_t refcount, PIRP Irp);
NTSTATUS increase_extent_refcount_shared_data(device_extension* Vcb, uint64_t address,
                                              uint64_t size, uint64_t offset,
                                              uint32_t count, PIRP Irp);
NTSTATUS increase_extent_refcount_tree(device_extension* Vcb, uint64_t address, uint64_t offset, struct btrfs_key* firstitem, uint8_t level, PIRP Irp);
NTSTATUS increase_extent_refcount_shared_block(device_extension* Vcb, uint64_t address,
                                               uint64_t offset, struct btrfs_key* firstitem,
                                               uint8_t level, PIRP Irp);
NTSTATUS decrease_extent_refcount_data(device_extension* Vcb, uint64_t address, uint64_t size, uint64_t root, uint64_t inode, uint64_t offset,
                                       uint32_t refcount, bool superseded, PIRP Irp);
NTSTATUS decrease_extent_refcount_shared_data(device_extension* Vcb, uint64_t address,
                                              uint64_t size, uint64_t offset,
                                              uint32_t count, bool superseded,
                                              PIRP Irp);
NTSTATUS decrease_extent_refcount_tree(device_extension* Vcb, uint64_t address,
                                       uint64_t root, PIRP Irp);
NTSTATUS decrease_extent_refcount_shared_block(device_extension* Vcb, uint64_t address,
                                               uint64_t offset, PIRP Irp);
NTSTATUS get_extent_refcount(device_extension* Vcb, uint64_t address, uint64_t size, uint64_t* rc, PIRP Irp);
bool is_extent_unique(device_extension* Vcb, uint64_t address, uint64_t size, PIRP Irp);
NTSTATUS get_extent_flags(device_extension* Vcb, uint64_t address, uint64_t* flags, PIRP Irp);
NTSTATUS update_extent_flags(device_extension* Vcb, uint64_t address, uint64_t flags, PIRP Irp);
void add_changed_extent(chunk* c, changed_extent* ce) __attribute__((nonnull(1,2)));
void remove_changed_extent(chunk* c, changed_extent* ce) __attribute__((nonnull(1,2)));
NTSTATUS update_changed_extent_ref(device_extension* Vcb, chunk* c, uint64_t address,
                                   uint64_t size, uint64_t root, uint64_t objid,
                                   uint64_t offset, int32_t count, bool no_csum,
                                   bool superseded, PIRP Irp, LIST_ENTRY* rollback);
NTSTATUS add_changed_extent_ref(chunk* c, uint64_t address, uint64_t size,
                                uint64_t root, uint64_t objid, uint64_t offset,
                                uint32_t count, bool no_csum, LIST_ENTRY* rollback);
NTSTATUS find_extent_shared_tree_refcount(device_extension* Vcb, uint64_t address, uint64_t parent, uint64_t* count, PIRP Irp);
NTSTATUS find_extent_shared_data_refcount(device_extension* Vcb, uint64_t address, uint64_t parent, uint32_t* count, PIRP Irp);
NTSTATUS insert_data_ref(device_extension* Vcb, uint64_t address, struct btrfs_extent_data_ref* edr, PIRP Irp);
uint64_t get_extent_data_ref_hash2(uint64_t root, uint64_t objid, uint64_t offset);
changed_extent* find_changed_extent(chunk* c, uint64_t address, uint64_t size);
changed_extent* get_changed_extent_item(chunk* c, uint64_t address, uint64_t size,
                                        bool no_csum);

// in worker-thread.c
void do_read_job(PIRP Irp);
bool start_direct_read(device_extension* Vcb, PIRP Irp);
NTSTATUS post_request(device_extension* Vcb, PIRP Irp);

// in registry.c
void read_registry(PUNICODE_STRING regpath, bool refresh);
NTSTATUS registry_mark_volume_mounted(uint8_t* uuid);
NTSTATUS registry_mark_volume_unmounted(uint8_t* uuid);
NTSTATUS registry_load_volume_options(device_extension* Vcb);
void watch_registry(HANDLE regh);

// in compress.c
NTSTATUS zlib_decompress(uint8_t* inbuf, uint32_t inlen, uint8_t* outbuf, uint32_t outlen);
NTSTATUS lzo_decompress(uint8_t* inbuf, uint32_t inlen, uint8_t* outbuf, uint32_t outlen, uint32_t inpageoff);
NTSTATUS zstd_decompress(uint8_t* inbuf, uint32_t inlen, uint8_t* outbuf, uint32_t outlen);
NTSTATUS write_compressed(fcb* fcb, uint64_t start_data, uint64_t end_data, void* data, PIRP Irp, LIST_ENTRY* rollback);
NTSTATUS zlib_compress(uint8_t* inbuf, uint32_t inlen, uint8_t* outbuf, uint32_t outlen, unsigned int level, unsigned int* space_left);
NTSTATUS lzo_compress(uint8_t* inbuf, uint32_t inlen, uint8_t* outbuf, uint32_t outlen, unsigned int* space_left);
NTSTATUS zstd_compress(uint8_t* inbuf, uint32_t inlen, uint8_t* outbuf, uint32_t outlen, uint32_t level, unsigned int* space_left);

// in galois.c
void galois_double(uint8_t* data, uint32_t len);
void galois_divpower(uint8_t* data, uint8_t div, uint32_t readlen);
uint8_t gpow2(uint8_t e);
uint8_t gmul(uint8_t a, uint8_t b);
uint8_t gdiv(uint8_t a, uint8_t b);

// in devctrl.c

_Dispatch_type_(IRP_MJ_DEVICE_CONTROL)
_Function_class_(DRIVER_DISPATCH)
NTSTATUS __stdcall drv_device_control(IN PDEVICE_OBJECT DeviceObject, IN PIRP Irp);

// in calcthread.c

_Function_class_(KSTART_ROUTINE)
void __stdcall calc_thread(void* context);

void do_calc_job(device_extension* Vcb, uint8_t* data, uint32_t sectors, void* csum);
NTSTATUS add_calc_job_decomp(device_extension* Vcb, uint8_t compression, void* in, unsigned int inlen,
                             void* out, unsigned int outlen, unsigned int off, calc_job** pcj);
NTSTATUS add_calc_job_comp(device_extension* Vcb, uint8_t compression, void* in, unsigned int inlen,
                           void* out, unsigned int outlen, calc_job** pcj);
void calc_thread_main(device_extension* Vcb, calc_job* cj);

// in balance.c
NTSTATUS start_balance(device_extension* Vcb, void* data, ULONG length, KPROCESSOR_MODE processor_mode);
NTSTATUS query_balance(device_extension* Vcb, void* data, ULONG length);
NTSTATUS pause_balance(device_extension* Vcb, KPROCESSOR_MODE processor_mode);
NTSTATUS resume_balance(device_extension* Vcb, KPROCESSOR_MODE processor_mode);
NTSTATUS stop_balance(device_extension* Vcb, KPROCESSOR_MODE processor_mode);
NTSTATUS look_for_balance_item(_Requires_lock_held_(_Curr_->tree_lock) device_extension* Vcb);
NTSTATUS remove_device(device_extension* Vcb, void* data, ULONG length, KPROCESSOR_MODE processor_mode);

_Function_class_(KSTART_ROUTINE)
void __stdcall balance_thread(void* context);
NTSTATUS start_balance_thread(device_extension* Vcb);
NTSTATUS can_start_balance(device_extension* Vcb);
NTSTATUS regenerate_space_list(device_extension* Vcb, device* dev);

// in power.c
bool can_hibernate();
bool begin_mount();
void end_mount();
NTSTATUS init_power();
void uninit_power();

// in volume.c
NTSTATUS vol_create(IN PDEVICE_OBJECT DeviceObject, IN PIRP Irp);
NTSTATUS vol_close(IN PDEVICE_OBJECT DeviceObject, IN PIRP Irp);
NTSTATUS vol_read(IN PDEVICE_OBJECT DeviceObject, IN PIRP Irp);
NTSTATUS vol_write(IN PDEVICE_OBJECT DeviceObject, IN PIRP Irp);
NTSTATUS vol_device_control(IN PDEVICE_OBJECT DeviceObject, IN PIRP Irp);
void add_volume_device(struct btrfs_super_block* sb, PUNICODE_STRING devpath, uint64_t length, ULONG disk_num, ULONG part_num);
NTSTATUS mountmgr_add_drive_letter(PDEVICE_OBJECT mountmgr, PUNICODE_STRING devpath);

_Function_class_(DRIVER_NOTIFICATION_CALLBACK_ROUTINE)
NTSTATUS __stdcall pnp_removal(PVOID NotificationStructure, PVOID Context);
void release_volume_child_device(volume_child* vc);
bool out_of_resources(NTSTATUS Status);

device_extension* hold_mounted_volume(volume_device_extension* vde) __attribute__((nonnull(1)));
void leave_volume_device(device_extension* Vcb) __attribute__((nonnull(1)));
void free_vol(volume_device_extension* vde);

// in scrub.c
NTSTATUS start_scrub(device_extension* Vcb, KPROCESSOR_MODE processor_mode);
NTSTATUS query_scrub(device_extension* Vcb, KPROCESSOR_MODE processor_mode, void* data, ULONG length);
NTSTATUS pause_scrub(device_extension* Vcb, KPROCESSOR_MODE processor_mode);
NTSTATUS resume_scrub(device_extension* Vcb, KPROCESSOR_MODE processor_mode);
NTSTATUS stop_scrub(device_extension* Vcb, KPROCESSOR_MODE processor_mode);
bool is_disk_gone(NTSTATUS Status);

// in send.c
NTSTATUS send_subvol(device_extension* Vcb, void* data, ULONG datalen, PFILE_OBJECT FileObject, PIRP Irp);
NTSTATUS read_send_buffer(device_extension* Vcb, PFILE_OBJECT FileObject, void* data, ULONG datalen, ULONG_PTR* retlen, KPROCESSOR_MODE processor_mode);
void cancel_sends(device_extension* Vcb);

// in fsrtl.c
NTSTATUS __stdcall compat_FsRtlValidateReparsePointBuffer(IN ULONG BufferLength, IN PREPARSE_DATA_BUFFER ReparseBuffer);

// in boot.c
void check_system_root();
void boot_add_device(DEVICE_OBJECT* pdo);
extern uint8_t boot_uuid[BTRFS_UUID_SIZE];

// based on function in sys/sysmacros.h
#define makedev(major, minor) (((minor) & 0xFF) | (((major) & 0xFFF) << 8) | (((uint64_t)((minor) & ~0xFF)) << 12) | (((uint64_t)((major) & ~0xFFF)) << 32))

// not in mingw yet
#ifndef _MSC_VER
typedef struct {
    FSRTL_COMMON_FCB_HEADER Header;
    PFAST_MUTEX FastMutex;
    LIST_ENTRY FilterContexts;
    EX_PUSH_LOCK PushLock;
    PVOID* FileContextSupportPointer;
    union {
        OPLOCK Oplock;
        PVOID ReservedForRemote;
    };
    PVOID ReservedContext;
} FSRTL_ADVANCED_FCB_HEADER_NEW;

#define FSRTL_FCB_HEADER_V2 2

#else
#define FSRTL_ADVANCED_FCB_HEADER_NEW FSRTL_ADVANCED_FCB_HEADER
#endif

// Whether a file's data is its reparse point, which is how WinBtrfs stores them. If the file has data of its
// own, the reparse point is in an xattr as for directories.
static __inline bool reparse_point_is_data(fcb* fcb) {
    return fcb->type == BTRFS_FT_REG_FILE && !fcb->reparse_xattr.Buffer;
}

static __inline POPLOCK fcb_oplock(fcb* fcb) {
    if (fcb->Header.Version >= FSRTL_FCB_HEADER_V2)
        return &((FSRTL_ADVANCED_FCB_HEADER_NEW*)&fcb->Header)->Oplock;
    else
        return &fcb->oplock;
}

static __inline FAST_IO_POSSIBLE fast_io_possible(fcb* fcb) {
    if (!FsRtlOplockIsFastIoPossible(fcb_oplock(fcb)))
        return FastIoIsNotPossible;

    if (!FsRtlAreThereCurrentFileLocks(&fcb->lock) && !fcb->Vcb->readonly &&
        (!fcb->subvol || !is_subvol_readonly(fcb->subvol, NULL)))
        return FastIoIsPossible;

    return FastIoIsQuestionable;
}

static __inline void print_open_trees(device_extension* Vcb) {
    LIST_ENTRY* le = Vcb->trees.Flink;
    while (le != &Vcb->trees) {
        tree* t = CONTAINING_RECORD(le, tree, list_entry);
        tree_data* td = CONTAINING_RECORD(t->itemlist.Flink, tree_data, list_entry);
        ERR("tree %p: root %I64x, level %u, first key (%I64x,%x,%I64x)\n",
                      t, t->root->id, t->header.level, td->key.objectid, td->key.type, td->key.offset);

        le = le->Flink;
    }
}

static __inline bool write_fcb_compressed(fcb* fcb) {
    if (fcb->inode_item.flags & BTRFS_INODE_NODATACOW)
        return false;

    // make sure we don't accidentally write the cache inodes or pagefile compressed
    if (fcb->subvol->id == BTRFS_ROOT_TREE_OBJECTID || fcb->Header.Flags2 & FSRTL_FLAG2_IS_PAGING_FILE)
        return false;

    if (fcb->type == BTRFS_FT_SYMLINK)
        return false;

    if (fcb->Vcb->options.compress_force)
        return true;

    if (fcb->inode_item.flags & BTRFS_INODE_NOCOMPRESS)
        return false;

    // like the COMPRESS flag, the btrfs.compression property asks for compression
    if (fcb->inode_item.flags & BTRFS_INODE_COMPRESS || fcb->prop_compression != PropCompression_None || fcb->Vcb->options.compress)
        return true;

    return false;
}

#ifdef DEBUG_FCB_REFCOUNTS
#ifdef DEBUG_LONG_MESSAGES
#define increase_fileref_refcount(fileref) {\
    LONG rc = InterlockedIncrement(&fileref->refcount);\
    MSG(funcname, __FILE__, __LINE__, "fileref %p: refcount now %i\n", 1, fileref, rc);\
}
#else
#define increase_fileref_refcount(fileref) {\
    LONG rc = InterlockedIncrement(&fileref->refcount);\
    MSG(funcname, "fileref %p: refcount now %i\n", 1, fileref, rc);\
}
#endif
#else
#define increase_fileref_refcount(fileref) InterlockedIncrement(&fileref->refcount)
#endif

#ifdef _MSC_VER
#define int3 __debugbreak()
#else
#define int3 asm("int3;")
#endif

#define hex_digit(c) ((c) <= 9) ? ((c) + '0') : ((c) - 10 + 'a')

// FIXME - find a way to catch unfreed trees again

// from sys/stat.h
#define __S_IFMT        0170000 /* These bits determine file type.  */
#define __S_IFDIR       0040000 /* Directory.  */
#define __S_IFCHR       0020000 /* Character device.  */
#define __S_IFBLK       0060000 /* Block device.  */
#define __S_IFREG       0100000 /* Regular file.  */
#define __S_IFIFO       0010000 /* FIFO.  */
#define __S_IFLNK       0120000 /* Symbolic link.  */
#define __S_IFSOCK      0140000 /* Socket.  */
#define __S_ISTYPE(mode, mask)  (((mode) & __S_IFMT) == (mask))

#ifndef S_ISDIR
#define S_ISDIR(mode)    __S_ISTYPE((mode), __S_IFDIR)
#endif

#ifndef S_IRUSR
#define S_IRUSR 0000400
#endif

#ifndef S_IWUSR
#define S_IWUSR 0000200
#endif

#ifndef S_IXUSR
#define S_IXUSR 0000100
#endif

#ifndef S_IRGRP
#define S_IRGRP (S_IRUSR >> 3)
#endif

#ifndef S_IWGRP
#define S_IWGRP (S_IWUSR >> 3)
#endif

#ifndef S_IXGRP
#define S_IXGRP (S_IXUSR >> 3)
#endif

#ifndef S_IROTH
#define S_IROTH (S_IRGRP >> 3)
#endif

#ifndef S_IWOTH
#define S_IWOTH (S_IWGRP >> 3)
#endif

#ifndef S_IXOTH
#define S_IXOTH (S_IXGRP >> 3)
#endif

#ifndef S_ISUID
#define S_ISUID 0004000
#endif

#ifndef S_ISGID
#define S_ISGID 0002000
#endif

#ifndef S_ISVTX
#define S_ISVTX 0001000
#endif

// based on functions in sys/sysmacros.h
#define major(rdev) ((((rdev) >> 8) & 0xFFF) | ((uint32_t)((rdev) >> 32) & ~0xFFF))
#define minor(rdev) (((rdev) & 0xFF) | ((uint32_t)((rdev) >> 12) & ~0xFF))

static __inline uint64_t fcb_alloc_size(fcb* fcb) {
    if (S_ISDIR(fcb->inode_item.mode))
        return 0;
    else if (fcb->atts & FILE_ATTRIBUTE_SPARSE_FILE)
        return fcb->inode_item.nbytes;
    else
        return sector_align(fcb->inode_item.size, fcb->Vcb->superblock.sectorsize);
}

typedef BOOLEAN (__stdcall *tPsIsDiskCountersEnabled)();

typedef VOID (__stdcall *tPsUpdateDiskCounters)(PEPROCESS Process, ULONG64 BytesRead, ULONG64 BytesWritten,
                                                ULONG ReadOperationCount, ULONG WriteOperationCount, ULONG FlushOperationCount);

typedef PFILE_OBJECT (__stdcall *tCcGetFileObjectFromSectionPtrsRef)(PSECTION_OBJECT_POINTERS SectionObjectPointer);

typedef void (__stdcall *tObDereferenceObjectDeferDelete)(PVOID Object);

typedef BOOLEAN (__stdcall *tCcCopyWriteEx)(PFILE_OBJECT FileObject, PLARGE_INTEGER FileOffset, ULONG Length, BOOLEAN Wait,
                                            PVOID Buffer, PETHREAD IoIssuerThread);

typedef BOOLEAN (__stdcall *tCcCopyReadEx)(PFILE_OBJECT FileObject, PLARGE_INTEGER FileOffset, ULONG Length, BOOLEAN Wait,
                                           PVOID Buffer, PIO_STATUS_BLOCK IoStatus, PETHREAD IoIssuerThread);

#ifndef CC_ENABLE_DISK_IO_ACCOUNTING
#define CC_ENABLE_DISK_IO_ACCOUNTING 0x00000010
#endif

typedef VOID (__stdcall *tCcSetAdditionalCacheAttributesEx)(PFILE_OBJECT FileObject, ULONG Flags);

typedef VOID (__stdcall *tFsRtlUpdateDiskCounters)(ULONG64 BytesRead, ULONG64 BytesWritten);

typedef NTSTATUS (__stdcall *tIoUnregisterPlugPlayNotificationEx)(PVOID NotificationEntry);

typedef NTSTATUS (__stdcall *tFsRtlGetEcpListFromIrp)(PIRP Irp, PECP_LIST* EcpList);

typedef NTSTATUS (__stdcall *tFsRtlGetNextExtraCreateParameter)(PECP_LIST EcpList, PVOID CurrentEcpContext, LPGUID NextEcpType,
                                                                PVOID* NextEcpContext, ULONG* NextEcpContextSize);

typedef NTSTATUS (__stdcall *tFsRtlValidateReparsePointBuffer)(ULONG BufferLength, PREPARSE_DATA_BUFFER ReparseBuffer);

typedef BOOLEAN (__stdcall *tFsRtlCheckLockForOplockRequest)(PFILE_LOCK FileLock, PLARGE_INTEGER AllocationSize);

typedef BOOLEAN (__stdcall *tFsRtlAreThereCurrentOrInProgressFileLocks)(PFILE_LOCK FileLock);

typedef BOOLEAN (__stdcall *tFsRtlCurrentOplockH)(POPLOCK Oplock);

typedef NTSTATUS (__stdcall *tFsRtlOplockBreakH)(POPLOCK Oplock, PIRP Irp,
                                                 ULONG Flags, PVOID Context,
                                                 POPLOCK_WAIT_COMPLETE_ROUTINE CompletionRoutine,
                                                 POPLOCK_FS_PREPOST_IRP PostIrpRoutine);

typedef NTSTATUS (__stdcall *tFsRtlCancellableWaitForSingleObject)(PVOID Object, PLARGE_INTEGER Timeout, PIRP Irp);

#ifndef _MSC_VER
PEPROCESS __stdcall PsGetThreadProcess(_In_ PETHREAD Thread); // not in mingw
#endif

// not in DDK headers - taken from winternl.h
typedef struct _LDR_DATA_TABLE_ENTRY {
    PVOID Reserved1[2];
    LIST_ENTRY InMemoryOrderLinks;
    PVOID Reserved2[2];
    PVOID DllBase;
    PVOID Reserved3[2];
    UNICODE_STRING FullDllName;
    BYTE Reserved4[8];
    PVOID Reserved5[3];
    union {
        ULONG CheckSum;
        PVOID Reserved6;
    };
    ULONG TimeDateStamp;
} LDR_DATA_TABLE_ENTRY,*PLDR_DATA_TABLE_ENTRY;

typedef struct _PEB_LDR_DATA {
    BYTE Reserved1[8];
    PVOID Reserved2[3];
    LIST_ENTRY InMemoryOrderModuleList;
} PEB_LDR_DATA,*PPEB_LDR_DATA;

typedef struct _RTL_USER_PROCESS_PARAMETERS {
    BYTE Reserved1[16];
    PVOID Reserved2[10];
    UNICODE_STRING ImagePathName;
    UNICODE_STRING CommandLine;
} RTL_USER_PROCESS_PARAMETERS,*PRTL_USER_PROCESS_PARAMETERS;

typedef VOID (NTAPI *PPS_POST_PROCESS_INIT_ROUTINE)(VOID);

typedef struct _PEB {
    BYTE Reserved1[2];
    BYTE BeingDebugged;
    BYTE Reserved2[1];
    PVOID Reserved3[2];
    PPEB_LDR_DATA Ldr;
    PRTL_USER_PROCESS_PARAMETERS ProcessParameters;
    BYTE Reserved4[104];
    PVOID Reserved5[52];
    PPS_POST_PROCESS_INIT_ROUTINE PostProcessInitRoutine;
    BYTE Reserved6[128];
    PVOID Reserved7[1];
    ULONG SessionId;
} PEB,*PPEB;

#ifdef _MSC_VER
__kernel_entry
NTSTATUS NTAPI ZwQueryInformationProcess(
    IN HANDLE ProcessHandle,
    IN PROCESSINFOCLASS ProcessInformationClass,
    OUT PVOID ProcessInformation,
    IN ULONG ProcessInformationLength,
    OUT PULONG ReturnLength OPTIONAL
);
#endif
