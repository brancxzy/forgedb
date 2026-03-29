/*
 * btree.c — B+ tree implementation
 *
 * Keys are int64 (primary key / rowid).  Data is stored only in leaf nodes.
 * Internal nodes route searches to the correct leaf.
 *
 * Page body layout:
 *
 *   INTERNAL:
 *     [num_keys: uint16][key_0..key_{n-1}: int64][ptr_0..ptr_n: uint32]
 *     keys and ptrs are tightly packed; num_keys in the first 2 bytes.
 *
 *   LEAF (slotted page):
 *     [slot_0..slot_{n-1}: leaf_slot_t]   <- grows forward from body start
 *     [        free space              ]
 *     [record_{n-1}..record_0]            <- grows backward from body end
 *
 *   Each record: [key: int64][data: variable bytes]
 *
 * The page_header_t.num_slots field stores the number of slots (= records)
 * in a leaf page, and the number of keys in an internal page.
 */

#include <string.h>
#include "storage.h"

/* ─── Internal page helpers ─────────────────────────────────────────────── */

/* Maximum keys we'll store in one internal node.
 * body = PAGE_BODY_SIZE (4064 bytes)
 * layout: 2 (num_keys) + N*8 (keys) + (N+1)*4 (ptrs) <= 4064
 * => 12N <= 4058 => N <= 338.  We use 200 for comfort. */
#define INTERNAL_MAX_KEYS  200
#define INTERNAL_MIN_KEYS  (INTERNAL_MAX_KEYS / 2)

/* Maximum slots in a leaf node.  With 4-byte slots and records >= 9 bytes,
 * the real limit is the free-space calculation; we cap the slot count here
 * as a sanity bound. */
#define LEAF_MAX_SLOTS  400
#define LEAF_MIN_SLOTS  (LEAF_MAX_SLOTS / 2)

/* Key / pointer array accessors for internal nodes.
 * Layout after the 2-byte num_keys: keys first, then pointers. */
static int64_t  *inode_keys(page_t *p) {
    return (int64_t *)(page_body(p) + 2);
}
static uint32_t *inode_ptrs(page_t *p) {
    return (uint32_t *)(page_body(p) + 2 + INTERNAL_MAX_KEYS * sizeof(int64_t));
}
static uint16_t inode_num_keys(page_t *p) {
    uint16_t n; memcpy(&n, page_body(p), 2); return n;
}
static void inode_set_num_keys(page_t *p, uint16_t n) {
    memcpy(page_body(p), &n, 2);
    page_hdr(p)->num_slots = n;
}

/* Leaf slot array accessor */
static leaf_slot_t *leaf_slots(page_t *p) {
    return (leaf_slot_t *)page_body(p);
}

/* ─── Initialize pages ──────────────────────────────────────────────────── */

static void init_leaf_page(page_t *p, page_id_t pid) {
    memset(p->data, 0, PAGE_SIZE);
    page_header_t *h = page_hdr(p);
    h->page_id    = pid;
    h->page_type  = PAGE_LEAF;
    h->num_slots  = 0;
    /* free area: starts after the (empty) slot array, ends at page end */
    h->free_start = (uint16_t)(PAGE_HEADER_SIZE);
    h->free_end   = (uint16_t)(PAGE_SIZE);
    h->next_page  = INVALID_PAGE_ID;
    h->parent_page = INVALID_PAGE_ID;
}

static void init_internal_page(page_t *p, page_id_t pid) {
    memset(p->data, 0, PAGE_SIZE);
    page_header_t *h = page_hdr(p);
    h->page_id    = pid;
    h->page_type  = PAGE_INTERNAL;
    h->num_slots  = 0;
    h->free_start = 0;
    h->free_end   = 0;
    h->next_page  = INVALID_PAGE_ID;
    h->parent_page = INVALID_PAGE_ID;
    inode_set_num_keys(p, 0);
}

/* ─── B+ tree init ──────────────────────────────────────────────────────── */

db_result_t btree_init(btree_t *bt, buffer_pool_t *bp, const char *table,
                       page_id_t root) {
    bt->bp = bp;
    strncpy(bt->table, table, MAX_TABLE_NAME - 1);
    bt->table[MAX_TABLE_NAME - 1] = '\0';
    bt->root_page = root;
    return DB_OK;
}

page_id_t btree_root(const btree_t *bt) { return bt->root_page; }

/* ─── Leaf free-space helpers ────────────────────────────────────────────── */

