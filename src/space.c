/* Copyright (c) Dénes Tornyi 2026
 *
 * This file is part of WinBtrfsFork.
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

// Sets of ranges, used for a chunk's free space, and for those parts of a file which are in the cache but not
// yet on disk. The ranges are sorted by address and don't touch each other. On a disk that has been in use
// for a while these can consist of thousands of pieces, and every allocation has to find one of the right
// size, and every range that's freed has to find its neighbours.
//
// We keep the pieces in two search trees, one by address and one by size and then address. These are treaps.
// Each piece has a random rank, which is never lower than that of its parent. This keeps the trees about as
// flat as a balanced tree, while making insertion and deletion simple. The list contains the same pieces by
// address, for going through all of them.

#include "btrfs_drv.h"

typedef enum { BY_ADDRESS, BY_SIZE } space_order;

static __inline bool goes_before(const space* a, const space* b, space_order order) {
    if (order == BY_SIZE && a->size != b->size)
        return a->size < b->size;

    return a->address < b->address;
}

static void link_into(space_list* list, space* s, space_order order) {
    space** link = &list->root[order];
    space *rest, **lower, **higher;

    while (*link && (*link)->rank <= s->rank) {
        link = goes_before(s, *link, order) ? &(*link)->node[order].lower : &(*link)->node[order].higher;
    }

    // Put s here. Split what was here before into what comes before s and what comes after.
    rest = *link;
    *link = s;
    lower = &s->node[order].lower;
    higher = &s->node[order].higher;

    while (rest) {
        if (goes_before(rest, s, order)) {
            *lower = rest;
            lower = &rest->node[order].higher;
            rest = *lower;
        } else {
            *higher = rest;
            higher = &rest->node[order].lower;
            rest = *higher;
        }
    }

    *lower = NULL;
    *higher = NULL;
}

static void unlink_from(space_list* list, space* s, space_order order) {
    space** link = &list->root[order];
    space *lower = s->node[order].lower, *higher = s->node[order].higher;

    while (*link != s) {
        link = goes_before(s, *link, order) ? &(*link)->node[order].lower : &(*link)->node[order].higher;
    }

    while (lower && higher) {
        if (lower->rank <= higher->rank) {
            *link = lower;
            link = &lower->node[order].higher;
            lower = *link;
        } else {
            *link = higher;
            link = &higher->node[order].lower;
            higher = *link;
        }
    }

    *link = lower ? lower : higher;
}

void init_space_list(space_list* list) {
    InitializeListHead(&list->list);
    list->root[BY_ADDRESS] = list->root[BY_SIZE] = NULL;
    list->random = (ULONG)((ULONG_PTR)list >> 4) | 1;
    list->num = 0;
}

void clear_space_list(space_list* list) {
    while (!IsListEmpty(&list->list)) {
        ExFreePool(CONTAINING_RECORD(RemoveHeadList(&list->list), space, list_entry));
    }

    list->root[BY_ADDRESS] = list->root[BY_SIZE] = NULL;
    list->num = 0;
}

static space* first_space(space_list* list) {
    return IsListEmpty(&list->list) ? NULL : CONTAINING_RECORD(list->list.Flink, space, list_entry);
}

space* next_space(space_list* list, space* s) {
    return s->list_entry.Flink == &list->list ? NULL : CONTAINING_RECORD(s->list_entry.Flink, space, list_entry);
}

// Returns the first piece ending at address or later, or NULL. This is the only one that can contain address.
space* find_space(space_list* list, uint64_t address) {
    space *s = list->root[BY_ADDRESS], *before = NULL;

    while (s) {
        if (s->address <= address) {
            before = s;
            s = s->node[BY_ADDRESS].higher;
        } else
            s = s->node[BY_ADDRESS].lower;
    }

    if (!before)
        return first_space(list);

    return before->address + before->size >= address ? before : next_space(list, before);
}

// Returns the smallest piece of at least this size, or NULL.
space* find_space_of_size(space_list* list, uint64_t size) {
    space *s = list->root[BY_SIZE], *found = NULL;

    while (s) {
        if (s->size >= size) {
            found = s;
            s = s->node[BY_SIZE].lower;
        } else
            s = s->node[BY_SIZE].higher;
    }

    return found;
}

space* find_largest_space(space_list* list) {
    space* s = list->root[BY_SIZE];

    while (s && s->node[BY_SIZE].higher) {
        s = s->node[BY_SIZE].higher;
    }

    return s;
}

// Adds a piece that doesn't touch any others. This goes before next, or at the end if next is NULL.
static void add_piece(space_list* list, space* s, uint64_t address, uint64_t size, space* next) {
    list->random ^= list->random << 13;
    list->random ^= list->random >> 17;
    list->random ^= list->random << 5;

    s->address = address;
    s->size = size;
    s->rank = list->random;

    InsertTailList(next ? &next->list_entry : &list->list, &s->list_entry);
    link_into(list, s, BY_ADDRESS);
    link_into(list, s, BY_SIZE);
    list->num++;
}

static void remove_piece(space_list* list, space* s) {
    unlink_from(list, s, BY_ADDRESS);
    unlink_from(list, s, BY_SIZE);
    RemoveEntryList(&s->list_entry);
    list->num--;

    ExFreePool(s);
}

// This mustn't move the piece past any of the others, as its position in the address tree doesn't change.
static void change_piece(space_list* list, space* s, uint64_t address, uint64_t size) {
    unlink_from(list, s, BY_SIZE);
    s->address = address;
    s->size = size;
    link_into(list, s, BY_SIZE);
}

static NTSTATUS add_rollback_space(LIST_ENTRY* rollback, bool add, space_list* list, uint64_t address,
                                   uint64_t length, chunk* c) {
    rollback_item* ri;

    ri = alloc_patiently(PagedPool, sizeof(rollback_item));
    if (!ri) {
        ERR("out of memory\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    ri->type = add ? ROLLBACK_ADD_SPACE : ROLLBACK_SUBTRACT_SPACE;
    ri->space.list = list;
    ri->space.address = address;
    ri->space.length = length;
    ri->space.chunk = c;

    InsertTailList(rollback, &ri->list_entry);

    return STATUS_SUCCESS;
}

NTSTATUS space_list_add2(space_list* list, uint64_t address, uint64_t length, chunk* c, LIST_ENTRY* rollback) {
    uint64_t end = address + length, new_start, new_end;
    space *first, *s, *new_piece = NULL;

    if (length == 0)
        return STATUS_SUCCESS;

    first = find_space(list, address);

    if (first && first->address <= address && first->address + first->size >= end) // it's already there
        return STATUS_SUCCESS;

    if (!first || first->address > end) { // doesn't touch any others
        new_piece = alloc_patiently(PagedPool, sizeof(space));
        if (!new_piece) {
            ERR("out of memory\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }

    if (rollback) { // only record what is new, not the overlap
        LIST_ENTRY* before = rollback->Blink;
        uint64_t pos = address;

        s = first;

        while (pos < end) {
            uint64_t gap_end = s && s->address < end ? s->address : end;

            if (gap_end > pos) {
                NTSTATUS Status = add_rollback_space(rollback, true, list, pos, gap_end - pos, c);

                if (!NT_SUCCESS(Status)) { // we haven't done anything yet that needs undoing
                    while (rollback->Blink != before) {
                        ExFreePool(CONTAINING_RECORD(RemoveTailList(rollback), rollback_item, list_entry));
                    }

                    if (new_piece)
                        ExFreePool(new_piece);

                    return Status;
                }
            }

            if (gap_end == end)
                break;

            pos = max(pos, s->address + s->size);
            s = next_space(list, s);
        }
    }

    if (new_piece) {
        add_piece(list, new_piece, address, length, first);

        return STATUS_SUCCESS;
    }

    new_start = min(address, first->address);
    new_end = max(end, first->address + first->size);

    while ((s = next_space(list, first)) && s->address <= new_end) {
        new_end = max(new_end, s->address + s->size);
        remove_piece(list, s);
    }

    change_piece(list, first, new_start, new_end - new_start);

    return STATUS_SUCCESS;
}

NTSTATUS space_list_subtract2(space_list* list, uint64_t address, uint64_t length, chunk* c, LIST_ENTRY* rollback) {
    uint64_t end = address + length;
    space* s = find_space(list, address);

    while (s && s->address < end) {
        uint64_t s_end = s->address + s->size;
        space *next = next_space(list, s), *behind = NULL;

        if (s_end <= address) { // only touches, without overlapping
            s = next;
            continue;
        }

        if (s->address < address && s_end > end) {
            behind = alloc_patiently(PagedPool, sizeof(space));
            if (!behind) {
                ERR("out of memory\n");
                return STATUS_INSUFFICIENT_RESOURCES;
            }
        }

        if (rollback) {
            uint64_t start = max(s->address, address);
            NTSTATUS Status = add_rollback_space(rollback, false, list, start, min(s_end, end) - start, c);

            if (!NT_SUCCESS(Status)) {
                if (behind)
                    ExFreePool(behind);

                return Status;
            }
        }

        if (s->address < address) {
            change_piece(list, s, s->address, address - s->address);

            if (behind)
                add_piece(list, behind, end, s_end - end, next);
        } else if (s_end > end)
            change_piece(list, s, end, s_end - end);
        else
            remove_piece(list, s);

        s = next;
    }

    return STATUS_SUCCESS;
}

// Adds all of other's pieces to list.
NTSTATUS space_list_merge(space_list* list, space_list* other) {
    LIST_ENTRY* le;

    le = other->list.Flink;
    while (le != &other->list) {
        space* s = CONTAINING_RECORD(le, space, list_entry);
        NTSTATUS Status = space_list_add2(list, s->address, s->size, NULL, NULL);

        if (!NT_SUCCESS(Status))
            return Status;

        le = le->Flink;
    }

    return STATUS_SUCCESS;
}

NTSTATUS space_list_add(chunk* c, uint64_t address, uint64_t length, LIST_ENTRY* rollback) {
    TRACE("(%p, %I64x, %I64x, %p)\n", c, address, length, rollback);

    c->changed = true;
    c->space_changed = true;

    return space_list_add2(&c->deleting, address, length, c, rollback);
}

NTSTATUS space_list_subtract(chunk* c, uint64_t address, uint64_t length, LIST_ENTRY* rollback) {
    NTSTATUS Status;

    c->changed = true;
    c->space_changed = true;

    Status = space_list_subtract2(&c->space, address, length, c, rollback);
    if (!NT_SUCCESS(Status))
        return Status;

    return space_list_subtract2(&c->deleting, address, length, c, rollback);
}
