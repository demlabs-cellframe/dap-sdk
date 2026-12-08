/*
 * AUTHORS:
 * Ruslan R. (The BadAss SysMan) Laishev  <ruslan.laishev@demlabs.net>
 * DeM Labs Ltd.   https://demlabs.net
 * Copyright  (c) 2022
 * All rights reserved.

 This file is part of DAP SDK the open source project

 DAP SDK is free software: you can redistribute it and/or modify
 it under the terms of the GNU General Public License as published by
 the Free Software Foundation, either version 3 of the License, or
 (at your option) any later version.

 DAP is distributed in the hope that it will be useful,
 but WITHOUT ANY WARRANTY; without even the implied warranty of
 MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 GNU General Public License for more details.

 You should have received a copy of the GNU General Public License
 along with any DAP based project.  If not, see <http://www.gnu.org/licenses/>.


    DESCRIPTION: A database driver module provide an interface to MDBX API.
        https://gitflic.ru/project/erthink/libmdbx
        TG group: @libmdbx


    MODIFICATION HISTORY:

          4-MAY-2022    RRL Developing for actual version of the LibMDBX

         12-MAY-2022    RRL Finished developing of preliminary version

         19-MAY-2022    RRL Added routines' decsriptions

           1-JUN-2022   RRL Introduced dap_assert()

          18-JUL-2022   RRL Fixed unitialized l_obj_arr in the s_db_mdbx_read_store_obj()
 */

#include <stddef.h>
#include <string.h>
#include <dirent.h>
#include <pthread.h>
#include <sys/stat.h>
#include <errno.h>
#include <uthash.h>
#include <stdatomic.h>

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "dap_global_db.h"
#include "dap_config.h"
#include "dap_global_db_driver_mdbx.h"
#include "dap_hash.h"
#include "dap_strfuncs.h"
#include "dap_file_utils.h"
#include "dap_common.h"
#include "dap_sign.h"
#include "dap_global_db_pkt.h"

#include "mdbx.h"                                                           /* LibMDBX API */
#define LOG_TAG "dap_global_db_mdbx"
#define DAP_GLOBAL_DB_TYPE_CURRENT DAP_GLOBAL_DB_TYPE_MDBX

/** Struct for a MDBX DB context */
typedef struct __db_ctx__ {
        size_t  namelen;                                                    /* Group name length */
        char name[DAP_GLOBAL_DB_GROUP_NAME_SIZE_MAX + 1];                   /* Group's name */
        MDBX_dbi    dbi;                                                    /* MDBX's internal context id */
        struct __db_ctx__ *pending_next;                                    /* link while the creating txn runs */
        UT_hash_handle hh;
} dap_db_ctx_t;

/*
 * MDBX record structure
 */
struct DAP_ALIGN_PACKED driver_record {                                     /* Timestamp and CRC is the driver key of the record, packed in big-endian format */
    uint64_t        key_len;                                                /* Legth of global DB text key part */
    uint64_t        value_len;                                              /* Length of value part */
    uint64_t        sign_len;                                               /* Size control */
    uint8_t         flags;                                                  /* Flag of the record : see RECORD_FLAGS enums */
    byte_t          key_n_value_n_sign[];                                   /* Serialized form */
};


static char s_db_path[MAX_PATH];                                            /* A root directory for the MDBX files */

/* Forward declarations of action routines */
static int              s_db_mdbx_deinit();
static int              s_db_mdbx_flush(void);
static int              s_db_mdbx_apply_store_obj(dap_store_obj_t *a_store_obj);
static dap_store_obj_t  *s_db_mdbx_read_last_store_obj(const char* a_group, bool a_with_holes);
static dap_store_obj_t  *s_db_mdbx_read_store_obj_below_timestamp(const char *a_group, dap_nanotime_t a_timestamp, size_t * a_count);
static dap_global_db_pkt_pack_t *s_db_mdbx_get_by_hash(const char *a_group, dap_global_db_driver_hash_t *a_hashes, size_t a_count);
static bool             s_db_mdbx_is_obj(const char *a_group, const char *a_key);
static bool             s_db_mdbx_is_hash(const char *a_group, dap_global_db_driver_hash_t a_hash);
static dap_store_obj_t  *s_db_mdbx_read_store_obj(const char *a_group, const char *a_key, size_t *a_count_out, bool a_with_holes);
static void             *s_db_mdbx_read_cond(const char *a_group, dap_global_db_driver_hash_t a_hash_from, size_t *a_count_out, bool a_keys_only_read, bool a_with_holes, bool a_prev);
static inline dap_global_db_hash_pkt_t *s_db_mdbx_read_hashes(const char *a_group, dap_global_db_driver_hash_t a_hash_from)
{
    return s_db_mdbx_read_cond(a_group, a_hash_from, NULL, true, true, false);
}
static inline dap_store_obj_t *s_db_mdbx_read_cond_store_obj(const char *a_group, dap_global_db_driver_hash_t a_hash_from, size_t *a_count_out, bool a_with_holes)
{
    return s_db_mdbx_read_cond(a_group, a_hash_from, a_count_out, false, a_with_holes, false);
}
static size_t           s_db_mdbx_read_count_store(const char *a_group, dap_global_db_driver_hash_t a_hash_from, bool a_with_holes);
static dap_list_t       *s_db_mdbx_get_groups_by_mask(const char *a_group_mask);
static int              s_db_mdbx_txn_start();
static int              s_db_mdbx_txn_end(bool a_commit);


static MDBX_env *s_mdbx_env;                                                /* MDBX's context area */
static char s_subdir [] = "";                                               /* Name of subdir for the MDBX's database files */

static char s_db_master_tbl [] = "MDBX$MASTER";                             /* A name of master table in the MDBX
                                                                              to keep and maintains application level information */
static MDBX_dbi s_db_master_dbi;                                            /* A handle of the MDBX' DBI of the master subDB */
static _Thread_local MDBX_txn *s_txn = NULL;

/*
 * dbi registry: group name -> shared MDBX dbi handle.
 *
 * libmdbx forbids mdbx_dbi_open() from concurrent transactions, and a handle
 * opened inside a transaction is only private to that transaction until it
 * commits. The driver used to call mdbx_dbi_open() on every operation from
 * every thread with its own transaction, which corrupted the DBI table -
 * observed as MDBX_BAD_DBI ("changed by another thread/transaction") and
 * groups silently receiving each other's records. Now:
 *   - reads/lookups only consult this registry (never dbi_open);
 *   - a group is opened exactly once, inside the write transaction that
 *     creates it (a dedicated transaction when there is none), and enters
 *     the registry when that transaction commits;
 *   - concurrent creators of the same new group wait for the first one
 *     instead of racing their own mdbx_dbi_open().
 */
static dap_db_ctx_t *s_dbi_registry = NULL;
static pthread_mutex_t s_dbi_registry_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_dbi_registry_cond = PTHREAD_COND_INITIALIZER;
static _Thread_local dap_db_ctx_t *s_dbi_pending = NULL;   /* opened by the current txn, not yet committed */
/* Process-wide set of group names with an open-but-uncommitted handle. The old
 * _Thread_local-only pending check could not see another thread's in-flight
 * creation, so two threads could race mdbx_dbi_open() for the same group —
 * the exact DBI-table corruption this registry exists to prevent. */
typedef struct dap_db_pending_name {
    char name[DAP_GLOBAL_DB_GROUP_NAME_SIZE_MAX + 1];
    UT_hash_handle hh;
} dap_db_pending_name_t;
static dap_db_pending_name_t *s_dbi_pending_names = NULL;  /* guarded by s_dbi_registry_lock */
/* Serializes group creation entry-to-exit so at most one thread runs
 * mdbx_dbi_open() for any group at a time. Never taken together with
 * s_dbi_registry_lock in the reverse order (registry lock is only acquired
 * while already holding this one). */
static pthread_mutex_t s_dbi_create_lock = PTHREAD_MUTEX_INITIALIZER;

/*
 *  DESCRIPTION: Validate that a buffer contains a valid group name.
 *      Must be non-empty, contain only printable ASCII (0x21..0x7E),
 *      and be null-terminated within the given length.
 */
static bool s_is_valid_group_name(const void *a_data, size_t a_len)
{
    if (!a_data || a_len < 2 || a_len > DAP_GLOBAL_DB_GROUP_NAME_SIZE_MAX + 1)
        return false;
    const uint8_t *l_bytes = (const uint8_t *)a_data;
    if (l_bytes[a_len - 1] != '\0')
        return false;
    for (size_t i = 0; i < a_len - 1; i++) {
        if (l_bytes[i] < 0x21 || l_bytes[i] > 0x7E)
            return false;
    }
    return true;
}

/*
 *  DESCRIPTION: Check MDBX$MASTER integrity and rebuild from MDBX's internal
 *      MAIN DBI catalog if corrupted entries are detected. The MAIN DBI is the
 *      authoritative source of truth for subDB names.
 *
 *  RETURNS:
 *       0  - no corruption detected
 *      >0  - number of groups recovered
 *      <0  - error
 */
