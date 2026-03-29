/*
 * page.c — page manager: raw page I/O against table files
 *
 * A table file is a flat sequence of PAGE_SIZE-byte pages.  Page 0 is always
 * the META page.  This file handles only disk I/O; caching is the buffer
 * pool's job.
 */

#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/stat.h>
#include "storage.h"

/* ─── Open / close ──────────────────────────────────────────────────────── */

db_result_t pm_open(page_manager_t *pm, const char *path) {
    strncpy(pm->path, path, sizeof(pm->path) - 1);
    pm->path[sizeof(pm->path) - 1] = '\0';

    /* Open (or create) the table file */
    pm->fd = open(path, O_RDWR | O_CREAT, 0644);
    if (pm->fd < 0) {
        perror("pm_open: open");
        return DB_ERR_IO;
    }

    /* Determine the current number of pages */
    off_t file_size = lseek(pm->fd, 0, SEEK_END);
    if (file_size < 0) {
        perror("pm_open: lseek");
        close(pm->fd);
        return DB_ERR_IO;
    }

    if (file_size == 0) {
        /* Brand-new file: allocate page 0 (META) */
        pm->num_pages = 0;
        page_id_t meta_pid;
        db_result_t rc = pm_alloc_page(pm, &meta_pid);
        if (rc != DB_OK) return rc;
        DB_ASSERT(meta_pid == 0, "meta page must be page 0");

        /* Write a zeroed meta page with the correct type */
        page_t meta;
        memset(&meta, 0, sizeof(meta));
        page_hdr(&meta)->page_id   = 0;
        page_hdr(&meta)->page_type = PAGE_META;
        meta_body_t *mb = (meta_body_t *)page_body(&meta);
        mb->num_pages  = 1;
        mb->root_page  = INVALID_PAGE_ID;
        mb->next_rowid = 1;
        if (pm_write_page(pm, &meta) != DB_OK) return DB_ERR_IO;
    } else {
        pm->num_pages = (uint32_t)(file_size / PAGE_SIZE);
    }

    return DB_OK;
}

void pm_close(page_manager_t *pm) {
    if (pm->fd >= 0) {
        close(pm->fd);
        pm->fd = -1;
    }
}

/* ─── Read / write ──────────────────────────────────────────────────────── */

db_result_t pm_read_page(page_manager_t *pm, page_id_t pid, page_t *out) {
    if (pid >= pm->num_pages) return DB_ERR_NOT_FOUND;

    off_t offset = (off_t)pid * PAGE_SIZE;
    if (lseek(pm->fd, offset, SEEK_SET) < 0) return DB_ERR_IO;

    ssize_t n = read(pm->fd, out->data, PAGE_SIZE);
    if (n != PAGE_SIZE) return DB_ERR_IO;

    out->dirty     = false;
    out->pin_count = 0;
    out->page_id   = pid;
    return DB_OK;
}

db_result_t pm_write_page(page_manager_t *pm, const page_t *p) {
    off_t offset = (off_t)p->page_id * PAGE_SIZE;
    if (lseek(pm->fd, offset, SEEK_SET) < 0) return DB_ERR_IO;

    ssize_t n = write(pm->fd, p->data, PAGE_SIZE);
    if (n != PAGE_SIZE) return DB_ERR_IO;

    return DB_OK;
}

/* ─── Page allocation ───────────────────────────────────────────────────── */

db_result_t pm_alloc_page(page_manager_t *pm, page_id_t *out_pid) {
    page_id_t new_pid = pm->num_pages;

    /* Extend the file by one blank page */
    off_t offset = (off_t)new_pid * PAGE_SIZE;
    if (lseek(pm->fd, offset, SEEK_SET) < 0) return DB_ERR_IO;

    uint8_t zeros[PAGE_SIZE];
    memset(zeros, 0, PAGE_SIZE);
    ssize_t n = write(pm->fd, zeros, PAGE_SIZE);
    if (n != PAGE_SIZE) return DB_ERR_IO;

    pm->num_pages++;
    *out_pid = new_pid;
    return DB_OK;
}

/* ─── Meta page helpers ─────────────────────────────────────────────────── */

db_result_t pm_read_meta(page_manager_t *pm, meta_body_t *out) {
    page_t p;
    db_result_t rc = pm_read_page(pm, 0, &p);
    if (rc != DB_OK) return rc;
    memcpy(out, page_body(&p), sizeof(meta_body_t));
    return DB_OK;
}

db_result_t pm_write_meta(page_manager_t *pm, const meta_body_t *m) {
    page_t p;
    db_result_t rc = pm_read_page(pm, 0, &p);
    if (rc != DB_OK) return rc;
    memcpy(page_body(&p), m, sizeof(meta_body_t));
    p.page_id = 0;
    return pm_write_page(pm, &p);
}