/* Bytes available in the leaf for a new slot + record */
static int leaf_free_space(page_t *p) {
    page_header_t *h = page_hdr(p);
    /* free_start grows toward free_end as we add slots/records */
    int used_by_slots = h->num_slots * (int)sizeof(leaf_slot_t);
    uint16_t slot_area_end = (uint16_t)(PAGE_HEADER_SIZE + used_by_slots);
    return (int)h->free_end - (int)slot_area_end;
}

/* ─── Leaf search ───────────────────────────────────────────────────────── */

/* Returns the slot index of key in leaf, or -1 if not found */
static int leaf_find(page_t *p, int64_t key) {
    uint16_t n = page_hdr(p)->num_slots;
    leaf_slot_t *slots = leaf_slots(p);
    for (int i = 0; i < n; i++) {
        int64_t k;
        memcpy(&k, p->data + slots[i].offset, sizeof(int64_t));
        if (k == key) return i;
    }
    return -1;
}

/* Binary search: index of first slot whose key >= search_key */
static int leaf_lower_bound(page_t *p, int64_t key) {
    int n = (int)page_hdr(p)->num_slots;
    leaf_slot_t *slots = leaf_slots(p);
    int lo = 0, hi = n;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        int64_t k;
        memcpy(&k, p->data + slots[mid].offset, sizeof(int64_t));
        if (k < key) lo = mid + 1;
        else         hi = mid;
    }
    return lo;
}

/* ─── Leaf insert (no split) ────────────────────────────────────────────── */

static db_result_t leaf_insert_record(page_t *p, int64_t key,
                                       const uint8_t *data, uint16_t data_len) {
    uint16_t rec_len = (uint16_t)(sizeof(int64_t) + data_len);
    int need = (int)sizeof(leaf_slot_t) + rec_len;
    if (leaf_free_space(p) < need) return DB_ERR_FULL;

    page_header_t *h   = page_hdr(p);
    leaf_slot_t   *slots = leaf_slots(p);
    int n = h->num_slots;

    /* Find insertion position (sorted order) */
    int pos = leaf_lower_bound(p, key);

    /* Write record data at the end (growing backward) */
    h->free_end -= rec_len;
    uint16_t rec_offset = h->free_end;
    memcpy(p->data + rec_offset, &key, sizeof(int64_t));
    if (data_len > 0)
        memcpy(p->data + rec_offset + sizeof(int64_t), data, data_len);

    /* Shift existing slots to make room */
    memmove(&slots[pos + 1], &slots[pos], (n - pos) * sizeof(leaf_slot_t));

    /* Write the new slot */
    slots[pos].offset = rec_offset;
    slots[pos].length = rec_len;
    h->num_slots++;

    /* Advance free_start past the new slot */
    h->free_start += sizeof(leaf_slot_t);

    p->dirty = true;
    return DB_OK;
}

/* ─── Internal node helpers ─────────────────────────────────────────────── */

/* Find the child pointer to follow for a given key */
static uint32_t inode_find_child(page_t *p, int64_t key) {
    int n = (int)inode_num_keys(p);
    int64_t  *keys = inode_keys(p);
    uint32_t *ptrs = inode_ptrs(p);
    int i = 0;
    while (i < n && key >= keys[i]) i++;
    return ptrs[i];
}

/* Insert a key+right-child pointer into an internal node (no split) */
static db_result_t inode_insert(page_t *p, int64_t key, uint32_t right_child) {
    int n = (int)inode_num_keys(p);
    if (n >= INTERNAL_MAX_KEYS) return DB_ERR_FULL;

    int64_t  *keys = inode_keys(p);
    uint32_t *ptrs = inode_ptrs(p);

    /* Find insertion position */
    int pos = 0;
    while (pos < n && keys[pos] < key) pos++;

    /* Shift keys and right-pointers */
    memmove(&keys[pos + 1], &keys[pos], (n - pos) * sizeof(int64_t));
    memmove(&ptrs[pos + 2], &ptrs[pos + 1], (n - pos) * sizeof(uint32_t));

    keys[pos]       = key;
    ptrs[pos + 1]   = right_child;
    inode_set_num_keys(p, (uint16_t)(n + 1));
    p->dirty = true;
    return DB_OK;
}

/* ─── Find the leaf page for a key ─────────────────────────────────────── */

