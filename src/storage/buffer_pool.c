/*
 * buffer_pool.c — LRU / clock-sweep buffer pool
 *
 * All page accesses go through bp_pin / bp_unpin.  Pages are identified by
 * (table_name, page_id).  A frame is evicted only when its pin count is 0.
 *
 * The clock algorithm gives each frame a "reference bit".  When we need to
 * evict, we sweep the clock hand: if ref_bit is set, clear it and advance;
 * if ref_bit is clear and pin_count == 0, evict that frame.
 */

#include "storage.h"

/* ─── Create / destroy ──────────────────────────────────────────────────── */

buffer_pool_t *bp_create(void) {
    buffer_pool_t *bp = calloc(1, sizeof(buffer_pool_t));
    if (!bp) return NULL;
    bp->clock_hand = 0;
    return bp;
}

void bp_destroy(buffer_pool_t *bp) {
    if (!bp) return;
    bp_flush_all(bp);
    /* close managers */
    for (int i = 0; i < bp->num_managers; i++) {
        pm_close(bp->managers[i]);
        free(bp->managers[i]);
    }
    free(bp);
}

/* ─── Table registration ────────────────────────────────────────────────── */

db_result_t bp_register_table(buffer_pool_t *bp, const char *table,
                               page_manager_t *pm) {
    /* Check for duplicate */
    for (int i = 0; i < bp->num_managers; i++)
        if (strcmp(bp->mgr_names[i], table) == 0) return DB_OK;

    if (bp->num_managers >= MAX_TABLES) return DB_ERR_FULL;
    strncpy(bp->mgr_names[bp->num_managers], table, MAX_TABLE_NAME - 1);
    bp->managers[bp->num_managers] = pm;
    bp->num_managers++;
    return DB_OK;
}

page_manager_t *bp_get_manager(buffer_pool_t *bp, const char *table) {
    for (int i = 0; i < bp->num_managers; i++)
        if (strcmp(bp->mgr_names[i], table) == 0)
            return bp->managers[i];
    return NULL;
}

/* ─── Frame lookup ──────────────────────────────────────────────────────── */

static frame_t *find_frame(buffer_pool_t *bp, const char *table,
                            page_id_t pid) {
    for (int i = 0; i < BUFFER_POOL_SIZE; i++) {
        frame_t *f = &bp->frames[i];
        if (f->valid && f->key.page_id == pid &&
            strcmp(f->key.table, table) == 0)
            return f;
    }
    return NULL;
}

/* ─── Eviction (clock sweep) ────────────────────────────────────────────── */

static db_result_t evict_frame(buffer_pool_t *bp, int *out_idx) {
    /* Two passes: first clear ref bits, second evict an unpinned frame */
    for (int pass = 0; pass < 2 * BUFFER_POOL_SIZE; pass++) {
        frame_t *f = &bp->frames[bp->clock_hand];

        if (!f->valid || f->page.pin_count == 0) {
            if (f->valid && f->page.dirty) {
                /* Write dirty page back to disk before evicting */
                page_manager_t *pm = bp_get_manager(bp, f->key.table);
                if (pm) pm_write_page(pm, &f->page);
            }
            *out_idx = bp->clock_hand;
            bp->clock_hand = (bp->clock_hand + 1) % BUFFER_POOL_SIZE;
            return DB_OK;
        }

        /* Pinned or referenced: give a second chance */
        if (f->ref_bit) {
            f->ref_bit = false;
        }
        bp->clock_hand = (bp->clock_hand + 1) % BUFFER_POOL_SIZE;
    }
    return DB_ERR_FULL;   /* every frame is pinned — very unusual */
}

/* ─── Pin / unpin ───────────────────────────────────────────────────────── */

db_result_t bp_pin(buffer_pool_t *bp, const char *table,
                   page_id_t pid, page_t **out) {
    /* Already in pool? */
    frame_t *f = find_frame(bp, table, pid);
    if (f) {
        f->page.pin_count++;
        f->ref_bit = true;
        *out = &f->page;
        return DB_OK;
    }

    /* Need to load from disk — find a victim frame */
    int idx;
    db_result_t rc = evict_frame(bp, &idx);
    if (rc != DB_OK) return rc;

    page_manager_t *pm = bp_get_manager(bp, table);
    if (!pm) return DB_ERR_NOT_FOUND;

    f = &bp->frames[idx];
    rc = pm_read_page(pm, pid, &f->page);
    if (rc != DB_OK) return rc;

    strncpy(f->key.table, table, MAX_TABLE_NAME - 1);
    f->key.table[MAX_TABLE_NAME - 1] = '\0';
    f->key.page_id      = pid;
    f->valid            = true;
    f->ref_bit          = true;
    f->page.pin_count   = 1;
    f->page.dirty       = false;
    f->page.page_id     = pid;

    *out = &f->page;
    return DB_OK;
}

db_result_t bp_unpin(buffer_pool_t *bp, const char *table,
                     page_id_t pid, bool dirty) {
    frame_t *f = find_frame(bp, table, pid);
    if (!f) return DB_ERR_NOT_FOUND;

    if (f->page.pin_count > 0)
        f->page.pin_count--;

    if (dirty) f->page.dirty = true;
    return DB_OK;
}

/* ─── Flush ─────────────────────────────────────────────────────────────── */

db_result_t bp_flush_table(buffer_pool_t *bp, const char *table) {
    page_manager_t *pm = bp_get_manager(bp, table);
    if (!pm) return DB_ERR_NOT_FOUND;

    for (int i = 0; i < BUFFER_POOL_SIZE; i++) {
        frame_t *f = &bp->frames[i];
        if (f->valid && strcmp(f->key.table, table) == 0 && f->page.dirty) {
            db_result_t rc = pm_write_page(pm, &f->page);
            if (rc != DB_OK) return rc;
            f->page.dirty = false;
        }
    }
    return DB_OK;
}

db_result_t bp_flush_all(buffer_pool_t *bp) {
    for (int i = 0; i < bp->num_managers; i++) {
        db_result_t rc = bp_flush_table(bp, bp->mgr_names[i]);
        if (rc != DB_OK) return rc;
    }
    return DB_OK;
}

/* ─── Allocate a new page through the buffer pool ───────────────────────── */

db_result_t bp_alloc_page(buffer_pool_t *bp, const char *table,
                          page_id_t *out_pid, page_t **out_page) {
    page_manager_t *pm = bp_get_manager(bp, table);
    if (!pm) return DB_ERR_NOT_FOUND;

    page_id_t new_pid;
    db_result_t rc = pm_alloc_page(pm, &new_pid);
    if (rc != DB_OK) return rc;

    /* Now pin the freshly allocated page */
    rc = bp_pin(bp, table, new_pid, out_page);
    if (rc != DB_OK) return rc;

    /* Zero out and set up header */
    memset((*out_page)->data, 0, PAGE_SIZE);
    page_hdr(*out_page)->page_id = new_pid;
    (*out_page)->dirty    = true;
    (*out_page)->page_id  = new_pid;

    *out_pid = new_pid;
    return DB_OK;
}