static int s_db_mdbx_check_and_repair_master(void)
{
int     rc;
MDBX_txn    *l_txn = NULL;
MDBX_cursor *l_cursor = NULL;
MDBX_val    l_key, l_data;
int         l_total = 0, l_corrupted = 0;

    /* Phase 1: read-only scan for corrupted entries */
    if (MDBX_SUCCESS != (rc = mdbx_txn_begin(s_mdbx_env, NULL, MDBX_TXN_RDONLY, &l_txn)))
        return  log_it(L_ERROR, "Repair: mdbx_txn_begin: (%d) %s", rc, mdbx_strerror(rc)), -EIO;

    if (MDBX_SUCCESS != (rc = mdbx_cursor_open(l_txn, s_db_master_dbi, &l_cursor))) {
        mdbx_txn_abort(l_txn);
        return  log_it(L_ERROR, "Repair: mdbx_cursor_open: (%d) %s", rc, mdbx_strerror(rc)), -EIO;
    }

    while (!(rc = mdbx_cursor_get(l_cursor, &l_key, &l_data, MDBX_NEXT))) {
        l_total++;
        if (!s_is_valid_group_name(l_data.iov_base, l_data.iov_len)) {
            if (!l_corrupted)
                log_it(L_WARNING, "--- Corrupted MDBX$MASTER entries detected ---");
            log_it(L_WARNING, "MDBX$MASTER entry #%d [%zu bytes]: non-ASCII or malformed name",
                   l_total - 1, l_data.iov_len);
            l_corrupted++;
        }
    }
    mdbx_cursor_close(l_cursor);
    if (rc != MDBX_NOTFOUND) {
        mdbx_txn_abort(l_txn);
        return log_it(L_ERROR, "Repair: cannot scan MASTER: (%d) %s", rc, mdbx_strerror(rc)), -EIO;
    }

    if (!l_corrupted) {
        if (MDBX_SUCCESS != (rc = mdbx_txn_abort(l_txn)))
            return log_it(L_ERROR, "Repair: cannot end MASTER scan: (%d) %s", rc, mdbx_strerror(rc)), -EIO;
        log_it(L_NOTICE, "MDBX$MASTER integrity check passed: all %d entries valid", l_total);
        return  0;
    }
    log_it(L_WARNING, "MDBX$MASTER: %d of %d entries corrupted, rebuilding from MDBX catalog...",
           l_corrupted, l_total);

    /* Phase 2a: collect valid subDB names from MAIN DBI (authoritative catalog) */
    MDBX_dbi l_main_dbi;
    if (MDBX_SUCCESS != (rc = mdbx_dbi_open(l_txn, NULL, 0, &l_main_dbi))) {
        mdbx_txn_abort(l_txn);
        return  log_it(L_ERROR, "Repair: cannot open MAIN DBI: (%d) %s", rc, mdbx_strerror(rc)), -EIO;
    }
    if (MDBX_SUCCESS != (rc = mdbx_cursor_open(l_txn, l_main_dbi, &l_cursor))) {
        mdbx_txn_abort(l_txn);
        return  log_it(L_ERROR, "Repair: mdbx_cursor_open(MAIN): (%d) %s", rc, mdbx_strerror(rc)), -EIO;
    }

    dap_list_t  *l_names = NULL;
    int         l_catalog_count = 0;
    char        l_name_buf[DAP_GLOBAL_DB_GROUP_NAME_SIZE_MAX + 1];

    while (!(rc = mdbx_cursor_get(l_cursor, &l_key, &l_data, MDBX_NEXT))) {
        if (!l_key.iov_len || l_key.iov_len > DAP_GLOBAL_DB_GROUP_NAME_SIZE_MAX)
            continue;
        memcpy(l_name_buf, l_key.iov_base, l_key.iov_len);
        l_name_buf[l_key.iov_len] = '\0';

        if (!strcmp(l_name_buf, s_db_master_tbl))
            continue;
        if (!s_is_valid_group_name(l_name_buf, l_key.iov_len + 1)) {
            log_it(L_ERROR, "MAIN DBI catalog also contains corrupted entry [%zu bytes], skipping",
                   l_key.iov_len);
            continue;
        }
        dap_list_t *l_entry = DAP_NEW_Z(dap_list_t);
        if (!l_entry || !(l_entry->data = dap_strdup(l_name_buf))) {
            DAP_DELETE(l_entry);
            rc = ENOMEM;
            break;
        }
        DL_PREPEND(l_names, l_entry);
        l_catalog_count++;
    }
    mdbx_cursor_close(l_cursor);
    int l_end_rc = mdbx_txn_abort(l_txn);
    int l_recovered = 0, l_result = -EIO;
    if (rc != MDBX_NOTFOUND || l_end_rc != MDBX_SUCCESS) {
        log_it(L_ERROR, "Repair: cannot scan MAIN: (%d) %s", rc, mdbx_strerror(rc != MDBX_NOTFOUND ? rc : l_end_rc));
        goto cleanup;
    }
    l_txn = NULL;

    log_it(L_NOTICE, "Found %d valid subDB names in MDBX internal catalog", l_catalog_count);

    /* Phase 2b: rebuild MDBX$MASTER in a write transaction */

    if (MDBX_SUCCESS != (rc = mdbx_txn_begin(s_mdbx_env, NULL, MDBX_TXN_READWRITE, &l_txn))) {
        log_it(L_ERROR, "Repair: mdbx_txn_begin(rw): (%d) %s", rc, mdbx_strerror(rc));
        goto cleanup;
    }

    if (MDBX_SUCCESS != (rc = mdbx_drop(l_txn, s_db_master_dbi, false))) {
        log_it(L_ERROR, "Repair: mdbx_drop(MASTER): (%d) %s", rc, mdbx_strerror(rc));
        mdbx_txn_abort(l_txn);
        goto cleanup;
    }

    for (dap_list_t *l_el = l_names; l_el; l_el = l_el->next) {
        const char *l_name = (const char *)l_el->data;
        size_t l_len = strlen(l_name) + 1;
        MDBX_val l_mk = { .iov_base = (void *)l_name, .iov_len = l_len };
        MDBX_val l_mv = l_mk;

        rc = mdbx_put(l_txn, s_db_master_dbi, &l_mk, &l_mv, MDBX_NOOVERWRITE);
        if (rc == MDBX_SUCCESS) {
            l_recovered++;
            log_it(L_NOTICE, "Recovered group '%s'", l_name);
        } else if (rc != MDBX_KEYEXIST) {
            log_it(L_ERROR, "Repair: mdbx_put('%s'): (%d) %s", l_name, rc, mdbx_strerror(rc));
        }
    }

    if (MDBX_SUCCESS != (rc = mdbx_txn_commit(l_txn))) {
        log_it(L_ERROR, "Repair: mdbx_txn_commit: (%d) %s", rc, mdbx_strerror(rc));
        goto cleanup;
    }
    log_it(L_WARNING, "MDBX$MASTER repair complete: recovered %d groups from MDBX catalog", l_recovered);
    l_result = l_recovered;

cleanup:
    {
        dap_list_t *l_el, *l_tmp;
        DL_FOREACH_SAFE(l_names, l_el, l_tmp) {
            DL_DELETE(l_names, l_el);
            DAP_DELETE(l_el->data);
            DAP_DELETE(l_el);
        }
    }
    return  l_result;
}


#ifdef  DAP_SYS_DEBUG   /* cmake ../ -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_FLAGS="-DDAP_SYS_DEBUG=1" */
/*
 *  DESCRIPTION: Dump all records from the table . Is supposed to be used at debug time.
 *
 *  INPUTS:
 *      a_db_ctx:   DB context
 *
 *  OUTPUTS:
 *      NONE:
 *
 *  RETURNS:
 *      NONE
 */
static void s_db_dump (dap_db_ctx_t *a_db_ctx)
{
int rc;
MDBX_val    l_key_iov, l_data_iov;
MDBX_cursor *l_cursor;
char    l_buf[1024] = {0};

    if ( MDBX_SUCCESS != (rc = mdbx_txn_begin(s_mdbx_env, NULL, MDBX_TXN_RDONLY, &a_db_ctx->txn)) )
        log_it(L_ERROR, "mdbx_txn_begin: (%d) %s", rc, mdbx_strerror(rc));
    else if ( MDBX_SUCCESS != (rc = mdbx_cursor_open(a_db_ctx->txn, a_db_ctx->dbi, &l_cursor)) )
        log_it(L_ERROR, "mdbx_cursor_open: (%d) %s", rc, mdbx_strerror(rc));
    else {
        while ( !(rc = mdbx_cursor_get (l_cursor, &l_key_iov, &l_data_iov, MDBX_NEXT )) )
            {
            rc = dap_bin2hex (l_buf, l_data_iov.iov_base, dap_min(l_data_iov.iov_len, 72) );

            debug_if(g_dap_global_db_debug_more, L_DEBUG, "[0:%zu]: '%.*s' = [0:%zu]: '%.*s'",
                    l_key_iov.iov_len, (int) l_key_iov.iov_len, (char *) l_key_iov.iov_base,
                    l_data_iov.iov_len, rc, l_buf);
            }
    }

    if (l_cursor)
        mdbx_cursor_close(l_cursor);

    if (a_db_ctx->txn)
        mdbx_txn_abort(a_db_ctx->txn);
}
#endif     /* DAP_SYS_DEBUG */

/*
 *   DESCRIPTION: Open or create (if a_flag=MDBX_CREATE) a DB context for a given group.
 *      Initialize an MDBX's internal context for the subDB (== a_group);
 *      Add new group/table name into the special MDBX subDB named MDBX$MASTER.
 *
 *   INPUTS:
 *      a_group:    A group name (in terms of MDBX it's subDB), ASCIZ
 *      a_flag:     A flag
 *
 *   OUTPUTS:
 *      NONE
 *
 *   RETURNS:
 *      A has been created DB Context
 *      NULL in case of error
 *
 */
// Returns a per-call copy of a registered context, or NULL when the group
// has no committed handle yet.
static dap_db_ctx_t *s_dbi_registry_get_locked(const char *a_group)
{
    dap_db_ctx_t *l_reg = NULL;
    HASH_FIND_STR(s_dbi_registry, a_group, l_reg);
    if (!l_reg)
        return NULL;
    dap_db_ctx_t *l_copy = DAP_NEW_Z(dap_db_ctx_t);
    if (l_copy) {
        l_copy->namelen = l_reg->namelen;
        memcpy(l_copy->name, l_reg->name, l_reg->namelen);
        l_copy->dbi = l_reg->dbi;
    }
    return l_copy;
}

static bool s_dbi_pending_contains(const char *a_group) /* s_dbi_registry_lock must be held */
{
    dap_db_pending_name_t *l_p = NULL;
    HASH_FIND_STR(s_dbi_pending_names, a_group, l_p);
    return l_p != NULL;
}

static void s_dbi_pending_add(const char *a_group) /* s_dbi_registry_lock must be held */
{
    dap_db_pending_name_t *l_p = NULL;
    HASH_FIND_STR(s_dbi_pending_names, a_group, l_p);
    if (l_p)
        return;
    l_p = DAP_NEW_Z(dap_db_pending_name_t);
    if (!l_p)
        return;
    snprintf(l_p->name, sizeof(l_p->name), "%s", a_group);
    HASH_ADD_STR(s_dbi_pending_names, name, l_p);
}

static void s_dbi_pending_del(const char *a_group) /* s_dbi_registry_lock must be held */
{
    dap_db_pending_name_t *l_p = NULL;
    HASH_FIND_STR(s_dbi_pending_names, a_group, l_p);
    if (l_p) {
        HASH_DEL(s_dbi_pending_names, l_p);
        DAP_DELETE(l_p);
    }
}

// Called from s_db_mdbx_txn_end() on a successful commit: the handles opened
// by this transaction are shared now and may serve every thread.
static void s_dbi_registry_commit_pending(void)
{
    if (!s_dbi_pending)
        return;
    pthread_mutex_lock(&s_dbi_registry_lock);
    dap_db_ctx_t *l_it = s_dbi_pending;
    s_dbi_pending = NULL;
    while (l_it) {
        dap_db_ctx_t *l_next = l_it->pending_next;
        l_it->pending_next = NULL;
        s_dbi_pending_del(l_it->name);       // visible to waiting creators no more
        dap_db_ctx_t *l_exist = NULL;
        HASH_FIND_STR(s_dbi_registry, l_it->name, l_exist);
        if (l_exist) {                       // someone won the race; keep theirs
            DAP_DELETE(l_it);
        } else {
            HASH_ADD_STR(s_dbi_registry, name, l_it);
        }
        l_it = l_next;
    }
    pthread_cond_broadcast(&s_dbi_registry_cond);
    pthread_mutex_unlock(&s_dbi_registry_lock);
}

// Aborted transaction: libmdbx closes the private handles itself, the
// descriptors with them.
static void s_dbi_registry_drop_pending(void)
{
    dap_db_ctx_t *l_it = s_dbi_pending;
    s_dbi_pending = NULL;
    pthread_mutex_lock(&s_dbi_registry_lock);
    while (l_it) {
        dap_db_ctx_t *l_next = l_it->pending_next;
        s_dbi_pending_del(l_it->name);
        DAP_DELETE(l_it);
        l_it = l_next;
    }
    pthread_cond_broadcast(&s_dbi_registry_cond);
    pthread_mutex_unlock(&s_dbi_registry_lock);
}

