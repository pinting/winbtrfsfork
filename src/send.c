/* Copyright (c) Mark Harmstone 2017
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
#include "crc32c.h"
#include "checkitem.h"

typedef struct send_dir {
    LIST_ENTRY list_entry;
    uint64_t inode;
    uint64_t gen;
    bool dummy;
    struct btrfs_timespec atime;
    struct btrfs_timespec mtime;
    struct btrfs_timespec ctime;
    struct send_dir* parent;
    uint16_t namelen;
    char* name;
    LIST_ENTRY deleted_children;
} send_dir;

typedef struct {
    uint64_t inode;
    LIST_ENTRY list_entry;
} dir_above;

typedef struct {
    LIST_ENTRY list_entry;
    uint64_t inode;
    uint64_t gen;
    bool dir;
    send_dir* sd;
    char tmpname[64];
} orphan;

typedef struct {
    LIST_ENTRY list_entry;
    ULONG namelen;
    char name[1];
} deleted_child;

typedef struct {
    LIST_ENTRY list_entry;
    send_dir* sd;
    uint16_t namelen;
    char name[1];
} ref;

typedef struct {
    send_dir* sd;
    uint64_t last_child_inode;
    LIST_ENTRY list_entry;
} pending_rmdir;

typedef struct {
    uint64_t offset;
    LIST_ENTRY list_entry;
    ULONG datalen;
    struct btrfs_file_extent_item data;
} send_ext;

typedef struct {
    device_extension* Vcb;
    root* root;
    root* parent;
    uint8_t* data;
    ULONG datalen;
    bool overflow; // something didn't fit
    ULONG num_clones;
    root** clones;
    LIST_ENTRY orphans;
    LIST_ENTRY dirs;
    LIST_ENTRY pending_rmdirs;
    KEVENT buffer_event;
    send_dir* root_dir;
    send_info* send;
    traverse_ptr tp;  // position in root...
    traverse_ptr tp2; // ...and in parent
    bool ended1;
    bool ended2;

    struct {
        uint64_t inode;
        bool deleting;
        bool names_done;
        bool new;
        uint64_t gen;
        uint64_t uid;
        uint64_t olduid;
        uint64_t gid;
        uint64_t oldgid;
        uint64_t mode;
        uint64_t oldmode;
        uint64_t size;
        uint64_t flags;
        struct btrfs_timespec atime;
        struct btrfs_timespec mtime;
        struct btrfs_timespec ctime;
        bool file;
        char* path;
        orphan* o;
        send_dir* sd;
        LIST_ENTRY refs;
        LIST_ENTRY oldrefs;
        LIST_ENTRY exts;
        LIST_ENTRY oldexts;
    } lastinode;
} send_context;

#define MAX_SEND_WRITE 0xc000 // 48 KB
#define MAX_CLONE_TRIES 100
#define SEND_BUFFER_LENGTH 0x100000 // 1 MB

// We wait for the reader whenever there's more in the buffer than SEND_BUFFER_LENGTH. This is how much can
// get added until the next time that we look.
#define SEND_BUFFER_EXTRA 0x40000 // 256 KB

static NTSTATUS find_send_dir(send_context* context, uint64_t dir, bool tree2, send_dir** psd, bool* added_dummy);
static NTSTATUS wait_for_flush(send_context* context);

// Returns NULL if there's no room for it. This happens if the paths are extremely long, and makes the whole
// send fail.
static uint8_t* send_reserve(send_context* context, ULONG length) {
    uint8_t* ptr = &context->data[context->datalen];

    if (context->overflow || length > SEND_BUFFER_LENGTH + SEND_BUFFER_EXTRA - context->datalen) {
        context->overflow = true;
        return NULL;
    }

    context->datalen += length;

    return ptr;
}

static NTSTATUS check_overflow(send_context* context) {
    if (!context->overflow)
        return STATUS_SUCCESS;

    ERR("paths of inode %I64x are too long\n", context->lastinode.inode);

    return STATUS_NAME_TOO_LONG;
}

static void send_command(send_context* context, uint16_t cmd) {
    struct btrfs_cmd_header* bsc = (struct btrfs_cmd_header*)send_reserve(context, sizeof(struct btrfs_cmd_header));

    if (!bsc)
        return;

    bsc->cmd = cmd;
    bsc->crc = 0;
}

static void send_command_finish(send_context* context, ULONG pos) {
    struct btrfs_cmd_header* bsc = (struct btrfs_cmd_header*)&context->data[pos];

    if (context->overflow) // it's incomplete
        return;

    bsc->len = context->datalen - pos - sizeof(struct btrfs_cmd_header);
    bsc->crc = calc_crc32c(0, (uint8_t*)bsc, context->datalen - pos);
}

// If data is NULL, the caller has to fill in the part that's returned, unless that's NULL too.
static uint8_t* send_add_tlv(send_context* context, uint16_t type, void* data, ULONG length) {
    struct btrfs_tlv_header* tlv;

    if (length > UINT16_MAX) {
        context->overflow = true;
        return NULL;
    }

    tlv = (struct btrfs_tlv_header*)send_reserve(context, sizeof(struct btrfs_tlv_header) + length);
    if (!tlv)
        return NULL;

    tlv->tlv_type = type;
    tlv->tlv_len = (uint16_t)length;

    if (length > 0 && data)
        RtlCopyMemory(&tlv[1], data, length);

    return (uint8_t*)&tlv[1];
}

static char* uint64_to_char(uint64_t num, char* buf) {
    char *tmp, tmp2[20];

    if (num == 0) {
        buf[0] = '0';
        return buf + 1;
    }

    tmp = &tmp2[20];
    while (num > 0) {
        tmp--;
        *tmp = (num % 10) + '0';
        num /= 10;
    }

    RtlCopyMemory(buf, tmp, tmp2 + sizeof(tmp2) - tmp);

    return &buf[tmp2 + sizeof(tmp2) - tmp];
}

static NTSTATUS get_orphan_name(send_context* context, uint64_t inode, uint64_t generation, char* name) {
    char *ptr, *ptr2;
    uint64_t index = 0;
    struct btrfs_key searchkey;

    name[0] = 'o';

    ptr = uint64_to_char(inode, &name[1]);
    *ptr = '-'; ptr++;
    ptr = uint64_to_char(generation, ptr);
    *ptr = '-'; ptr++;
    ptr2 = ptr;

    searchkey.objectid = BTRFS_FIRST_FREE_OBJECTID;
    searchkey.type = BTRFS_DIR_ITEM_KEY;

    do {
        NTSTATUS Status;
        traverse_ptr tp;

        ptr = uint64_to_char(index, ptr);
        *ptr = 0;

        searchkey.offset = calc_crc32c(0xfffffffe, (uint8_t*)name, (ULONG)(ptr - name));

        Status = find_item(context->Vcb, context->root, &tp, &searchkey, false, NULL);
        if (!NT_SUCCESS(Status)) {
            ERR("find_item returned %08lx\n", Status);
            return Status;
        }

        if (!keycmp(searchkey, tp.item->key))
            goto cont;

        if (context->parent) {
            Status = find_item(context->Vcb, context->parent, &tp, &searchkey, false, NULL);
            if (!NT_SUCCESS(Status)) {
                ERR("find_item returned %08lx\n", Status);
                return Status;
            }

            if (!keycmp(searchkey, tp.item->key))
                goto cont;
        }

        return STATUS_SUCCESS;

cont:
        index++;
        ptr = ptr2;
    } while (true);
}

static void add_orphan(send_context* context, orphan* o) {
    LIST_ENTRY* le;

    le = context->orphans.Flink;
    while (le != &context->orphans) {
        orphan* o2 = CONTAINING_RECORD(le, orphan, list_entry);

        if (o2->inode > o->inode) {
            InsertHeadList(o2->list_entry.Blink, &o->list_entry);
            return;
        }

        le = le->Flink;
    }

    InsertTailList(&context->orphans, &o->list_entry);
}

static orphan* find_orphan(send_context* context, uint64_t inode, uint64_t gen) {
    LIST_ENTRY* le = context->orphans.Flink;

    while (le != &context->orphans) {
        orphan* o = CONTAINING_RECORD(le, orphan, list_entry);

        if (o->inode == inode && o->gen == gen)
            return o;
        else if (o->inode > inode)
            break;

        le = le->Flink;
    }

    return NULL;
}

// end is where the file's previous extent ends
static NTSTATUS check_extent(device_extension* Vcb, const tree_data* td, uint64_t end) {
    const check_params params = { Vcb->superblock.nodesize, Vcb->superblock.sectorsize, Vcb->csum_size };
    const char* wrong = check_file_extent(&params, td->key.offset, td->data, td->size, &end);

    if (wrong) {
        ERR("(%I64x,%x,%I64x): invalid %s\n", td->key.objectid, td->key.type, td->key.offset, wrong);
        return STATUS_FILE_CORRUPT_ERROR;
    }

    return STATUS_SUCCESS;
}

static NTSTATUS send_read_symlink(send_context* context, uint64_t inode, char** link, uint16_t* linklen) {
    NTSTATUS Status;
    struct btrfs_key searchkey;
    traverse_ptr tp;
    struct btrfs_file_extent_item* ed;

    searchkey.objectid = inode;
    searchkey.type = BTRFS_EXTENT_DATA_KEY;
    searchkey.offset = 0;

    Status = find_item(context->Vcb, context->root, &tp, &searchkey, false, NULL);
    if (!NT_SUCCESS(Status)) {
        ERR("find_item returned %08lx\n", Status);
        return Status;
    }

    if (keycmp(tp.item->key, searchkey)) {
        ERR("could not find (%I64x,%x,%I64x)\n", tp.item->key.objectid, tp.item->key.type, tp.item->key.offset);
        return STATUS_INTERNAL_ERROR;
    }

    Status = check_extent(context->Vcb, tp.item, 0);
    if (!NT_SUCCESS(Status))
        return Status;

    ed = (struct btrfs_file_extent_item*)tp.item->data;

    if (ed->type != BTRFS_FILE_EXTENT_INLINE || ed->compression != BTRFS_COMPRESS_NONE) {
        WARN("symlink data was not inline or was compressed, returning blank string\n");
        *link = NULL;
        *linklen = 0;
        return STATUS_SUCCESS;
    }

    *link = (char*)&ed->disk_bytenr;
    *linklen = (uint16_t)ed->ram_bytes;

    return STATUS_SUCCESS;
}

static NTSTATUS send_inode(send_context* context, traverse_ptr* tp, traverse_ptr* tp2) {
    NTSTATUS Status;
    struct btrfs_inode_item* ii;

    context->lastinode.names_done = false;

    if (tp2 && !tp) {
        struct btrfs_inode_item* ii2 = (struct btrfs_inode_item*)tp2->item->data;

        if (tp2->item->size < sizeof(struct btrfs_inode_item)) {
            ERR("(%I64x,%x,%I64x) was %u bytes, expected %Iu\n", tp2->item->key.objectid, tp2->item->key.type, tp2->item->key.offset,
                tp2->item->size, sizeof(struct btrfs_inode_item));
            return STATUS_INTERNAL_ERROR;
        }

        context->lastinode.inode = tp2->item->key.objectid;
        context->lastinode.deleting = true;
        context->lastinode.gen = ii2->generation;
        context->lastinode.mode = ii2->mode;
        context->lastinode.flags = ii2->flags;
        context->lastinode.o = find_orphan(context, tp2->item->key.objectid, ii2->generation);
        context->lastinode.sd = NULL;

        return STATUS_SUCCESS;
    }

    ii = (struct btrfs_inode_item*)tp->item->data;

    if (tp->item->size < sizeof(struct btrfs_inode_item)) {
        ERR("(%I64x,%x,%I64x) was %u bytes, expected %Iu\n", tp->item->key.objectid, tp->item->key.type, tp->item->key.offset,
            tp->item->size, sizeof(struct btrfs_inode_item));
        return STATUS_INTERNAL_ERROR;
    }

    context->lastinode.inode = tp->item->key.objectid;
    context->lastinode.deleting = false;
    context->lastinode.gen = ii->generation;
    context->lastinode.uid = ii->uid;
    context->lastinode.gid = ii->gid;
    context->lastinode.mode = ii->mode;
    context->lastinode.size = ii->size;
    context->lastinode.atime = ii->atime;
    context->lastinode.mtime = ii->mtime;
    context->lastinode.ctime = ii->ctime;
    context->lastinode.flags = ii->flags;
    context->lastinode.file = false;
    context->lastinode.o = NULL;
    context->lastinode.sd = NULL;

    if (context->lastinode.path) {
        ExFreePool(context->lastinode.path);
        context->lastinode.path = NULL;
    }

    if (tp2) {
        struct btrfs_inode_item* ii2 = (struct btrfs_inode_item*)tp2->item->data;

        if (tp2->item->size < sizeof(struct btrfs_inode_item)) {
            ERR("(%I64x,%x,%I64x) was %u bytes, expected %Iu\n", tp2->item->key.objectid, tp2->item->key.type, tp2->item->key.offset,
                tp2->item->size, sizeof(struct btrfs_inode_item));
            return STATUS_INTERNAL_ERROR;
        }

        context->lastinode.oldmode = ii2->mode;
        context->lastinode.olduid = ii2->uid;
        context->lastinode.oldgid = ii2->gid;

        if ((ii2->mode & __S_IFREG) == __S_IFREG && (ii2->mode & __S_IFLNK) != __S_IFLNK && (ii2->mode & __S_IFSOCK) != __S_IFSOCK)
            context->lastinode.file = true;

        context->lastinode.new = false;

        context->lastinode.o = find_orphan(context, tp->item->key.objectid, ii->generation);

        if (S_ISDIR(ii->mode) && tp->item->key.objectid != BTRFS_FIRST_FREE_OBJECTID) {
            Status = find_send_dir(context, tp->item->key.objectid, false, &context->lastinode.sd, NULL);
            if (!NT_SUCCESS(Status)) {
                ERR("find_send_dir returned %08lx\n", Status);
                return Status;
            }

            // these get sent again after each change to the directory
            context->lastinode.sd->atime = ii->atime;
            context->lastinode.sd->mtime = ii->mtime;
            context->lastinode.sd->ctime = ii->ctime;
            context->lastinode.sd->dummy = false;
        }
    } else
        context->lastinode.new = true;

    if (tp->item->key.objectid == BTRFS_FIRST_FREE_OBJECTID) {
        // already done by load_root_dir
    } else if (!tp2) {
        ULONG pos = context->datalen;
        uint16_t cmd;
        send_dir* sd;

        char name[64];
        orphan* o;

        // skip creating orphan directory if we've already done so
        if (S_ISDIR(ii->mode)) {
            orphan* o2 = find_orphan(context, tp->item->key.objectid, ii->generation);

            if (o2) {
                context->lastinode.o = o2;
                o2->sd->atime = ii->atime;
                o2->sd->mtime = ii->mtime;
                o2->sd->ctime = ii->ctime;
                o2->sd->dummy = false;
                return STATUS_SUCCESS;
            }
        }

        if ((ii->mode & __S_IFSOCK) == __S_IFSOCK)
            cmd = BTRFS_SEND_C_MKSOCK;
        else if ((ii->mode & __S_IFLNK) == __S_IFLNK)
            cmd = BTRFS_SEND_C_SYMLINK;
        else if ((ii->mode & __S_IFCHR) == __S_IFCHR || (ii->mode & __S_IFBLK) == __S_IFBLK)
            cmd = BTRFS_SEND_C_MKNOD;
        else if ((ii->mode & __S_IFDIR) == __S_IFDIR)
            cmd = BTRFS_SEND_C_MKDIR;
        else if ((ii->mode & __S_IFIFO) == __S_IFIFO)
            cmd = BTRFS_SEND_C_MKFIFO;
        else {
            cmd = BTRFS_SEND_C_MKFILE;
            context->lastinode.file = true;
        }

        send_command(context, cmd);

        Status = get_orphan_name(context, tp->item->key.objectid, ii->generation, name);
        if (!NT_SUCCESS(Status)) {
            ERR("get_orphan_name returned %08lx\n", Status);
            return Status;
        }

        send_add_tlv(context, BTRFS_SEND_A_PATH, name, (uint16_t)strlen(name));
        send_add_tlv(context, BTRFS_SEND_A_INO, &tp->item->key.objectid, sizeof(uint64_t));

        if (cmd == BTRFS_SEND_C_MKNOD || cmd == BTRFS_SEND_C_MKFIFO || cmd == BTRFS_SEND_C_MKSOCK) {
            uint64_t rdev = makedev((ii->rdev & 0xFFFFFFFFFFF) >> 20, ii->rdev & 0xFFFFF), mode = ii->mode;

            send_add_tlv(context, BTRFS_SEND_A_RDEV, &rdev, sizeof(uint64_t));
            send_add_tlv(context, BTRFS_SEND_A_MODE, &mode, sizeof(uint64_t));
        } else if (cmd == BTRFS_SEND_C_SYMLINK && ii->size > 0) {
            char* link;
            uint16_t linklen;

            Status = send_read_symlink(context, tp->item->key.objectid, &link, &linklen);
            if (!NT_SUCCESS(Status)) {
                ERR("send_read_symlink returned %08lx\n", Status);
                return Status;
            }

            send_add_tlv(context, BTRFS_SEND_A_PATH_LINK, link, linklen);
        }

        send_command_finish(context, pos);

        if (S_ISDIR(ii->mode)) {
            Status = find_send_dir(context, tp->item->key.objectid, false, &sd, NULL);
            if (!NT_SUCCESS(Status)) {
                ERR("find_send_dir returned %08lx\n", Status);
                return Status;
            }

            sd->dummy = false;
            sd->atime = ii->atime;
            sd->mtime = ii->mtime;
            sd->ctime = ii->ctime;
        } else
            sd = NULL;

        context->lastinode.sd = sd;

        o = ExAllocatePoolWithTag(PagedPool, sizeof(orphan), ALLOC_TAG);
        if (!o) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        o->inode = tp->item->key.objectid;
        o->gen = ii->generation;
        o->dir = (S_ISDIR(ii->mode) && ii->size > 0) ? true : false;
        strcpy(o->tmpname, name);
        o->sd = sd;
        add_orphan(context, o);

        context->lastinode.path = ExAllocatePoolWithTag(PagedPool, strlen(o->tmpname) + 1, ALLOC_TAG);
        if (!context->lastinode.path) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        strcpy(context->lastinode.path, o->tmpname);

        context->lastinode.o = o;
    }

    return STATUS_SUCCESS;
}

static NTSTATUS send_add_dir(send_context* context, uint64_t inode, uint64_t gen, send_dir* parent, char* name, uint16_t namelen, bool dummy, LIST_ENTRY* lastentry, send_dir** psd) {
    LIST_ENTRY* le;
    send_dir* sd = ExAllocatePoolWithTag(PagedPool, sizeof(send_dir), ALLOC_TAG);

    if (!sd) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    sd->inode = inode;
    sd->gen = gen;
    sd->dummy = dummy;
    sd->parent = parent;

    if (!dummy) {
        sd->atime = context->lastinode.atime;
        sd->mtime = context->lastinode.mtime;
        sd->ctime = context->lastinode.ctime;
    }

    if (namelen > 0) {
        sd->name = ExAllocatePoolWithTag(PagedPool, namelen, ALLOC_TAG);
        if (!sd->name) {
            ERR("out of memory\n");
            ExFreePool(sd);
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        memcpy(sd->name, name, namelen);
    } else
        sd->name = NULL;

    sd->namelen = namelen;

    InitializeListHead(&sd->deleted_children);

    if (lastentry)
        InsertHeadList(lastentry->Blink, &sd->list_entry); // inserts before the first one with a higher inode number
    else {
        le = context->dirs.Flink;
        while (le != &context->dirs) {
            send_dir* sd2 = CONTAINING_RECORD(le, send_dir, list_entry);

            if (sd2->inode > sd->inode) {
                InsertHeadList(sd2->list_entry.Blink, &sd->list_entry);

                if (psd)
                    *psd = sd;

                return STATUS_SUCCESS;
            }

            le = le->Flink;
        }

        InsertTailList(&context->dirs, &sd->list_entry);
    }

    if (psd)
        *psd = sd;

    return STATUS_SUCCESS;
}

// Anything over UINT16_MAX is too long to be sent, so it stops there.
static __inline ULONG find_path_len(send_dir* parent, uint16_t namelen) {
    ULONG len = namelen;

    while (parent && parent->namelen > 0 && len <= UINT16_MAX) {
        len += parent->namelen + 1;
        parent = parent->parent;
    }

    return len;
}

static void find_path(char* path, send_dir* parent, char* name, ULONG namelen) {
    ULONG len = namelen;

    RtlCopyMemory(path, name, namelen);

    while (parent && parent->namelen > 0) {
        RtlMoveMemory(path + parent->namelen + 1, path, len);
        RtlCopyMemory(path, parent->name, parent->namelen);
        path[parent->namelen] = '/';
        len += parent->namelen + 1;

        parent = parent->parent;
    }
}

static void send_add_tlv_path(send_context* context, uint16_t type, send_dir* parent, char* name, uint16_t namelen) {
    char* path = (char*)send_add_tlv(context, type, NULL, find_path_len(parent, namelen));

    if (path)
        find_path(path, parent, name, namelen);
}

static NTSTATUS set_path(send_context* context, send_dir* parent, char* name, uint16_t namelen) {
    ULONG len = find_path_len(parent, namelen);
    char* path;

    if (len > UINT16_MAX) {
        ERR("path of inode %I64x is too long\n", context->lastinode.inode);
        return STATUS_NAME_TOO_LONG;
    }

    path = ExAllocatePoolWithTag(PagedPool, len + 1, ALLOC_TAG);
    if (!path) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    find_path(path, parent, name, namelen);
    path[len] = 0;

    if (context->lastinode.path)
        ExFreePool(context->lastinode.path);

    context->lastinode.path = path;

    return STATUS_SUCCESS;
}

static NTSTATUS found_path(send_context* context, send_dir* parent, char* name, uint16_t namelen) {
    ULONG pos = context->datalen;

    if (context->lastinode.o) {
        send_command(context, BTRFS_SEND_C_RENAME);

        send_add_tlv_path(context, BTRFS_SEND_A_PATH, context->root_dir, context->lastinode.o->tmpname, (uint16_t)strlen(context->lastinode.o->tmpname));

        send_add_tlv_path(context, BTRFS_SEND_A_PATH_TO, parent, name, namelen);

        send_command_finish(context, pos);
    } else {
        send_command(context, BTRFS_SEND_C_LINK);

        send_add_tlv_path(context, BTRFS_SEND_A_PATH, parent, name, namelen);

        send_add_tlv(context, BTRFS_SEND_A_PATH_LINK, context->lastinode.path, context->lastinode.path ? (uint16_t)strlen(context->lastinode.path) : 0);

        send_command_finish(context, pos);
    }

    if (context->lastinode.o) {
        NTSTATUS Status;

        if (context->lastinode.o->sd) {
            if (context->lastinode.o->sd->name)
                ExFreePool(context->lastinode.o->sd->name);

            context->lastinode.o->sd->name = ExAllocatePoolWithTag(PagedPool, namelen, ALLOC_TAG);
            if (!context->lastinode.o->sd->name) {
                ERR("out of memory\n");
                return STATUS_INSUFFICIENT_RESOURCES;
            }

            RtlCopyMemory(context->lastinode.o->sd->name, name, namelen);
            context->lastinode.o->sd->namelen = namelen;
            context->lastinode.o->sd->parent = parent;
        }

        Status = set_path(context, parent, name, namelen);
        if (!NT_SUCCESS(Status)) {
            ERR("set_path returned %08lx\n", Status);
            return Status;
        }

        RemoveEntryList(&context->lastinode.o->list_entry);
        ExFreePool(context->lastinode.o);

        context->lastinode.o = NULL;
    }

    return STATUS_SUCCESS;
}

static void send_utimes_command_dir(send_context* context, send_dir* sd, struct btrfs_timespec* atime, struct btrfs_timespec* mtime, struct btrfs_timespec* ctime) {
    ULONG pos = context->datalen;

    send_command(context, BTRFS_SEND_C_UTIMES);

    send_add_tlv_path(context, BTRFS_SEND_A_PATH, sd->parent, sd->name, sd->namelen);

    send_add_tlv(context, BTRFS_SEND_A_ATIME, atime, sizeof(struct btrfs_timespec));
    send_add_tlv(context, BTRFS_SEND_A_MTIME, mtime, sizeof(struct btrfs_timespec));
    send_add_tlv(context, BTRFS_SEND_A_CTIME, ctime, sizeof(struct btrfs_timespec));

    send_command_finish(context, pos);
}

// Used to mean "no generation". We can't use 0, as mkfs.btrfs --rootdir gives that to everything it copies.
#define NO_GENERATION UINT64_MAX

// Returns NO_GENERATION if the inode doesn't exist.
static NTSTATUS get_inode_gen(send_context* context, root* r, uint64_t inode, uint64_t* gen) {
    NTSTATUS Status;
    struct btrfs_key searchkey;
    traverse_ptr tp;

    searchkey.objectid = inode;
    searchkey.type = BTRFS_INODE_ITEM_KEY;
    searchkey.offset = 0;

    Status = find_item(context->Vcb, r, &tp, &searchkey, false, NULL);
    if (!NT_SUCCESS(Status)) {
        ERR("find_item returned %08lx\n", Status);
        return Status;
    }

    if (!keycmp(tp.item->key, searchkey) && tp.item->size >= sizeof(struct btrfs_inode_item))
        *gen = ((struct btrfs_inode_item*)tp.item->data)->generation;
    else
        *gen = NO_GENERATION;

    return STATUS_SUCCESS;
}

static bool is_dir_known(send_context* context, uint64_t inode, uint64_t gen) {
    LIST_ENTRY* le;

    le = context->dirs.Flink;
    while (le != &context->dirs) {
        send_dir* sd = CONTAINING_RECORD(le, send_dir, list_entry);

        if (sd->inode > inode)
            break;
        else if (sd->inode == inode && sd->gen == gen)
            return true;

        le = le->Flink;
    }

    return false;
}

// Finds a directory of the parent snapshot, and adds all that are above it first, beginning with the topmost.
// If find_send_dir did this by calling itself, a deep enough directory would overflow the stack.
static NTSTATUS add_dirs_above(send_context* context, uint64_t dir, send_dir** psd) {
    NTSTATUS Status;
    LIST_ENTRY dirs;
    unsigned int depth = 0;

    InitializeListHead(&dirs);

    while (true) {
        dir_above* da;
        struct btrfs_key searchkey;
        traverse_ptr tp;
        uint64_t gen;

        if (++depth > MAX_DIR_DEPTH) {
            ERR("inode %I64x is its own parent\n", dir);
            Status = STATUS_FILE_CORRUPT_ERROR;
            goto end;
        }

        da = ExAllocatePoolWithTag(PagedPool, sizeof(dir_above), ALLOC_TAG);
        if (!da) {
            ERR("out of memory\n");
            Status = STATUS_INSUFFICIENT_RESOURCES;
            goto end;
        }

        da->inode = dir;
        InsertHeadList(&dirs, &da->list_entry);

        if (dir == BTRFS_FIRST_FREE_OBJECTID)
            break;

        Status = get_inode_gen(context, context->parent, dir, &gen);
        if (!NT_SUCCESS(Status)) {
            ERR("get_inode_gen returned %08lx\n", Status);
            goto end;
        }

        if (gen == NO_GENERATION || is_dir_known(context, dir, gen))
            break;

        searchkey.objectid = dir;
        searchkey.type = BTRFS_INODE_REF_KEY;
        searchkey.offset = 0xffffffffffffffff;

        Status = find_item(context->Vcb, context->parent, &tp, &searchkey, false, NULL);
        if (!NT_SUCCESS(Status)) {
            ERR("find_item returned %08lx\n", Status);
            goto end;
        }

        if (tp.item->key.objectid != searchkey.objectid || tp.item->key.type != searchkey.type)
            break;

        dir = tp.item->key.offset;
    }

    while (!IsListEmpty(&dirs)) {
        dir_above* da = CONTAINING_RECORD(RemoveHeadList(&dirs), dir_above, list_entry);

        Status = find_send_dir(context, da->inode, true, psd, NULL);

        ExFreePool(da);

        if (!NT_SUCCESS(Status)) {
            ERR("find_send_dir returned %08lx\n", Status);
            goto end;
        }
    }

    Status = STATUS_SUCCESS;

end:
    while (!IsListEmpty(&dirs)) {
        ExFreePool(CONTAINING_RECORD(RemoveHeadList(&dirs), dir_above, list_entry));
    }

    return Status;
}

static NTSTATUS find_send_dir(send_context* context, uint64_t dir, bool tree2, send_dir** psd, bool* added_dummy) {
    NTSTATUS Status;
    LIST_ENTRY* le;
    char name[64];
    uint64_t gen, parent_gen = NO_GENERATION;
    bool in_parent = false;

    // The inode number might have been reused for a different directory, so check the generation.
    if (dir != BTRFS_FIRST_FREE_OBJECTID && context->parent) {
        Status = get_inode_gen(context, context->parent, dir, &parent_gen);
        if (!NT_SUCCESS(Status)) {
            ERR("get_inode_gen returned %08lx\n", Status);
            return Status;
        }

        in_parent = parent_gen != NO_GENERATION;
    }

    if (dir == BTRFS_FIRST_FREE_OBJECTID)
        gen = 0; // the two root directories always correspond, regardless of their generations
    else if (tree2)
        gen = parent_gen;
    else {
        Status = get_inode_gen(context, context->root, dir, &gen);
        if (!NT_SUCCESS(Status)) {
            ERR("get_inode_gen returned %08lx\n", Status);
            return Status;
        }

        in_parent = in_parent && gen == parent_gen;
    }

    le = context->dirs.Flink;
    while (le != &context->dirs) {
        send_dir* sd2 = CONTAINING_RECORD(le, send_dir, list_entry);

        if (sd2->inode > dir)
            break;
        else if (sd2->inode == dir && sd2->gen == gen) {
            *psd = sd2;

            if (added_dummy)
                *added_dummy = false;

            return STATUS_SUCCESS;
        }

        le = le->Flink;
    }

    if (dir == BTRFS_FIRST_FREE_OBJECTID) {
        Status = send_add_dir(context, dir, gen, NULL, NULL, 0, false, le, psd);
        if (!NT_SUCCESS(Status)) {
            ERR("send_add_dir returned %08lx\n", Status);
            return Status;
        }

        if (added_dummy)
            *added_dummy = false;

        return STATUS_SUCCESS;
    }

    if (in_parent) {
        struct btrfs_key searchkey;
        traverse_ptr tp;

        searchkey.objectid = dir;
        searchkey.type = BTRFS_INODE_REF_KEY; // directories should never have an extiref
        searchkey.offset = 0xffffffffffffffff;

        Status = find_item(context->Vcb, context->parent, &tp, &searchkey, false, NULL);
        if (!NT_SUCCESS(Status)) {
            ERR("find_item returned %08lx\n", Status);
            return Status;
        }

        if (tp.item->key.objectid == searchkey.objectid && tp.item->key.type == searchkey.type) {
            struct btrfs_inode_ref* ir = (struct btrfs_inode_ref*)tp.item->data;
            send_dir* parent;

            if (tp.item->size < sizeof(struct btrfs_inode_ref) || tp.item->size < sizeof(struct btrfs_inode_ref) + ir->name_len) {
                ERR("(%I64x,%x,%I64x) was truncated\n", tp.item->key.objectid, tp.item->key.type, tp.item->key.offset);
                return STATUS_INTERNAL_ERROR;
            }

            if (tp.item->key.offset == BTRFS_FIRST_FREE_OBJECTID)
                parent = context->root_dir;
            else {
                Status = add_dirs_above(context, tp.item->key.offset, &parent);
                if (!NT_SUCCESS(Status)) {
                    ERR("add_dirs_above returned %08lx\n", Status);
                    return Status;
                }
            }

            Status = send_add_dir(context, dir, gen, parent, (char*)&ir[1], ir->name_len, true, NULL, psd);
            if (!NT_SUCCESS(Status)) {
                ERR("send_add_dir returned %08lx\n", Status);
                return Status;
            }

            if (added_dummy)
                *added_dummy = false;

            return STATUS_SUCCESS;
        }
    }

    Status = get_orphan_name(context, dir, gen, name);
    if (!NT_SUCCESS(Status)) {
        ERR("get_orphan_name returned %08lx\n", Status);
        return Status;
    }

    Status = send_add_dir(context, dir, gen, NULL, name, (uint16_t)strlen(name), true, le, psd);
    if (!NT_SUCCESS(Status)) {
        ERR("send_add_dir returned %08lx\n", Status);
        return Status;
    }

    if (added_dummy)
        *added_dummy = true;

    return STATUS_SUCCESS;
}

static NTSTATUS send_inode_ref(send_context* context, traverse_ptr* tp, bool tree2) {
    NTSTATUS Status;
    uint64_t inode = tp ? tp->item->key.objectid : 0, dir = tp ? tp->item->key.offset : 0;
    struct btrfs_inode_ref* ir;
    uint16_t len;
    send_dir* sd = NULL;
    orphan* o2 = NULL;

    if (inode == dir) // root
        return STATUS_SUCCESS;

    if (tp->item->size < sizeof(struct btrfs_inode_ref)) {
        ERR("(%I64x,%x,%I64x) was %u bytes, expected at least %Iu\n", tp->item->key.objectid, tp->item->key.type, tp->item->key.offset,
            tp->item->size, sizeof(struct btrfs_inode_ref));
        return STATUS_INTERNAL_ERROR;
    }

    if (dir != BTRFS_FIRST_FREE_OBJECTID) {
        bool added_dummy;

        Status = find_send_dir(context, dir, tree2, &sd, &added_dummy);
        if (!NT_SUCCESS(Status)) {
            ERR("find_send_dir returned %08lx\n", Status);
            return Status;
        }

        // directory has higher inode number than file, so might need to be created
        if (added_dummy) {
            if (!find_orphan(context, dir, sd->gen)) {
                ULONG pos = context->datalen;

                send_command(context, BTRFS_SEND_C_MKDIR);

                send_add_tlv_path(context, BTRFS_SEND_A_PATH, NULL, sd->name, sd->namelen);

                send_add_tlv(context, BTRFS_SEND_A_INO, &dir, sizeof(uint64_t));

                send_command_finish(context, pos);

                o2 = ExAllocatePoolWithTag(PagedPool, sizeof(orphan), ALLOC_TAG);
                if (!o2) {
                    ERR("out of memory\n");
                    return STATUS_INSUFFICIENT_RESOURCES;
                }

                o2->inode = dir;
                o2->gen = sd->gen;
                o2->dir = true;
                memcpy(o2->tmpname, sd->name, sd->namelen);
                o2->tmpname[sd->namelen] = 0;
                o2->sd = sd;
                add_orphan(context, o2);
            }
        }
    } else
        sd = context->root_dir;

    len = tp->item->size;
    ir = (struct btrfs_inode_ref*)tp->item->data;

    while (len > 0) {
        ref* r;

        if (len < sizeof(struct btrfs_inode_ref) || len < sizeof(struct btrfs_inode_ref) + ir->name_len) {
            ERR("(%I64x,%x,%I64x) was truncated\n", tp->item->key.objectid, tp->item->key.type, tp->item->key.offset);
            return STATUS_INTERNAL_ERROR;
        }

        r = ExAllocatePoolWithTag(PagedPool, offsetof(ref, name[0]) + ir->name_len, ALLOC_TAG);
        if (!r) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        r->sd = sd;
        r->namelen = ir->name_len;
        RtlCopyMemory(r->name, &ir[1], ir->name_len);

        InsertTailList(tree2 ? &context->lastinode.oldrefs : &context->lastinode.refs, &r->list_entry);

        len -= (uint16_t)sizeof(struct btrfs_inode_ref) + ir->name_len;
        ir = (struct btrfs_inode_ref*)((uint8_t*)&ir[1] + ir->name_len);
    }

    return STATUS_SUCCESS;
}

static NTSTATUS send_inode_extref(send_context* context, traverse_ptr* tp, bool tree2) {
    struct btrfs_inode_extref* ier;
    uint16_t len;

    if (tp->item->size < offsetof(struct btrfs_inode_extref, name)) {
        ERR("(%I64x,%x,%I64x) was %u bytes, expected at least %Iu\n", tp->item->key.objectid, tp->item->key.type, tp->item->key.offset,
            tp->item->size, offsetof(struct btrfs_inode_extref, name));
        return STATUS_INTERNAL_ERROR;
    }

    len = tp->item->size;
    ier = (struct btrfs_inode_extref*)tp->item->data;

    while (len > 0) {
        NTSTATUS Status;
        send_dir* sd = NULL;
        orphan* o2 = NULL;
        ref* r;

        if (len < offsetof(struct btrfs_inode_extref, name) || len < offsetof(struct btrfs_inode_extref, name) + ier->name_len) {
            ERR("(%I64x,%x,%I64x) was truncated\n", tp->item->key.objectid, tp->item->key.type, tp->item->key.offset);
            return STATUS_INTERNAL_ERROR;
        }

        if (ier->parent_objectid != BTRFS_FIRST_FREE_OBJECTID) {
            bool added_dummy;

            Status = find_send_dir(context, ier->parent_objectid, tree2, &sd, &added_dummy);
            if (!NT_SUCCESS(Status)) {
                ERR("find_send_dir returned %08lx\n", Status);
                return Status;
            }

            // directory has higher inode number than file, so might need to be created
            if (added_dummy) {
                if (!find_orphan(context, ier->parent_objectid, sd->gen)) {
                    ULONG pos = context->datalen;

                    send_command(context, BTRFS_SEND_C_MKDIR);

                    send_add_tlv_path(context, BTRFS_SEND_A_PATH, NULL, sd->name, sd->namelen);
                    send_add_tlv(context, BTRFS_SEND_A_INO, &ier->parent_objectid, sizeof(uint64_t));

                    send_command_finish(context, pos);

                    o2 = ExAllocatePoolWithTag(PagedPool, sizeof(orphan), ALLOC_TAG);
                    if (!o2) {
                        ERR("out of memory\n");
                        return STATUS_INSUFFICIENT_RESOURCES;
                    }

                    o2->inode = ier->parent_objectid;
                    o2->gen = sd->gen;
                    o2->dir = true;
                    memcpy(o2->tmpname, sd->name, sd->namelen);
                    o2->tmpname[sd->namelen] = 0;
                    o2->sd = sd;
                    add_orphan(context, o2);
                }
            }
        } else
            sd = context->root_dir;

        r = ExAllocatePoolWithTag(PagedPool, offsetof(ref, name[0]) + ier->name_len, ALLOC_TAG);
        if (!r) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        r->sd = sd;
        r->namelen = ier->name_len;
        RtlCopyMemory(r->name, ier->name, ier->name_len);

        InsertTailList(tree2 ? &context->lastinode.oldrefs : &context->lastinode.refs, &r->list_entry);

        len -= (uint16_t)offsetof(struct btrfs_inode_extref, name) + ier->name_len;
        ier = (struct btrfs_inode_extref*)&ier->name[ier->name_len];
    }

    return STATUS_SUCCESS;
}

static void send_subvol_header(send_context* context, root* r, file_ref* fr) {
    ULONG pos = context->datalen;

    send_command(context, context->parent ? BTRFS_SEND_C_SNAPSHOT : BTRFS_SEND_C_SUBVOL);

    send_add_tlv(context, BTRFS_SEND_A_PATH, fr->dc->utf8.Buffer, fr->dc->utf8.Length);

    send_add_tlv(context, BTRFS_SEND_A_UUID, r->root_item.rtransid == 0 ? &r->root_item.uuid : &r->root_item.received_uuid, BTRFS_UUID_SIZE);
    send_add_tlv(context, BTRFS_SEND_A_CTRANSID, &r->root_item.ctransid, sizeof(uint64_t));

    if (context->parent) {
        send_add_tlv(context, BTRFS_SEND_A_CLONE_UUID,
                     context->parent->root_item.rtransid == 0 ? &context->parent->root_item.uuid : &context->parent->root_item.received_uuid, BTRFS_UUID_SIZE);
        send_add_tlv(context, BTRFS_SEND_A_CLONE_CTRANSID, &context->parent->root_item.ctransid, sizeof(uint64_t));
    }

    send_command_finish(context, pos);
}

static void send_chown_command(send_context* context, char* path, uint64_t uid, uint64_t gid) {
    ULONG pos = context->datalen;

    send_command(context, BTRFS_SEND_C_CHOWN);

    send_add_tlv(context, BTRFS_SEND_A_PATH, path, path ? (uint16_t)strlen(path) : 0);
    send_add_tlv(context, BTRFS_SEND_A_UID, &uid, sizeof(uint64_t));
    send_add_tlv(context, BTRFS_SEND_A_GID, &gid, sizeof(uint64_t));

    send_command_finish(context, pos);
}

static void send_chmod_command(send_context* context, char* path, uint64_t mode) {
    ULONG pos = context->datalen;

    send_command(context, BTRFS_SEND_C_CHMOD);

    mode &= 07777;

    send_add_tlv(context, BTRFS_SEND_A_PATH, path, path ? (uint16_t)strlen(path) : 0);
    send_add_tlv(context, BTRFS_SEND_A_MODE, &mode, sizeof(uint64_t));

    send_command_finish(context, pos);
}

static void send_utimes_command(send_context* context, char* path, struct btrfs_timespec* atime, struct btrfs_timespec* mtime, struct btrfs_timespec* ctime) {
    ULONG pos = context->datalen;

    send_command(context, BTRFS_SEND_C_UTIMES);

    send_add_tlv(context, BTRFS_SEND_A_PATH, path, path ? (uint16_t)strlen(path) : 0);
    send_add_tlv(context, BTRFS_SEND_A_ATIME, atime, sizeof(struct btrfs_timespec));
    send_add_tlv(context, BTRFS_SEND_A_MTIME, mtime, sizeof(struct btrfs_timespec));
    send_add_tlv(context, BTRFS_SEND_A_CTIME, ctime, sizeof(struct btrfs_timespec));

    send_command_finish(context, pos);
}

static void send_truncate_command(send_context* context, char* path, uint64_t size) {
    ULONG pos = context->datalen;

    send_command(context, BTRFS_SEND_C_TRUNCATE);

    send_add_tlv(context, BTRFS_SEND_A_PATH, path, path ? (uint16_t)strlen(path) : 0);
    send_add_tlv(context, BTRFS_SEND_A_SIZE, &size, sizeof(uint64_t));

    send_command_finish(context, pos);
}

static NTSTATUS send_unlink_command(send_context* context, send_dir* parent, uint16_t namelen, char* name) {
    ULONG pos = context->datalen;

    send_command(context, BTRFS_SEND_C_UNLINK);

    send_add_tlv_path(context, BTRFS_SEND_A_PATH, parent, name, namelen);

    send_command_finish(context, pos);

    return STATUS_SUCCESS;
}

static void send_rmdir_command(send_context* context, uint16_t pathlen, char* path) {
    ULONG pos = context->datalen;

    send_command(context, BTRFS_SEND_C_RMDIR);
    send_add_tlv(context, BTRFS_SEND_A_PATH, path, pathlen);
    send_command_finish(context, pos);
}

static NTSTATUS get_dir_last_child(send_context* context, uint64_t* last_inode) {
    NTSTATUS Status;
    struct btrfs_key searchkey;
    traverse_ptr tp;
    bool end;

    *last_inode = 0;

    searchkey.objectid = context->lastinode.inode;
    searchkey.type = BTRFS_DIR_INDEX_KEY;
    searchkey.offset = 2;

    Status = find_item(context->Vcb, context->parent, &tp, &searchkey, false, NULL);
    if (!NT_SUCCESS(Status)) {
        ERR("find_item returned %08lx\n", Status);
        return Status;
    }

    do {
        if (tp.item->key.objectid == searchkey.objectid && tp.item->key.type == searchkey.type) {
            struct btrfs_dir_item* di = (struct btrfs_dir_item*)tp.item->data;

            if (tp.item->size < sizeof(struct btrfs_dir_item) || tp.item->size < sizeof(struct btrfs_dir_item) + di->data_len + di->name_len) {
                ERR("(%I64x,%x,%I64x) was truncated\n", tp.item->key.objectid, tp.item->key.type, tp.item->key.offset);
                return STATUS_INTERNAL_ERROR;
            }

            if (di->location.type == BTRFS_INODE_ITEM_KEY)
                *last_inode = max(*last_inode, di->location.objectid);
        } else if (keycmp(tp.item->key, searchkey) == 1) // find_item might have returned the previous item
            break;

        Status = advance_item(context->Vcb, &tp, &end, NULL);
        if (!NT_SUCCESS(Status))
            return Status;
    } while (!end);

    return STATUS_SUCCESS;
}

static NTSTATUS add_pending_rmdir(send_context* context, uint64_t last_inode) {
    pending_rmdir* pr;
    LIST_ENTRY* le;

    pr = ExAllocatePoolWithTag(PagedPool, sizeof(pending_rmdir), ALLOC_TAG);
    if (!pr) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    pr->sd = context->lastinode.sd;
    pr->last_child_inode = last_inode;

    le = context->pending_rmdirs.Flink;
    while (le != &context->pending_rmdirs) {
        pending_rmdir* pr2 = CONTAINING_RECORD(le, pending_rmdir, list_entry);

        if (pr2->last_child_inode > pr->last_child_inode) {
            InsertHeadList(pr2->list_entry.Blink, &pr->list_entry);
            return STATUS_SUCCESS;
        }

        le = le->Flink;
    }

    InsertTailList(&context->pending_rmdirs, &pr->list_entry);

    return STATUS_SUCCESS;
}

static NTSTATUS look_for_collision(send_context* context, send_dir* sd, char* name, ULONG namelen, uint64_t* inode, bool* dir) {
    NTSTATUS Status;
    struct btrfs_key searchkey;
    traverse_ptr tp;
    struct btrfs_dir_item* di;
    uint16_t len;

    if (sd != context->root_dir) {
        uint64_t gen;

        Status = get_inode_gen(context, context->parent, sd->inode, &gen);
        if (!NT_SUCCESS(Status)) {
            ERR("get_inode_gen returned %08lx\n", Status);
            return Status;
        }

        if (gen != sd->gen) // this is a new directory
            return STATUS_SUCCESS;
    }

    searchkey.objectid = sd->inode;
    searchkey.type = BTRFS_DIR_ITEM_KEY;
    searchkey.offset = calc_crc32c(0xfffffffe, (uint8_t*)name, namelen);

    Status = find_item(context->Vcb, context->parent, &tp, &searchkey, false, NULL);
    if (!NT_SUCCESS(Status)) {
        ERR("find_item returned %08lx\n", Status);
        return Status;
    }

    if (keycmp(tp.item->key, searchkey))
        return STATUS_SUCCESS;

    di = (struct btrfs_dir_item*)tp.item->data;
    len = tp.item->size;

    do {
        if (len < sizeof(struct btrfs_dir_item) || len < sizeof(struct btrfs_dir_item) + di->data_len + di->name_len) {
            ERR("(%I64x,%x,%I64x) was truncated\n", tp.item->key.objectid, tp.item->key.type, tp.item->key.offset);
            return STATUS_INTERNAL_ERROR;
        }

        if (di->name_len == namelen && RtlCompareMemory(&di[1], name, namelen) == namelen) {
            *inode = di->location.type == BTRFS_INODE_ITEM_KEY ? di->location.objectid : 0;
            *dir = di->type == BTRFS_FT_DIR ? true: false;
            return STATUS_OBJECT_NAME_COLLISION;
        }

        len -= (uint16_t)sizeof(struct btrfs_dir_item) + di->data_len + di->name_len;
        di = (struct btrfs_dir_item*)((uint8_t*)&di[1] + di->data_len + di->name_len);
    } while (len > 0);

    return STATUS_SUCCESS;
}

// Gives something in the parent subvolume a temporary name, to get it out of the way.
static NTSTATUS make_file_orphan(send_context* context, uint64_t inode, bool dir, ref* r) {
    NTSTATUS Status;
    ULONG pos = context->datalen;
    send_dir* sd = NULL;
    orphan* o;
    char name[64];
    uint64_t gen;

    Status = get_inode_gen(context, context->parent, inode, &gen);
    if (!NT_SUCCESS(Status)) {
        ERR("get_inode_gen returned %08lx\n", Status);
        return Status;
    }

    if (!dir) {
        deleted_child* dc;

        dc = ExAllocatePoolWithTag(PagedPool, offsetof(deleted_child, name[0]) + r->namelen, ALLOC_TAG);
        if (!dc) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        dc->namelen = r->namelen;
        RtlCopyMemory(dc->name, r->name, r->namelen);
        InsertTailList(&r->sd->deleted_children, &dc->list_entry);
    }

    if (find_orphan(context, inode, gen)) { // another name of something we've already dealt with
        send_command(context, BTRFS_SEND_C_UNLINK);

        send_add_tlv_path(context, BTRFS_SEND_A_PATH, r->sd, r->name, r->namelen);

        send_command_finish(context, pos);

        return STATUS_SUCCESS;
    }

    Status = get_orphan_name(context, inode, gen, name);
    if (!NT_SUCCESS(Status)) {
        ERR("get_orphan_name returned %08lx\n", Status);
        return Status;
    }

    if (dir) {
        Status = find_send_dir(context, inode, true, &sd, NULL);
        if (!NT_SUCCESS(Status)) {
            ERR("find_send_dir returned %08lx\n", Status);
            return Status;
        }

        sd->dummy = true;

        send_command(context, BTRFS_SEND_C_RENAME);

        send_add_tlv_path(context, BTRFS_SEND_A_PATH, r->sd, r->name, r->namelen);
        send_add_tlv_path(context, BTRFS_SEND_A_PATH_TO, context->root_dir, name, (uint16_t)strlen(name));

        send_command_finish(context, pos);

        if (sd->name)
            ExFreePool(sd->name);

        sd->namelen = (uint16_t)strlen(name);
        sd->name = ExAllocatePoolWithTag(PagedPool, sd->namelen, ALLOC_TAG);
        if (!sd->name) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        RtlCopyMemory(sd->name, name, sd->namelen);
        sd->parent = context->root_dir;
    } else {
        send_command(context, BTRFS_SEND_C_RENAME);

        send_add_tlv_path(context, BTRFS_SEND_A_PATH, r->sd, r->name, r->namelen);

        send_add_tlv_path(context, BTRFS_SEND_A_PATH_TO, context->root_dir, name, (uint16_t)strlen(name));

        send_command_finish(context, pos);
    }

    o = ExAllocatePoolWithTag(PagedPool, sizeof(orphan), ALLOC_TAG);
    if (!o) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    o->inode = inode;
    o->gen = gen;
    o->dir = true;
    strcpy(o->tmpname, name);
    o->sd = sd;
    add_orphan(context, o);

    return STATUS_SUCCESS;
}

static deleted_child* find_deleted_child(send_dir* sd, char* name, uint16_t namelen) {
    LIST_ENTRY* le = sd->deleted_children.Flink;

    while (le != &sd->deleted_children) {
        deleted_child* dc = CONTAINING_RECORD(le, deleted_child, list_entry);

        if (dc->namelen == namelen && RtlCompareMemory(dc->name, name, namelen) == namelen)
            return dc;

        le = le->Flink;
    }

    return NULL;
}

// Called when the current inode no longer has a temporary name.
static void remove_orphan(send_context* context) {
    if (!context->lastinode.o)
        return;

    RemoveEntryList(&context->lastinode.o->list_entry);
    ExFreePool(context->lastinode.o);
    context->lastinode.o = NULL;
}

// The current directory might have to move into one that is currently inside it, and which itself gets moved
// out later on, e.g. if a/b becomes b/a. In this case give the other directory a temporary name.
static NTSTATUS break_cycle(send_context* context, send_dir* target) {
    while (true) {
        NTSTATUS Status;
        send_dir *sd = target, *moving = NULL;
        unsigned int depth = 0;
        ref* r;

        if (context->datalen > SEND_BUFFER_LENGTH) {
            Status = wait_for_flush(context);
            if (!NT_SUCCESS(Status)) {
                ERR("wait_for_flush returned %08lx\n", Status);
                return Status;
            }

            if (context->send->cancelling)
                return STATUS_SUCCESS;
        }

        while (sd && sd != context->lastinode.sd) {
            if (++depth > MAX_DIR_DEPTH) {
                ERR("inode %I64x is its own parent\n", target->inode);
                return STATUS_FILE_CORRUPT_ERROR;
            }

            if (!moving && sd->parent && sd->inode != BTRFS_FIRST_FREE_OBJECTID) {
                struct btrfs_key searchkey;
                traverse_ptr tp;

                searchkey.objectid = sd->inode;
                searchkey.type = BTRFS_INODE_REF_KEY;
                searchkey.offset = 0xffffffffffffffff;

                Status = find_item(context->Vcb, context->root, &tp, &searchkey, false, NULL);
                if (!NT_SUCCESS(Status)) {
                    ERR("find_item returned %08lx\n", Status);
                    return Status;
                }

                if (tp.item->key.objectid != sd->inode || tp.item->key.type != BTRFS_INODE_REF_KEY || tp.item->key.offset != sd->parent->inode)
                    moving = sd;
            }

            sd = sd->parent;
        }

        if (!sd) // it's not inside
            return STATUS_SUCCESS;

        if (!moving) {
            ERR("directory %I64x would have to be moved into itself\n", context->lastinode.inode);
            return STATUS_INTERNAL_ERROR;
        }

        r = ExAllocatePoolWithTag(PagedPool, offsetof(ref, name[0]) + moving->namelen, ALLOC_TAG);
        if (!r) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        r->sd = moving->parent;
        r->namelen = moving->namelen;
        RtlCopyMemory(r->name, moving->name, moving->namelen);

        Status = make_file_orphan(context, moving->inode, true, r);

        if (NT_SUCCESS(Status) && !r->sd->dummy)
            send_utimes_command_dir(context, r->sd, &r->sd->atime, &r->sd->mtime, &r->sd->ctime);

        ExFreePool(r);

        if (!NT_SUCCESS(Status)) {
            ERR("make_file_orphan returned %08lx\n", Status);
            return Status;
        }
    }
}

// Frees a directory that the receiver has just deleted. If the subvolume is damaged, something might still
// refer to it.
static void remove_send_dir(send_context* context, send_dir* sd) {
    LIST_ENTRY* le;

    RemoveEntryList(&sd->list_entry);

    le = context->dirs.Flink;
    while (le != &context->dirs) {
        send_dir* sd2 = CONTAINING_RECORD(le, send_dir, list_entry);

        if (sd2->parent == sd)
            sd2->parent = NULL;

        le = le->Flink;
    }

    le = context->orphans.Flink;
    while (le != &context->orphans) {
        orphan* o = CONTAINING_RECORD(le, orphan, list_entry);

        if (o->sd == sd)
            o->sd = NULL;

        le = le->Flink;
    }

    if (context->lastinode.sd == sd)
        context->lastinode.sd = NULL;

    while (!IsListEmpty(&sd->deleted_children)) {
        ExFreePool(CONTAINING_RECORD(RemoveHeadList(&sd->deleted_children), deleted_child, list_entry));
    }

    if (sd->name)
        ExFreePool(sd->name);

    ExFreePool(sd);
}

static NTSTATUS flush_refs(send_context* context) {
    NTSTATUS Status;
    LIST_ENTRY* le;
    ref* kept = NULL; // name that the file has in both subvolumes
    ref* newref = NULL;

    if (S_ISDIR(context->lastinode.mode)) {
        ref* r = IsListEmpty(&context->lastinode.refs) ? NULL : CONTAINING_RECORD(context->lastinode.refs.Flink, ref, list_entry);
        ref* or = IsListEmpty(&context->lastinode.oldrefs) ? NULL : CONTAINING_RECORD(context->lastinode.oldrefs.Flink, ref, list_entry);

        if (or && !context->lastinode.o) {
            Status = set_path(context, or->sd, or->name, or->namelen);
            if (!NT_SUCCESS(Status)) {
                ERR("set_path returned %08lx\n", Status);
                return Status;
            }

            if (!context->lastinode.sd) {
                Status = find_send_dir(context, context->lastinode.inode, true, &context->lastinode.sd, NULL);
                if (!NT_SUCCESS(Status)) {
                    ERR("find_send_dir returned %08lx\n", Status);
                    return Status;
                }
            }
        } else if (context->lastinode.o) { // it already has a temporary name
            Status = set_path(context, NULL, context->lastinode.o->tmpname, (uint16_t)strlen(context->lastinode.o->tmpname));
            if (!NT_SUCCESS(Status)) {
                ERR("set_path returned %08lx\n", Status);
                return Status;
            }

            context->lastinode.sd = context->lastinode.o->sd;
        }

        if (!context->lastinode.sd) { // its directory entry says that it's something else
            ERR("inode %I64x should not be a directory\n", context->lastinode.inode);
            return STATUS_FILE_CORRUPT_ERROR;
        }

        if (r && context->parent) {
            uint64_t inode;
            bool dir;

            Status = look_for_collision(context, r->sd, r->name, r->namelen, &inode, &dir);
            if (!NT_SUCCESS(Status) && Status != STATUS_OBJECT_NAME_COLLISION) {
                ERR("look_for_collision returned %08lx\n", Status);
                return Status;
            }

            if (Status == STATUS_OBJECT_NAME_COLLISION && inode > context->lastinode.inode) {
                Status = make_file_orphan(context, inode, dir, r);
                if (!NT_SUCCESS(Status)) {
                    ERR("make_file_orphan returned %08lx\n", Status);
                    return Status;
                }
            }
        }

        if (r && or) {
            Status = break_cycle(context, r->sd);
            if (!NT_SUCCESS(Status)) {
                ERR("break_cycle returned %08lx\n", Status);
                return Status;
            }

            if (context->send->cancelling)
                return STATUS_SUCCESS;

            // the above might have changed this directory's path
            if (!context->lastinode.o) {
                Status = set_path(context, or->sd, or->name, or->namelen);
                if (!NT_SUCCESS(Status)) {
                    ERR("set_path returned %08lx\n", Status);
                    return Status;
                }
            }

            if (context->lastinode.o) {
                Status = found_path(context, r->sd, r->name, r->namelen);
                if (!NT_SUCCESS(Status)) {
                    ERR("found_path returned %08lx\n", Status);
                    return Status;
                }

                if (!r->sd->dummy)
                    send_utimes_command_dir(context, r->sd, &r->sd->atime, &r->sd->mtime, &r->sd->ctime);
            } else if (r->sd != or->sd || r->namelen != or->namelen || RtlCompareMemory(r->name, or->name, r->namelen) != r->namelen) { // moved or renamed
                ULONG pos = context->datalen;

                send_command(context, BTRFS_SEND_C_RENAME);

                send_add_tlv(context, BTRFS_SEND_A_PATH, context->lastinode.path, (uint16_t)strlen(context->lastinode.path));

                send_add_tlv_path(context, BTRFS_SEND_A_PATH_TO, r->sd, r->name, r->namelen);

                send_command_finish(context, pos);

                if (!r->sd->dummy)
                    send_utimes_command_dir(context, r->sd, &r->sd->atime, &r->sd->mtime, &r->sd->ctime);

                if (or->sd != r->sd && !or->sd->dummy)
                    send_utimes_command_dir(context, or->sd, &or->sd->atime, &or->sd->mtime, &or->sd->ctime);

                if (context->lastinode.sd->name)
                    ExFreePool(context->lastinode.sd->name);

                context->lastinode.sd->name = ExAllocatePoolWithTag(PagedPool, r->namelen, ALLOC_TAG);
                if (!context->lastinode.sd->name) {
                    ERR("out of memory\n");
                    return STATUS_INSUFFICIENT_RESOURCES;
                }

                RtlCopyMemory(context->lastinode.sd->name, r->name, r->namelen);
                context->lastinode.sd->namelen = r->namelen;
                context->lastinode.sd->parent = r->sd;

                Status = set_path(context, r->sd, r->name, r->namelen);
                if (!NT_SUCCESS(Status)) {
                    ERR("set_path returned %08lx\n", Status);
                    return Status;
                }
            }
        } else if (r && !or) { // new
            Status = found_path(context, r->sd, r->name, r->namelen);
            if (!NT_SUCCESS(Status)) {
                ERR("found_path returned %08lx\n", Status);
                return Status;
            }

            if (!r->sd->dummy)
                send_utimes_command_dir(context, r->sd, &r->sd->atime, &r->sd->mtime, &r->sd->ctime);
        } else { // deleted
            uint64_t last_inode;

            Status = get_dir_last_child(context, &last_inode);
            if (!NT_SUCCESS(Status)) {
                ERR("get_dir_last_child returned %08lx\n", Status);
                return Status;
            }

            if (last_inode <= context->lastinode.inode) {
                send_rmdir_command(context, (uint16_t)strlen(context->lastinode.path), context->lastinode.path);

                if (!context->lastinode.o && !or->sd->dummy)
                    send_utimes_command_dir(context, or->sd, &or->sd->atime, &or->sd->mtime, &or->sd->ctime);
            } else if (!context->lastinode.o) {
                char name[64];
                ULONG pos = context->datalen;

                Status = get_orphan_name(context, context->lastinode.inode, context->lastinode.gen, name);
                if (!NT_SUCCESS(Status)) {
                    ERR("get_orphan_name returned %08lx\n", Status);
                    return Status;
                }

                send_command(context, BTRFS_SEND_C_RENAME);
                send_add_tlv(context, BTRFS_SEND_A_PATH, context->lastinode.path, (uint16_t)strlen(context->lastinode.path));
                send_add_tlv(context, BTRFS_SEND_A_PATH_TO, name, (uint16_t)strlen(name));
                send_command_finish(context, pos);

                if (context->lastinode.sd->name)
                    ExFreePool(context->lastinode.sd->name);

                context->lastinode.sd->name = ExAllocatePoolWithTag(PagedPool, strlen(name), ALLOC_TAG);
                if (!context->lastinode.sd->name) {
                    ERR("out of memory\n");
                    return STATUS_INSUFFICIENT_RESOURCES;
                }

                RtlCopyMemory(context->lastinode.sd->name, name, strlen(name));
                context->lastinode.sd->namelen = (uint16_t)strlen(name);
                context->lastinode.sd->dummy = true;
                context->lastinode.sd->parent = NULL;

                if (!or->sd->dummy)
                    send_utimes_command_dir(context, or->sd, &or->sd->atime, &or->sd->mtime, &or->sd->ctime);

                Status = add_pending_rmdir(context, last_inode);
                if (!NT_SUCCESS(Status)) {
                    ERR("add_pending_rmdir returned %08lx\n", Status);
                    return Status;
                }
            } else {
                Status = add_pending_rmdir(context, last_inode);
                if (!NT_SUCCESS(Status)) {
                    ERR("add_pending_rmdir returned %08lx\n", Status);
                    return Status;
                }
            }

            remove_orphan(context);
        }

        while (!IsListEmpty(&context->lastinode.refs)) {
            r = CONTAINING_RECORD(RemoveHeadList(&context->lastinode.refs), ref, list_entry);
            ExFreePool(r);
        }

        while (!IsListEmpty(&context->lastinode.oldrefs)) {
            or = CONTAINING_RECORD(RemoveHeadList(&context->lastinode.oldrefs), ref, list_entry);
            ExFreePool(or);
        }

        return STATUS_SUCCESS;
    } else {
        // Remove unchanged refs.
        le = context->lastinode.oldrefs.Flink;
        while (le != &context->lastinode.oldrefs) {
            ref* or = CONTAINING_RECORD(le, ref, list_entry);
            LIST_ENTRY* le2;

            le = le->Flink;

            le2 = context->lastinode.refs.Flink;
            while (le2 != &context->lastinode.refs) {
                ref* r = CONTAINING_RECORD(le2, ref, list_entry);

                if (r->sd == or->sd && r->namelen == or->namelen && RtlCompareMemory(r->name, or->name, r->namelen) == r->namelen) {
                    RemoveEntryList(&r->list_entry);
                    ExFreePool(r);

                    RemoveEntryList(&or->list_entry);

                    if (kept)
                        ExFreePool(or);
                    else
                        kept = or;

                    break;
                }

                le2 = le2->Flink;
            }
        }

        // Make room for the new names. This can move directories, so do it before looking up the file's path.
        le = context->lastinode.refs.Flink;
        while (context->parent && le != &context->lastinode.refs) {
            ref* r = CONTAINING_RECORD(le, ref, list_entry);
            uint64_t inode;
            bool dir;

            Status = look_for_collision(context, r->sd, r->name, r->namelen, &inode, &dir);
            if (!NT_SUCCESS(Status) && Status != STATUS_OBJECT_NAME_COLLISION) {
                ERR("look_for_collision returned %08lx\n", Status);
                goto end;
            }

            if (Status == STATUS_OBJECT_NAME_COLLISION && inode > context->lastinode.inode) {
                Status = make_file_orphan(context, inode, dir, r);
                if (!NT_SUCCESS(Status)) {
                    ERR("make_file_orphan returned %08lx\n", Status);
                    goto end;
                }
            }

            if (context->datalen > SEND_BUFFER_LENGTH) {
                Status = wait_for_flush(context);
                if (!NT_SUCCESS(Status)) {
                    ERR("wait_for_flush returned %08lx\n", Status);
                    goto end;
                }

                if (context->send->cancelling)
                    goto end;
            }

            le = le->Flink;
        }

        // Find a name that is valid now, and will be until the new ones have been created.
        if (kept)
            Status = set_path(context, kept->sd, kept->name, kept->namelen);
        else if (context->lastinode.o)
            Status = set_path(context, NULL, context->lastinode.o->tmpname, (uint16_t)strlen(context->lastinode.o->tmpname));
        else {
            Status = STATUS_SUCCESS;

            // skip any that have already been given to another file
            le = context->lastinode.oldrefs.Flink;
            while (le != &context->lastinode.oldrefs) {
                ref* or = CONTAINING_RECORD(le, ref, list_entry);

                if (!find_deleted_child(or->sd, or->name, or->namelen)) {
                    Status = set_path(context, or->sd, or->name, or->namelen);
                    break;
                }

                le = le->Flink;
            }
        }

        if (!NT_SUCCESS(Status)) {
            ERR("set_path returned %08lx\n", Status);
            goto end;
        }

        // We don't need the temporary name if the file has kept one of its names or is being deleted.
        if (context->lastinode.o && (kept || IsListEmpty(&context->lastinode.refs))) {
            Status = send_unlink_command(context, NULL, (uint16_t)strlen(context->lastinode.o->tmpname), context->lastinode.o->tmpname);
            if (!NT_SUCCESS(Status)) {
                ERR("send_unlink_command returned %08lx\n", Status);
                goto end;
            }

            remove_orphan(context);
        }

        while (!IsListEmpty(&context->lastinode.refs)) {
            ref* r;

            if (context->datalen > SEND_BUFFER_LENGTH) {
                Status = wait_for_flush(context);
                if (!NT_SUCCESS(Status)) {
                    ERR("wait_for_flush returned %08lx\n", Status);
                    goto end;
                }

                if (context->send->cancelling)
                    goto end;
            }

            r = CONTAINING_RECORD(RemoveHeadList(&context->lastinode.refs), ref, list_entry);

            Status = found_path(context, r->sd, r->name, r->namelen);
            if (!NT_SUCCESS(Status)) {
                ERR("found_path returned %08lx\n", Status);
                ExFreePool(r);
                goto end;
            }

            if (!r->sd->dummy)
                send_utimes_command_dir(context, r->sd, &r->sd->atime, &r->sd->mtime, &r->sd->ctime);

            if (!kept && !newref)
                newref = r;
            else
                ExFreePool(r);
        }

        while (!IsListEmpty(&context->lastinode.oldrefs)) {
            ref* or;
            deleted_child* dc;

            if (context->datalen > SEND_BUFFER_LENGTH) {
                Status = wait_for_flush(context);
                if (!NT_SUCCESS(Status)) {
                    ERR("wait_for_flush returned %08lx\n", Status);
                    goto end;
                }

                if (context->send->cancelling)
                    goto end;
            }

            or = CONTAINING_RECORD(RemoveHeadList(&context->lastinode.oldrefs), ref, list_entry);
            dc = find_deleted_child(or->sd, or->name, or->namelen);

            if (dc) {
                RemoveEntryList(&dc->list_entry);
                ExFreePool(dc);
            } else {
                Status = send_unlink_command(context, or->sd, or->namelen, or->name);
                if (!NT_SUCCESS(Status)) {
                    ERR("send_unlink_command returned %08lx\n", Status);
                    ExFreePool(or);
                    goto end;
                }

                if (!or->sd->dummy)
                    send_utimes_command_dir(context, or->sd, &or->sd->atime, &or->sd->mtime, &or->sd->ctime);
            }

            ExFreePool(or);
        }

        // The old name no longer exists.
        if (newref) {
            Status = set_path(context, newref->sd, newref->name, newref->namelen);
            if (!NT_SUCCESS(Status)) {
                ERR("set_path returned %08lx\n", Status);
                goto end;
            }
        }
    }

    Status = STATUS_SUCCESS;

end:
    if (kept)
        ExFreePool(kept);

    if (newref)
        ExFreePool(newref);

    return Status;
}

static NTSTATUS load_names(send_context* context, bool tree2) {
    NTSTATUS Status;
    struct btrfs_key searchkey;
    traverse_ptr tp;
    bool end;

    searchkey.objectid = context->lastinode.inode;
    searchkey.type = BTRFS_INODE_REF_KEY;
    searchkey.offset = 0;

    Status = find_item(context->Vcb, tree2 ? context->parent : context->root, &tp, &searchkey, false, NULL);
    if (!NT_SUCCESS(Status)) {
        ERR("find_item returned %08lx\n", Status);
        return Status;
    }

    while (tp.item->key.objectid < searchkey.objectid || (tp.item->key.objectid == searchkey.objectid && tp.item->key.type <= BTRFS_INODE_EXTREF_KEY)) {
        if (tp.item->key.objectid == searchkey.objectid && tp.item->key.type == BTRFS_INODE_REF_KEY) {
            Status = send_inode_ref(context, &tp, tree2);
            if (!NT_SUCCESS(Status)) {
                ERR("send_inode_ref returned %08lx\n", Status);
                return Status;
            }
        } else if (tp.item->key.objectid == searchkey.objectid && tp.item->key.type == BTRFS_INODE_EXTREF_KEY) {
            Status = send_inode_extref(context, &tp, tree2);
            if (!NT_SUCCESS(Status)) {
                ERR("send_inode_extref returned %08lx\n", Status);
                return Status;
            }
        }

        Status = advance_item(context->Vcb, &tp, &end, NULL);
        if (!NT_SUCCESS(Status))
            return Status;

        if (end)
            break;
    }

    return STATUS_SUCCESS;
}

// Updates the names of the current inode and sets lastinode.path, unless we've already done that. We have to
// look up the names here rather than collecting them as we go. The comparison skips tree nodes shared by both
// subvolumes, and so also any names that are the same in both.
static NTSTATUS find_current_path(send_context* context) {
    NTSTATUS Status;

    if (context->lastinode.names_done || context->lastinode.inode == 0 || context->lastinode.inode == BTRFS_FIRST_FREE_OBJECTID)
        return STATUS_SUCCESS;

    context->lastinode.names_done = true;

    if (!context->lastinode.deleting) {
        Status = load_names(context, false);
        if (!NT_SUCCESS(Status)) {
            ERR("load_names returned %08lx\n", Status);
            return Status;
        }
    }

    if (context->lastinode.deleting || !context->lastinode.new) {
        Status = load_names(context, true);
        if (!NT_SUCCESS(Status)) {
            ERR("load_names returned %08lx\n", Status);
            return Status;
        }
    }

    if (IsListEmpty(&context->lastinode.refs) && IsListEmpty(&context->lastinode.oldrefs)) {
        ERR("inode %I64x has no name\n", context->lastinode.inode);
        return STATUS_INTERNAL_ERROR;
    }

    Status = flush_refs(context);
    if (!NT_SUCCESS(Status))
        ERR("flush_refs returned %08lx\n", Status);

    return Status;
}

// Waits until the buffer has been read. The tree nodes might get freed in the meantime, so we then have to
// look up the positions in both trees again.
static NTSTATUS wait_for_flush(send_context* context) {
    NTSTATUS Status;
    struct btrfs_key key1, key2;

    Status = check_overflow(context);
    if (!NT_SUCCESS(Status))
        return Status;

    if (!context->ended1)
        key1 = context->tp.item->key;

    if (!context->ended2)
        key2 = context->tp2.item->key;

    ExReleaseResourceLite(&context->Vcb->tree_lock);

    KeSetEvent(&context->buffer_event, 0, true);
    KeWaitForSingleObject(&context->send->cleared_event, Executive, KernelMode, false, NULL);

    ExAcquireResourceSharedLite(&context->Vcb->tree_lock, true);

    if (context->send->cancelling)
        return STATUS_SUCCESS;

    if (!context->ended1) {
        Status = find_item(context->Vcb, context->root, &context->tp, &key1, false, NULL);
        if (!NT_SUCCESS(Status)) {
            ERR("find_item returned %08lx\n", Status);
            return Status;
        }

        if (keycmp(context->tp.item->key, key1)) {
            ERR("readonly subvolume changed\n");
            return STATUS_INTERNAL_ERROR;
        }
    }

    if (!context->ended2) {
        Status = find_item(context->Vcb, context->parent, &context->tp2, &key2, false, NULL);
        if (!NT_SUCCESS(Status)) {
            ERR("find_item returned %08lx\n", Status);
            return Status;
        }

        if (keycmp(context->tp2.item->key, key2)) {
            ERR("readonly subvolume changed\n");
            return STATUS_INTERNAL_ERROR;
        }
    }

    return STATUS_SUCCESS;
}

static NTSTATUS add_ext_holes(device_extension* Vcb, LIST_ENTRY* exts, uint64_t size) {
    uint64_t lastoff = 0;
    LIST_ENTRY* le;

    le = exts->Flink;
    while (le != exts) {
        send_ext* ext = CONTAINING_RECORD(le, send_ext, list_entry);

        if (ext->offset > lastoff) {
            send_ext* ext2 = ExAllocatePoolWithTag(PagedPool, sizeof(send_ext), ALLOC_TAG);

            if (!ext2) {
                ERR("out of memory\n");
                return STATUS_INSUFFICIENT_RESOURCES;
            }

            ext2->offset = lastoff;
            ext2->datalen = sizeof(struct btrfs_file_extent_item);
            ext2->data.ram_bytes = ext2->data.num_bytes = ext->offset - lastoff;
            ext2->data.type = BTRFS_FILE_EXTENT_REG;
            ext2->data.disk_bytenr = ext2->data.disk_num_bytes = ext2->data.offset = 0;

            InsertHeadList(le->Blink, &ext2->list_entry);
        }

        if (ext->data.type == BTRFS_FILE_EXTENT_INLINE)
            lastoff = ext->offset + ext->data.ram_bytes;
        else
            lastoff = ext->offset + ext->data.num_bytes;

        le = le->Flink;
    }

    if (size > lastoff) {
        send_ext* ext2 = ExAllocatePoolWithTag(PagedPool, sizeof(send_ext), ALLOC_TAG);

        if (!ext2) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        ext2->offset = lastoff;
        ext2->datalen = sizeof(struct btrfs_file_extent_item);
        ext2->data.ram_bytes = ext2->data.num_bytes = sector_align(size - lastoff, Vcb->superblock.sectorsize);
        ext2->data.type = BTRFS_FILE_EXTENT_REG;
        ext2->data.disk_bytenr = ext2->data.disk_num_bytes = ext2->data.offset = 0;

        InsertTailList(exts, &ext2->list_entry);
    }

    return STATUS_SUCCESS;
}

static NTSTATUS divide_ext(send_ext* ext, uint64_t len) {
    send_ext* ext2;

    if (ext->data.type == BTRFS_FILE_EXTENT_INLINE) {
        ext2 = ExAllocatePoolWithTag(PagedPool, max(sizeof(send_ext), (ULONG)(offsetof(send_ext, data.disk_bytenr) + ext->data.ram_bytes - len)), ALLOC_TAG);

        if (!ext2) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        ext2->offset = ext->offset + len;
        ext2->datalen = (ULONG)(offsetof(struct btrfs_file_extent_item, disk_bytenr) + ext->data.ram_bytes - len);
        ext2->data.ram_bytes = ext->data.ram_bytes - len;
        ext2->data.compression = ext->data.compression;
        ext2->data.encryption = ext->data.encryption;
        ext2->data.other_encoding = ext->data.other_encoding;
        ext2->data.type = ext->data.type;
        RtlCopyMemory(&ext2->data.disk_bytenr, (uint8_t*)&ext->data.disk_bytenr + len, (ULONG)(ext->data.ram_bytes - len));

        InsertHeadList(&ext->list_entry, &ext2->list_entry);

        ext->data.ram_bytes = len;

        return STATUS_SUCCESS;
    }

    ext2 = ExAllocatePoolWithTag(PagedPool, sizeof(send_ext), ALLOC_TAG);

    if (!ext2) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    ext2->offset = ext->offset + len;
    ext2->datalen = sizeof(struct btrfs_file_extent_item);

    ext2->data.compression = ext->data.compression;
    ext2->data.encryption = ext->data.encryption;
    ext2->data.other_encoding = ext->data.other_encoding;
    ext2->data.type = ext->data.type;
    ext2->data.num_bytes = ext->data.num_bytes - len;

    if (ext->data.disk_num_bytes == 0) {
        ext2->data.ram_bytes = ext2->data.num_bytes;
        ext->data.ram_bytes = len;

        ext2->data.disk_bytenr = ext2->data.disk_num_bytes = ext2->data.offset = 0;
    } else {
        ext2->data.ram_bytes = ext->data.ram_bytes;

        ext2->data.disk_bytenr = ext->data.disk_bytenr;
        ext2->data.disk_num_bytes = ext->data.disk_num_bytes;
        ext2->data.offset = ext->data.offset + len;
    }

    InsertHeadList(&ext->list_entry, &ext2->list_entry);

    ext->data.num_bytes = len;

    return STATUS_SUCCESS;
}

static void trim_exts(LIST_ENTRY* exts, uint64_t size) {
    while (!IsListEmpty(exts)) {
        send_ext* ext = CONTAINING_RECORD(exts->Blink, send_ext, list_entry);

        if (ext->offset < size) {
            if (ext->data.type == BTRFS_FILE_EXTENT_INLINE)
                ext->data.ram_bytes = min(ext->data.ram_bytes, size - ext->offset);
            else
                ext->data.num_bytes = min(ext->data.num_bytes, size - ext->offset);

            break;
        }

        RemoveEntryList(&ext->list_entry);
        ExFreePool(ext);
    }
}

static NTSTATUS sync_ext_cutoff_points(send_context* context) {
    NTSTATUS Status;
    send_ext *ext1, *ext2;

    ext1 = CONTAINING_RECORD(context->lastinode.exts.Flink, send_ext, list_entry);
    ext2 = CONTAINING_RECORD(context->lastinode.oldexts.Flink, send_ext, list_entry);

    do {
        uint64_t len1, len2;

        len1 = ext1->data.type == BTRFS_FILE_EXTENT_INLINE ? ext1->data.ram_bytes : ext1->data.num_bytes;
        len2 = ext2->data.type == BTRFS_FILE_EXTENT_INLINE ? ext2->data.ram_bytes : ext2->data.num_bytes;

        if (len1 < len2) {
            Status = divide_ext(ext2, len1);
            if (!NT_SUCCESS(Status)) {
                ERR("divide_ext returned %08lx\n", Status);
                return Status;
            }
        } else if (len2 < len1) {
            Status = divide_ext(ext1, len2);
            if (!NT_SUCCESS(Status)) {
                ERR("divide_ext returned %08lx\n", Status);
                return Status;
            }
        }

        if (ext1->list_entry.Flink == &context->lastinode.exts || ext2->list_entry.Flink == &context->lastinode.oldexts)
            break;

        ext1 = CONTAINING_RECORD(ext1->list_entry.Flink, send_ext, list_entry);
        ext2 = CONTAINING_RECORD(ext2->list_entry.Flink, send_ext, list_entry);
    } while (true);

    // One list might be longer than the other. This makes both of them stop at the end of the file, with the
    // same number of entries.
    trim_exts(&context->lastinode.exts, context->lastinode.size);
    trim_exts(&context->lastinode.oldexts, context->lastinode.size);

    return STATUS_SUCCESS;
}

static bool send_add_tlv_clone_path(send_context* context, root* r, uint64_t inode) {
    NTSTATUS Status;
    struct btrfs_key searchkey;
    traverse_ptr tp;
    ULONG len = 0;
    uint64_t num;
    uint8_t* ptr;

    num = inode;

    while (num != BTRFS_FIRST_FREE_OBJECTID) {
        if (len > UINT16_MAX) { // or it's its own parent
            ERR("path of inode %I64x is too long\n", inode);
            return false;
        }

        searchkey.objectid = num;
        searchkey.type = BTRFS_INODE_EXTREF_KEY;
        searchkey.offset = 0xffffffffffffffff;

        Status = find_item(context->Vcb, r, &tp, &searchkey, false, NULL);
        if (!NT_SUCCESS(Status)) {
            ERR("find_item returned %08lx\n", Status);
            return false;
        }

        if (tp.item->key.objectid != searchkey.objectid || (tp.item->key.type != BTRFS_INODE_REF_KEY && tp.item->key.type != BTRFS_INODE_EXTREF_KEY)) {
            ERR("could not find INODE_REF for inode %I64x\n", searchkey.objectid);
            return false;
        }

        if (len > 0)
            len++;

        if (tp.item->key.type == BTRFS_INODE_REF_KEY) {
            struct btrfs_inode_ref* ir = (struct btrfs_inode_ref*)tp.item->data;

            if (tp.item->size < sizeof(struct btrfs_inode_ref) || tp.item->size < sizeof(struct btrfs_inode_ref) + ir->name_len) {
                ERR("(%I64x,%x,%I64x) was truncated\n", tp.item->key.objectid, tp.item->key.type, tp.item->key.offset);
                return false;
            }

            len += ir->name_len;
            num = tp.item->key.offset;
        } else {
            struct btrfs_inode_extref* ier = (struct btrfs_inode_extref*)tp.item->data;

            if (tp.item->size < offsetof(struct btrfs_inode_extref, name) || tp.item->size < offsetof(struct btrfs_inode_extref, name) + ier->name_len) {
                ERR("(%I64x,%x,%I64x) was truncated\n", tp.item->key.objectid, tp.item->key.type, tp.item->key.offset);
                return false;
            }

            len += ier->name_len;
            num = ier->parent_objectid;
        }
    }

    if (len > UINT16_MAX)
        return false;

    ptr = send_add_tlv(context, BTRFS_SEND_A_CLONE_PATH, NULL, len);
    if (!ptr)
        return false;

    ptr += len;

    num = inode;

    while (num != BTRFS_FIRST_FREE_OBJECTID) {
        searchkey.objectid = num;
        searchkey.type = BTRFS_INODE_EXTREF_KEY;
        searchkey.offset = 0xffffffffffffffff;

        Status = find_item(context->Vcb, r, &tp, &searchkey, false, NULL);
        if (!NT_SUCCESS(Status)) {
            ERR("find_item returned %08lx\n", Status);
            return false;
        }

        if (tp.item->key.objectid != searchkey.objectid || (tp.item->key.type != BTRFS_INODE_REF_KEY && tp.item->key.type != BTRFS_INODE_EXTREF_KEY)) {
            ERR("could not find INODE_REF for inode %I64x\n", searchkey.objectid);
            return false;
        }

        if (num != inode) {
            ptr--;
            *ptr = '/';
        }

        if (tp.item->key.type == BTRFS_INODE_REF_KEY) {
            struct btrfs_inode_ref* ir = (struct btrfs_inode_ref*)tp.item->data;

            RtlCopyMemory(ptr - ir->name_len, &ir[1], ir->name_len);
            ptr -= ir->name_len;
            num = tp.item->key.offset;
        } else {
            struct btrfs_inode_extref* ier = (struct btrfs_inode_extref*)tp.item->data;

            RtlCopyMemory(ptr - ier->name_len, ier->name, ier->name_len);
            ptr -= ier->name_len;
            num = ier->parent_objectid;
        }
    }

    return true;
}

// Clones the data from a file of another subvolume, if that has it. start is where the beginning of the extent
// would be in the file, which can be before the beginning of the file.
static bool try_clone_from(send_context* context, send_ext* se, root* r, uint64_t inode, uint64_t start) {
    NTSTATUS Status;
    struct btrfs_key searchkey;
    traverse_ptr tp;
    struct btrfs_file_extent_item* ed;
    uint64_t source_size; // Linux refuses to clone past the end of the source
    uint64_t clone_offset = start + se->data.offset;
    uint64_t clone_len = min(context->lastinode.size - se->offset, se->data.num_bytes);
    uint32_t mask = context->Vcb->superblock.sectorsize - 1;
    ULONG pos;

    if (clone_offset & mask || clone_len & mask)
        return false;

    searchkey.objectid = inode;
    searchkey.type = BTRFS_INODE_ITEM_KEY;
    searchkey.offset = 0;

    Status = find_item(context->Vcb, r, &tp, &searchkey, false, NULL);
    if (!NT_SUCCESS(Status)) {
        ERR("find_item returned %08lx\n", Status);
        return false;
    }

    if (keycmp(tp.item->key, searchkey) || tp.item->size < sizeof(struct btrfs_inode_item))
        return false;

    source_size = ((struct btrfs_inode_item*)tp.item->data)->size;

    if (clone_offset + clone_len < clone_offset || clone_offset + clone_len > source_size)
        return false;

    searchkey.type = BTRFS_EXTENT_DATA_KEY;
    searchkey.offset = clone_offset;

    Status = find_item(context->Vcb, r, &tp, &searchkey, false, NULL);
    if (!NT_SUCCESS(Status)) {
        ERR("find_item returned %08lx\n", Status);
        return false;
    }

    if (tp.item->key.objectid != searchkey.objectid || tp.item->key.type != searchkey.type || tp.item->size < sizeof(struct btrfs_file_extent_item))
        return false;

    ed = (struct btrfs_file_extent_item*)tp.item->data;

    if (ed->type != BTRFS_FILE_EXTENT_REG || ed->disk_bytenr != se->data.disk_bytenr || ed->disk_num_bytes != se->data.disk_num_bytes ||
        tp.item->key.offset - ed->offset != start || ed->offset > se->data.offset ||
        ed->offset + ed->num_bytes < se->data.offset + se->data.num_bytes)
        return false;

    pos = context->datalen;

    send_command(context, BTRFS_SEND_C_CLONE);

    send_add_tlv(context, BTRFS_SEND_A_FILE_OFFSET, &se->offset, sizeof(uint64_t));
    send_add_tlv(context, BTRFS_SEND_A_CLONE_LEN, &clone_len, sizeof(uint64_t));
    send_add_tlv(context, BTRFS_SEND_A_PATH, context->lastinode.path, context->lastinode.path ? (uint16_t)strlen(context->lastinode.path) : 0);
    send_add_tlv(context, BTRFS_SEND_A_CLONE_UUID, r->root_item.rtransid == 0 ? &r->root_item.uuid : &r->root_item.received_uuid, BTRFS_UUID_SIZE);
    send_add_tlv(context, BTRFS_SEND_A_CLONE_CTRANSID, &r->root_item.ctransid, sizeof(uint64_t));

    if (!send_add_tlv_clone_path(context, r, inode)) {
        context->datalen = pos;
        return false;
    }

    send_add_tlv(context, BTRFS_SEND_A_CLONE_OFFSET, &clone_offset, sizeof(uint64_t));

    send_command_finish(context, pos);

    return true;
}

// Tries the subvolumes that the receiver has. The extents of a snapshot often only have references from the
// subvolume that it was made of, or the other way round. So if we don't have the one that the reference names,
// look at the same place in the others.
static bool try_clone_edr(send_context* context, send_ext* se, struct btrfs_extent_data_ref* edr) {
    ULONG i;

    if (context->parent && try_clone_from(context, se, context->parent, edr->objectid, edr->offset))
        return true;

    for (i = 0; i < context->num_clones; i++) {
        if (context->clones[i] != context->root && try_clone_from(context, se, context->clones[i], edr->objectid, edr->offset))
            return true;
    }

    return false;
}

static bool try_clone(send_context* context, send_ext* se) {
    NTSTATUS Status;
    struct btrfs_key searchkey;
    traverse_ptr tp;
    struct btrfs_extent_item* ei;
    uint64_t rc = 0;
    unsigned int tries = 0;

    searchkey.objectid = se->data.disk_bytenr;
    searchkey.type = BTRFS_EXTENT_ITEM_KEY;
    searchkey.offset = se->data.disk_num_bytes;

    Status = find_item(context->Vcb, context->Vcb->extent_root, &tp, &searchkey, false, NULL);
    if (!NT_SUCCESS(Status)) {
        ERR("find_item returned %08lx\n", Status);
        return false;
    }

    if (keycmp(tp.item->key, searchkey)) {
        ERR("(%I64x,%x,%I64x) not found\n", searchkey.objectid, searchkey.type, searchkey.offset);
        return false;
    }

    if (tp.item->size < sizeof(struct btrfs_extent_item)) {
        ERR("(%I64x,%x,%I64x) was %u bytes, expected at least %Iu\n", tp.item->key.objectid, tp.item->key.type, tp.item->key.offset, tp.item->size, sizeof(struct btrfs_extent_item));
        return false;
    }

    ei = (struct btrfs_extent_item*)tp.item->data;

    if (tp.item->size > sizeof(struct btrfs_extent_item)) {
        uint32_t len = tp.item->size - sizeof(struct btrfs_extent_item);
        uint8_t* ptr = (uint8_t*)&ei[1];

        while (len > 0) {
            struct btrfs_extent_inline_ref* eir = (struct btrfs_extent_inline_ref*)ptr;

            if (len < sizeof(struct btrfs_extent_inline_ref)) {
                ERR("%I64x,%x,%I64x was truncated\n", tp.item->key.objectid,
                    tp.item->key.type, tp.item->key.offset);

                return false;
            }

            ptr += sizeof(struct btrfs_extent_inline_ref);
            len -= sizeof(struct btrfs_extent_inline_ref);

            switch (eir->type) {
                case BTRFS_EXTENT_DATA_REF_KEY: {
                    struct btrfs_extent_data_ref* edr = (struct btrfs_extent_data_ref*)(ptr - sizeof(uint64_t));

                    if (len < sizeof(struct btrfs_extent_data_ref) - sizeof(uint64_t)) {
                        ERR("%I64x,%x,%I64x was truncated\n", tp.item->key.objectid,
                            tp.item->key.type, tp.item->key.offset);

                        return false;
                    }

                    ptr += sizeof(struct btrfs_extent_data_ref) - sizeof(uint64_t);
                    len -= sizeof(struct btrfs_extent_data_ref) - sizeof(uint64_t);

                    rc += edr->count;

                    if (try_clone_edr(context, se, edr))
                        return true;

                    break;
                }

                case BTRFS_SHARED_DATA_REF_KEY: {
                    struct btrfs_shared_data_ref* sdr = (struct btrfs_shared_data_ref*)ptr;

                    if (len < sizeof(struct btrfs_shared_data_ref)) {
                        ERR("%I64x,%x,%I64x was truncated\n", tp.item->key.objectid,
                            tp.item->key.type, tp.item->key.offset);

                        return false;
                    }

                    ptr += sizeof(struct btrfs_shared_data_ref);
                    len -= sizeof(struct btrfs_shared_data_ref);

                    rc += sdr->count;

                    break;
                }

                default:
                    ERR("%I64x,%x,%I64x: unexpected type %x\n",
                        tp.item->key.objectid, tp.item->key.type,
                        tp.item->key.offset, eir->type);

                    return false;
            }
        }
    }

    if (rc >= ei->refs)
        return false;

    searchkey.type = BTRFS_EXTENT_DATA_REF_KEY;
    searchkey.offset = 0;

    Status = find_item(context->Vcb, context->Vcb->extent_root, &tp, &searchkey, false, NULL);
    if (!NT_SUCCESS(Status)) {
        ERR("find_item returned %08lx\n", Status);
        return false;
    }

    while (true) {
        traverse_ptr next_tp;

        if (tp.item->key.objectid == searchkey.objectid && tp.item->key.type == searchkey.type) {
            if (tp.item->size < sizeof(struct btrfs_extent_data_ref))
                ERR("(%I64x,%x,%I64x) has size %u, not %Iu as expected\n", tp.item->key.objectid, tp.item->key.type, tp.item->key.offset, tp.item->size, sizeof(struct btrfs_extent_data_ref));
            else {
                if (try_clone_edr(context, se, (struct btrfs_extent_data_ref*)tp.item->data))
                    return true;

                // deduplicated data can have any number of these
                tries++;
                if (tries == MAX_CLONE_TRIES)
                    return false;
            }
        } else if (tp.item->key.objectid > searchkey.objectid || (tp.item->key.objectid == searchkey.objectid && tp.item->key.type > searchkey.type))
            break;

        if (find_next_item(context->Vcb, &tp, &next_tp, false, NULL))
            tp = next_tp;
        else
            break;
    }

    return false;
}

static NTSTATUS flush_extents(send_context* context) {
    NTSTATUS Status;

    if ((IsListEmpty(&context->lastinode.exts) && IsListEmpty(&context->lastinode.oldexts)) || context->lastinode.size == 0)
        return STATUS_SUCCESS;

    if (context->parent) {
        Status = add_ext_holes(context->Vcb, &context->lastinode.exts, context->lastinode.size);
        if (!NT_SUCCESS(Status)) {
            ERR("add_ext_holes returned %08lx\n", Status);
            return Status;
        }

        Status = add_ext_holes(context->Vcb, &context->lastinode.oldexts, context->lastinode.size);
        if (!NT_SUCCESS(Status)) {
            ERR("add_ext_holes returned %08lx\n", Status);
            return Status;
        }

        Status = sync_ext_cutoff_points(context);
        if (!NT_SUCCESS(Status)) {
            ERR("sync_ext_cutoff_points returned %08lx\n", Status);
            return Status;
        }
    }

    while (!IsListEmpty(&context->lastinode.exts)) {
        send_ext *se, *se2;
        ULONG pos;

        if (context->datalen > SEND_BUFFER_LENGTH) {
            Status = wait_for_flush(context);
            if (!NT_SUCCESS(Status)) {
                ERR("wait_for_flush returned %08lx\n", Status);
                return Status;
            }

            if (context->send->cancelling)
                return STATUS_SUCCESS;
        }

        se = CONTAINING_RECORD(RemoveHeadList(&context->lastinode.exts), send_ext, list_entry);

        if (IsListEmpty(&context->lastinode.oldexts))
            se2 = NULL;
        else
            se2 = CONTAINING_RECORD(RemoveHeadList(&context->lastinode.oldexts), send_ext, list_entry);

        if (se2) {
            if (se->data.type == BTRFS_FILE_EXTENT_INLINE && se2->data.type == BTRFS_FILE_EXTENT_INLINE &&
                RtlCompareMemory(&se->data.disk_bytenr, &se2->data.disk_bytenr, (ULONG)se->data.ram_bytes) == (ULONG)se->data.ram_bytes) {
                ExFreePool(se);
                ExFreePool(se2);
                continue;
            }

            if (se->data.type == BTRFS_FILE_EXTENT_REG && se2->data.type == BTRFS_FILE_EXTENT_REG) {
                if (RtlCompareMemory(&se->data.disk_bytenr, &se2->data.disk_bytenr, sizeof(struct btrfs_file_extent_item) - offsetof(struct btrfs_file_extent_item, disk_bytenr)) == sizeof(struct btrfs_file_extent_item) - offsetof(struct btrfs_file_extent_item, disk_bytenr)) {
                    ExFreePool(se);
                    ExFreePool(se2);
                    continue;
                }
            }
        }

        if (se->data.type == BTRFS_FILE_EXTENT_INLINE) {
            pos = context->datalen;

            send_command(context, BTRFS_SEND_C_WRITE);

            send_add_tlv(context, BTRFS_SEND_A_PATH, context->lastinode.path, context->lastinode.path ? (uint16_t)strlen(context->lastinode.path) : 0);
            send_add_tlv(context, BTRFS_SEND_A_FILE_OFFSET, &se->offset, sizeof(uint64_t));

            send_add_tlv(context, BTRFS_SEND_A_DATA, (uint8_t*)&se->data.disk_bytenr, (uint16_t)se->data.ram_bytes);

            send_command_finish(context, pos);

            ExFreePool(se);
            if (se2) ExFreePool(se2);
            continue;
        }

        if (se->data.disk_num_bytes != 0 && (context->parent || context->num_clones > 0)) {
            if (try_clone(context, se)) {
                ExFreePool(se);
                if (se2) ExFreePool(se2);
                continue;
            }
        }

        if (se->data.disk_num_bytes == 0) { // write sparse
            uint64_t off, offset;
            uint8_t* zeros;

            for (off = se->data.offset; off < se->data.offset + se->data.num_bytes; off += MAX_SEND_WRITE) {
                uint16_t length = (uint16_t)min(min(se->data.offset + se->data.num_bytes - off, MAX_SEND_WRITE), context->lastinode.size - (se->offset + off - se->data.offset));

                if (context->datalen > SEND_BUFFER_LENGTH) {
                    Status = wait_for_flush(context);
                    if (!NT_SUCCESS(Status)) {
                        ERR("wait_for_flush returned %08lx\n", Status);
                        ExFreePool(se);
                        if (se2) ExFreePool(se2);
                        return Status;
                    }

                    if (context->send->cancelling) {
                        ExFreePool(se);
                        if (se2) ExFreePool(se2);
                        return STATUS_SUCCESS;
                    }
                }

                pos = context->datalen;

                send_command(context, BTRFS_SEND_C_WRITE);

                send_add_tlv(context, BTRFS_SEND_A_PATH, context->lastinode.path, context->lastinode.path ? (uint16_t)strlen(context->lastinode.path) : 0);

                offset = se->offset + off - se->data.offset;
                send_add_tlv(context, BTRFS_SEND_A_FILE_OFFSET, &offset, sizeof(uint64_t));

                zeros = send_add_tlv(context, BTRFS_SEND_A_DATA, NULL, length);
                if (zeros)
                    RtlZeroMemory(zeros, length);

                send_command_finish(context, pos);
            }
        } else if (se->data.compression == BTRFS_COMPRESS_NONE) {
            uint64_t off, offset;
            uint8_t* buf;

            buf = ExAllocatePoolWithTag(NonPagedPool, MAX_SEND_WRITE + (2 * context->Vcb->superblock.sectorsize), ALLOC_TAG);
            if (!buf) {
                ERR("out of memory\n");
                ExFreePool(se);
                if (se2) ExFreePool(se2);
                return STATUS_INSUFFICIENT_RESOURCES;
            }

            for (off = se->data.offset; off < se->data.offset + se->data.num_bytes; off += MAX_SEND_WRITE) {
                uint16_t length = (uint16_t)min(se->data.offset + se->data.num_bytes - off, MAX_SEND_WRITE);
                ULONG skip_start;
                uint64_t addr = se->data.disk_bytenr + off;
                void* csum;

                if (context->datalen > SEND_BUFFER_LENGTH) {
                    Status = wait_for_flush(context);
                    if (!NT_SUCCESS(Status)) {
                        ERR("wait_for_flush returned %08lx\n", Status);
                        ExFreePool(buf);
                        ExFreePool(se);
                        if (se2) ExFreePool(se2);
                        return Status;
                    }

                    if (context->send->cancelling) {
                        ExFreePool(buf);
                        ExFreePool(se);
                        if (se2) ExFreePool(se2);
                        return STATUS_SUCCESS;
                    }
                }

                skip_start = addr & (context->Vcb->superblock.sectorsize - 1);
                addr -= skip_start;

                if (context->lastinode.flags & BTRFS_INODE_NODATASUM)
                    csum = NULL;
                else {
                    uint32_t len;

                    len = (uint32_t)sector_align(length + skip_start, context->Vcb->superblock.sectorsize) >> context->Vcb->sector_shift;

                    csum = ExAllocatePoolWithTag(PagedPool, len * context->Vcb->csum_size, ALLOC_TAG);
                    if (!csum) {
                        ERR("out of memory\n");
                        ExFreePool(buf);
                        ExFreePool(se);
                        if (se2) ExFreePool(se2);
                        return STATUS_INSUFFICIENT_RESOURCES;
                    }

                    Status = load_csum(context->Vcb, csum, addr, len, NULL);
                    if (!NT_SUCCESS(Status)) {
                        ERR("load_csum returned %08lx\n", Status);
                        ExFreePool(csum);
                        ExFreePool(buf);
                        ExFreePool(se);
                        if (se2) ExFreePool(se2);
                        return Status;
                    }
                }

                Status = read_data(context->Vcb, addr, (uint32_t)sector_align(length + skip_start, context->Vcb->superblock.sectorsize),
                                   csum, false, buf, NULL, NULL, NULL, 0, false, NormalPagePriority);
                if (!NT_SUCCESS(Status)) {
                    ERR("read_data returned %08lx\n", Status);
                    ExFreePool(buf);
                    ExFreePool(se);
                    if (se2) ExFreePool(se2);
                    if (csum) ExFreePool(csum);
                    return Status;
                }

                if (csum)
                    ExFreePool(csum);

                pos = context->datalen;

                send_command(context, BTRFS_SEND_C_WRITE);

                send_add_tlv(context, BTRFS_SEND_A_PATH, context->lastinode.path, context->lastinode.path ? (uint16_t)strlen(context->lastinode.path) : 0);

                offset = se->offset + off - se->data.offset;
                send_add_tlv(context, BTRFS_SEND_A_FILE_OFFSET, &offset, sizeof(uint64_t));

                length = (uint16_t)min(context->lastinode.size - offset, length);
                send_add_tlv(context, BTRFS_SEND_A_DATA, buf + skip_start, length);

                send_command_finish(context, pos);
            }

            ExFreePool(buf);
        } else {
            uint8_t *buf, *compbuf;
            uint64_t off;
            void* csum;

            buf = ExAllocatePoolWithTag(PagedPool, (ULONG)se->data.ram_bytes, ALLOC_TAG);
            if (!buf) {
                ERR("out of memory\n");
                ExFreePool(se);
                if (se2) ExFreePool(se2);
                return STATUS_INSUFFICIENT_RESOURCES;
            }

            compbuf = ExAllocatePoolWithTag(PagedPool, (ULONG)se->data.disk_num_bytes, ALLOC_TAG);
            if (!compbuf) {
                ERR("out of memory\n");
                ExFreePool(buf);
                ExFreePool(se);
                if (se2) ExFreePool(se2);
                return STATUS_INSUFFICIENT_RESOURCES;
            }

            if (context->lastinode.flags & BTRFS_INODE_NODATASUM)
                csum = NULL;
            else {
                uint32_t len;

                len = (uint32_t)(se->data.disk_num_bytes >> context->Vcb->sector_shift);

                csum = ExAllocatePoolWithTag(PagedPool, len * context->Vcb->csum_size, ALLOC_TAG);
                if (!csum) {
                    ERR("out of memory\n");
                    ExFreePool(compbuf);
                    ExFreePool(buf);
                    ExFreePool(se);
                    if (se2) ExFreePool(se2);
                    return STATUS_INSUFFICIENT_RESOURCES;
                }

                Status = load_csum(context->Vcb, csum, se->data.disk_bytenr, len, NULL);
                if (!NT_SUCCESS(Status)) {
                    ERR("load_csum returned %08lx\n", Status);
                    ExFreePool(csum);
                    ExFreePool(compbuf);
                    ExFreePool(buf);
                    ExFreePool(se);
                    if (se2) ExFreePool(se2);
                    return Status;
                }
            }

            Status = read_data(context->Vcb, se->data.disk_bytenr, (uint32_t)se->data.disk_num_bytes, csum, false, compbuf, NULL, NULL, NULL, 0, false, NormalPagePriority);
            if (!NT_SUCCESS(Status)) {
                ERR("read_data returned %08lx\n", Status);
                ExFreePool(compbuf);
                ExFreePool(buf);
                ExFreePool(se);
                if (se2) ExFreePool(se2);
                if (csum) ExFreePool(csum);
                return Status;
            }

            if (csum)
                ExFreePool(csum);

            if (se->data.compression == BTRFS_COMPRESS_ZLIB) {
                Status = zlib_decompress(compbuf, (uint32_t)se->data.disk_num_bytes, buf, (uint32_t)se->data.ram_bytes);
                if (!NT_SUCCESS(Status)) {
                    ERR("zlib_decompress returned %08lx\n", Status);
                    ExFreePool(compbuf);
                    ExFreePool(buf);
                    ExFreePool(se);
                    if (se2) ExFreePool(se2);
                    return Status;
                }
            } else if (se->data.compression == BTRFS_COMPRESS_LZO) {
                Status = lzo_decompress(&compbuf[sizeof(uint32_t)], (uint32_t)(se->data.disk_num_bytes - sizeof(uint32_t)), buf, (uint32_t)se->data.ram_bytes, sizeof(uint32_t));
                if (!NT_SUCCESS(Status)) {
                    ERR("lzo_decompress returned %08lx\n", Status);
                    ExFreePool(compbuf);
                    ExFreePool(buf);
                    ExFreePool(se);
                    if (se2) ExFreePool(se2);
                    return Status;
                }
            } else if (se->data.compression == BTRFS_COMPRESS_ZSTD) {
                Status = zstd_decompress(compbuf, (uint32_t)se->data.disk_num_bytes, buf, (uint32_t)se->data.ram_bytes);
                if (!NT_SUCCESS(Status)) {
                    ERR("zstd_decompress returned %08lx\n", Status);
                    ExFreePool(compbuf);
                    ExFreePool(buf);
                    ExFreePool(se);
                    if (se2) ExFreePool(se2);
                    return Status;
                }
            }

            ExFreePool(compbuf);

            for (off = se->data.offset; off < se->data.offset + se->data.num_bytes; off += MAX_SEND_WRITE) {
                uint16_t length = (uint16_t)min(se->data.offset + se->data.num_bytes - off, MAX_SEND_WRITE);
                uint64_t offset;

                if (context->datalen > SEND_BUFFER_LENGTH) {
                    Status = wait_for_flush(context);
                    if (!NT_SUCCESS(Status)) {
                        ERR("wait_for_flush returned %08lx\n", Status);
                        ExFreePool(buf);
                        ExFreePool(se);
                        if (se2) ExFreePool(se2);
                        return Status;
                    }

                    if (context->send->cancelling) {
                        ExFreePool(buf);
                        ExFreePool(se);
                        if (se2) ExFreePool(se2);
                        return STATUS_SUCCESS;
                    }
                }

                pos = context->datalen;

                send_command(context, BTRFS_SEND_C_WRITE);

                send_add_tlv(context, BTRFS_SEND_A_PATH, context->lastinode.path, context->lastinode.path ? (uint16_t)strlen(context->lastinode.path) : 0);

                offset = se->offset + off - se->data.offset;
                send_add_tlv(context, BTRFS_SEND_A_FILE_OFFSET, &offset, sizeof(uint64_t));

                length = (uint16_t)min(context->lastinode.size - offset, length);
                send_add_tlv(context, BTRFS_SEND_A_DATA, &buf[off], length);

                send_command_finish(context, pos);
            }

            ExFreePool(buf);
        }

        ExFreePool(se);
        if (se2) ExFreePool(se2);
    }

    return STATUS_SUCCESS;
}

static NTSTATUS finish_inode(send_context* context) {
    LIST_ENTRY* le;

    NTSTATUS Status = find_current_path(context);

    if (!NT_SUCCESS(Status)) {
        ERR("find_current_path returned %08lx\n", Status);
        return Status;
    }

    if (context->send->cancelling)
        return STATUS_SUCCESS;

    if (!context->lastinode.deleting) {
        bool chown;

        if (context->lastinode.file) {
            Status = flush_extents(context);
            if (!NT_SUCCESS(Status)) {
                ERR("flush_extents returned %08lx\n", Status);
                return Status;
            }

            if (context->send->cancelling)
                return STATUS_SUCCESS;

            send_truncate_command(context, context->lastinode.path, context->lastinode.size);
        }

        chown = context->lastinode.new || context->lastinode.uid != context->lastinode.olduid || context->lastinode.gid != context->lastinode.oldgid;

        if (chown)
            send_chown_command(context, context->lastinode.path, context->lastinode.uid, context->lastinode.gid);

        // Don't do this for symlinks, as chmod on the receiving side would follow the link.
        if ((context->lastinode.mode & __S_IFLNK) != __S_IFLNK &&
            (context->lastinode.new || context->lastinode.mode != context->lastinode.oldmode || (chown && context->lastinode.mode & 06000))) // Linux clears these when changing the owner
            send_chmod_command(context, context->lastinode.path, context->lastinode.mode);

        send_utimes_command(context, context->lastinode.path, &context->lastinode.atime, &context->lastinode.mtime, &context->lastinode.ctime);
    }

    while (!IsListEmpty(&context->lastinode.exts)) {
        ExFreePool(CONTAINING_RECORD(RemoveHeadList(&context->lastinode.exts), send_ext, list_entry));
    }

    while (!IsListEmpty(&context->lastinode.oldexts)) {
        ExFreePool(CONTAINING_RECORD(RemoveHeadList(&context->lastinode.oldexts), send_ext, list_entry));
    }

    if (context->parent) {
        le = context->pending_rmdirs.Flink;

        while (le != &context->pending_rmdirs) {
            pending_rmdir* pr = CONTAINING_RECORD(le, pending_rmdir, list_entry);

            if (pr->last_child_inode <= context->lastinode.inode) {
                // a file can have had names in any number of directories
                if (context->datalen > SEND_BUFFER_LENGTH) {
                    Status = wait_for_flush(context);
                    if (!NT_SUCCESS(Status)) {
                        ERR("wait_for_flush returned %08lx\n", Status);
                        return Status;
                    }

                    if (context->send->cancelling)
                        return STATUS_SUCCESS;
                }

                le = le->Flink;

                send_rmdir_command(context, pr->sd->namelen, pr->sd->name);

                remove_send_dir(context, pr->sd);

                RemoveEntryList(&pr->list_entry);
                ExFreePool(pr);
            } else
                break;
        }
    }

    Status = check_overflow(context);
    if (!NT_SUCCESS(Status))
        return Status;

    context->lastinode.inode = 0;
    context->lastinode.o = NULL;

    if (context->lastinode.path) {
        ExFreePool(context->lastinode.path);
        context->lastinode.path = NULL;
    }

    return STATUS_SUCCESS;
}

// Inline data gets decompressed here, as we might have to split it later on.
static NTSTATUS add_inline_ext(LIST_ENTRY* exts, traverse_ptr* tp) {
    NTSTATUS Status;
    struct btrfs_file_extent_item* ed = (struct btrfs_file_extent_item*)tp->item->data;
    uint8_t* data = (uint8_t*)&ed->disk_bytenr;
    uint32_t inlen = tp->item->size - (uint32_t)offsetof(struct btrfs_file_extent_item, disk_bytenr), outlen;
    send_ext* se;

    if (ed->ram_bytes > MAX_SEND_WRITE || (ed->compression == BTRFS_COMPRESS_LZO && inlen < sizeof(uint32_t))) {
        ERR("(%I64x,%x,%I64x) has %u bytes of inline data, expected %I64u\n", tp->item->key.objectid, tp->item->key.type, tp->item->key.offset, inlen, ed->ram_bytes);
        return STATUS_INTERNAL_ERROR;
    }

    outlen = (uint32_t)ed->ram_bytes;

    se = ExAllocatePoolWithTag(PagedPool, max(sizeof(send_ext), offsetof(send_ext, data.disk_bytenr) + outlen), ALLOC_TAG);
    if (!se) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    se->offset = tp->item->key.offset;
    se->datalen = (ULONG)offsetof(struct btrfs_file_extent_item, disk_bytenr) + outlen;
    RtlCopyMemory(&se->data, ed, offsetof(struct btrfs_file_extent_item, disk_bytenr));
    se->data.compression = BTRFS_COMPRESS_NONE;

    if (ed->compression != BTRFS_COMPRESS_NONE)
        RtlZeroMemory(&se->data.disk_bytenr, outlen);

    switch (ed->compression) {
        case BTRFS_COMPRESS_ZLIB:
            Status = zlib_decompress(data, inlen, (uint8_t*)&se->data.disk_bytenr, outlen);
            break;

        case BTRFS_COMPRESS_LZO:
            Status = lzo_decompress(data + sizeof(uint32_t), inlen - sizeof(uint32_t), (uint8_t*)&se->data.disk_bytenr, outlen, sizeof(uint32_t));
            break;

        case BTRFS_COMPRESS_ZSTD:
            Status = zstd_decompress(data, inlen, (uint8_t*)&se->data.disk_bytenr, outlen);
            break;

        default:
            RtlCopyMemory(&se->data.disk_bytenr, data, outlen);
            Status = STATUS_SUCCESS;
    }

    if (!NT_SUCCESS(Status)) {
        ERR("decompressing (%I64x,%x,%I64x) returned %08lx\n", tp->item->key.objectid, tp->item->key.type, tp->item->key.offset, Status);
        ExFreePool(se);
        return Status;
    }

    InsertTailList(exts, &se->list_entry);

    return STATUS_SUCCESS;
}

static NTSTATUS add_ext(device_extension* Vcb, LIST_ENTRY* exts, traverse_ptr* tp) {
    NTSTATUS Status;
    struct btrfs_file_extent_item* ed = (struct btrfs_file_extent_item*)tp->item->data;
    send_ext* se;
    uint64_t end = 0;

    if (!IsListEmpty(exts)) {
        send_ext* last = CONTAINING_RECORD(exts->Blink, send_ext, list_entry);

        end = last->offset + (last->data.type == BTRFS_FILE_EXTENT_INLINE ? last->data.ram_bytes : last->data.num_bytes);
    }

    Status = check_extent(Vcb, tp->item, end);
    if (!NT_SUCCESS(Status))
        return Status;

    if (ed->encryption != 0) {
        ERR("unknown encryption type %u\n", ed->encryption);
        return STATUS_INTERNAL_ERROR;
    }

    if (ed->other_encoding != 0) {
        ERR("unknown encoding type %u\n", ed->other_encoding);
        return STATUS_INTERNAL_ERROR;
    }

    if (ed->compression != BTRFS_COMPRESS_NONE && ed->compression != BTRFS_COMPRESS_ZLIB &&
        ed->compression != BTRFS_COMPRESS_LZO && ed->compression != BTRFS_COMPRESS_ZSTD) {
        ERR("unknown compression type %u\n", ed->compression);
        return STATUS_INTERNAL_ERROR;
    }

    if (ed->ram_bytes == 0)
        return STATUS_SUCCESS;

    if (ed->type == BTRFS_FILE_EXTENT_INLINE)
        return add_inline_ext(exts, tp);

    if (ed->type != BTRFS_FILE_EXTENT_REG)
        return STATUS_SUCCESS;

    if (ed->disk_num_bytes == 0) // hole
        return STATUS_SUCCESS;

    se = ExAllocatePoolWithTag(PagedPool, sizeof(send_ext), ALLOC_TAG);
    if (!se) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    se->offset = tp->item->key.offset;
    se->datalen = sizeof(struct btrfs_file_extent_item);
    RtlCopyMemory(&se->data, ed, sizeof(struct btrfs_file_extent_item));
    InsertTailList(exts, &se->list_entry);

    return STATUS_SUCCESS;
}

static NTSTATUS send_extent_data(send_context* context, traverse_ptr* tp, traverse_ptr* tp2) {
    NTSTATUS Status;

    if ((tp ? tp : tp2)->item->key.objectid != context->lastinode.inode) // its inode is the same in both subvolumes
        return STATUS_SUCCESS;

    if (tp && tp2 && tp->item->size == tp2->item->size && RtlCompareMemory(tp->item->data, tp2->item->data, tp->item->size) == tp->item->size)
        return STATUS_SUCCESS;

    Status = find_current_path(context);
    if (!NT_SUCCESS(Status)) {
        ERR("find_current_path returned %08lx\n", Status);
        return Status;
    }

    if (context->send->cancelling)
        return STATUS_SUCCESS;

    if ((context->lastinode.mode & __S_IFLNK) == __S_IFLNK)
        return STATUS_SUCCESS;

    if (tp) {
        Status = add_ext(context->Vcb, &context->lastinode.exts, tp);
        if (!NT_SUCCESS(Status)) {
            ERR("add_ext returned %08lx\n", Status);
            return Status;
        }
    }

    if (tp2) {
        Status = add_ext(context->Vcb, &context->lastinode.oldexts, tp2);
        if (!NT_SUCCESS(Status)) {
            ERR("add_ext returned %08lx\n", Status);
            return Status;
        }
    }

    return STATUS_SUCCESS;
}

typedef struct {
    uint16_t namelen;
    char* name;
    uint16_t value1len;
    char* value1;
    uint16_t value2len;
    char* value2;
    LIST_ENTRY list_entry;
} xattr_cmp;

static NTSTATUS send_xattr(send_context* context, traverse_ptr* tp, traverse_ptr* tp2) {
    NTSTATUS Status;

    if ((tp ? tp : tp2)->item->key.objectid != context->lastinode.inode) // its inode is the same in both subvolumes
        return STATUS_SUCCESS;

    if (tp && tp2 && tp->item->size == tp2->item->size && RtlCompareMemory(tp->item->data, tp2->item->data, tp->item->size) == tp->item->size)
        return STATUS_SUCCESS;

    Status = find_current_path(context);
    if (!NT_SUCCESS(Status)) {
        ERR("find_current_path returned %08lx\n", Status);
        return Status;
    }

    if (context->send->cancelling)
        return STATUS_SUCCESS;

    if (tp && tp->item->size < sizeof(struct btrfs_dir_item)) {
        ERR("(%I64x,%x,%I64x) was %u bytes, expected at least %Iu\n", tp->item->key.objectid, tp->item->key.type, tp->item->key.offset,
            tp->item->size, sizeof(struct btrfs_dir_item));
        return STATUS_INTERNAL_ERROR;
    }

    if (tp2 && tp2->item->size < sizeof(struct btrfs_dir_item)) {
        ERR("(%I64x,%x,%I64x) was %u bytes, expected at least %Iu\n", tp2->item->key.objectid, tp2->item->key.type, tp2->item->key.offset,
            tp2->item->size, sizeof(struct btrfs_dir_item));
        return STATUS_INTERNAL_ERROR;
    }

    if (tp && !tp2) {
        ULONG len;
        struct btrfs_dir_item* di;

        len = tp->item->size;
        di = (struct btrfs_dir_item*)tp->item->data;

        do {
            ULONG pos;

            if (len < sizeof(struct btrfs_dir_item) || len < sizeof(struct btrfs_dir_item) + di->data_len + di->name_len) {
                ERR("(%I64x,%x,%I64x) was truncated\n", tp->item->key.objectid, tp->item->key.type, tp->item->key.offset);
                return STATUS_INTERNAL_ERROR;
            }

            pos = context->datalen;
            send_command(context, BTRFS_SEND_C_SET_XATTR);
            send_add_tlv(context, BTRFS_SEND_A_PATH, context->lastinode.path, context->lastinode.path ? (uint16_t)strlen(context->lastinode.path) : 0);
            send_add_tlv(context, BTRFS_SEND_A_XATTR_NAME, &di[1], di->name_len);
            send_add_tlv(context, BTRFS_SEND_A_XATTR_DATA, (uint8_t*)&di[1] + di->name_len, di->data_len);
            send_command_finish(context, pos);

            len -= (ULONG)sizeof(struct btrfs_dir_item) + di->data_len + di->name_len;
            di = (struct btrfs_dir_item*)((uint8_t*)&di[1] + di->data_len + di->name_len);
        } while (len > 0);
    } else if (!tp && tp2) {
        ULONG len;
        struct btrfs_dir_item* di;

        len = tp2->item->size;
        di = (struct btrfs_dir_item*)tp2->item->data;

        do {
            ULONG pos;

            if (len < sizeof(struct btrfs_dir_item) || len < sizeof(struct btrfs_dir_item) + di->data_len + di->name_len) {
                ERR("(%I64x,%x,%I64x) was truncated\n", tp2->item->key.objectid, tp2->item->key.type, tp2->item->key.offset);
                return STATUS_INTERNAL_ERROR;
            }

            pos = context->datalen;
            send_command(context, BTRFS_SEND_C_REMOVE_XATTR);
            send_add_tlv(context, BTRFS_SEND_A_PATH, context->lastinode.path, context->lastinode.path ? (uint16_t)strlen(context->lastinode.path) : 0);
            send_add_tlv(context, BTRFS_SEND_A_XATTR_NAME, &di[1], di->name_len);
            send_command_finish(context, pos);

            len -= (ULONG)sizeof(struct btrfs_dir_item) + di->data_len + di->name_len;
            di = (struct btrfs_dir_item*)((uint8_t*)&di[1] + di->data_len + di->name_len);
        } while (len > 0);
    } else {
        ULONG len;
        struct btrfs_dir_item* di;
        LIST_ENTRY xattrs;

        InitializeListHead(&xattrs);

        len = tp->item->size;
        di = (struct btrfs_dir_item*)tp->item->data;

        do {
            xattr_cmp* xa;

            if (len < sizeof(struct btrfs_dir_item) || len < sizeof(struct btrfs_dir_item) + di->data_len + di->name_len) {
                ERR("(%I64x,%x,%I64x) was truncated\n", tp->item->key.objectid, tp->item->key.type, tp->item->key.offset);

                while (!IsListEmpty(&xattrs)) {
                    ExFreePool(CONTAINING_RECORD(RemoveHeadList(&xattrs), xattr_cmp, list_entry));
                }

                return STATUS_INTERNAL_ERROR;
            }

            xa = ExAllocatePoolWithTag(PagedPool, sizeof(xattr_cmp), ALLOC_TAG);
            if (!xa) {
                ERR("out of memory\n");

                while (!IsListEmpty(&xattrs)) {
                    ExFreePool(CONTAINING_RECORD(RemoveHeadList(&xattrs), xattr_cmp, list_entry));
                }

                return STATUS_INSUFFICIENT_RESOURCES;
            }

            xa->namelen = di->name_len;
            xa->name = (char*)&di[1];
            xa->value1len = di->data_len;
            xa->value1 = (char*)&di[1] + di->name_len;
            xa->value2len = 0;
            xa->value2 = NULL;

            InsertTailList(&xattrs, &xa->list_entry);

            len -= (ULONG)sizeof(struct btrfs_dir_item) + di->data_len + di->name_len;
            di = (struct btrfs_dir_item*)((uint8_t*)&di[1] + di->data_len + di->name_len);
        } while (len > 0);

        len = tp2->item->size;
        di = (struct btrfs_dir_item*)tp2->item->data;

        do {
            xattr_cmp* xa;
            LIST_ENTRY* le;
            bool found = false;

            if (len < sizeof(struct btrfs_dir_item) || len < sizeof(struct btrfs_dir_item) + di->data_len + di->name_len) {
                ERR("(%I64x,%x,%I64x) was truncated\n", tp2->item->key.objectid, tp2->item->key.type, tp2->item->key.offset);

                while (!IsListEmpty(&xattrs)) {
                    ExFreePool(CONTAINING_RECORD(RemoveHeadList(&xattrs), xattr_cmp, list_entry));
                }

                return STATUS_INTERNAL_ERROR;
            }

            le = xattrs.Flink;
            while (le != &xattrs) {
                xa = CONTAINING_RECORD(le, xattr_cmp, list_entry);

                if (xa->namelen == di->name_len && RtlCompareMemory(xa->name, &di[1], di->name_len) == di->name_len) {
                    xa->value2len = di->data_len;
                    xa->value2 = (char*)&di[1] + di->name_len;
                    found = true;
                    break;
                }

                le = le->Flink;
            }

            if (!found) {
                xa = ExAllocatePoolWithTag(PagedPool, sizeof(xattr_cmp), ALLOC_TAG);
                if (!xa) {
                    ERR("out of memory\n");

                    while (!IsListEmpty(&xattrs)) {
                        ExFreePool(CONTAINING_RECORD(RemoveHeadList(&xattrs), xattr_cmp, list_entry));
                    }

                    return STATUS_INSUFFICIENT_RESOURCES;
                }

                xa->namelen = di->name_len;
                xa->name = (char*)&di[1];
                xa->value1len = 0;
                xa->value1 = NULL;
                xa->value2len = di->data_len;
                xa->value2 = (char*)&di[1] + di->name_len;

                InsertTailList(&xattrs, &xa->list_entry);
            }

            len -= (ULONG)sizeof(struct btrfs_dir_item) + di->data_len + di->name_len;
            di = (struct btrfs_dir_item*)((uint8_t*)&di[1] + di->data_len + di->name_len);
        } while (len > 0);

        while (!IsListEmpty(&xattrs)) {
            xattr_cmp* xa = CONTAINING_RECORD(RemoveHeadList(&xattrs), xattr_cmp, list_entry);

            if (xa->value1len != xa->value2len || !xa->value1 || !xa->value2 || RtlCompareMemory(xa->value1, xa->value2, xa->value1len) != xa->value1len) {
                ULONG pos;

                if (!xa->value1) {
                    pos = context->datalen;
                    send_command(context, BTRFS_SEND_C_REMOVE_XATTR);
                    send_add_tlv(context, BTRFS_SEND_A_PATH, context->lastinode.path, context->lastinode.path ? (uint16_t)strlen(context->lastinode.path) : 0);
                    send_add_tlv(context, BTRFS_SEND_A_XATTR_NAME, xa->name, xa->namelen);
                    send_command_finish(context, pos);
                } else {
                    pos = context->datalen;
                    send_command(context, BTRFS_SEND_C_SET_XATTR);
                    send_add_tlv(context, BTRFS_SEND_A_PATH, context->lastinode.path, context->lastinode.path ? (uint16_t)strlen(context->lastinode.path) : 0);
                    send_add_tlv(context, BTRFS_SEND_A_XATTR_NAME, xa->name, xa->namelen);
                    send_add_tlv(context, BTRFS_SEND_A_XATTR_DATA, xa->value1, xa->value1len);
                    send_command_finish(context, pos);
                }
            }

            ExFreePool(xa);
        }
    }

    return STATUS_SUCCESS;
}

// We always need the root directory. If it's the same as in the parent subvolume, the comparison won't come
// across it.
static NTSTATUS load_root_dir(send_context* context) {
    NTSTATUS Status;
    struct btrfs_key searchkey;
    traverse_ptr tp;
    struct btrfs_inode_item* ii;

    searchkey.objectid = BTRFS_FIRST_FREE_OBJECTID;
    searchkey.type = BTRFS_INODE_ITEM_KEY;
    searchkey.offset = 0;

    Status = find_item(context->Vcb, context->root, &tp, &searchkey, false, NULL);
    if (!NT_SUCCESS(Status)) {
        ERR("find_item returned %08lx\n", Status);
        return Status;
    }

    if (keycmp(tp.item->key, searchkey) || tp.item->size < sizeof(struct btrfs_inode_item)) {
        ERR("could not find the root directory of subvol %I64x\n", context->root->id);
        return STATUS_INTERNAL_ERROR;
    }

    Status = find_send_dir(context, BTRFS_FIRST_FREE_OBJECTID, false, &context->root_dir, NULL);
    if (!NT_SUCCESS(Status)) {
        ERR("find_send_dir returned %08lx\n", Status);
        return Status;
    }

    ii = (struct btrfs_inode_item*)tp.item->data;

    context->root_dir->atime = ii->atime;
    context->root_dir->mtime = ii->mtime;
    context->root_dir->ctime = ii->ctime;

    return STATUS_SUCCESS;
}

_Function_class_(KSTART_ROUTINE)
static void __stdcall send_thread(void* ctx) {
    send_context* context = (send_context*)ctx;
    NTSTATUS Status;
    struct btrfs_key searchkey;
    ULONG i;

    ExAcquireResourceExclusiveLite(&context->Vcb->tree_lock, true);

    if (context->Vcb->removing) { // dismounted since send_subvol checked
        ExReleaseResourceLite(&context->Vcb->tree_lock);
        Status = STATUS_VOLUME_DISMOUNTED;
        goto end;
    }

    Status = flush_subvol_fcbs(context->root);

    if (NT_SUCCESS(Status) && context->parent)
        Status = flush_subvol_fcbs(context->parent);

    if (NT_SUCCESS(Status) && context->Vcb->need_write)
        Status = do_write(context->Vcb, NULL);

    free_trees(context->Vcb);

    if (!NT_SUCCESS(Status)) {
        ERR("writing the subvolume returned %08lx\n", Status);
        ExReleaseResourceLite(&context->Vcb->tree_lock);
        goto end;
    }

    ExConvertExclusiveToSharedLite(&context->Vcb->tree_lock);

    Status = load_root_dir(context);
    if (!NT_SUCCESS(Status)) {
        ERR("load_root_dir returned %08lx\n", Status);
        ExReleaseResourceLite(&context->Vcb->tree_lock);
        goto end;
    }

    context->ended1 = false;
    context->ended2 = !context->parent;

    searchkey.objectid = searchkey.offset = 0;
    searchkey.type = 0;

    Status = find_item(context->Vcb, context->root, &context->tp, &searchkey, false, NULL);
    if (!NT_SUCCESS(Status)) {
        ERR("find_item returned %08lx\n", Status);
        ExReleaseResourceLite(&context->Vcb->tree_lock);
        goto end;
    }

    if (context->parent) {
        Status = find_item(context->Vcb, context->parent, &context->tp2, &searchkey, false, NULL);
        if (!NT_SUCCESS(Status)) {
            ERR("find_item returned %08lx\n", Status);
            ExReleaseResourceLite(&context->Vcb->tree_lock);
            goto end;
        }

        do {
            if (context->datalen > SEND_BUFFER_LENGTH) {
                Status = wait_for_flush(context);
                if (!NT_SUCCESS(Status)) {
                    ERR("wait_for_flush returned %08lx\n", Status);
                    ExReleaseResourceLite(&context->Vcb->tree_lock);
                    goto end;
                }

                if (context->send->cancelling) {
                    ExReleaseResourceLite(&context->Vcb->tree_lock);
                    goto end;
                }
            }

            while (!context->ended1 && !context->ended2 && context->tp.tree->header.bytenr == context->tp2.tree->header.bytenr) {
                Status = skip_to_difference(context->Vcb, &context->tp, &context->tp2, &context->ended1, &context->ended2);
                if (!NT_SUCCESS(Status)) {
                    ERR("skip_to_difference returned %08lx\n", Status);
                    ExReleaseResourceLite(&context->Vcb->tree_lock);
                    goto end;
                }
            }

            if (context->ended1 && context->ended2) // the last tree nodes are the same
                break;

            if (!context->ended1 && !context->ended2 && !keycmp(context->tp.item->key, context->tp2.item->key)) {
                bool no_next = false, no_next2 = false;

                TRACE("~ %I64x,%x,%I64x\n", context->tp.item->key.objectid, context->tp.item->key.type, context->tp.item->key.offset);

                if (context->lastinode.inode != 0 && context->tp.item->key.objectid > context->lastinode.inode) {
                    Status = finish_inode(context);
                    if (!NT_SUCCESS(Status)) {
                        ERR("finish_inode returned %08lx\n", Status);
                        ExReleaseResourceLite(&context->Vcb->tree_lock);
                        goto end;
                    }

                    if (context->send->cancelling) {
                        ExReleaseResourceLite(&context->Vcb->tree_lock);
                        goto end;
                    }
                }

                if (context->tp.item->key.type == BTRFS_INODE_ITEM_KEY) {
                    if (context->tp.item->size == context->tp2.item->size && context->tp.item->size > 0 && RtlCompareMemory(context->tp.item->data, context->tp2.item->data, context->tp.item->size) == context->tp.item->size) {
                        uint64_t inode = context->tp.item->key.objectid;

                        while (true) {
                            Status = advance_item(context->Vcb, &context->tp, &context->ended1, NULL);
                            if (!NT_SUCCESS(Status)) {
                                ExReleaseResourceLite(&context->Vcb->tree_lock);
                                goto end;
                            }

                            if (context->ended1)
                                break;

                            if (context->tp.item->key.objectid != inode)
                                break;
                        }

                        while (true) {
                            Status = advance_item(context->Vcb, &context->tp2, &context->ended2, NULL);
                            if (!NT_SUCCESS(Status)) {
                                ExReleaseResourceLite(&context->Vcb->tree_lock);
                                goto end;
                            }

                            if (context->ended2)
                                break;

                            if (context->tp2.item->key.objectid != inode)
                                break;
                        }

                        no_next = true;
                    } else if (context->tp.item->key.objectid != BTRFS_FIRST_FREE_OBJECTID && context->tp.item->size > sizeof(uint64_t) && context->tp2.item->size > sizeof(uint64_t) && *(uint64_t*)context->tp.item->data != *(uint64_t*)context->tp2.item->data) {
                        uint64_t inode = context->tp.item->key.objectid;

                        Status = send_inode(context, NULL, &context->tp2);
                        if (!NT_SUCCESS(Status)) {
                            ERR("send_inode returned %08lx\n", Status);
                            ExReleaseResourceLite(&context->Vcb->tree_lock);
                            goto end;
                        }

                        while (true) {
                            Status = advance_item(context->Vcb, &context->tp2, &context->ended2, NULL);
                            if (!NT_SUCCESS(Status)) {
                                ExReleaseResourceLite(&context->Vcb->tree_lock);
                                goto end;
                            }

                            if (context->ended2)
                                break;

                            if (context->tp2.item->key.objectid != inode)
                                break;
                        }

                        Status = finish_inode(context);
                        if (!NT_SUCCESS(Status)) {
                            ERR("finish_inode returned %08lx\n", Status);
                            ExReleaseResourceLite(&context->Vcb->tree_lock);
                            goto end;
                        }

                        if (context->send->cancelling) {
                            ExReleaseResourceLite(&context->Vcb->tree_lock);
                            goto end;
                        }

                        no_next2 = true;

                        Status = send_inode(context, &context->tp, NULL);
                        if (!NT_SUCCESS(Status)) {
                            ERR("send_inode returned %08lx\n", Status);
                            ExReleaseResourceLite(&context->Vcb->tree_lock);
                            goto end;
                        }
                    } else {
                        Status = send_inode(context, &context->tp, &context->tp2);
                        if (!NT_SUCCESS(Status)) {
                            ERR("send_inode returned %08lx\n", Status);
                            ExReleaseResourceLite(&context->Vcb->tree_lock);
                            goto end;
                        }
                    }
                } else if (context->tp.item->key.type == BTRFS_EXTENT_DATA_KEY) {
                    Status = send_extent_data(context, &context->tp, &context->tp2);
                    if (!NT_SUCCESS(Status)) {
                        ERR("send_extent_data returned %08lx\n", Status);
                        ExReleaseResourceLite(&context->Vcb->tree_lock);
                        goto end;
                    }

                    if (context->send->cancelling) {
                        ExReleaseResourceLite(&context->Vcb->tree_lock);
                        goto end;
                    }
                } else if (context->tp.item->key.type == BTRFS_XATTR_ITEM_KEY) {
                    Status = send_xattr(context, &context->tp, &context->tp2);
                    if (!NT_SUCCESS(Status)) {
                        ERR("send_xattr returned %08lx\n", Status);
                        ExReleaseResourceLite(&context->Vcb->tree_lock);
                        goto end;
                    }

                    if (context->send->cancelling) {
                        ExReleaseResourceLite(&context->Vcb->tree_lock);
                        goto end;
                    }
                }

                if (!no_next) {
                    Status = advance_item(context->Vcb, &context->tp, &context->ended1, NULL);
                    if (!NT_SUCCESS(Status)) {
                        ExReleaseResourceLite(&context->Vcb->tree_lock);
                        goto end;
                    }

                    if (!no_next2) {
                        Status = advance_item(context->Vcb, &context->tp2, &context->ended2, NULL);
                        if (!NT_SUCCESS(Status)) {
                            ExReleaseResourceLite(&context->Vcb->tree_lock);
                            goto end;
                        }
                    }
                }
            } else if (context->ended2 || (!context->ended1 && !context->ended2 && keycmp(context->tp.item->key, context->tp2.item->key) == -1)) {
                TRACE("A %I64x,%x,%I64x\n", context->tp.item->key.objectid, context->tp.item->key.type, context->tp.item->key.offset);

                if (context->lastinode.inode != 0 && context->tp.item->key.objectid > context->lastinode.inode) {
                    Status = finish_inode(context);
                    if (!NT_SUCCESS(Status)) {
                        ERR("finish_inode returned %08lx\n", Status);
                        ExReleaseResourceLite(&context->Vcb->tree_lock);
                        goto end;
                    }

                    if (context->send->cancelling) {
                        ExReleaseResourceLite(&context->Vcb->tree_lock);
                        goto end;
                    }
                }

                if (context->tp.item->key.type == BTRFS_INODE_ITEM_KEY) {
                    Status = send_inode(context, &context->tp, NULL);
                    if (!NT_SUCCESS(Status)) {
                        ERR("send_inode returned %08lx\n", Status);
                        ExReleaseResourceLite(&context->Vcb->tree_lock);
                        goto end;
                    }
                } else if (context->tp.item->key.type == BTRFS_EXTENT_DATA_KEY) {
                    Status = send_extent_data(context, &context->tp, NULL);
                    if (!NT_SUCCESS(Status)) {
                        ERR("send_extent_data returned %08lx\n", Status);
                        ExReleaseResourceLite(&context->Vcb->tree_lock);
                        goto end;
                    }

                    if (context->send->cancelling) {
                        ExReleaseResourceLite(&context->Vcb->tree_lock);
                        goto end;
                    }
                } else if (context->tp.item->key.type == BTRFS_XATTR_ITEM_KEY) {
                    Status = send_xattr(context, &context->tp, NULL);
                    if (!NT_SUCCESS(Status)) {
                        ERR("send_xattr returned %08lx\n", Status);
                        ExReleaseResourceLite(&context->Vcb->tree_lock);
                        goto end;
                    }

                    if (context->send->cancelling) {
                        ExReleaseResourceLite(&context->Vcb->tree_lock);
                        goto end;
                    }
                }

                Status = advance_item(context->Vcb, &context->tp, &context->ended1, NULL);
                if (!NT_SUCCESS(Status)) {
                    ExReleaseResourceLite(&context->Vcb->tree_lock);
                    goto end;
                }
            } else if (context->ended1 || (!context->ended1 && !context->ended2 && keycmp(context->tp.item->key, context->tp2.item->key) == 1)) {
                TRACE("B %I64x,%x,%I64x\n", context->tp2.item->key.objectid, context->tp2.item->key.type, context->tp2.item->key.offset);

                if (context->lastinode.inode != 0 && context->tp2.item->key.objectid > context->lastinode.inode) {
                    Status = finish_inode(context);
                    if (!NT_SUCCESS(Status)) {
                        ERR("finish_inode returned %08lx\n", Status);
                        ExReleaseResourceLite(&context->Vcb->tree_lock);
                        goto end;
                    }

                    if (context->send->cancelling) {
                        ExReleaseResourceLite(&context->Vcb->tree_lock);
                        goto end;
                    }
                }

                if (context->tp2.item->key.type == BTRFS_INODE_ITEM_KEY) {
                    Status = send_inode(context, NULL, &context->tp2);
                    if (!NT_SUCCESS(Status)) {
                        ERR("send_inode returned %08lx\n", Status);
                        ExReleaseResourceLite(&context->Vcb->tree_lock);
                        goto end;
                    }
                } else if (context->tp2.item->key.type == BTRFS_EXTENT_DATA_KEY && !context->lastinode.deleting) {
                    Status = send_extent_data(context, NULL, &context->tp2);
                    if (!NT_SUCCESS(Status)) {
                        ERR("send_extent_data returned %08lx\n", Status);
                        ExReleaseResourceLite(&context->Vcb->tree_lock);
                        goto end;
                    }

                    if (context->send->cancelling) {
                        ExReleaseResourceLite(&context->Vcb->tree_lock);
                        goto end;
                    }
                } else if (context->tp2.item->key.type == BTRFS_XATTR_ITEM_KEY && !context->lastinode.deleting) {
                    Status = send_xattr(context, NULL, &context->tp2);
                    if (!NT_SUCCESS(Status)) {
                        ERR("send_xattr returned %08lx\n", Status);
                        ExReleaseResourceLite(&context->Vcb->tree_lock);
                        goto end;
                    }

                    if (context->send->cancelling) {
                        ExReleaseResourceLite(&context->Vcb->tree_lock);
                        goto end;
                    }
                }

                Status = advance_item(context->Vcb, &context->tp2, &context->ended2, NULL);
                if (!NT_SUCCESS(Status)) {
                    ExReleaseResourceLite(&context->Vcb->tree_lock);
                    goto end;
                }
            }
        } while (!context->ended1 || !context->ended2);
    } else {
        do {
            if (context->datalen > SEND_BUFFER_LENGTH) {
                Status = wait_for_flush(context);
                if (!NT_SUCCESS(Status)) {
                    ERR("wait_for_flush returned %08lx\n", Status);
                    ExReleaseResourceLite(&context->Vcb->tree_lock);
                    goto end;
                }

                if (context->send->cancelling) {
                    ExReleaseResourceLite(&context->Vcb->tree_lock);
                    goto end;
                }
            }

            if (context->lastinode.inode != 0 && context->tp.item->key.objectid > context->lastinode.inode) {
                Status = finish_inode(context);
                if (!NT_SUCCESS(Status)) {
                    ERR("finish_inode returned %08lx\n", Status);
                    ExReleaseResourceLite(&context->Vcb->tree_lock);
                    goto end;
                }

                if (context->send->cancelling) {
                    ExReleaseResourceLite(&context->Vcb->tree_lock);
                    goto end;
                }
            }

            if (context->tp.item->key.type == BTRFS_INODE_ITEM_KEY) {
                Status = send_inode(context, &context->tp, NULL);
                if (!NT_SUCCESS(Status)) {
                    ERR("send_inode returned %08lx\n", Status);
                    ExReleaseResourceLite(&context->Vcb->tree_lock);
                    goto end;
                }
            } else if (context->tp.item->key.type == BTRFS_EXTENT_DATA_KEY) {
                Status = send_extent_data(context, &context->tp, NULL);
                if (!NT_SUCCESS(Status)) {
                    ERR("send_extent_data returned %08lx\n", Status);
                    ExReleaseResourceLite(&context->Vcb->tree_lock);
                    goto end;
                }

                if (context->send->cancelling) {
                    ExReleaseResourceLite(&context->Vcb->tree_lock);
                    goto end;
                }
            } else if (context->tp.item->key.type == BTRFS_XATTR_ITEM_KEY) {
                Status = send_xattr(context, &context->tp, NULL);
                if (!NT_SUCCESS(Status)) {
                    ERR("send_xattr returned %08lx\n", Status);
                    ExReleaseResourceLite(&context->Vcb->tree_lock);
                    goto end;
                }

                if (context->send->cancelling) {
                    ExReleaseResourceLite(&context->Vcb->tree_lock);
                    goto end;
                }
            }

            Status = advance_item(context->Vcb, &context->tp, &context->ended1, NULL);
            if (!NT_SUCCESS(Status)) {
                ExReleaseResourceLite(&context->Vcb->tree_lock);
                goto end;
            }
        } while (!context->ended1);
    }

    if (context->lastinode.inode != 0) {
        Status = finish_inode(context);
        if (!NT_SUCCESS(Status)) {
            ERR("finish_inode returned %08lx\n", Status);
            ExReleaseResourceLite(&context->Vcb->tree_lock);
            goto end;
        }

        if (context->send->cancelling) {
            ExReleaseResourceLite(&context->Vcb->tree_lock);
            goto end;
        }
    }

    // Temporary names have been added to and removed from the root directory.
    send_utimes_command(context, NULL, &context->root_dir->atime, &context->root_dir->mtime, &context->root_dir->ctime);

    ExReleaseResourceLite(&context->Vcb->tree_lock);

    Status = check_overflow(context);
    if (!NT_SUCCESS(Status))
        goto end;

    KeSetEvent(&context->buffer_event, 0, true);
    KeWaitForSingleObject(&context->send->cleared_event, Executive, KernelMode, false, NULL);

end:
    if (!NT_SUCCESS(Status) && context->send->ccb)
        context->send->ccb->send_status = Status;

    // The reader might ask for more after getting the last piece, and be holding the lock while waiting for
    // us.
    context->send->finished = true;
    KeSetEvent(&context->buffer_event, 0, false);

    ExAcquireResourceExclusiveLite(&context->Vcb->send_load_lock, true);

    // if we've been stopped, free what's left of the current inode
    while (!IsListEmpty(&context->lastinode.refs)) {
        ExFreePool(CONTAINING_RECORD(RemoveHeadList(&context->lastinode.refs), ref, list_entry));
    }

    while (!IsListEmpty(&context->lastinode.oldrefs)) {
        ExFreePool(CONTAINING_RECORD(RemoveHeadList(&context->lastinode.oldrefs), ref, list_entry));
    }

    while (!IsListEmpty(&context->lastinode.exts)) {
        ExFreePool(CONTAINING_RECORD(RemoveHeadList(&context->lastinode.exts), send_ext, list_entry));
    }

    while (!IsListEmpty(&context->lastinode.oldexts)) {
        ExFreePool(CONTAINING_RECORD(RemoveHeadList(&context->lastinode.oldexts), send_ext, list_entry));
    }

    if (context->lastinode.path)
        ExFreePool(context->lastinode.path);

    while (!IsListEmpty(&context->pending_rmdirs)) {
        ExFreePool(CONTAINING_RECORD(RemoveHeadList(&context->pending_rmdirs), pending_rmdir, list_entry));
    }

    while (!IsListEmpty(&context->orphans)) {
        orphan* o = CONTAINING_RECORD(RemoveHeadList(&context->orphans), orphan, list_entry);
        ExFreePool(o);
    }

    while (!IsListEmpty(&context->dirs)) {
        send_dir* sd = CONTAINING_RECORD(RemoveHeadList(&context->dirs), send_dir, list_entry);

        if (sd->name)
            ExFreePool(sd->name);

        while (!IsListEmpty(&sd->deleted_children)) {
            deleted_child* dc = CONTAINING_RECORD(RemoveHeadList(&sd->deleted_children), deleted_child, list_entry);
            ExFreePool(dc);
        }

        ExFreePool(sd);
    }

    ZwClose(context->send->thread);
    context->send->thread = NULL;

    if (context->send->ccb)
        context->send->ccb->send = NULL;

    RemoveEntryList(&context->send->list_entry);
    ExFreePool(context->send);
    ExFreePool(context->data);

    InterlockedDecrement(&context->root->send_ops);

    if (context->parent)
        InterlockedDecrement(&context->parent->send_ops);

    for (i = 0; i < context->num_clones; i++) {
        InterlockedDecrement(&context->clones[i]->send_ops);
    }

    // Once there are no sends left and the lock has been released, the volume can be freed.
    InterlockedDecrement(&context->Vcb->running_sends);

    ExReleaseResourceLite(&context->Vcb->send_load_lock);

    if (context->clones)
        ExFreePool(context->clones);

    ExFreePool(context);

    PsTerminateSystemThread(STATUS_SUCCESS);
}

// Stops a subvolume from being deleted or made writable during a send. Holding these locks means that neither
// can be in progress. Until this is called, the caller's file object keeps the root in memory, even if the
// subvolume has been deleted.
static NTSTATUS hold_subvol(device_extension* Vcb, fcb* fcb) {
    root* r = fcb->subvol;
    NTSTATUS Status = STATUS_SUCCESS;
    LIST_ENTRY* le;

    ExAcquireResourceSharedLite(&Vcb->tree_lock, true);
    ExAcquireResourceExclusiveLite(fcb->Header.Resource, true);

    if (r->dropped)
        Status = STATUS_FILE_DELETED;

    // deleted but not committed yet
    le = Vcb->drop_roots.Flink;
    while (le != &Vcb->drop_roots) {
        if (CONTAINING_RECORD(le, root, list_entry) == r)
            Status = STATUS_FILE_DELETED;

        le = le->Flink;
    }

    if (Vcb->removing)
        Status = STATUS_VOLUME_DISMOUNTED;

    if (NT_SUCCESS(Status) && !Vcb->readonly && !(r->root_item.flags & BTRFS_ROOT_SUBVOL_RDONLY))
        Status = STATUS_INVALID_PARAMETER;

    if (NT_SUCCESS(Status))
        InterlockedIncrement(&r->send_ops);

    ExReleaseResourceLite(fcb->Header.Resource);
    ExReleaseResourceLite(&Vcb->tree_lock);

    return Status;
}

NTSTATUS send_subvol(device_extension* Vcb, void* data, ULONG datalen, PFILE_OBJECT FileObject, PIRP Irp) {
    NTSTATUS Status;
    fcb* fcb;
    ccb* ccb;
    root* parsubvol = NULL;
    send_context* context;
    send_info* send;
    ULONG num_clones = 0, num_cloneobjs = 0, held_clones = 0;
    root** clones = NULL;
    PFILE_OBJECT parobj = NULL;
    PFILE_OBJECT* cloneobjs = NULL;
    bool held_parent = false;
    OBJECT_ATTRIBUTES oa;
    ULONG i;

    if (!FileObject || !FileObject->FsContext || !FileObject->FsContext2 || FileObject->FsContext == Vcb->volume_fcb)
        return STATUS_INVALID_PARAMETER;

    if (!SeSinglePrivilegeCheck(RtlConvertLongToLuid(SE_MANAGE_VOLUME_PRIVILEGE), Irp->RequestorMode))
        return STATUS_PRIVILEGE_NOT_HELD;

    fcb = FileObject->FsContext;
    ccb = FileObject->FsContext2;

    if (fcb->inode != BTRFS_FIRST_FREE_OBJECTID || fcb == Vcb->root_fileref->fcb)
        return STATUS_INVALID_PARAMETER;

    Status = hold_subvol(Vcb, fcb);
    if (!NT_SUCCESS(Status))
        return Status;

    if (data) {
        btrfs_send_subvol* bss = (btrfs_send_subvol*)data;
        HANDLE parent;

#if defined(_WIN64)
        if (IoIs32bitProcess(Irp)) {
            btrfs_send_subvol32* bss32 = (btrfs_send_subvol32*)data;

            if (datalen < offsetof(btrfs_send_subvol32, num_clones)) {
                Status = STATUS_INVALID_PARAMETER;
                goto end;
            }

            parent = Handle32ToHandle(bss32->parent);

            if (datalen >= offsetof(btrfs_send_subvol32, clones[0]))
                num_clones = bss32->num_clones;

            if (num_clones > 0 &&
                (datalen < offsetof(btrfs_send_subvol32, clones[0]) ||
                 num_clones > (datalen - offsetof(btrfs_send_subvol32, clones[0])) / sizeof(uint32_t))) {
                Status = STATUS_INVALID_PARAMETER;
                goto end;
            }
        } else {
#endif
            if (datalen < offsetof(btrfs_send_subvol, num_clones)) {
                Status = STATUS_INVALID_PARAMETER;
                goto end;
            }

            parent = bss->parent;

            if (datalen >= offsetof(btrfs_send_subvol, clones[0]))
                num_clones = bss->num_clones;

            if (num_clones > 0 &&
                (datalen < offsetof(btrfs_send_subvol, clones[0]) ||
                 num_clones > (datalen - offsetof(btrfs_send_subvol, clones[0])) / sizeof(HANDLE))) {
                Status = STATUS_INVALID_PARAMETER;
                goto end;
            }
#if defined(_WIN64)
        }
#endif

        if (parent) {
            struct _fcb* parfcb;

            Status = ObReferenceObjectByHandle(parent, 0, file_object_type, Irp->RequestorMode, (void**)&parobj, NULL);
            if (!NT_SUCCESS(Status)) {
                ERR("ObReferenceObjectByHandle returned %08lx\n", Status);
                parobj = NULL;
                goto end;
            }

            parfcb = same_mount(parobj, FileObject) ? parobj->FsContext : NULL;

            if (!parfcb || parfcb == Vcb->root_fileref->fcb || parfcb == Vcb->volume_fcb || parfcb->inode != BTRFS_FIRST_FREE_OBJECTID ||
                parfcb->subvol == fcb->subvol) {
                Status = STATUS_INVALID_PARAMETER;
                goto end;
            }

            Status = hold_subvol(Vcb, parfcb);
            if (!NT_SUCCESS(Status))
                goto end;

            parsubvol = parfcb->subvol;
            held_parent = true;
        }

        if (num_clones > 0) {
            clones = ExAllocatePoolWithTag(PagedPool, sizeof(root*) * num_clones, ALLOC_TAG);
            cloneobjs = ExAllocatePoolWithTag(PagedPool, sizeof(PFILE_OBJECT) * num_clones, ALLOC_TAG);
            if (!clones || !cloneobjs) {
                ERR("out of memory\n");
                Status = STATUS_INSUFFICIENT_RESOURCES;
                goto end;
            }

            for (i = 0; i < num_clones; i++) {
                HANDLE h;
                struct _fcb* clonefcb;

#if defined(_WIN64)
                if (IoIs32bitProcess(Irp)) {
                    btrfs_send_subvol32* bss32 = (btrfs_send_subvol32*)data;

                    h = Handle32ToHandle(bss32->clones[i]);
                } else
#endif
                    h = bss->clones[i];

                Status = ObReferenceObjectByHandle(h, 0, file_object_type, Irp->RequestorMode, (void**)&cloneobjs[i], NULL);
                if (!NT_SUCCESS(Status)) {
                    ERR("ObReferenceObjectByHandle returned %08lx\n", Status);
                    goto end;
                }

                num_cloneobjs++;

                clonefcb = same_mount(cloneobjs[i], FileObject) ? cloneobjs[i]->FsContext : NULL;

                if (!clonefcb || clonefcb == Vcb->root_fileref->fcb || clonefcb == Vcb->volume_fcb || clonefcb->inode != BTRFS_FIRST_FREE_OBJECTID) {
                    Status = STATUS_INVALID_PARAMETER;
                    goto end;
                }

                Status = hold_subvol(Vcb, clonefcb);
                if (!NT_SUCCESS(Status))
                    goto end;

                clones[i] = clonefcb->subvol;
                held_clones++;
            }
        }
    }

    ExAcquireResourceExclusiveLite(&Vcb->send_load_lock, true);

    if (ccb->send) {
        WARN("send operation already running\n");

        ExReleaseResourceLite(&Vcb->send_load_lock);
        Status = STATUS_DEVICE_NOT_READY;
        goto end;
    }

    context = ExAllocatePoolWithTag(NonPagedPool, sizeof(send_context), ALLOC_TAG);
    if (!context) {
        ERR("out of memory\n");

        ExReleaseResourceLite(&Vcb->send_load_lock);
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto end;
    }

    RtlZeroMemory(context, sizeof(send_context));

    context->Vcb = Vcb;
    context->root = fcb->subvol;
    context->parent = parsubvol;
    InitializeListHead(&context->orphans);
    InitializeListHead(&context->dirs);
    InitializeListHead(&context->pending_rmdirs);
    context->num_clones = num_clones;
    context->clones = clones;
    InitializeListHead(&context->lastinode.refs);
    InitializeListHead(&context->lastinode.oldrefs);
    InitializeListHead(&context->lastinode.exts);
    InitializeListHead(&context->lastinode.oldexts);

    context->data = ExAllocatePoolWithTag(PagedPool, SEND_BUFFER_LENGTH + SEND_BUFFER_EXTRA, ALLOC_TAG);
    if (!context->data) {
        ERR("out of memory\n");
        ExFreePool(context);

        ExReleaseResourceLite(&Vcb->send_load_lock);
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto end;
    }

    context->datalen = 0;

    // Stops the subvolume from being renamed. Nobody waits for send_load_lock while holding either of these.
    ExAcquireResourceSharedLite(&Vcb->tree_lock, true);
    ExAcquireResourceSharedLite(&Vcb->fileref_lock, true);

    send_subvol_header(context, fcb->subvol, ccb->fileref);

    ExReleaseResourceLite(&Vcb->fileref_lock);
    ExReleaseResourceLite(&Vcb->tree_lock);

    KeInitializeEvent(&context->buffer_event, NotificationEvent, false);

    send = ExAllocatePoolWithTag(NonPagedPool, sizeof(send_info), ALLOC_TAG);
    if (!send) {
        ERR("out of memory\n");
        ExFreePool(context->data);
        ExFreePool(context);

        ExReleaseResourceLite(&Vcb->send_load_lock);
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto end;
    }

    // Only waiting for this resets it. A cancel can set it at any time, even before the thread starts
    // waiting.
    KeInitializeEvent(&send->cleared_event, SynchronizationEvent, false);

    send->context = context;
    context->send = send;

    ccb->send = send;
    send->ccb = ccb;
    ccb->send_status = STATUS_SUCCESS;

    send->cancelling = false;
    send->finished = false;

    InterlockedIncrement(&Vcb->running_sends);

    InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);

    Status = PsCreateSystemThread(&send->thread, 0, &oa, NULL, NULL, send_thread, context);
    if (!NT_SUCCESS(Status)) {
        ERR("PsCreateSystemThread returned %08lx\n", Status);
        ccb->send = NULL;
        InterlockedDecrement(&Vcb->running_sends);
        ExFreePool(send);
        ExFreePool(context->data);
        ExFreePool(context);
        ExReleaseResourceLite(&Vcb->send_load_lock);
        goto end;
    }

    InsertTailList(&Vcb->send_ops, &send->list_entry);
    ExReleaseResourceLite(&Vcb->send_load_lock);

    Status = STATUS_SUCCESS;

end:
    if (!NT_SUCCESS(Status)) { // otherwise the thread does this when it finishes
        InterlockedDecrement(&fcb->subvol->send_ops);

        if (held_parent)
            InterlockedDecrement(&parsubvol->send_ops);

        for (i = 0; i < held_clones; i++) {
            InterlockedDecrement(&clones[i]->send_ops);
        }

        if (clones)
            ExFreePool(clones);
    }

    // Do this last, without holding any locks. It might close the file, which waits for any send started
    // through it.
    for (i = 0; i < num_cloneobjs; i++) {
        ObDereferenceObject(cloneobjs[i]);
    }

    if (cloneobjs)
        ExFreePool(cloneobjs);

    if (parobj)
        ObDereferenceObject(parobj);

    return Status;
}

NTSTATUS read_send_buffer(device_extension* Vcb, PFILE_OBJECT FileObject, void* data, ULONG datalen, ULONG_PTR* retlen, KPROCESSOR_MODE processor_mode) {
    NTSTATUS Status;
    ccb* ccb;
    send_context* context;

    ccb = FileObject ? FileObject->FsContext2 : NULL;
    if (!ccb)
        return STATUS_INVALID_PARAMETER;

    if (!SeSinglePrivilegeCheck(RtlConvertLongToLuid(SE_MANAGE_VOLUME_PRIVILEGE), processor_mode))
        return STATUS_PRIVILEGE_NOT_HELD;

    ExAcquireResourceExclusiveLite(&Vcb->send_load_lock, true);

    if (!ccb->send) {
        ExReleaseResourceLite(&Vcb->send_load_lock);
        return !NT_SUCCESS(ccb->send_status) ? ccb->send_status : STATUS_END_OF_FILE;
    }

    // The thread is finishing and won't produce any more data. If we waited for it, it would be waiting for
    // our lock.
    if (ccb->send->cancelling) {
        Status = !NT_SUCCESS(ccb->send_status) ? ccb->send_status : STATUS_CANCELLED;
        ExReleaseResourceLite(&Vcb->send_load_lock);
        return Status;
    }

    context = (send_context*)ccb->send->context;

    KeWaitForSingleObject(&context->buffer_event, Executive, KernelMode, false, NULL);

    if (ccb->send->finished && context->datalen == 0) {
        Status = !NT_SUCCESS(ccb->send_status) ? ccb->send_status : STATUS_END_OF_FILE;
        ExReleaseResourceLite(&Vcb->send_load_lock);
        return Status;
    }

    if (datalen == 0) {
        ExReleaseResourceLite(&Vcb->send_load_lock);
        return STATUS_SUCCESS;
    }

    RtlCopyMemory(data, context->data, min(datalen, context->datalen));

    if (datalen < context->datalen) { // not empty yet
        *retlen = datalen;
        RtlMoveMemory(context->data, &context->data[datalen], context->datalen - datalen);
        context->datalen -= datalen;
        ExReleaseResourceLite(&Vcb->send_load_lock);
    } else {
        *retlen = context->datalen;
        context->datalen = 0;

        // Do this with the lock held. After an error the thread doesn't wait for us, and frees both of them.
        KeClearEvent(&context->buffer_event);

        if (ccb->send->finished) // it might have been set just before we cleared it
            KeSetEvent(&context->buffer_event, 0, false);

        KeSetEvent(&ccb->send->cleared_event, 0, false);

        ExReleaseResourceLite(&Vcb->send_load_lock);
    }

    return STATUS_SUCCESS;
}

// Cancels all sends and waits for them to finish. Anybody reading from one gets an error, as what they've
// read is incomplete. Don't call this with tree_lock held, as the threads need it, and somebody waiting for
// their data holds send_load_lock.
void cancel_sends(device_extension* Vcb) {
    while (Vcb->running_sends != 0) {
        LARGE_INTEGER delay;
        LIST_ENTRY* le;

        ExAcquireResourceExclusiveLite(&Vcb->send_load_lock, true);

        le = Vcb->send_ops.Flink;
        while (le != &Vcb->send_ops) {
            send_info* send = CONTAINING_RECORD(le, send_info, list_entry);

            if (!send->cancelling) {
                if (send->ccb)
                    send->ccb->send_status = STATUS_VOLUME_DISMOUNTED;

                send->cancelling = true;
                KeSetEvent(&send->cleared_event, 0, false);
            }

            le = le->Flink;
        }

        ExReleaseResourceLite(&Vcb->send_load_lock);

        delay.QuadPart = -10000; // 1 ms
        KeDelayExecutionThread(KernelMode, false, &delay);
    }

    // the last one might still be holding this
    ExAcquireResourceExclusiveLite(&Vcb->send_load_lock, true);
    ExReleaseResourceLite(&Vcb->send_load_lock);
}