static db_result_t find_leaf(btree_t *bt, int64_t key, page_id_t *out_pid) {
    page_id_t cur = bt->root_page;

    for (;;) {
        page_t *p;
        db_result_t rc = bp_pin(bt->bp, bt->table, cur, &p);
        if (rc != DB_OK) return rc;

        uint8_t ptype = page_hdr(p)->page_type;
        if (ptype == PAGE_LEAF) {
            bp_unpin(bt->bp, bt->table, cur, false);
            *out_pid = cur;
            return DB_OK;
        }

        /* Follow child pointer */
        page_id_t child = inode_find_child(p, key);
        bp_unpin(bt->bp, bt->table, cur, false);
        cur = child;
    }
}

/* ─── Split helpers ─────────────────────────────────────────────────────── */

/*
 * Split leaf p into two leaves (p keeps left half, new page keeps right half).
 * Returns the smallest key of the right page and the new page's id.
 */
static db_result_t leaf_split(btree_t *bt, page_id_t leaf_pid,
                               int64_t *out_split_key, page_id_t *out_new_pid) {
    page_t *left;
    bp_pin(bt->bp, bt->table, leaf_pid, &left);

    /* Allocate new right leaf */
    page_id_t right_pid;
    page_t   *right;
    db_result_t rc = bp_alloc_page(bt->bp, bt->table, &right_pid, &right);
    if (rc != DB_OK) { bp_unpin(bt->bp, bt->table, leaf_pid, false); return rc; }

    init_leaf_page(right, right_pid);

    /* Link: new right leaf takes over left's next pointer */
    page_hdr(right)->next_page = page_hdr(left)->next_page;
    page_hdr(left)->next_page  = right_pid;

    int total = page_hdr(left)->num_slots;
    int mid   = total / 2;   /* right gets [mid..total-1] */

    leaf_slot_t *slots = leaf_slots(left);

    /* Copy second half to right page */
    for (int i = mid; i < total; i++) {
        int64_t  k;
        uint16_t rec_len = slots[i].length;
        memcpy(&k, left->data + slots[i].offset, sizeof(int64_t));
        uint8_t *data_ptr = left->data + slots[i].offset + sizeof(int64_t);
        uint16_t data_len = (uint16_t)(rec_len - sizeof(int64_t));
        leaf_insert_record(right, k, data_ptr, data_len);
    }

    /* Truncate left page — compact the slot array and reclaim data space */
    page_header_t *lh = page_hdr(left);
    lh->num_slots  = (uint16_t)mid;
    lh->free_start = (uint16_t)(PAGE_HEADER_SIZE + mid * sizeof(leaf_slot_t));
    /* Recalculate free_end: find the lowest data offset among remaining slots */
    uint16_t min_offset = PAGE_SIZE;
    for (int i = 0; i < mid; i++)
        if (slots[i].offset < min_offset) min_offset = slots[i].offset;
    lh->free_end = min_offset;
    left->dirty = true;

    /* The split key pushed up to the parent is the smallest key of right */
    int64_t split_key;
    memcpy(&split_key, right->data + leaf_slots(right)[0].offset, sizeof(int64_t));
    *out_split_key = split_key;
    *out_new_pid   = right_pid;

    bp_unpin(bt->bp, bt->table, leaf_pid, true);
    bp_unpin(bt->bp, bt->table, right_pid, true);
    return DB_OK;
}

/*
 * Split internal node p_pid into two internal nodes.
 * The middle key is pushed up to the parent; it is returned in *out_split_key.
 */
static db_result_t inode_split(btree_t *bt, page_id_t pid,
                                int64_t *out_split_key, page_id_t *out_new_pid) {
    page_t *left;
    bp_pin(bt->bp, bt->table, pid, &left);

    int n = (int)inode_num_keys(left);
    int mid = n / 2;   /* median key index */

    int64_t  *lkeys = inode_keys(left);
    uint32_t *lptrs = inode_ptrs(left);

    /* Allocate new right internal node */
    page_id_t right_pid;
    page_t   *right;
    db_result_t rc = bp_alloc_page(bt->bp, bt->table, &right_pid, &right);
    if (rc != DB_OK) { bp_unpin(bt->bp, bt->table, pid, false); return rc; }
    init_internal_page(right, right_pid);

    int64_t  *rkeys = inode_keys(right);
    uint32_t *rptrs = inode_ptrs(right);

    /* Right node gets keys [mid+1..n-1] and pointers [mid+1..n] */
    int right_n = n - mid - 1;
    memcpy(rkeys, &lkeys[mid + 1], right_n * sizeof(int64_t));
    memcpy(rptrs, &lptrs[mid + 1], (right_n + 1) * sizeof(uint32_t));
    inode_set_num_keys(right, (uint16_t)right_n);
    right->dirty = true;

    /* The key at position mid is pushed UP — not stored in either child */
    *out_split_key = lkeys[mid];

    /* Left node is truncated */
    inode_set_num_keys(left, (uint16_t)mid);
    left->dirty = true;

    *out_new_pid = right_pid;

    bp_unpin(bt->bp, bt->table, pid, true);
    bp_unpin(bt->bp, bt->table, right_pid, true);
    return DB_OK;
}

