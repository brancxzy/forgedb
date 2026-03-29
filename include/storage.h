/*
 * storage.h — page manager, buffer pool, and B+ tree declarations
 *
 * The storage layer sits at the bottom of the ForgeDB stack.  It exposes:
 *
 *   PageManager  – raw page I/O against a single table file
 *   BufferPool   – an LRU cache of fixed-size pages shared by all tables
 *   BTree        – a B+ tree built on top of buffered pages
 *
 * Callers above this layer never touch file descriptors or raw bytes directly;
 * they always go through the buffer pool.
 */

#ifndef FORGEDB_STORAGE_H
#define FORGEDB_STORAGE_H

#include "common.h"

/* ═══════════════════════════════════════════════════════════════════════════
 * PAGE LAYOUT
 * ═══════════════════════════════════════════════════════════════════════════
 *
 * Every page is PAGE_SIZE (4096) bytes.  The first sizeof(page_header_t)
 * bytes are a fixed header; the rest is the "body" whose interpretation
 * depends on page_type.
 *
 * Page types:
 *   PAGE_FREE      – not yet allocated (all zeros)
 *   PAGE_META      – page 0 of every table file, stores file-level metadata
 *   PAGE_INTERNAL  – B+ tree internal (routing) node
 *   PAGE_LEAF      – B+ tree leaf node, stores actual row data
 */

typedef enum {
    PAGE_FREE     = 0,
    PAGE_META     = 1,
    PAGE_INTERNAL = 2,
    PAGE_LEAF     = 3,
} page_type_t;

/*
 * page_header_t — 32-byte header at the start of every page.
 *
 * For leaf pages:
 *   num_slots      = number of (slot_offset, slot_len) entries in the slot array
 *   free_start     = byte offset just past the last slot entry (grows →)
 *   free_end       = byte offset of the last written record (grows ←)
 *   next_page      = page_id of the next leaf (leaf chaining for range scans)
 *
 * For internal pages:
 *   num_slots      = number of keys stored
 *   free_start / free_end unused (keys/ptrs are packed tightly after header)
 *   next_page      = INVALID_PAGE_ID
 */
typedef struct __attribute__((packed)) {
    page_id_t   page_id;       /*  4 bytes */
    uint8_t     page_type;     /*  1 byte  */
    uint8_t     flags;         /*  1 byte  (reserved)  */
    uint16_t    num_slots;     /*  2 bytes */
    uint16_t    free_start;    /*  2 bytes – offset where free area begins */
    uint16_t    free_end;      /*  2 bytes – offset where free area ends   */
    page_id_t   next_page;     /*  4 bytes – leaf chain / INVALID          */
    page_id_t   parent_page;   /*  4 bytes – INVALID for root              */
    lsn_t       page_lsn;      /*  8 bytes – LSN of last WAL record that   */
                               /*            modified this page            */
    uint8_t     _pad[4];       /*  4 bytes – round to 32                   */
} page_header_t;

#define PAGE_HEADER_SIZE  sizeof(page_header_t)  /* must be 32 */
#define PAGE_BODY_SIZE    (PAGE_SIZE - PAGE_HEADER_SIZE)

/* A page in memory: the raw bytes plus a dirty / pin-count metadata word
 * maintained by the buffer pool. */
typedef struct {
    uint8_t  data[PAGE_SIZE];   /* raw page bytes including header */
    bool     dirty;
    int      pin_count;
    page_id_t page_id;          /* cached for fast lookup (mirrors header) */
} page_t;