static dap_db_ctx_t *s_cre_db_ctx_for_group(const char *a_group, int a_flags, MDBX_txn *a_txn)
{
int rc;
dap_db_ctx_t *l_db_ctx = NULL;
size_t l_name_len;
MDBX_val    l_key_iov, l_data_iov;

    debug_if(g_dap_global_db_debug_more, L_DEBUG, "Init group/table '%s', flags: %#x ...", a_group, a_flags);

    if ( (l_name_len = strlen(a_group)) >(int) DAP_GLOBAL_DB_GROUP_NAME_SIZE_MAX )
        return  log_it(L_ERROR, "Group name '%s' is too long (%zu>%lu)", a_group, l_name_len, DAP_GLOBAL_DB_GROUP_NAME_SIZE_MAX), NULL;

    // One creator at a time process-wide; the previous TLS-only pending check
    // let two threads race mdbx_dbi_open() for the same new group
    pthread_mutex_lock(&s_dbi_create_lock);

    // A committed handle may already exist (registry), or a concurrent write
    // transaction may be opening this very group right now: wait for it
    // instead of racing a second mdbx_dbi_open() (see the registry comment).
    pthread_mutex_lock(&s_dbi_registry_lock);
    l_db_ctx = s_dbi_registry_get_locked(a_group);
    int l_wait_spins = 0;
    while (!l_db_ctx && s_dbi_pending_contains(a_group)) {
        if (++l_wait_spins > 600) {          // ~30s: a creator's txn is stuck
            log_it(L_CRITICAL, "Pending DBI creation for '%s' stuck, proceed on own risk", a_group);
            break;
        }
        struct timespec l_ts;
        clock_gettime(CLOCK_REALTIME, &l_ts);
        l_ts.tv_nsec += 50 * 1000 * 1000;
        if (l_ts.tv_nsec >= 1000000000) { l_ts.tv_sec++; l_ts.tv_nsec -= 1000000000; }
        pthread_cond_timedwait(&s_dbi_registry_cond, &s_dbi_registry_lock, &l_ts);
        l_db_ctx = s_dbi_registry_get_locked(a_group);
    }
    pthread_mutex_unlock(&s_dbi_registry_lock);
    if (l_db_ctx) {
        pthread_mutex_unlock(&s_dbi_create_lock);
        return l_db_ctx;
    }

    if ( !(l_db_ctx = DAP_NEW_Z(dap_db_ctx_t)) ) {
        pthread_mutex_unlock(&s_dbi_create_lock);
        return  log_it(L_ERROR, "Cannot allocate DB context for '%s', errno=%d", a_group, errno), NULL;
    }

    memcpy(l_db_ctx->name, a_group, l_db_ctx->namelen = l_name_len);

    MDBX_txn *l_txn = a_txn;
    if (!a_txn && MDBX_SUCCESS != (rc = mdbx_txn_begin(s_mdbx_env, NULL, 0, &l_txn)) ) {
        DAP_DEL_Z(l_db_ctx);
        pthread_mutex_unlock(&s_dbi_create_lock);
        return  log_it(L_CRITICAL, "mdbx_txn_begin: (%d) %s", rc, mdbx_strerror(rc)), NULL;
    }

    rc = mdbx_dbi_open(l_txn, a_group, a_flags, &l_db_ctx->dbi);
    if  ( MDBX_SUCCESS != rc ) {
        DAP_DEL_Z(l_db_ctx);
        pthread_mutex_unlock(&s_dbi_create_lock);
        return  log_it(L_CRITICAL, "mdbx_dbi_open: (%d) %s", rc, mdbx_strerror(rc)), NULL;
    }

    l_data_iov.iov_base =  l_key_iov.iov_base = l_db_ctx->name;
    l_data_iov.iov_len = l_key_iov.iov_len = l_db_ctx->namelen + 1;

    if (MDBX_SUCCESS != (rc = mdbx_put(l_txn, s_db_master_dbi, &l_key_iov, &l_data_iov, MDBX_NOOVERWRITE))
         && (rc != MDBX_KEYEXIST)) {
        log_it (L_ERROR, "mdbx_put: (%d) %s", rc, mdbx_strerror(rc));
        if (!a_txn && MDBX_SUCCESS != (rc = mdbx_txn_abort(l_txn)) ) {
            DAP_DEL_Z(l_db_ctx);
            pthread_mutex_unlock(&s_dbi_create_lock);
            return  log_it(L_CRITICAL, "mdbx_txn_abort: (%d) %s", rc, mdbx_strerror(rc)), NULL;
        }
        DAP_DEL_Z(l_db_ctx);
        pthread_mutex_unlock(&s_dbi_create_lock);
        return NULL;
    }

    if (!a_txn) {
        // Own transaction: after the commit the handle is shared - register it
        // right away and hand out a per-call copy.
        if (MDBX_SUCCESS != (rc = mdbx_txn_commit(l_txn)) ) {
            DAP_DEL_Z(l_db_ctx);
            pthread_mutex_unlock(&s_dbi_create_lock);
            return  log_it(L_CRITICAL, "mdbx_txn_commit: (%d) %s", rc, mdbx_strerror(rc)), NULL;
        }
        pthread_mutex_lock(&s_dbi_registry_lock);
        dap_db_ctx_t *l_exist = NULL;
        HASH_FIND_STR(s_dbi_registry, l_db_ctx->name, l_exist);
        if (!l_exist)
            HASH_ADD_STR(s_dbi_registry, name, l_db_ctx);
        else
            DAP_DELETE(l_db_ctx);
        dap_db_ctx_t *l_copy = s_dbi_registry_get_locked(a_group);
        pthread_cond_broadcast(&s_dbi_registry_cond);
        pthread_mutex_unlock(&s_dbi_registry_lock);
        pthread_mutex_unlock(&s_dbi_create_lock);
        return l_copy;
    }

    // Caller's transaction: the handle becomes shared when that transaction
    // commits (s_db_mdbx_txn_end moves it into the registry). Publish the
    // in-flight group name process-wide so concurrent creators wait for it.
    pthread_mutex_lock(&s_dbi_registry_lock);
    s_dbi_pending_add(a_group);
    pthread_mutex_unlock(&s_dbi_registry_lock);
    l_db_ctx->pending_next = s_dbi_pending;
    s_dbi_pending = l_db_ctx;
    dap_db_ctx_t *l_copy = DAP_NEW_Z(dap_db_ctx_t);
    if (l_copy) {
        l_copy->namelen = l_db_ctx->namelen;
        memcpy(l_copy->name, l_db_ctx->name, l_db_ctx->namelen);
        l_copy->dbi = l_db_ctx->dbi;
    }
    pthread_mutex_unlock(&s_dbi_create_lock);
    return l_copy;
}

/*
 *  DESCRIPTION: Action routine - cleanup this module's internal contexts, DB contexts hash table,
 *      close MDBX context. After call this routine any DB operation of this module is impossible.
 *      You must/can perfroms initialization.
 *
 *  INPUTS:
 *      NONE
 *
 *  OUTPUTS:
 *      NONE
 *
 *  RETURNS:
 *      0   - SUCCESS
 */

static  int s_db_mdbx_deinit(void)
{
    s_dbi_registry_drop_pending();
    pthread_mutex_lock(&s_dbi_registry_lock);
    dap_db_ctx_t *l_reg_ctx = NULL, *l_reg_tmp = NULL;
    HASH_ITER(hh, s_dbi_registry, l_reg_ctx, l_reg_tmp) {
        HASH_DEL(s_dbi_registry, l_reg_ctx);
        DAP_DELETE(l_reg_ctx);
    }
    pthread_mutex_unlock(&s_dbi_registry_lock);
    if (s_mdbx_env)
        mdbx_env_close(s_mdbx_env);

    return 0;
}

/*
 *  DESCRIPTION: Performs an initial module internal context creation and setup,
 *      Fill dispatch procedure table (a_drv_callback) by entries of this module;
 *      Create MDBX data files on the specified path, open MDBX context area;
 *      Load from the MDBX$MASTER table names of groups - create DB context
 *
 *      This is a first routine before any other calls of action routines in this module !!!
 *
 *
 *  INPUTS:
 *      a_mdbx_path:    A root directory for the MDBX database files
 *      a_drv_callback
 *
 *  IMPLICITE OUTPUTS:
 *      s_mdbx_env
 *
 *  RETURNS:
 *      0       - SUCCESS
 *      0>      - <errno>
 */