/* ─── Insert ─────────────────────────────────────────────────────────────── */

/*
 * We use an iterative top-down approach with a simple parent stack rather
 * than the full recursive split-on-the-way-up approach, to avoid deep
 * recursion.  The parent stack records the path from root to the leaf.
 */

#define MAX_DEPTH  32

typedef struct {
    page_id_t pid;
} path_entry_t;

db_result_t btree_insert(btree_t *bt, int64_t key,
                         const uint8_t *data, uint16_t data_len) {
    /* Walk to the leaf, recording parent path */
    path_entry_t path[MAX_DEPTH];
    int depth = 0;

    page_id_t cur = bt->root_page;
    for (;;) {
        page_t *p;
        db_result_t rc = bp_pin(bt->bp, bt->table, cur, &p);
        if (rc != DB_OK) return rc;

        if (page_hdr(p)->page_type == PAGE_LEAF) {
            bp_unpin(bt->bp, bt->table, cur, false);
            break;
        }

        path[depth++].pid = cur;
        page_id_t child = inode_find_child(p, key);
        bp_unpin(bt->bp, bt->table, cur, false);
        cur = child;
    }
    page_id_t leaf_pid = cur;

    /* Check for duplicate key in the leaf */
    {
        page_t *lp;
        bp_pin(bt->bp, bt->table, leaf_pid, &lp);
        int idx = leaf_find(lp, key);
        bp_unpin(bt->bp, bt->table, leaf_pid, false);
        if (idx >= 0) return DB_ERR_DUPLICATE;
    }

    /* Try to insert directly */
    {
        page_t *lp;
        bp_pin(bt->bp, bt->table, leaf_pid, &lp);
        db_result_t rc = leaf_insert_record(lp, key, data, data_len);
        bp_unpin(bt->bp, bt->table, leaf_pid, rc == DB_OK);
        if (rc == DB_OK) return DB_OK;
        /* Fall through if leaf is full */
    }

    /* Leaf is full — split it and propagate up */
    int64_t   split_key;
    page_id_t new_pid;
    db_result_t rc = leaf_split(bt, leaf_pid, &split_key, &new_pid);
    if (rc != DB_OK) return rc;

    /* Re-insert the key into the correct half */
    {
        page_t *target;
        page_id_t target_pid = (key >= split_key) ? new_pid : leaf_pid;
        bp_pin(bt->bp, bt->table, target_pid, &target);
        rc = leaf_insert_record(target, key, data, data_len);
        bp_unpin(bt->bp, bt->table, target_pid, rc == DB_OK);
        if (rc != DB_OK) return rc;
    }

    /* Propagate split key up the parent stack */
    int64_t   promote_key = split_key;
    page_id_t promote_ptr = new_pid;

    while (depth > 0) {
        page_id_t parent_pid = path[--depth].pid;
        page_t *parent;
        bp_pin(bt->bp, bt->table, parent_pid, &parent);
        rc = inode_insert(parent, promote_key, promote_ptr);
        bp_unpin(bt->bp, bt->table, parent_pid, rc == DB_OK);

        if (rc == DB_OK) return DB_OK;   /* parent had room */

        /* Parent is also full — split it */
        rc = inode_split(bt, parent_pid, &promote_key, &promote_ptr);
        if (rc != DB_OK) return rc;
    }

    /* Root was split — create a new root */
    page_id_t new_root_pid;
    page_t   *new_root;
    rc = bp_alloc_page(bt->bp, bt->table, &new_root_pid, &new_root);
    if (rc != DB_OK) return rc;
    init_internal_page(new_root, new_root_pid);

    inode_keys(new_root)[0] = promote_key;
    inode_ptrs(new_root)[0] = bt->root_page;
    inode_ptrs(new_root)[1] = promote_ptr;
    inode_set_num_keys(new_root, 1);
    new_root->dirty = true;
    bp_unpin(bt->bp, bt->table, new_root_pid, true);

    bt->root_page = new_root_pid;
    return DB_OK;
}