static inline page_header_t *page_hdr(page_t *p) {
    return (page_header_t *)p->data;
}
static inline uint8_t *page_body(page_t *p) {
    return p->data + PAGE_HEADER_SIZE;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * PAGE MANAGER — raw file I/O
 * ═══════════════════════════════════════════════════════════════════════════
 *
 * Each table file is a flat array of PAGE_SIZE-byte pages.  Page 0 is always
 * the META page that records the next available page_id and the B+ tree root.
 */
typedef struct {
    int       fd;                     /* file descriptor for the table file */
    char      path[256];              /* path to the .tbl file              */
    uint32_t  num_pages;              /* total pages currently allocated    */
} page_manager_t;

/* Meta page body layout (sits in page 0, immediately after the header) */
typedef struct __attribute__((packed)) {
    uint32_t   num_pages;      /* total pages in file                     */
    page_id_t  root_page;      /* B+ tree root page_id                    */
    rowid_t    next_rowid;     /* auto-increment counter                  */
    uint8_t    _pad[4];
} meta_body_t;

db_result_t pm_open(page_manager_t *pm, const char *path);
void        pm_close(page_manager_t *pm);
db_result_t pm_read_page(page_manager_t *pm, page_id_t pid, page_t *out);
db_result_t pm_write_page(page_manager_t *pm, const page_t *p);
db_result_t pm_alloc_page(page_manager_t *pm, page_id_t *out_pid);
db_result_t pm_read_meta(page_manager_t *pm, meta_body_t *out);
db_result_t pm_write_meta(page_manager_t *pm, const meta_body_t *m);

/* ═══════════════════════════════════════════════════════════════════════════
 * BUFFER POOL — LRU page cache
 * ═══════════════════════════════════════════════════════════════════════════
 *
 * The buffer pool holds BUFFER_POOL_SIZE frames in memory.  Pages are
 * identified by (table_name, page_id).  The pool uses a clock / second-chance
 * algorithm for eviction.
 *
 * API:
 *   bp_pin   – fetch a page (loads from disk if not cached), increments pin
 *   bp_unpin – decrement pin; if dirty=true marks the frame dirty
 *   bp_flush – write all dirty frames to disk
 */

#define BUFFER_POOL_SIZE  64   /* number of frames in the pool */

typedef struct {
    page_id_t   page_id;
    char        table[MAX_TABLE_NAME];
} frame_key_t;

typedef struct {
    page_t      page;
    frame_key_t key;
    bool        valid;
    bool        ref_bit;   /* for clock eviction */
} frame_t;

typedef struct {
    frame_t         frames[BUFFER_POOL_SIZE];
    int             clock_hand;    /* current eviction candidate */
    page_manager_t *managers[MAX_TABLES];
    char            mgr_names[MAX_TABLES][MAX_TABLE_NAME];
    int             num_managers;
} buffer_pool_t;

buffer_pool_t *bp_create(void);
void           bp_destroy(buffer_pool_t *bp);
db_result_t    bp_register_table(buffer_pool_t *bp, const char *table,
                                 page_manager_t *pm);
db_result_t    bp_pin(buffer_pool_t *bp, const char *table,
                      page_id_t pid, page_t **out);
db_result_t    bp_unpin(buffer_pool_t *bp, const char *table,
                        page_id_t pid, bool dirty);
db_result_t    bp_flush_table(buffer_pool_t *bp, const char *table);
db_result_t    bp_flush_all(buffer_pool_t *bp);
db_result_t    bp_alloc_page(buffer_pool_t *bp, const char *table,
                             page_id_t *out_pid, page_t **out_page);
page_manager_t *bp_get_manager(buffer_pool_t *bp, const char *table);

/* ═══════════════════════════════════════════════════════════════════════════
 * B+ TREE
 * ═══════════════════════════════════════════════════════════════════════════
 *
 * The B+ tree uses int64 keys (the table's primary key / rowid).
 *
 * Internal page body layout:
 *   [num_keys: 2][key_0..key_{n-1}: 8 each][ptr_0..ptr_n: 4 each]
 *
 * Leaf page body layout — slotted page:
 *   [slot_0: {offset:2, len:2}] ... [slot_{n-1}]   <- grows forward
 *   [ -------- free space -------- ]
 *   [record_{n-1}] ... [record_0]                   <- grows backward
 *
 *   Each record: [key:8][data: variable-length row bytes]
 *
 * Leaves are chained via page_header_t.next_page for ordered scans.
 */

/* How many keys fit in one internal node */
#define BTREE_INTERNAL_MAX_KEYS  \
    (int)(((PAGE_BODY_SIZE - 2 - 4) / (8 + 4)))   /* (body - num_keys - extra_ptr) / (key+ptr) */

/* Leaf slot descriptor (4 bytes, packed in the body from offset 0) */
typedef struct __attribute__((packed)) {
    uint16_t offset;   /* byte offset from start of page (not body!) */
    uint16_t length;   /* total record length in bytes                */
} leaf_slot_t;

typedef struct {
    buffer_pool_t *bp;
    char           table[MAX_TABLE_NAME];
    page_id_t      root_page;    /* may change when root is split */
} btree_t;

/* Callback used by btree_scan; return false to stop the scan early */
typedef bool (*btree_scan_cb)(int64_t key, const uint8_t *data, uint16_t len,
                               void *ctx);

db_result_t btree_init(btree_t *bt, buffer_pool_t *bp, const char *table,
                       page_id_t root);
db_result_t btree_insert(btree_t *bt, int64_t key,
                         const uint8_t *data, uint16_t data_len);
db_result_t btree_search(btree_t *bt, int64_t key,
                         uint8_t *buf, uint16_t buf_size, uint16_t *out_len);
db_result_t btree_delete(btree_t *bt, int64_t key);
db_result_t btree_scan(btree_t *bt, int64_t key_min, int64_t key_max,
                       btree_scan_cb cb, void *ctx);

/* expose so the executor can persist the new root after splits */
page_id_t   btree_root(const btree_t *bt);

#endif /* FORGEDB_STORAGE_H */