int dap_global_db_driver_mdbx_init(const char *a_mdbx_path, dap_global_db_driver_callbacks_t *a_drv_dpt)
{
int rc;
MDBX_txn    *l_txn;
MDBX_cursor *l_cursor;
MDBX_val    l_key_iov, l_data_iov;
dap_list_t  *l_slist = NULL;
char        *l_cp;
size_t     l_upper_limit_of_db_size = 16;
    // MB to B, default 4GB. The cast is not cosmetic: both operands are 32-bit, so a
    // limit of 4096 MB or more wrapped around and reached mdbx as 0 - every operator
    // who raised it above 4 GB silently got "no limit" instead of the number set, and
    // a node that kept the default stopped writing once the file reached 1 GB (the
    // whole 5.8 fleet hit the 1 GB latch: "GlobalDB write dropped (storage full)"
    // thousands of times per node; 4 GB covers service state growth comfortably now
    // that the ledger state lives in the flat-file snapshots, not in here).
    l_upper_limit_of_db_size = (size_t)0x100000 * dap_config_get_item_uint32_default(g_config,  "global_db", "mdbx_upper_limit_of_db_size", 4096);
    log_it(L_INFO, "Set MDBX Upper Limit of DB Size to %zu bytes", l_upper_limit_of_db_size);

    snprintf(s_db_path, sizeof(s_db_path), "%s/%s", a_mdbx_path, s_subdir );/* Make a path to MDBX root */
    dap_path_to_native_inplace(s_db_path);
    /* Strip trailing dir separator — MDBX/Wine chokes on paths like "C:\foo\bar\" */
    size_t l_path_len = strlen(s_db_path);
    while (l_path_len > 1 && DAP_IS_DIR_SEPARATOR(s_db_path[l_path_len - 1]))
        s_db_path[--l_path_len] = '\0';
    dap_mkdir_with_parents(s_db_path);                                      /* Create directory for the MDBX storage */

    log_it(L_NOTICE, "Directory '%s' will be used as an location for MDBX database files", s_db_path);
    s_mdbx_env = NULL;
    if ( MDBX_SUCCESS != (rc = mdbx_env_create(&s_mdbx_env)) )
        return  log_it(L_CRITICAL, "mdbx_env_create: (%d) %s", rc, mdbx_strerror(rc)), -ENOENT;

#if 0
    if ( g_dap_global_db_debug_more )
        mdbx_setup_debug	(	MDBX_LOG_VERBOSE, 0, 0);
#endif


    log_it(L_NOTICE, "Set maximum number of local groups: %lu", DAP_GLOBAL_DB_GROUPS_COUNT_MAX);
    dap_assert ( !(rc =  mdbx_env_set_maxdbs (s_mdbx_env, DAP_GLOBAL_DB_GROUPS_COUNT_MAX)) );/* Set maximum number of the file-tables (MDBX subDB)
                                                                              according to number of supported groups */

                                                                            /* We set "unlim" for all MDBX characteristics at the moment */
    MDBX_env_flags_t l_env_flags = MDBX_CREATE | MDBX_SAFE_NOSYNC;
#ifdef DAP_OS_WINDOWS
    bool l_is_wine = dap_is_wine();
    if (l_is_wine) {
        log_it(L_WARNING, "Running under Wine — applying MDBX compatibility workarounds");
        /* Wine cannot extend memory-mapped files (MDBX_UNABLE_EXTEND_MAPSIZE)
         * and lacks shared-memory/locking APIs (error 775), so pre-allocate
         * the full map and open in exclusive mode */
        rc = mdbx_env_set_geometry(s_mdbx_env,
                l_upper_limit_of_db_size, l_upper_limit_of_db_size,
                l_upper_limit_of_db_size, 0, 0, -1);
        l_env_flags |= MDBX_EXCLUSIVE;
    } else
#endif
        rc = mdbx_env_set_geometry(s_mdbx_env, -1, -1, l_upper_limit_of_db_size, -1, -1, -1);
    if (MDBX_SUCCESS != rc)
        return  log_it (L_CRITICAL, "mdbx_env_set_geometry (%s): (%d) %s", s_db_path, rc, mdbx_strerror(rc)),  -EINVAL;

    if ( MDBX_SUCCESS != (rc = mdbx_env_open(s_mdbx_env, s_db_path, l_env_flags, 0664)) )
        return  log_it (L_CRITICAL, "mdbx_env_open (%s): (%d) %s", s_db_path, rc, mdbx_strerror(rc)),  -EINVAL;

    // An existing environment keeps the geometry recorded in its meta pages, so the
    // limit set before the open applies only to a database this call creates. Without
    // this, raising mdbx_upper_limit_of_db_size on a node that already hit MAP_FULL
    // changed nothing: it kept reporting "storage full" with the new value in the log
    // until the database was thrown away. Re-apply it to the live environment; a
    // refusal (e.g. the configured upper is below the current file size) is logged and
    // the node keeps running with the stored geometry instead of failing to start.
    if (MDBX_SUCCESS != (rc = mdbx_env_set_geometry(s_mdbx_env, -1, -1,
                                                    l_upper_limit_of_db_size, -1, -1, -1)))
        log_it(L_WARNING, "mdbx_env_set_geometry after open (%s): (%d) %s - the database keeps "
               "the size limit it was created with", s_db_path, rc, mdbx_strerror(rc));
    else {
        MDBX_envinfo l_info;
        if (mdbx_env_info_ex(s_mdbx_env, NULL, &l_info, sizeof(l_info)) == MDBX_SUCCESS)
            log_it(L_NOTICE, "MDBX geometry applied to the open database: now %" DAP_UINT64_FORMAT_U
                   ", upper limit %" DAP_UINT64_FORMAT_U " bytes",
                   l_info.mi_geo.current, l_info.mi_geo.upper);
    }

    /*
     * Since MDBX don't maintain a list of subDB with public API, we will use a "MASTER Table",
     * be advised that this MASTER teble is not maintained accurately!!!
     *
     * So, Create (If)/Open a master DB (table) to keep  list of subDBs (group/table/subDB name)
    */
    if ( MDBX_SUCCESS != (rc = mdbx_txn_begin(s_mdbx_env, NULL, 0, &l_txn)) )
        return  log_it(L_CRITICAL, "mdbx_txn_begin: (%d) %s", rc, mdbx_strerror(rc)), -EIO;

    if ( MDBX_SUCCESS != (rc = mdbx_dbi_open(l_txn, s_db_master_tbl, MDBX_CREATE, &s_db_master_dbi)) )
        return  log_it(L_CRITICAL, "mdbx_dbi_open: (%d) %s", rc, mdbx_strerror(rc)), -EIO;

    dap_assert ( MDBX_SUCCESS == (rc = mdbx_txn_commit (l_txn)) );

    /* Check MDBX$MASTER integrity and repair from MDBX catalog if needed */
    s_db_mdbx_check_and_repair_master();

    /*
     * Run over records in the  MASTER table to get subDB names
     */
    if ( MDBX_SUCCESS != (rc = mdbx_txn_begin(s_mdbx_env, NULL, MDBX_TXN_RDONLY, &l_txn)) )
        log_it(L_ERROR, "mdbx_txn_begin: (%d) %s", rc, mdbx_strerror(rc));
    else if ( MDBX_SUCCESS != (rc = mdbx_cursor_open(l_txn, s_db_master_dbi, &l_cursor)) )
        log_it(L_ERROR, "mdbx_cursor_open: (%d) %s", rc, mdbx_strerror(rc));
    else{
        debug_if(g_dap_global_db_debug_more, L_DEBUG, "--- List of stored groups ---");

        for ( int i = 0;  !(rc = mdbx_cursor_get (l_cursor, &l_key_iov, &l_data_iov, MDBX_NEXT )); i++ )
            {
            debug_if(g_dap_global_db_debug_more, L_DEBUG, "MDBX SubDB #%03d [0:%zu]: '%.*s' = [0:%zu]: '%.*s'", i,
                    l_key_iov.iov_len, (int) l_key_iov.iov_len, (char *) l_key_iov.iov_base,
                    l_data_iov.iov_len, (int) l_data_iov.iov_len, (char *) l_data_iov.iov_base);

            /* Form a simple list of the group/table name to be used after */
            l_cp = dap_strdup(l_data_iov.iov_base);                         /* We expect an ASCIZ string as the table name */
            l_data_iov.iov_len = strlen(l_cp);
            l_slist = dap_list_append(l_slist, l_cp);
            }
        debug_if(g_dap_global_db_debug_more, L_DEBUG, "--- End-Of-List  ---");
        mdbx_cursor_close(l_cursor);
        }
    dap_assert ( MDBX_SUCCESS == mdbx_txn_commit (l_txn) );


    /* Run over the list and create/open group/tables and DB context ... */
    dap_list_t *l_el, *l_tmp;
    DL_FOREACH_SAFE(l_slist, l_el, l_tmp) {
        l_data_iov.iov_base = l_el->data;
        dap_db_ctx_t *l_db_ctx = s_cre_db_ctx_for_group(l_data_iov.iov_base, MDBX_CREATE, NULL);
        if (l_db_ctx)
            DAP_DELETE(l_db_ctx);
        DL_DELETE(l_slist, l_el);
        DAP_DELETE(l_el->data);
        DAP_DELETE(l_el);
    }

    /*
    ** Fill the Driver Interface Table
    */
    a_drv_dpt->apply_store_obj             = s_db_mdbx_apply_store_obj;
    a_drv_dpt->read_last_store_obj         = s_db_mdbx_read_last_store_obj;
    a_drv_dpt->read_store_obj_by_timestamp = s_db_mdbx_read_store_obj_below_timestamp;
    a_drv_dpt->get_by_hash                 = s_db_mdbx_get_by_hash;
    a_drv_dpt->read_store_obj              = s_db_mdbx_read_store_obj;
    a_drv_dpt->read_cond_store_obj         = s_db_mdbx_read_cond_store_obj;
    a_drv_dpt->read_hashes                 = s_db_mdbx_read_hashes;
    a_drv_dpt->read_count_store            = s_db_mdbx_read_count_store;
    a_drv_dpt->get_groups_by_mask          = s_db_mdbx_get_groups_by_mask;
    a_drv_dpt->is_obj                      = s_db_mdbx_is_obj;
    a_drv_dpt->is_hash                     = s_db_mdbx_is_hash;
    a_drv_dpt->deinit                      = s_db_mdbx_deinit;
    a_drv_dpt->flush                       = s_db_mdbx_flush;
    a_drv_dpt->transaction_start           = s_db_mdbx_txn_start;
    a_drv_dpt->transaction_end             = s_db_mdbx_txn_end;

    /*
     * MDBX support transactions but on the current circuimstance we will not get
     * advantages of using DB Driver level BEGIN/END transactions
     */
    a_drv_dpt->transaction_start   = NULL;
    a_drv_dpt->transaction_end     = NULL;

    return MDBX_SUCCESS;
}

/*
 *  DESCRIPTION: Open DBI for the specified group/table name.
 *      Caller must free the returned context with DAP_DELETE.
 *
 *  INPUTS:
 *      a_group:    Group/table name
 *      a_txn:      Transaction to use for opening DBI
 *
 *  OUTPUTS:
 *      NONE
 *
 *  RETURNS
 *      address of DB Context (must be freed by caller)
 *      NULL    - error opening DBI
 *
 */
static  dap_db_ctx_t  *s_get_db_ctx_for_group(const char *a_group, MDBX_txn *a_txn)
{
    (void) a_txn;   // lookups no longer need the caller's transaction
    if ( !a_group )
        return NULL;
    if ( strlen(a_group) > DAP_GLOBAL_DB_GROUP_NAME_SIZE_MAX )
        return log_it(L_ERROR, "Group name '%s' is too long", a_group), NULL;

    // Registry only - never mdbx_dbi_open() from a lookup (see the registry
    // comment): reopened handles from concurrent transactions corrupt the
    // MDBX DBI table and made groups receive each other's records.
    pthread_mutex_lock(&s_dbi_registry_lock);
    dap_db_ctx_t *l_db_ctx = s_dbi_registry_get_locked(a_group);
    pthread_mutex_unlock(&s_dbi_registry_lock);
    return l_db_ctx;
}

/*
 *  DESCRIPTION: Action routine - perform flushing action. Actualy MDBX internaly maintain processes of the flushing
 *      and other things related to  data integrity.
 *
 *  INPUTS:
 *      NONE
 *
 *  OUTPUTS:
 *      NONE
 *
 *  RETURNS:
 *      0 - SUCCESS
 */
static  int s_db_mdbx_flush(void)
{
    return  log_it(L_DEBUG, "Flushing resident part of the MDBX to disk"), 0;
}

/*
 *  DESCRIPTION: Action routine to read record from the table
 *
 *  INPUTS:
 *      a_group:    A group/table name to be looked in
 *      a_obj:      An address to the <store object> with the record
 *
 *  OUTPUTS:
 *      NONE
 *
 *  RETURNS:
 *      error code
 */
