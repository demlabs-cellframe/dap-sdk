/*
 Copyright (c) 2017-2018 (c) Project "DeM Labs Inc" https://github.com/demlabsinc
  All rights reserved.

 This file is part of DAP (Distributed Applications Platform) the open source project

    DAP (Distributed Applications Platform) is free software: you can redistribute it and/or modify
    it under the terms of the GNU Lesser General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    DAP is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU Lesser General Public License for more details.

    You should have received a copy of the GNU Lesser General Public License
    along with any DAP based project.  If not, see <http://www.gnu.org/licenses/>.
*/

#ifndef _ENC_KS_H_
#define _ENC_KS_H_
#include <time.h>
#include <pthread.h>
#include "uthash.h"
#include "dap_common.h"
#include "dap_enc_key.h"
#include "stdbool.h"

// TODO rewrite code for remove this module (with no stream setting sockets disconnects)
#define DAP_STREAM_NODE_ADDR_CERT_NAME  "node-addr"
#define DAP_STREAM_NODE_ADDR_CERT_TYPE DAP_ENC_KEY_TYPE_SIG_DILITHIUM

#define DAP_ENC_KS_KEY_ID_SIZE 33
struct dap_http_client;
typedef struct dap_enc_key dap_enc_key_t;
typedef struct dap_enc_ks_key{
    char id[DAP_ENC_KS_KEY_ID_SIZE];
    dap_enc_key_t *key;
    time_t time_created;
    pthread_mutex_t mutex;
    uint8_t *acl_list;
    uint16_t acl_len;
    uint32_t refs;      // live borrowers; eviction/delete frees only at zero
    bool orphaned;      // removed from the store, memory waits for refs to drain
    dap_stream_node_addr_t node_addr;
    UT_hash_handle hh; // makes this structure hashable with UTHASH library
} dap_enc_ks_key_t;

void dap_enc_ks_deinit();

// Returns a borrowed record with one reference held; release with dap_enc_ks_put().
dap_enc_ks_key_t * dap_enc_ks_find(const char * v_id);
void dap_enc_ks_put(dap_enc_ks_key_t *a_key);
// Returns the key of the keystore record named by the request's KeyID header with
// one reference held; the record is stored in *a_ks_key_out and must be released
// with dap_enc_ks_put() when the borrower is done (enc_http_delegate_delete does it).
dap_enc_key_t * dap_enc_ks_find_http(struct dap_http_client * http, dap_enc_ks_key_t **a_ks_key_out);

dap_enc_ks_key_t * dap_enc_ks_new();
dap_enc_ks_key_t * dap_enc_ks_add(struct dap_enc_key * key);

bool dap_enc_ks_save_in_storage(dap_enc_ks_key_t* key);
void dap_enc_ks_delete(const char *id);
// Free a record created with dap_enc_ks_new() that was not saved in storage.
void dap_enc_ks_free_unsaved(dap_enc_ks_key_t *a_key);

#endif