/* ─── Search ─────────────────────────────────────────────────────────────── */

db_result_t btree_search(btree_t *bt, int64_t key,
                         uint8_t *buf, uint16_t buf_size, uint16_t *out_len) {
    page_id_t leaf_pid;
    db_result_t rc = find_leaf(bt, key, &leaf_pid);
    if (rc != DB_OK) return rc;

    page_t *p;
    rc = bp_pin(bt->bp, bt->table, leaf_pid, &p);
    if (rc != DB_OK) return rc;

    int idx = leaf_find(p, key);
    if (idx < 0) {
        bp_unpin(bt->bp, bt->table, leaf_pid, false);
        return DB_ERR_NOT_FOUND;
    }

    leaf_slot_t *slots = leaf_slots(p);
    uint16_t data_len = (uint16_t)(slots[idx].length - sizeof(int64_t));
    if (data_len > buf_size) {
        bp_unpin(bt->bp, bt->table, leaf_pid, false);
        return DB_ERR_INVALID;
    }

    memcpy(buf, p->data + slots[idx].offset + sizeof(int64_t), data_len);
    if (out_len) *out_len = data_len;

    bp_unpin(bt->bp, bt->table, leaf_pid, false);
    return DB_OK;
}

/* ─── Delete ─────────────────────────────────────────────────────────────── */

db_result_t btree_delete(btree_t *bt, int64_t key) {
    page_id_t leaf_pid;
    db_result_t rc = find_leaf(bt, key, &leaf_pid);
    if (rc != DB_OK) return rc;

    page_t *p;
    rc = bp_pin(bt->bp, bt->table, leaf_pid, &p);
    if (rc != DB_OK) return rc;

    int idx = leaf_find(p, key);
    if (idx < 0) {
        bp_unpin(bt->bp, bt->table, leaf_pid, false);
        return DB_ERR_NOT_FOUND;
    }

    /* Remove: shift the slot array left and reclaim the data space.
     * We do a simple compaction: move the slot entry and leave the record data
     * as dead space.  A periodic vacuum would reclaim it; for now it is fine
     * for this implementation. */
    page_header_t *h = page_hdr(p);
    leaf_slot_t   *slots = leaf_slots(p);
    int n = h->num_slots;

    /* Shift slots */
    memmove(&slots[idx], &slots[idx + 1], (n - idx - 1) * sizeof(leaf_slot_t));
    h->num_slots--;
    h->free_start -= sizeof(leaf_slot_t);

    /* If the removed record was at the bottom of the data area, reclaim */
    /* (Simplified: just leave dead bytes — they are reclaimed on page split/merge) */

    p->dirty = true;
    bp_unpin(bt->bp, bt->table, leaf_pid, true);
    return DB_OK;
}

/* ─── Scan (range query) ─────────────────────────────────────────────────── */

db_result_t btree_scan(btree_t *bt, int64_t key_min, int64_t key_max,
                       btree_scan_cb cb, void *ctx) {
    /* Find the leftmost leaf that might contain key_min */
    page_id_t leaf_pid;
    db_result_t rc = find_leaf(bt, key_min, &leaf_pid);
    if (rc != DB_OK) return rc;

    /* Walk the leaf chain */
    while (leaf_pid != INVALID_PAGE_ID) {
        page_t *p;
        rc = bp_pin(bt->bp, bt->table, leaf_pid, &p);
        if (rc != DB_OK) return rc;

        page_header_t *h     = page_hdr(p);
        leaf_slot_t   *slots = leaf_slots(p);
        int n = h->num_slots;
        bool stop = false;

        for (int i = 0; i < n && !stop; i++) {
            int64_t k;
            memcpy(&k, p->data + slots[i].offset, sizeof(int64_t));

            if (k > key_max) { stop = true; break; }
            if (k < key_min) continue;

            uint16_t data_len = (uint16_t)(slots[i].length - sizeof(int64_t));
            const uint8_t *data = p->data + slots[i].offset + sizeof(int64_t);

            if (!cb(k, data, data_len, ctx)) { stop = true; break; }
        }

        page_id_t next = h->next_page;
        bp_unpin(bt->bp, bt->table, leaf_pid, false);

        if (stop) break;
        leaf_pid = next;
    }
    return DB_OK;
}