int s_fill_store_obj(const char *a_group, MDBX_val *a_key, MDBX_val *a_data, dap_store_obj_t *a_obj)
{
    dap_return_val_if_fail(a_group && a_key && a_data && a_obj, -1)
    /* Fill the <store obj> by data from the retrieved record */
    if (!dap_strlen(a_group))
        return log_it(L_ERROR, "Zero length of global DB group name"), -2;
    else
        a_obj->group = dap_strdup(a_group);
    if (!a_obj->group)
        return log_it(L_CRITICAL, "Cannot allocate a memory for store object group"), -3;

    if (a_key->iov_len != sizeof(dap_global_db_driver_hash_t)) {
        DAP_DELETE(a_obj->group);
        return log_it(L_ERROR, "Invalid length of global DB record key, expected %zu, got %zu",
                                                    sizeof(dap_global_db_driver_hash_t), a_key->iov_len), -4;
    }
    dap_global_db_driver_hash_t *l_driver_key = a_key->iov_base;
    a_obj->timestamp = be64toh(l_driver_key->bets);
    a_obj->crc = be64toh(l_driver_key->becrc);

    struct driver_record *l_record = a_data->iov_base;
    uint64_t l_sum = 0; // the three uint64 length fields can wrap a plain sum
    if (a_data->iov_len < sizeof(*l_record) ||
            __builtin_add_overflow(l_record->key_len, l_record->value_len, &l_sum) ||
            __builtin_add_overflow(l_sum, l_record->sign_len, &l_sum) ||
            l_sum > a_data->iov_len - sizeof(*l_record)) {
        DAP_DELETE(a_obj->group);
        return log_it(L_ERROR, "Corrupted global DB record internal value"), -6;
    }
    if (!l_record->key_len || !*l_record->key_n_value_n_sign) {
        DAP_DELETE(a_obj->group);
        return log_it(L_ERROR, "Ivalid driver record with zero text key length"), -9;
    }
    if ( !(a_obj->key = DAP_DUP_SIZE((char*)l_record->key_n_value_n_sign, l_record->key_len)) ) {
        DAP_DELETE(a_obj->group);
        return log_it(L_CRITICAL, "Cannot allocate a memory for store object key"), -5;
    }
    a_obj->value_len = l_record->value_len;
    a_obj->flags = l_record->flags;
        if (a_obj->value_len &&
            !(a_obj->value = DAP_DUP_SIZE(l_record->key_n_value_n_sign + l_record->key_len, a_obj->value_len))) {
        DAP_DEL_MULTY(a_obj->group, a_obj->key);
        return log_it(L_CRITICAL, "Cannot allocate a memory for store object value"), -7;
    }
    if (l_record->sign_len >= sizeof(dap_sign_t)) {
        dap_sign_t *l_sign = (dap_sign_t *)(l_record->key_n_value_n_sign + l_record->key_len + l_record->value_len);
        if (dap_sign_get_size(l_sign) != l_record->sign_len ||
                !(a_obj->sign = DAP_DUP_SIZE(l_sign, l_record->sign_len))) {
            DAP_DEL_MULTY(a_obj->group, a_obj->key, a_obj->value);
            if (dap_sign_get_size(l_sign) != l_record->sign_len)
                return log_it(L_ERROR, "Corrupted global DB record internal value"), -6;
            else
                return log_it(L_CRITICAL, "Cannot allocate a memory for store object value"), -8;
        }
    }
    return 0;
}

static int s_get_obj_by_text_key(MDBX_txn *a_txn, MDBX_dbi a_dbi, MDBX_val *a_key, MDBX_val *a_data, const char *a_text_key)
{
    int rc = 0;
    MDBX_cursor *l_cursor = NULL;
    if ( MDBX_SUCCESS != (rc = mdbx_cursor_open(a_txn, a_dbi, &l_cursor)) ) {
        log_it(L_ERROR, "mdbx_cursor_open: (%d) %s", rc, mdbx_strerror(rc));
        return rc;
    }
    if ( MDBX_SUCCESS != (rc = mdbx_cursor_get(l_cursor, a_key, a_data, MDBX_FIRST)) ) {
        if (rc != MDBX_NOTFOUND)
            log_it(L_ERROR, "mdbx_cursor_get: (%d) %s", rc, mdbx_strerror(rc));
        mdbx_cursor_close(l_cursor);
        return rc;
    }
    size_t l_key_len = strlen(a_text_key) + 1;
    do {
        struct driver_record *l_record = a_data->iov_base;
        // >=, not >: a record with an empty value and no sign - a hole left by a delete, or a
        // record written with an empty value - is exactly sizeof(driver_record) + key_len long.
        // Those are the records a with_holes read and a delete have to find; skipping them left
        // the key looking "present but unreadable", and the next write erased it as broken.
        if (a_data->iov_len >= sizeof(struct driver_record) + l_key_len &&
                l_key_len == l_record->key_len &&
                !memcmp(l_record->key_n_value_n_sign, a_text_key, l_key_len)) {
            mdbx_cursor_close(l_cursor);
            return MDBX_SUCCESS;
        }
    } while ( MDBX_SUCCESS == (rc = mdbx_cursor_get(l_cursor, a_key, a_data, MDBX_NEXT)) );
    mdbx_cursor_close(l_cursor);
    return MDBX_NOTFOUND;
}

DAP_STATIC_INLINE bool s_is_hole(struct driver_record *a_record)
{
    return a_record->flags & DAP_GLOBAL_DB_RECORD_DEL;
}

/*
 *  DESCRIPTION: Action routine - lookup in the group/table a last stored record (with the bigest Id).
 *      We mainatain internaly <id> of record (it's just sequence),
 *      so actualy we need to performs a full scan of the table to reach a record with the bigest <id>.
 *      In case of success create and return <store_object> for the has been found records.
 *
 *  INPUTS:
 *      a_group:    A group/table name to be scanned
 *
 *  OUTPUTS:
 *      NONE
 *
 *  RETURNS:
 *      An address to the <store object> with the record
 *      NULL - table is empty
 */
dap_store_obj_t *s_db_mdbx_read_last_store_obj(const char* a_group, bool a_with_holes)
{
int rc;
dap_db_ctx_t *l_db_ctx = NULL;
MDBX_val    l_key={0}, l_data={0};
MDBX_cursor *l_cursor = NULL;
dap_store_obj_t *l_obj = NULL;

     /* Sanity check for group/table */
    dap_return_val_if_fail(a_group, NULL);

    MDBX_txn *l_txn = s_txn;
    if (!s_txn && MDBX_SUCCESS != (rc = mdbx_txn_begin(s_mdbx_env, NULL, MDBX_TXN_RDONLY, &l_txn)) )
        return log_it (L_ERROR, "mdbx_txn_begin: (%d) %s", rc, mdbx_strerror(rc)), NULL;

    if ( !(l_db_ctx = s_get_db_ctx_for_group(a_group, l_txn)) )
        goto ret;

    if ( MDBX_SUCCESS != (rc = mdbx_cursor_open(l_txn, l_db_ctx->dbi, &l_cursor)) ) {
        log_it(L_ERROR, "mdbx_cursor_open: (%d) %s", rc, mdbx_strerror(rc));
        goto ret;
    }
    if ( MDBX_SUCCESS != (rc = mdbx_cursor_get(l_cursor, &l_key, &l_data, MDBX_LAST)) ) {
        if (rc != MDBX_NOTFOUND)
            log_it(L_ERROR, "mdbx_cursor_get: (%d) %s", rc, mdbx_strerror(rc));
        goto ret;                                                           /* Not found anything or error - return NULL */
    }

    if (!a_with_holes) {
        while (s_is_hole(l_data.iov_base)) {
            rc = mdbx_cursor_get(l_cursor, &l_key, &l_data, MDBX_PREV);
            if (rc != MDBX_SUCCESS) {
                if (rc != MDBX_NOTFOUND)
                    log_it(L_ERROR, "mdbx_cursor_get: (%d) %s", rc, mdbx_strerror(rc));
                goto ret;
            }
        }
    }

    /* Found ! Allocate memory for <store object>, <key> and <value> */
    if ( (l_obj = DAP_CALLOC(1, sizeof( dap_store_obj_t ))) ) {
        if (s_fill_store_obj(a_group, &l_key, &l_data, l_obj)) {
            rc = MDBX_PROBLEM;
            DAP_DEL_Z(l_obj);
        }
    } else
        rc = MDBX_PROBLEM, log_it (L_ERROR, "Cannot allocate a memory for store object, errno=%d", errno);
ret:
    DAP_DELETE(l_db_ctx);
    if (l_cursor)
        mdbx_cursor_close(l_cursor);
    if (!s_txn)
        mdbx_txn_commit(l_txn);
    return l_obj;
}

static dap_store_obj_t *s_db_mdbx_read_store_obj_below_timestamp(const char *a_group, dap_nanotime_t a_timestamp, size_t * a_count) {
    dap_return_val_if_fail(a_group, NULL);
    dap_global_db_driver_hash_t l_hash_from = { .bets = htobe64(a_timestamp), .becrc = (uint64_t)-1 };
    return s_db_mdbx_read_cond(a_group, l_hash_from, a_count, false, true, true);
}



/*
 *  DESCRIPTION: An action routine to check a presence specified key in the group/table
 *
 *  INPUTS:
 *      a_group:    A group/table to looking in
 *      a_key:      A key of record to looked for
 *  OUTPUTS:
 *      NONE
 *  RETURNS
 *      1   -   SUCCESS, record is exist
 *      0   - Record-No-Found
 */
bool s_db_mdbx_is_obj(const char *a_group, const char *a_key)
{
    int rc, rc2;
    dap_db_ctx_t *l_db_ctx;
    MDBX_val l_key, l_data;
    bool l_ret = false;

    dap_return_val_if_fail(a_group && a_key, NULL)

    MDBX_txn *l_txn = s_txn;
    if (!s_txn && MDBX_SUCCESS != (rc = mdbx_txn_begin(s_mdbx_env, NULL, MDBX_TXN_RDONLY, &l_txn)) )
       return log_it(L_ERROR, "mdbx_txn_begin: (%d) %s", rc, mdbx_strerror(rc)), false;

    if ( !(l_db_ctx = s_get_db_ctx_for_group(a_group, l_txn)) )
        goto cleanup;

    rc = s_get_obj_by_text_key(l_txn, l_db_ctx->dbi, &l_key, &l_data, a_key);
    l_ret = (rc == MDBX_SUCCESS);

cleanup:
    DAP_DELETE(l_db_ctx);
    if (!s_txn && MDBX_SUCCESS != (rc2 = mdbx_txn_commit(l_txn)) )
        log_it (L_ERROR, "mdbx_txn_commit: (%d) %s", rc2, mdbx_strerror(rc2));
    return l_ret;
}

static bool s_db_mdbx_is_hash(const char *a_group, dap_global_db_driver_hash_t a_hash)
{
    dap_return_val_if_fail(a_group, NULL);
    int rc;
    bool l_ret = false;
    dap_db_ctx_t *l_db_ctx = NULL;
    MDBX_txn *l_txn = s_txn ? s_txn : NULL;

    if (!s_txn && MDBX_SUCCESS != (rc = mdbx_txn_begin(s_mdbx_env, NULL, MDBX_TXN_RDONLY, &l_txn)) )
        return log_it(L_ERROR, "mdbx_txn_begin: (%d) %s", rc, mdbx_strerror(rc)), NULL;

    if ( !(l_db_ctx = s_get_db_ctx_for_group(a_group, l_txn)) )
        goto cleanup;

    MDBX_val l_key, l_data;
    l_key.iov_base = &a_hash;
    l_key.iov_len =  sizeof(a_hash);
    rc = mdbx_get(l_txn, l_db_ctx->dbi, &l_key, &l_data);
    if (rc != MDBX_NOTFOUND && rc != MDBX_SUCCESS)
        log_it (L_ERROR, "mdbx_get: (%d) %s", rc, mdbx_strerror(rc));
    l_ret = (rc == MDBX_SUCCESS);

cleanup:
    DAP_DELETE(l_db_ctx);
    if (!s_txn)
        mdbx_txn_commit(l_txn);
    return l_ret;
}

static dap_global_db_pkt_pack_t *s_db_mdbx_get_by_hash(const char *a_group, dap_global_db_driver_hash_t *a_hashes, size_t a_count)
{
    dap_return_val_if_fail(a_group && a_count, NULL);
    int rc;
    dap_db_ctx_t *l_db_ctx = NULL;
    MDBX_txn *l_txn = s_txn;
    dap_global_db_pkt_pack_t *l_ret = NULL;

    if (!s_txn && MDBX_SUCCESS != (rc = mdbx_txn_begin(s_mdbx_env, NULL, MDBX_TXN_RDONLY, &l_txn)) )
        return log_it(L_ERROR, "mdbx_txn_begin: (%d) %s", rc, mdbx_strerror(rc)), NULL;

    if ( !(l_db_ctx = s_get_db_ctx_for_group(a_group, l_txn)) )
        goto cleanup;
    MDBX_val l_key, l_data;
    for (size_t i = 0; i < a_count; i++) {
        l_key.iov_base = a_hashes + i;                                    /* Fill IOV for MDBX key */
        l_key.iov_len =  sizeof(dap_global_db_driver_hash_t);
        rc = mdbx_get(l_txn, l_db_ctx->dbi, &l_key, &l_data);
        if (MDBX_SUCCESS == rc) {
            struct driver_record *l_record = l_data.iov_base;
            uint64_t l_sum = 0; // the three uint64 length fields can wrap a plain sum
            if (l_data.iov_len < sizeof(*l_record) ||
                    __builtin_add_overflow(l_record->key_len, l_record->value_len, &l_sum) ||
                    __builtin_add_overflow(l_sum, l_record->sign_len, &l_sum) ||
                    l_sum > l_data.iov_len - sizeof(*l_record)) {
                log_it(L_ERROR, "Corrupted global DB record internal value");
                rc = MDBX_PROBLEM;
                continue;
            }
            size_t l_data_len = l_record->key_len + l_record->value_len + l_record->sign_len + l_db_ctx->namelen + 1;
            size_t l_add_size = l_data_len + sizeof(dap_global_db_pkt_t);
            dap_global_db_pkt_pack_t *l_new_pack = l_ret
                ? DAP_REALLOC(l_ret, l_ret->data_size + sizeof(dap_global_db_pkt_pack_t) + l_add_size)
                : DAP_NEW_Z_SIZE(dap_global_db_pkt_pack_t, sizeof(dap_global_db_pkt_pack_t) + l_add_size);
            if (!l_new_pack) {
                log_it(L_CRITICAL, "Cannot allocate a memory for store object packet");
                rc = MDBX_PROBLEM;
                break;
            }
            l_ret = l_new_pack;
            dap_global_db_pkt_t *l_pkt = (dap_global_db_pkt_t*)(l_ret->data + l_ret->data_size);

            /* Fill packet header */
            if (l_key.iov_len != sizeof(dap_global_db_driver_hash_t)) {
                log_it(L_ERROR, "Invalid length of global DB record key, expected %zu, got %zu",
                                                            sizeof(dap_global_db_driver_hash_t), l_key.iov_len);
                rc = MDBX_PROBLEM;
                continue;
            }
            dap_global_db_driver_hash_t *l_driver_key = l_key.iov_base;
            l_pkt->timestamp = be64toh(l_driver_key->bets);
            l_pkt->crc = be64toh(l_driver_key->becrc);
            if (!l_db_ctx->namelen) {
                log_it(L_ERROR, "Zero length of global DB group name");
                rc = MDBX_PROBLEM;
                break;
            }
            l_pkt->group_len = l_db_ctx->namelen + 1;
            if (!l_record->key_len || !*l_record->key_n_value_n_sign) {
                log_it(L_ERROR, "Ivalid driver record with zero text key length");
                rc = MDBX_PROBLEM;
                break;
            }
            l_pkt->key_len = l_record->key_len;
            l_pkt->value_len = l_record->value_len;
            l_pkt->data_len = l_data_len;
            l_pkt->flags = l_record->flags & DAP_GLOBAL_DB_RECORD_DEL;

            /* Put serialized data into the payload part of the packet */
            byte_t *l_data_ptr = dap_mempcpy(l_pkt->data, l_db_ctx->name, l_pkt->group_len);
            l_data_ptr = dap_mempcpy(l_data_ptr, l_record->key_n_value_n_sign, l_record->key_len);
            if (l_record->value_len)
                l_data_ptr = dap_mempcpy(l_data_ptr, l_record->key_n_value_n_sign + l_record->key_len, l_record->value_len);
            if (l_record->sign_len >= sizeof(dap_sign_t)) {
                dap_sign_t *l_sign = (dap_sign_t *)(l_record->key_n_value_n_sign + l_record->key_len + l_record->value_len);
                if (dap_sign_get_size(l_sign) != l_record->sign_len) {
                    log_it(L_ERROR, "Corrupted global DB record internal value");
                    rc = MDBX_PROBLEM;
                    continue;
                }
                l_data_ptr = dap_mempcpy(l_data_ptr, l_sign, l_record->sign_len);
            }
            assert((size_t)(l_data_ptr - l_pkt->data) == l_data_len);
            l_ret->data_size += l_add_size;
            l_ret->obj_count++;
        }
    }
cleanup:
    DAP_DELETE(l_db_ctx);
    if (!s_txn)
        mdbx_txn_commit(l_txn);
    return l_ret;
}

/**
 * @brief Reads some objects from a database by conditions
 * @param a_iter iterator to looked for item
 * @param a_count_out[in] a number of objects to be read, if equals 0 reads with no limits
 * @param a_count_out[out] a number of objects that were read
 * @return If successful, a pointer to an objects, otherwise NULL.
 */
static void *s_db_mdbx_read_cond(const char *a_group, dap_global_db_driver_hash_t a_hash_from, size_t *a_count_out, bool a_keys_only_read, bool a_with_holes, bool a_prev)
{
    dap_return_val_if_fail(a_group && *a_group, NULL);
    dap_db_ctx_t *l_db_ctx = NULL;
    size_t l_element_size = a_keys_only_read ? sizeof(dap_global_db_driver_hash_t) : sizeof(dap_store_obj_t);
    size_t l_count_current = 0,
           l_count_out = a_count_out ? *a_count_out : 0;
    if (!l_count_out)
        l_count_out = a_keys_only_read ? DAP_GLOBAL_DB_COND_READ_KEYS_DEFAULT : DAP_GLOBAL_DB_COND_READ_COUNT_DEFAULT;
    byte_t *l_obj_arr = NULL;
    int rc = 0;
    MDBX_txn *l_txn = s_txn;
    MDBX_cursor *l_cursor = NULL;

    if (!s_txn && MDBX_SUCCESS != (rc = mdbx_txn_begin(s_mdbx_env, NULL, MDBX_TXN_RDONLY, &l_txn))) {
        log_it (L_ERROR, "mdbx_txn: (%d) %s", rc, mdbx_strerror(rc));
        goto safe_ret;
    }

    if ( !(l_db_ctx = s_get_db_ctx_for_group(a_group, l_txn)) )
        goto safe_ret;
    if ( MDBX_SUCCESS != (rc = mdbx_cursor_open(l_txn, l_db_ctx->dbi, &l_cursor)) ) {
        log_it(L_ERROR, "mdbx_cursor_open: (%d) %s", rc, mdbx_strerror(rc));
        goto safe_ret;
    }
    MDBX_val l_key = { .iov_base = &a_hash_from, .iov_len = sizeof(a_hash_from) },
             l_data = {};
    if (a_prev)
        rc = mdbx_cursor_get(l_cursor, &l_key, &l_data, MDBX_FIRST);
    else
        rc = mdbx_cursor_get(l_cursor, &l_key, &l_data, MDBX_SET_UPPERBOUND);
    if ( MDBX_SUCCESS != rc) {
        if (rc != MDBX_NOTFOUND)
            log_it(L_ERROR, "mdbx_cursor_get: (%d) %s", rc, mdbx_strerror(rc));
        goto safe_ret;
    }
    if (a_prev && memcmp(l_key.iov_base, &a_hash_from, sizeof(a_hash_from)) >= 0)
        goto safe_ret;
    size_t l_group_name_len = l_db_ctx->namelen + 1;
    size_t l_addition_size = a_keys_only_read ? l_group_name_len + sizeof(dap_global_db_hash_pkt_t): 0;

    l_obj_arr = DAP_NEW_Z_SIZE(byte_t, (l_count_out + 1) * l_element_size + l_addition_size);
    if (!l_obj_arr) {
        log_it(L_CRITICAL, "Can't allocate memory l_count_out %zu, l_element_size %zu, l_addition_size %zu", l_count_out, l_element_size, l_addition_size);
        goto safe_ret;
    }
    if (a_keys_only_read) {
        dap_global_db_hash_pkt_t *l_pkt = (dap_global_db_hash_pkt_t *)l_obj_arr;
        l_pkt->group_name_len = l_group_name_len;
        memcpy(l_pkt->group_n_hashses, a_group, l_group_name_len);
    }
    /* Iterate cursor to retrieve records from DB */
    do {
        if (a_prev && memcmp(l_key.iov_base, &a_hash_from, sizeof(a_hash_from)) >= 0)
            break;
        if (a_keys_only_read) {
            if (l_key.iov_len == sizeof(dap_global_db_driver_hash_t)) {
                dap_global_db_hash_pkt_t *l_pkt = (dap_global_db_hash_pkt_t *)l_obj_arr;
                dap_global_db_driver_hash_t *l_hashes_ptr = (dap_global_db_driver_hash_t *)(l_pkt->group_n_hashses + l_group_name_len);
                *(l_hashes_ptr + l_count_current++) = *(dap_global_db_driver_hash_t *)l_key.iov_base;
            }
        } else {
            if (a_with_holes || !s_is_hole(l_data.iov_base)) {
                if (s_fill_store_obj(a_group, &l_key, &l_data, (dap_store_obj_t *)l_obj_arr + l_count_current)) {
                    rc = MDBX_PROBLEM;
                    break;
                }
                ++l_count_current;
            }
        }
    } while (l_count_current < l_count_out &&
            (MDBX_SUCCESS == (rc = mdbx_cursor_get(l_cursor, &l_key, &l_data, MDBX_NEXT))));
    // cut unused memory
    if (rc == MDBX_NOTFOUND) {
        if (!l_count_current) {
            DAP_DEL_Z(l_obj_arr);
        } else {
            // Add blank object to the end as marker of final itreation
            ++l_count_current;
            if (l_count_current < l_count_out) {
                byte_t *l_obj_arr_cut = DAP_REALLOC(l_obj_arr, l_element_size * l_count_current + l_addition_size);
                if (!l_obj_arr_cut)
                    log_it(L_ERROR, "Cannot cut area to keep %zu <store objects>", l_count_current);
                else
                    l_obj_arr = l_obj_arr_cut;
            }
        }
    }
    if ( (MDBX_SUCCESS != rc) && (rc != MDBX_NOTFOUND) )
        log_it (L_ERROR, "mdbx_read_cond_store_obj: (%d) %s", rc, mdbx_strerror(rc));

safe_ret:
    DAP_DELETE(l_db_ctx);
    if (l_cursor)
        mdbx_cursor_close(l_cursor);
    if (l_txn)
        mdbx_txn_commit(l_txn);
    if (a_count_out)
        *a_count_out = l_count_current;
    if (a_keys_only_read && l_obj_arr)
        ((dap_global_db_hash_pkt_t *)l_obj_arr)->hashes_count = l_count_current;
    return l_obj_arr;
}

/**
 * @brief Reads a number of records for specified record's iterator.
 * @param a_iter started iterator
 * @return count of has been found record.
 */
static size_t s_db_mdbx_read_count_store(const char *a_group, dap_global_db_driver_hash_t a_hash_from, bool a_with_holes)
{
    dap_return_val_if_fail(a_group, 0);
    dap_db_ctx_t *l_db_ctx = NULL;
    int rc = 0;
    size_t l_ret = 0;
    MDBX_txn *l_txn = s_txn;

    if (!s_txn && MDBX_SUCCESS != (rc = mdbx_txn_begin(s_mdbx_env, NULL, MDBX_TXN_RDONLY, &l_txn))) {
        log_it(L_ERROR, "mdbx_txn: (%d) %s", rc, mdbx_strerror(rc));
        return 0;
    }

    if ( !(l_db_ctx = s_get_db_ctx_for_group(a_group, l_txn)) )
        goto cleanup;
    // Return all entries count
    if (dap_global_db_driver_hash_is_blank(&a_hash_from) && a_with_holes) {
        MDBX_stat l_stat;
        rc = mdbx_dbi_stat(l_txn, l_db_ctx->dbi, &l_stat, sizeof(MDBX_stat));
        if (rc != MDBX_SUCCESS)
            log_it(L_ERROR, "mdbx_dbi_stat: (%d) %s", rc, mdbx_strerror(rc));
        else if (!l_stat.ms_entries)
            debug_if(g_dap_global_db_debug_more, L_NOTICE, "No object (-s) to be retrieved from the group '%s'", a_group);
        l_ret = (rc == MDBX_SUCCESS ? l_stat.ms_entries : 0);
        goto cleanup;
    }
    // Return count of entries after specified position by driver hash
    MDBX_cursor *l_cursor = NULL;
    if ( MDBX_SUCCESS != (rc = mdbx_cursor_open(l_txn, l_db_ctx->dbi, &l_cursor)) ) {
        log_it(L_ERROR, "mdbx_cursor_open: (%d) %s", rc, mdbx_strerror(rc));
        mdbx_txn_commit(l_txn);
        return 0;
    }
    MDBX_val l_key = { .iov_base = &a_hash_from, .iov_len = sizeof(a_hash_from) },
             l_data = {};
    if ( MDBX_SUCCESS != (rc = mdbx_cursor_get(l_cursor, &l_key, &l_data, MDBX_SET_UPPERBOUND))) {
        mdbx_cursor_close(l_cursor);
        if (!s_txn)
            mdbx_txn_commit(l_txn);
        if (rc != MDBX_NOTFOUND)
            log_it(L_ERROR, "mdbx_cursor_get: (%d) %s", rc, mdbx_strerror(rc));
        return 0;
    }
    l_ret = a_with_holes || !s_is_hole(l_data.iov_base);
    while ((MDBX_SUCCESS == (rc = mdbx_cursor_get(l_cursor, &l_key, &l_data, MDBX_NEXT))))
        if(a_with_holes || !s_is_hole(l_data.iov_base))
            l_ret++;
    mdbx_cursor_close(l_cursor);

cleanup:
    DAP_DELETE(l_db_ctx);
    if (!s_txn)
        mdbx_txn_commit(l_txn);
    return l_ret;
}

/*
 *  DESCRIPTION: Action routine - returns a list of group/table names in DB contexts hash table is matched
 *      to specified pattern.
 *
 *  INPUTS:
 *      a_group_mask:   A pattern string
 *
 *  OUTPUTS:
 *      NONE
 *
 *  RETURNS:
 *      list of has been found groups
 */

static dap_list_t  *s_db_mdbx_get_groups_by_mask(const char *a_group_mask)
{
    dap_list_t *l_ret_list = NULL;
    int rc;
    MDBX_txn *l_txn;
    MDBX_cursor *l_cursor;
    MDBX_val l_key_iov, l_data_iov;

    dap_return_val_if_fail(a_group_mask, NULL);

    if ( MDBX_SUCCESS != (rc = mdbx_txn_begin(s_mdbx_env, NULL, MDBX_TXN_RDONLY, &l_txn)) )
        return log_it(L_ERROR, "mdbx_txn_begin: (%d) %s", rc, mdbx_strerror(rc)), NULL;

    if ( MDBX_SUCCESS != (rc = mdbx_cursor_open(l_txn, s_db_master_dbi, &l_cursor)) ) {
        log_it(L_ERROR, "mdbx_cursor_open: (%d) %s", rc, mdbx_strerror(rc));
        mdbx_txn_abort(l_txn);
        return NULL;
    }

    for ( int i = 0; !(rc = mdbx_cursor_get (l_cursor, &l_key_iov, &l_data_iov, MDBX_NEXT )); i++ ) {
        const char *l_group_name = l_data_iov.iov_base;
        if (dap_global_db_group_match_mask(l_group_name, a_group_mask))
            l_ret_list = dap_list_append(l_ret_list, dap_strdup(l_group_name));
    }

    mdbx_cursor_close(l_cursor);
    mdbx_txn_commit(l_txn);

    return l_ret_list;
}


/*
 *  DESCRIPTION:  Action routine - insert/delete a record with data from the <store_object>  to/from database.
 *      Be advised that we performs a transaction processing to ensure DB consistency
 *
 *  INPUTS:
 *      a_store_obj:    An object with data to be stored
 *
 *  OUTPUTS:
 *      NONE:
 *
 *  RETURNS:
 *      0   - SUCCESS
 *      0>  - <errno>
 */
static int s_db_mdbx_apply_store_obj_with_txn(dap_store_obj_t *a_store_obj, MDBX_txn *a_txn)
{
    dap_return_val_if_fail(a_store_obj && a_store_obj->group && (a_store_obj->crc || !a_store_obj->key), -EINVAL)

    uint8_t l_type_erase = a_store_obj->flags & DAP_GLOBAL_DB_RECORD_ERASE;
    dap_return_val_if_fail(a_store_obj->key || l_type_erase, -EINVAL);

    dap_db_ctx_t *l_db_ctx;
    l_db_ctx = s_get_db_ctx_for_group(a_store_obj->group, a_txn);
    if (!l_db_ctx) {
        l_db_ctx = s_cre_db_ctx_for_group(a_store_obj->group, MDBX_CREATE, a_txn);
        if (!l_db_ctx)
            return log_it(L_WARNING, "Cannot create DB context for the group '%s'", a_store_obj->group), -EIO;
        log_it(L_NOTICE, "DB context for the group '%s' has been created", a_store_obj->group);
        if (l_type_erase) {
            DAP_DELETE(l_db_ctx);
            return a_store_obj->key ? DAP_GLOBAL_DB_RC_NOT_FOUND : DAP_GLOBAL_DB_RC_SUCCESS;
        }
    }
    int rc = -EIO;
    MDBX_val l_key = {}, l_data;
    /* At this point we have got the DB Context for the table/group so we are can performs a main work */
    if (!l_type_erase) {
        if( !a_store_obj->key || !*a_store_obj->key)
            return -ENOENT;
        rc = s_get_obj_by_text_key(a_txn, l_db_ctx->dbi, &l_key, &l_data, a_store_obj->key);
        // Drop object with same text key
        if (MDBX_SUCCESS == rc && MDBX_SUCCESS != (rc = mdbx_del(a_txn, l_db_ctx->dbi, &l_key, NULL)) && rc != MDBX_NOTFOUND) {
            DAP_DELETE(l_db_ctx);
            return log_it(L_ERROR, "mdbx_del: (%d) %s", rc, mdbx_strerror(rc)), rc;
        }
        /* Fill IOV for MDBX key */
        dap_global_db_driver_hash_t l_driver_key = dap_global_db_driver_hash_get(a_store_obj);
        l_key.iov_base = &l_driver_key;
        l_key.iov_len = sizeof(l_driver_key);
        /* Compute a length of the area to keep record */
        size_t l_key_len = strnlen(a_store_obj->key, DAP_GLOBAL_DB_KEY_SIZE_MAX - 1) + 1;
        size_t l_record_len = sizeof(struct driver_record) + a_store_obj->value_len + l_key_len;
        if (a_store_obj->sign)
            l_record_len += dap_sign_get_size(a_store_obj->sign);
        struct driver_record *l_record = DAP_NEW_Z_SIZE_RET_VAL_IF_FAIL(struct driver_record, l_record_len, MDBX_PANIC);
        dap_strncpy((char *)l_record->key_n_value_n_sign, a_store_obj->key, DAP_GLOBAL_DB_KEY_SIZE_MAX);
        l_record->key_len = l_key_len;
        l_record->value_len = a_store_obj->value_len;
        // Don't save NEW attribute
        l_record->flags = a_store_obj->flags & ~DAP_GLOBAL_DB_RECORD_NEW;
        if (a_store_obj->value_len)                                                 /* Put <value> into the record */
            memcpy(l_record->key_n_value_n_sign + l_key_len, a_store_obj->value, a_store_obj->value_len);
        if (a_store_obj->sign) {
            /* Put the authorization sign */
            l_record->sign_len = dap_sign_get_size(a_store_obj->sign);
            if (!l_record->sign_len) {
                DAP_DELETE(l_record);
                DAP_DELETE(l_db_ctx);
                log_it(L_ERROR, "Global DB store object sign corrupted");
                return MDBX_EINVAL;
            }
            memcpy(l_record->key_n_value_n_sign + l_key_len + a_store_obj->value_len, a_store_obj->sign, l_record->sign_len);
        }
        l_data.iov_base = l_record;
        l_data.iov_len = l_record_len;
        if ( MDBX_SUCCESS != (rc = mdbx_put(a_txn, l_db_ctx->dbi, &l_key, &l_data, 0)) ) {
            if (rc == MDBX_MAP_FULL)
                dap_global_db_driver_storage_full_set();
            log_it (L_ERROR, "mdbx_put: (%d) %s", rc, mdbx_strerror(rc));
        }
        DAP_DELETE(l_record);
    } else {
        /* Delete record */
        dap_global_db_driver_hash_t l_driver_key = {};
        if (a_store_obj->crc && a_store_obj->timestamp) {
            l_driver_key = dap_global_db_driver_hash_get(a_store_obj);
            l_key.iov_base = &l_driver_key;
            l_key.iov_len = sizeof(l_driver_key);
            rc = MDBX_SUCCESS;
        } else if (a_store_obj->key)
            rc = s_get_obj_by_text_key(a_txn, l_db_ctx->dbi, &l_key, &l_data, a_store_obj->key);
        else {
            if (MDBX_SUCCESS != (rc = mdbx_drop(a_txn, l_db_ctx->dbi, false)))
                log_it (L_ERROR, "mdbx_drop: (%d) %s", rc, mdbx_strerror(rc));
        }
        if (l_key.iov_len && rc == MDBX_SUCCESS) {
            rc = mdbx_del(a_txn, l_db_ctx->dbi, &l_key, NULL);
            if (rc == MDBX_NOTFOUND)
                rc = DAP_GLOBAL_DB_RC_NOT_FOUND;                                  /* Not found? It's OK */
            else if (rc != MDBX_SUCCESS)
                log_it(L_ERROR, "mdbx_del: (%d) %s", rc, mdbx_strerror(rc));
        }
    }
    DAP_DELETE(l_db_ctx);
    return rc;
}

static int s_db_mdbx_apply_store_obj(dap_store_obj_t *a_store_obj)
{
    if (s_txn)
        return s_db_mdbx_apply_store_obj_with_txn(a_store_obj, s_txn);

    int rc = 0, rc2;
    MDBX_txn *l_txn;
    if (MDBX_SUCCESS != (rc = mdbx_txn_begin(s_mdbx_env, NULL, MDBX_TXN_READWRITE, &l_txn)) )
        return log_it(L_ERROR, "mdbx_txn_begin: (%d) %s", rc, mdbx_strerror(rc)), rc;
    rc = s_db_mdbx_apply_store_obj_with_txn(a_store_obj, l_txn);
    if ( rc != MDBX_SUCCESS ) {                                      /* Check result of mdbx_drop/del */
        if ( MDBX_SUCCESS != (rc2 = mdbx_txn_abort(l_txn)) )
            log_it (L_ERROR, "mdbx_txn_abort: (%d) %s", rc2, mdbx_strerror(rc2));
        s_dbi_registry_drop_pending();
    } else if ( MDBX_SUCCESS != (rc2 = mdbx_txn_commit(l_txn)) ) {
        log_it (L_ERROR, "mdbx_txn_commit: (%d) %s", rc2, mdbx_strerror(rc2));
        s_dbi_registry_drop_pending();
    } else {
        // Single-object writes commit here (not via s_db_mdbx_txn_end), so a
        // group opened by this transaction must move into the registry now.
        s_dbi_registry_commit_pending();
    }
    return rc;
}

/*
 *  DESCRIPTION: Action routine - retrieve from specified group/table a record with the given key,
 *      theoreticaly we can return a set of records - but actualy we don't allow dupplicates in the DB,
 *      so count of records is always == 1.
 *
 *  INPUTS:
 *      a_group:    A group/table name to lokkind in
 *      a_key:      A key's record to looked for
 *
 *  OUTPUTS:
 *      a_count_out
 *
 *  RETURNS
 *      Array of store objects
 */

static dap_store_obj_t *s_db_mdbx_read_store_obj(const char *a_group, const char *a_key, size_t *a_count_out, bool a_with_holes)
{
int rc, rc2;
size_t l_count_current = 0;
dap_db_ctx_t *l_db_ctx = NULL;
dap_store_obj_t *l_obj_arr = NULL;
MDBX_val    l_key, l_data;
MDBX_stat   l_stat;
MDBX_cursor *l_cursor = NULL;
MDBX_txn *l_txn = s_txn;

    dap_return_val_if_fail(a_group, NULL);

    if (!s_txn && MDBX_SUCCESS != (rc = mdbx_txn_begin(s_mdbx_env, NULL, MDBX_TXN_RDONLY, &l_txn)) ) {
        log_it(L_ERROR, "mdbx_txn_begin: (%d) %s", rc, mdbx_strerror(rc));
        goto safe_ret;
    }

    if (!(l_db_ctx = s_get_db_ctx_for_group(a_group, l_txn)))
        goto safe_ret;

    if ( a_key ) {
        /*
         *  Perfroms a find/get a record with the given key
         */
        if (MDBX_SUCCESS == (rc = s_get_obj_by_text_key(l_txn, l_db_ctx->dbi, &l_key, &l_data, a_key))) {
            if (!a_with_holes && s_is_hole(l_data.iov_base))
                rc = MDBX_NOTFOUND;
            else {
                /* Found ! Make new <store_obj> */
                if ( !(l_obj_arr = DAP_CALLOC(1, sizeof(dap_store_obj_t))) ) {
                    log_it (L_ERROR, "Cannot allocate a memory for store object key, errno=%d", errno);
                    rc = MDBX_PROBLEM;
                } else if ( !s_fill_store_obj(a_group, &l_key, &l_data, l_obj_arr) )
                    l_count_current = 1;
                else {
                    rc = MDBX_PROBLEM;
                    DAP_DEL_Z(l_obj_arr);
                }
            }
        } else if ( rc != MDBX_NOTFOUND )
            log_it (L_ERROR, "mdbx_get: (%d) %s", rc, mdbx_strerror(rc));
        /*
        ** If a_key is NULL - retrieve a requested number of records from the table
        */
    } else {
        /*
         * Retrieve statistic for group/table, we need to compute a number of records can be retreived
         */
        if (MDBX_SUCCESS != (rc2 = mdbx_dbi_stat(l_txn, l_db_ctx->dbi, &l_stat, sizeof(MDBX_stat)))) {
            log_it (L_ERROR, "mdbx_dbi_stat: (%d) %s", rc2, mdbx_strerror(rc2));
            goto safe_ret;
        } else if (!l_stat.ms_entries) {                                    /* Nothing to retrieve , table contains no record */
            debug_if(g_dap_global_db_debug_more, L_WARNING, "No object (-s) to be retrieved from the group '%s'", a_group);
            goto safe_ret;
        }
        size_t l_count_out = a_count_out && *a_count_out && *a_count_out <= l_stat.ms_entries ? *a_count_out : l_stat.ms_entries;

        /*
         * Allocate memory for array[l_count_out] of returned objects
        */
        if ( !(l_obj_arr = (dap_store_obj_t *)DAP_NEW_Z_SIZE(char, l_count_out * sizeof(dap_store_obj_t))) ) {
            log_it(L_ERROR, "Cannot allocate %zu bytes for %zu store objects", l_count_out * sizeof(dap_store_obj_t), l_count_out);
            goto safe_ret;
        }
        /* Iterate cursor to retrieve records from DB */
        if ( MDBX_SUCCESS != (rc = mdbx_cursor_open(l_txn, l_db_ctx->dbi, &l_cursor)) ) {
            log_it (L_ERROR, "mdbx_cursor_open: (%d) %s", rc, mdbx_strerror(rc));
            goto safe_ret;
        }
        if ( MDBX_SUCCESS != (rc = mdbx_cursor_get(l_cursor, &l_key, &l_data, MDBX_FIRST)) ) {
            if (rc != MDBX_NOTFOUND)
                log_it (L_ERROR, "mdbx_cursor_get FIRST: (%d) %s", rc, mdbx_strerror(rc));
            goto safe_ret;
        }
        dap_store_obj_t *l_obj = l_obj_arr;
        do {
            if (a_with_holes || !s_is_hole(l_data.iov_base)) {
                if (s_fill_store_obj(a_group, &l_key, &l_data, l_obj)) {
                    rc = MDBX_PROBLEM;
                    break;
                }
                l_count_current++;
                l_count_out--;
                l_obj++;
            }
        } while (MDBX_SUCCESS == (rc = mdbx_cursor_get(l_cursor, &l_key, &l_data, MDBX_NEXT)) && l_count_out);

        if ( (MDBX_SUCCESS != rc) && (rc != MDBX_NOTFOUND) )
            log_it (L_ERROR, "mdbx_get ALL: (%d) %s", rc, mdbx_strerror(rc));

        // Cut unused memory
        if (!l_count_current) {
            DAP_DEL_Z(l_obj_arr);
        } else if (l_count_current < l_count_out) {
            dap_store_obj_t *l_obj_arr_cut = DAP_REALLOC_COUNT(l_obj_arr, l_count_current);
            if (!l_obj_arr_cut)
                log_it(L_ERROR, "Cannot cut area to keep %zu <store objects>", l_count_current);
            else
                l_obj_arr = l_obj_arr_cut;
        }
    }
safe_ret:
    DAP_DELETE(l_db_ctx);
    if (l_cursor)
        mdbx_cursor_close(l_cursor);
    if (!s_txn)
        mdbx_txn_commit(l_txn);
    if (a_count_out)
        *a_count_out = l_count_current;
    return l_obj_arr;
}

// s_txn is a single static handle, not stack-based: a naive nested txn_start (BUSY,
// silently ignored by every caller) followed by that inner call's own txn_end(true)
// would commit/null the *outer* transaction early, losing isolation for the rest of
// the outer batch - a latent bug for any future/rare call path that opens a txn while
// one is already active. Track nesting depth so only the outermost start/end actually
// begins/commits the mdbx transaction; inner start/end calls are no-ops that just
// adjust the depth.
static _Thread_local unsigned s_txn_depth = 0;

static int s_db_mdbx_txn_start()
{
    if (s_txn) {
        ++s_txn_depth;
        return MDBX_SUCCESS;
    }
    int rc;
    if (MDBX_SUCCESS != (rc = mdbx_txn_begin(s_mdbx_env, NULL, MDBX_TXN_READWRITE, &s_txn)) )
        return log_it(L_ERROR, "mdbx_txn_begin: (%d) %s", rc, mdbx_strerror(rc)), rc;
    s_txn_depth = 1;
    return rc;

}

static int s_db_mdbx_txn_end(bool a_commit)
{
    if (!s_txn)
        return MDBX_BAD_TXN;
    if (s_txn_depth > 1) {
        --s_txn_depth;
        return MDBX_SUCCESS;
    }
    int rc;
    if (!a_commit) {
        if ( MDBX_SUCCESS != (rc = mdbx_txn_abort(s_txn)) )
            log_it (L_ERROR, "mdbx_txn_abort: (%d) %s", rc, mdbx_strerror(rc));
        s_dbi_registry_drop_pending();
    } else {
        if ( MDBX_SUCCESS != (rc = mdbx_txn_commit(s_txn)) ) {
            if (rc == MDBX_MAP_FULL)
                dap_global_db_driver_storage_full_set();
            log_it (L_ERROR, "mdbx_txn_commit: (%d) %s", rc, mdbx_strerror(rc));
        }
        // A failed commit means libmdbx aborted the transaction and closed its
        // private dbi handles.
        if (rc == MDBX_SUCCESS)
            s_dbi_registry_commit_pending();
        else
            s_dbi_registry_drop_pending();
    }
    // Any result but THREAD_MISMATCH means libmdbx has already terminated and
    // freed the transaction (a failed commit is aborted): keeping the handle
    // would route every later read/write of this thread into a dead txn.
    if (rc != MDBX_THREAD_MISMATCH) {
        s_txn = NULL;
        s_txn_depth = 0;
    }
    return rc;
}
