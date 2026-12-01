/*
 * Authors:
 * Cellframe Team <https://cellframe.net>
 * DeM Labs Inc.   https://demlabs.net
 * DeM Labs Open source community https://gitlab.demlabs.net
 * Copyright  (c) 2017-2025
 * All rights reserved.

 This file is part of DAP (Distributed Applications Platform) the open source project

    DAP (Distributed Applications Platform) is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    DAP is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with any DAP based project.  If not, see <http://www.gnu.org/licenses/>.
*/

/**
 * @file dap_net_trans.h
 * @brief Network Trans Abstraction Layer for DAP
 * 
 * This file defines a pluggable trans abstraction system that allows
 * DAP Stream to operate over multiple network transs (HTTP, UDP, WebSocket, etc.)
 * with optional traffic obfuscation for DPI bypass.
 * 
 * Design Goals:
 * - Trans-agnostic stream protocol
 * - Pluggable trans implementations
 * - Optional obfuscation engine integration
 * - Backward compatibility with existing HTTP-based protocol
 * - Support for multiple simultaneous transs
 * 
 * Architecture:
 * Level 4: Applications (VPN, Services, Channels)
 *          ↓
 * Level 3: DAP Stream Protocol (dap_stream_t)
 *          ↓
 * Level 2: Trans Abstraction Layer (THIS FILE)
 *          ├─ dap_net_trans_t
 *          ├─ dap_net_trans_ops
 *          └─ Obfuscation Engine Hook
 *          ↓
 * Level 1: Network Transs (HTTP, UDP, WebSocket, TLS, DNS, Obfs4)
 * 
 * @date 2025-10-23
 * @author Cellframe Team
 */

#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "uthash.h"
#include "dap_common.h"
#include "dap_list.h"
#include "dap_config.h"
#include "dap_enc_key.h"

// Forward declarations
typedef struct dap_stream dap_stream_t;
typedef struct dap_stream_obfuscation dap_stream_obfuscation_t;
typedef struct dap_server dap_server_t;
typedef struct dap_events_socket dap_events_socket_t;
typedef struct dap_events_socket_callbacks dap_events_socket_callbacks_t;
typedef struct dap_cert dap_cert_t;
typedef struct dap_stream_session dap_stream_session_t;
typedef struct dap_worker dap_worker_t;

// Forward declarations for client types (to avoid circular dependencies)
typedef struct dap_client dap_client_t;
struct dap_client_trans_ctx;

// Forward declarations for client callback types (defined in dap_client.h)
typedef void (*dap_client_callback_t)(dap_client_t *, void *);
typedef void (*dap_client_callback_int_t)(dap_client_t *, void *, int);
typedef void (*dap_client_callback_data_size_t)(dap_client_t *, void *, size_t);

/**
 * @brief Trans type enumeration
 * 
 * Defines all supported trans protocols. Each trans has unique
 * characteristics and capabilities.
 */
typedef enum dap_net_trans_type {
    DAP_NET_TRANS_MIN            = 0x01,  ///< Minimum trans type value
    DAP_NET_TRANS_HTTP           = 0x01,  ///< HTTP/HTTPS (current default, legacy)
    DAP_NET_TRANS_UDP_BASIC      = 0x02,  ///< Basic UDP (unreliable, low latency)
    DAP_NET_TRANS_UDP_RELIABLE   = 0x03,  ///< UDP with ARQ (reliable, ordered)
    DAP_NET_TRANS_UDP_QUIC_LIKE  = 0x04,  ///< QUIC-inspired multiplexed UDP
    DAP_NET_TRANS_WEBSOCKET      = 0x05,  ///< WebSocket 
    DAP_NET_TRANS_TLS_DIRECT     = 0x06,  ///< Legacy TLS mimicry carrier
    DAP_NET_TRANS_DNS_TUNNEL     = 0x07,  ///< DNS-based tunneling
    DAP_NET_TRANS_TLS13          = 0x08,  ///< Standard authenticated TLS 1.3 (separate registration)
    DAP_NET_TRANS_WSS            = 0x09,  ///< DAP over authenticated WebSocket/TLS
    DAP_NET_TRANS_REALITY        = 0x0A,  ///< VLESS+REALITY client transport (Xray-compatible, client role only)
    DAP_NET_TRANS_TROJAN         = 0x0B,  ///< Trojan (TLS + password-hash header) client transport
    DAP_NET_TRANS_ANYTLS         = 0x0C,  ///< AnyTLS (TLS + auth + mux/padding session) client transport
    DAP_NET_TRANS_XHTTP          = 0x0D,  ///< XHTTP (VLESS over HTTP/2, Xray splithttp) client transport
    DAP_NET_TRANS_SHADOWTLS      = 0x0E,  ///< ShadowTLS v3 (relayed TLS handshake + HMAC framing) client transport
    DAP_NET_TRANS_MAX            = 0x0E   ///< Maximum trans type value
} dap_net_trans_type_t;

/**
 * @brief Trans capability flags
 * 
 * Bitfield flags indicating trans features and characteristics.
 * Used for runtime capability detection and trans selection.
 */
typedef enum dap_net_trans_cap {
    DAP_NET_TRANS_CAP_RELIABLE         = 0x0001,  ///< Guaranteed delivery
    DAP_NET_TRANS_CAP_ORDERED          = 0x0002,  ///< In-order delivery
    DAP_NET_TRANS_CAP_OBFUSCATION      = 0x0004,  ///< Built-in obfuscation
    DAP_NET_TRANS_CAP_PADDING          = 0x0008,  ///< Random padding support
    DAP_NET_TRANS_CAP_MIMICRY          = 0x0010,  ///< Protocol mimicry
    DAP_NET_TRANS_CAP_MULTIPLEXING     = 0x0020,  ///< Multiple streams per connection
    DAP_NET_TRANS_CAP_BIDIRECTIONAL    = 0x0040,  ///< Full duplex
    DAP_NET_TRANS_CAP_LOW_LATENCY      = 0x0080,  ///< Optimized for latency
    DAP_NET_TRANS_CAP_HIGH_THROUGHPUT  = 0x0100,  ///< Optimized for bandwidth
    DAP_NET_TRANS_CAP_TRANSPORT_READ   = 0x0200,  ///< Transport owns the esocket read path (generic stream read cb must not be installed)
    DAP_NET_TRANS_CAP_TRANSPORT_IO     = 0x0400,  ///< Transport owns ALL esocket callbacks (read/write/error/delete); implies TRANSPORT_READ
    DAP_NET_TRANS_CAP_NO_SESSION_RESUME = 0x0800  ///< Every connect needs a fresh handshake; DAP session-resume must be skipped
} dap_net_trans_cap_t;

/**
 * @brief Trans socket type
 * 
 * Indicates the underlying socket type used by the trans.
 * This allows code to determine connection behavior without hardcoding trans type checks.
 */
typedef enum dap_net_trans_socket_type {
    DAP_NET_TRANS_SOCKET_TCP   = 0,  ///< TCP socket (SOCK_STREAM)
    DAP_NET_TRANS_SOCKET_UDP   = 1,  ///< UDP socket (SOCK_DGRAM)
    DAP_NET_TRANS_SOCKET_OTHER = 2   ///< Custom socket type (trans-specific)
} dap_net_trans_socket_type_t;

// Forward declaration of trans structure
typedef struct dap_net_trans dap_net_trans_t;

/**
 * @brief Callback invoked when connection completes
 * @param a_stream Stream that was connected
 * @param a_error_code 0 on success, negative error code on failure
 */
typedef void (*dap_net_trans_connect_cb_t)(dap_stream_t *a_stream, int a_error_code);

/**
 * @brief Callback invoked when handshake completes
 * @param a_stream Stream that completed handshake
 * @param a_response Server response data (may be NULL)
 * @param a_response_size Size of response data in bytes
 * @param a_error_code 0 on success, negative error code on failure
 */
typedef void (*dap_net_trans_handshake_cb_t)(dap_stream_t *a_stream, 
                                                     const void *a_response, 
                                                     size_t a_response_size, 
                                                     int a_error_code);

/**
 * @brief Callback invoked when session is created
 * @param a_stream Stream with new session
 * @param a_session_id Assigned session identifier
 * @param a_response_data Full response data from server (may be NULL, must be freed by caller if not NULL)
 * @param a_response_size Size of response data in bytes
 * @param a_error_code 0 on success, negative error code on failure
 * @note If a_response_data is not NULL, the caller is responsible for freeing it.
 *       Transs that provide full response should allocate and pass it here.
 *       Transs that only provide session_id should pass NULL for a_response_data.
 */
typedef void (*dap_net_trans_session_cb_t)(dap_stream_t *a_stream, 
                                                   uint32_t a_session_id,
                                                   const char *a_response_data,
                                                   size_t a_response_size,
                                                   int a_error_code);

/**
 * @brief Callback invoked when stream is ready for data transfer
 * @param a_stream Stream that is ready
 * @param a_error_code 0 on success, negative error code on failure
 */
typedef void (*dap_net_trans_ready_cb_t)(dap_stream_t *a_stream, int a_error_code);

/**
 * @brief Parameters for stage preparation
 * 
 * Contains parameters needed to prepare trans-specific resources
 * for client stage operations (e.g., creating socket for STAGE_STREAM_SESSION).
 * Trans should fully prepare esocket: create, set callbacks, connect, add to worker.
 */
typedef struct dap_net_stage_prepare_params {
    const char *host;                      ///< Remote hostname or IP address
    uint16_t port;                         ///< Remote port number
    const dap_stream_node_addr_t *node_addr; ///< Node address for stream creation (NULL if not needed)
    bool authorized;                       ///< Stream authorization flag (for STAGE_STREAM_SESSION)
    dap_events_socket_callbacks_t *callbacks; ///< Socket callbacks to use
    void *client_ctx;                  ///< Client pointer (typically dap_client_t* for esocket _inheritor)
    dap_worker_t *worker;                  ///< Worker thread to add esocket to (required for connection)
} dap_net_stage_prepare_params_t;

/**
 * @brief Result of stage preparation
 * 
 * Contains prepared socket and socket type information.
 */
typedef struct dap_net_stage_prepare_result {
    dap_events_socket_t *esocket;          ///< Prepared event socket (or NULL on error)
    dap_stream_t *stream;                  ///< Optional stream (if trans creates it early, NULL otherwise)
    int error_code;                        ///< 0 on success, negative error code on failure
} dap_net_stage_prepare_result_t;

/**
 * @brief Parameters for handshake initialization
 * 
 * Contains all parameters needed to initiate encryption handshake.
 * Used by trans->ops->handshake_init().
 */
typedef struct dap_net_handshake_params {
    dap_enc_key_type_t enc_type;          ///< Symmetric encryption algorithm
    dap_enc_key_type_t pkey_exchange_type;///< Public key exchange algorithm
    size_t pkey_exchange_size;             ///< Public key size in bytes
    size_t block_key_size;                 ///< Symmetric key block size
    uint32_t protocol_version;             ///< DAP protocol version
    dap_cert_t *auth_cert;                ///< Optional authentication certificate
    uint8_t *alice_pub_key;               ///< Client public key (allocated by caller)
    size_t alice_pub_key_size;            ///< Public key size
    size_t sign_count;                    ///< Number of signatures in alice_pub_key
    uint8_t tls_fp_profile_index;         ///< TLS fingerprint profile index (TL.8, 0=default)
} dap_net_handshake_params_t;

/**
 * @brief Parameters for session creation
 * 
 * Contains parameters for creating a streaming session with specified channels.
 * Used by trans->ops->session_create().
 */
typedef struct dap_net_session_params {
    const char *channels;                  ///< Active channel IDs (e.g., "C,F,N")
    dap_enc_key_type_t enc_type;          ///< Stream encryption type
    size_t enc_key_size;                   ///< Encryption key size
    bool enc_headers;                      ///< Encrypt packet headers flag
    uint32_t protocol_version;             ///< Protocol version
} dap_net_session_params_t;

/**
 * @brief Trans operations interface
 * 
 * This is the core abstraction interface. Each trans implementation
 * provides a vtable of these operations. All operations use async callbacks
 * for non-blocking I/O.
 */
typedef struct dap_net_trans_ops {
    /**
     * @brief Initialize trans-specific resources
     * @param a_trans Trans instance to initialize
     * @param a_config Configuration parameters
     * @return 0 on success, negative error code on failure
     * @note Called once during trans registration
     */
    int (*init)(dap_net_trans_t *a_trans, dap_config_t *a_config);

    /**
     * @brief Cleanup trans-specific resources
     * @param a_trans Trans instance to deinitialize
     * @note Called during shutdown or trans unregistration
     */
    void (*deinit)(dap_net_trans_t *a_trans);

    /**
     * @brief Establish connection to remote host
     * @param a_stream Stream to connect
     * @param a_host Hostname or IP address
     * @param a_port Port number
     * @param a_callback Callback invoked when connection completes
     * @return 0 on success (async), negative error code on immediate failure
     * @note Callback invoked in worker thread ctx
     */
    int (*connect)(dap_stream_t *a_stream, 
                   const char *a_host, 
                   uint16_t a_port, 
                   dap_net_trans_connect_cb_t a_callback);

    /**
     * @brief Start listening for incoming connections (server-side)
     * @param a_trans Trans instance
     * @param a_addr Address to bind (NULL = any)
     * @param a_port Port to listen on
     * @param a_server Server instance
     * @return 0 on success, negative error code on failure
     */
    int (*listen)(dap_net_trans_t *a_trans, 
                  const char *a_addr, 
                  uint16_t a_port, 
                  dap_server_t *a_server);

    /**
     * @brief Accept incoming connection (server-side)
     * @param a_listener Listener socket
     * @param a_stream_out Output parameter for new stream
     * @return 0 on success with new stream, negative error code on failure
     * @note Called from listener socket callback
     */
    int (*accept)(dap_events_socket_t *a_listener, dap_stream_t **a_stream_out);

    /**
     * @brief Initiate trans-specific handshake (client-side)
     * @param a_stream Stream to perform handshake on
     * @param a_params Handshake parameters (encryption settings, keys)
     * @param a_callback Callback invoked when handshake completes
     * @return 0 on success (async), negative error code on failure
     * @note Replaces HTTP POST /enc/gd4y5yh78w42aaagh
     */
    int (*handshake_init)(dap_stream_t *a_stream, 
                          dap_net_handshake_params_t *a_params, 
                          dap_net_trans_handshake_cb_t a_callback);

    /**
     * @brief Process handshake request (server-side)
     * @param a_stream Stream receiving handshake
     * @param a_data Handshake request data
     * @param a_data_size Size of request data
     * @param a_response Output parameter for response data (caller must free)
     * @param a_response_size Output parameter for response size
     * @return 0 on success with response data, negative error code on failure
     * @note Server processes client handshake_init request
     */
    int (*handshake_process)(dap_stream_t *a_stream, 
                             const void *a_data, 
                             size_t a_data_size, 
                             void **a_response, 
                             size_t *a_response_size);

    /**
     * @brief Create stream session with specified channels (client-side)
     * @param a_stream Stream to create session on
     * @param a_params Session parameters (channels, encryption)
     * @param a_callback Callback invoked when session created
     * @return 0 on success (async), negative error code on failure
     * @note Replaces HTTP encrypted request to /stream_ctl
     */
    int (*session_create)(dap_stream_t *a_stream, 
                          dap_net_session_params_t *a_params, 
                          dap_net_trans_session_cb_t a_callback);

    /**
     * @brief Start streaming with session ID
     * @param a_stream Stream to start
     * @param a_session_id Session identifier
     * @param a_callback Callback invoked when stream ready
     * @return 0 on success (async), negative error code on failure
     * @note Replaces HTTP GET /stream/globaldb?session_id=X
     */
    int (*session_start)(dap_stream_t *a_stream, 
                         uint32_t a_session_id, 
                         dap_net_trans_ready_cb_t a_callback);

    /**
     * @brief Read data from trans
     * @param a_stream Stream to read from
     * @param a_buffer Buffer to read into
     * @param a_size Maximum bytes to read
     * @return Bytes read (>0), 0 on EOF, negative error code on failure
     * @note May return partial read, caller handles reassembly
     */
    ssize_t (*read)(dap_stream_t *a_stream, void *a_buffer, size_t a_size);

    /**
     * @brief Write data to trans
     * @param a_stream Stream to write to
     * @param a_data Data to write
     * @param a_size Number of bytes to write
     * @return Bytes written (>0), negative error code on failure
     * @note May return partial write, caller handles buffering
     */
    ssize_t (*write)(dap_stream_t *a_stream, const void *a_data, size_t a_size);

    /**
     * @brief Close stream connection
     * @param a_stream Stream to close
     * @note Cleanup trans-specific stream data
     */
    void (*close)(dap_stream_t *a_stream);

    /**
     * @brief Query trans capabilities
     * @param a_trans Trans instance
     * @return Bitfield of DAP_NET_TRANS_CAP_* flags
     */
    uint32_t (*get_capabilities)(dap_net_trans_t *a_trans);

    /**
     * @brief Register server-side handlers for DAP protocol endpoints
     * @param a_trans Trans instance
     * @param a_trans_ctx Trans server ctx (dap_net_trans_server_ctx_t*)
     * @return 0 on success, negative error code on failure
     * @note Optional: If NULL, trans doesn't need server-side handler registration
     *       Called by dap_net_trans_server_register_handlers() to register
     *       trans-specific handlers (e.g., WebSocket upgrade handlers)
     */
    int (*register_server_handlers)(dap_net_trans_t *a_trans, void *a_trans_ctx);

    /**
     * @brief Prepare trans-specific resources for client stage
     * @param a_trans Trans instance
     * @param a_params Stage preparation parameters (host, port, callbacks, ctx)
     * @param a_result Output parameter for preparation result (esocket, optional stream, error code)
     * @return 0 on success, negative error code on failure
     * @note Called before handshake/session operations to create and configure socket
     *       Trans should create appropriate socket type (TCP/UDP) and wrap it
     *       in dap_events_socket_t with provided callbacks
     *       Trans MAY also create a stream and return it in a_result->stream if it needs
     *       the stream to persist across multiple client stages (e.g., UDP creates stream early)
     *       If a_result->stream is NULL, client will create a temporary stream for the operation
     *       If NULL, default behavior is used (TCP socket creation)
     */
    int (*stage_prepare)(dap_net_trans_t *a_trans,
                         const dap_net_stage_prepare_params_t *a_params,
                         dap_net_stage_prepare_result_t *a_result);
    
    /**
     * @brief Get client context from stream's esocket (optional)
     * @param a_stream Stream to extract client context from
     * @return Client context pointer (dap_client_t*) or NULL if not applicable
     * @note Trans-specific method to extract client context from esocket->_inheritor
     *       Allows trans to encapsulate its own data structures in _inheritor
     *       while providing clean access to client context when needed
     */
    void* (*get_client_context)(dap_stream_t *a_stream);

    /**
     * @brief Get maximum packet size for this trans (optional)
     * @param a_trans Trans instance
     * @return Maximum packet size in bytes, or 0 if unlimited/streaming
     * @note Used by dap_stream for automatic fragmentation of channel packets.
     *       For datagram-based transs (UDP, DNS), this should return the MTU
     *       minus headers overhead. For streaming transs (TCP, WebSocket), 
     *       return 0 to indicate no fragmentation needed.
     *       Typical values: UDP=1200, DNS=500, TCP/HTTP/WebSocket=0
     */
    size_t (*get_max_packet_size)(dap_net_trans_t *a_trans);

} dap_net_trans_ops_t;

/**
 * @brief Trans instance structure
 * 
 * Represents a registered trans implementation. Multiple transs
 * can be registered simultaneously. Stored in global registry hash table.
 */
struct dap_net_trans {
    dap_net_trans_type_t type;      ///< Trans type enum
    const dap_net_trans_ops_t *ops; ///< Operations table (vtable)
    void *_inheritor;                      ///< Trans-specific private data
    dap_stream_obfuscation_t *obfuscation; ///< Optional obfuscation engine
    uint32_t capabilities;                 ///< Capability flags cache
    dap_net_trans_socket_type_t socket_type; ///< Underlying socket type (TCP/UDP/other)
    char name[64];                         ///< Human-readable trans name
    bool is_close_session;                 ///< Close session flag
    bool has_session_control;              ///< Trans supports session control
    uint16_t mtu;                          ///< Maximum Transmission Unit (0 for default)
    UT_hash_handle hh;                     ///< Hash table handle (keyed by type)
};

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize trans abstraction system (internal - called by dap_module)
 * @return 0 on success, -1 on failure
 * @note This function is not part of the public API and should not be called directly.
 *       It is used internally by the dap_module system for automatic initialization.
 */
int dap_net_trans_init(void);

/**
 * @brief Cleanup trans abstraction system (internal - called by dap_module)
 * @note This function is not part of the public API and should not be called directly.
 *       It is used internally by the dap_module system for automatic deinitialization.
 */
void dap_net_trans_deinit(void);

/**
 * @brief Register a new trans implementation
 * 
 * Adds trans to global registry. Multiple transs can be registered.
 * 
 * @param a_name Human-readable trans name (max 63 chars)
 * @param a_type Trans type identifier
 * @param a_ops Operations table (must remain valid)
 * @param a_socket_type Underlying socket type (TCP/UDP/other)
 * @param a_inheritor Trans-specific private data (optional)
 * @return 0 on success, negative error code on failure
 * @note Fails if trans type already registered
 */
int dap_net_trans_register(const char *a_name, 
                                    dap_net_trans_type_t a_type, 
                                    const dap_net_trans_ops_t *a_ops,
                                    dap_net_trans_socket_type_t a_socket_type,
                                    void *a_inheritor);

/**
 * @brief Unregister a trans implementation
 * 
 * Removes trans from global registry. Calls deinit() if provided.
 * 
 * @param a_type Trans type to unregister
 * @return 0 on success, negative error code if not found
 */
int dap_net_trans_unregister(dap_net_trans_type_t a_type);

/**
 * @brief Find registered trans by type
 * 
 * @param a_type Trans type to find
 * @return Trans instance or NULL if not found
 */
dap_net_trans_t *dap_net_trans_find(dap_net_trans_type_t a_type);

/**
 * @brief Find registered trans by name
 * 
 * @param a_name Trans name to find
 * @return Trans instance or NULL if not found
 */
dap_net_trans_t *dap_net_trans_find_by_name(const char *a_name);

/**
 * @brief Register the REALITY (VLESS) client transport
 *
 * Client-role transport (Xray-compatible REALITY + VLESS + vision flow).
 * Server listen/accept are not provided: on the server side the node is
 * fronted by Xray (Reality inbound :443 -> 127.0.0.1:<http port>).
 * Idempotent: repeated calls keep the single registration.
 *
 * @return 0 on success (or already registered), negative on failure
 * @note The implementation is built only when the CMake option
 *       DAP_SDK_NET_TRANS_REALITY is ON (auto-enabled together with
 *       DAP_TLS13_OPENSSL); linking fails otherwise.
 */
int dap_net_trans_reality_register(void);

/**
 * @brief Unregister the REALITY (VLESS) client transport
 * @return 0 on success (or if it was not registered), negative on failure
 */
int dap_net_trans_reality_unregister(void);

/**
 * @brief Register the Trojan client transport (TLS + password-hash header)
 * @return 0 on success (or already registered), negative on failure
 * @note Built only when DAP_SDK_NET_TRANS_TROJAN is ON (auto-enabled with
 *       DAP_TLS13_OPENSSL); linking fails otherwise.
 */
int dap_net_trans_trojan_register(void);

/**
 * @brief Unregister the Trojan client transport
 * @return 0 on success (or if it was not registered), negative on failure
 */
int dap_net_trans_trojan_unregister(void);

/**
 * @brief Register the AnyTLS client transport (TLS + auth + mux/padding session)
 * @return 0 on success (or already registered), negative on failure
 * @note Built only when DAP_SDK_NET_TRANS_ANYTLS is ON (auto-enabled with
 *       DAP_TLS13_OPENSSL); linking fails otherwise.
 */
int dap_net_trans_anytls_register(void);

/**
 * @brief Unregister the AnyTLS client transport
 * @return 0 on success (or if it was not registered), negative on failure
 */
int dap_net_trans_anytls_unregister(void);

/**
 * @brief Register the XHTTP client transport (VLESS over HTTP/2)
 * @return 0 on success (or already registered), negative on failure
 * @note Built only when DAP_SDK_NET_TRANS_XHTTP is ON (auto-enabled with
 *       DAP_TLS13_OPENSSL); linking fails otherwise.
 */
int dap_net_trans_xhttp_register(void);

/**
 * @brief Unregister the XHTTP client transport
 * @return 0 on success (or if it was not registered), negative on failure
 */
int dap_net_trans_xhttp_unregister(void);

/**
 * @brief Register the ShadowTLS v3 client transport
 * @return 0 on success (or already registered), negative on failure
 * @note Built only when DAP_SDK_NET_TRANS_SHADOWTLS is ON (auto-enabled with
 *       DAP_TLS13_OPENSSL); linking fails otherwise.
 */
int dap_net_trans_shadowtls_register(void);

/**
 * @brief Unregister the ShadowTLS v3 client transport
 * @return 0 on success (or if it was not registered), negative on failure
 */
int dap_net_trans_shadowtls_unregister(void);

/**
 * @brief Get trans name string
 * @param a_type Trans type enum
 * @return Trans name or "UNKNOWN"
 */
const char *dap_net_trans_type_to_str(dap_net_trans_type_t a_type);

/**
 * @brief Parse trans type from string
 * @param a_str Trans type string (e.g., "http", "udp", "websocket")
 * @return Trans type enum, or DAP_NET_TRANS_HTTP if unknown
 * @note Supported strings: "http", "https", "udp", "udp_basic", "udp_reliable",
 *       "udp_quic", "quic", "websocket", "ws", "tls", "tls_direct", "dns", "dns_tunnel"
 */
dap_net_trans_type_t dap_net_trans_type_from_str(const char *a_str);

/**
 * @brief Strict variant of dap_net_trans_type_from_str()
 * @param a_str Trans type string (same names as dap_net_trans_type_from_str)
 * @param a_out Parsed type; untouched on failure
 * @return true if a_str names a known trans type; false for NULL/unknown
 *         (no silent substitution with HTTP)
 */
bool dap_net_trans_type_parse(const char *a_str, dap_net_trans_type_t *a_out);

/**
 * @brief Get list of all registered transs
 * 
 * @return Linked list of dap_net_trans_t* (caller must free list, not contents)
 */
dap_list_t *dap_net_trans_list_all(void);

/**
 * @brief Attach obfuscation engine to trans
 * 
 * Enables traffic obfuscation for the specified trans. Obfuscation
 * engine will be invoked for all I/O operations.
 * 
 * @param a_trans Trans to attach obfuscation to
 * @param a_obfuscation Obfuscation engine instance
 * @return 0 on success, negative error code on failure
 */
int dap_net_trans_attach_obfuscation(dap_net_trans_t *a_trans, 
                                              dap_stream_obfuscation_t *a_obfuscation);

/**
 * @brief Detach obfuscation engine from trans
 * 
 * Disables traffic obfuscation for the specified trans.
 * 
 * @param a_trans Trans to detach obfuscation from
 */
void dap_net_trans_detach_obfuscation(dap_net_trans_t *a_trans);

/**
 * @brief Write data through trans with automatic obfuscation
 * 
 * If obfuscation engine is attached to the trans, this function
 * automatically applies obfuscation (padding, mixing, mimicry) before writing.
 * Otherwise, performs direct write through trans.
 * 
 * @param a_stream Stream to write to
 * @param a_data Data to write
 * @param a_size Size of data in bytes
 * @return Number of original bytes written (>0), or negative error code
 * 
 * @note Returns original data size, not obfuscated size (transparent to caller)
 * @note Obfuscated data is automatically freed after write
 */
ssize_t dap_net_trans_write_obfuscated(dap_stream_t *a_stream, 
                                               const void *a_data, 
                                               size_t a_size);

/**
 * @brief Read data through trans with automatic deobfuscation
 * 
 * If obfuscation engine is attached to the trans, this function
 * automatically removes obfuscation (unpad, demix, unwrap mimicry) after reading.
 * Otherwise, performs direct read through trans.
 * 
 * @param a_stream Stream to read from
 * @param a_buffer Buffer to read into
 * @param a_size Maximum bytes to read
 * @return Number of deobfuscated bytes read (>0), 0 on EOF, or negative error code
 * 
 * @note Allocates temporary buffer for obfuscated data internally
 * @note Handles protocol mimicry headers, padding, and mixing automatically
 */
ssize_t dap_net_trans_read_deobfuscated(dap_stream_t *a_stream, 
                                                void *a_buffer, 
                                                size_t a_size);

/**
 * @brief Prepare trans-specific resources for client stage
 * 
 * This function routes the stage preparation request to the appropriate
 * trans implementation. If trans doesn't provide stage_prepare callback,
 * default TCP socket creation is used.
 * 
 * @param a_trans_type Trans type to use
 * @param a_params Stage preparation parameters (host, port, callbacks, ctx)
 * @param a_result Output parameter for preparation result (socket and error code)
 * @return 0 on success, negative error code on failure
 */
int dap_net_trans_stage_prepare(dap_net_trans_type_t a_trans_type,
                                      const dap_net_stage_prepare_params_t *a_params,
                                      dap_net_stage_prepare_result_t *a_result);

// =========================================================================
// QoS / Link quality measurement wrappers
//
// These call the transport's own implementation if provided, otherwise
// Delegated to dap_net_trans_qos module (transport-independent probe/echo).
// =========================================================================

/**
 * @brief Probe transport latency via probe/echo protocol (no KEM overhead).
 * Uses the same handshake path but sends a PROBE packet instead of a key.
 * @return Latency in ms (>=0) on success, negative on failure.
 */
int dap_net_trans_probe_latency(dap_net_trans_t *a_trans, const char *a_host,
                                uint16_t a_port, uint32_t a_timeout_ms);

/**
 * @brief Measure round-trip time with multiple probes
 * @param a_trans Transport instance
 * @param a_host Remote hostname or IP
 * @param a_port Remote port
 * @param a_count Number of probes
 * @param a_timeout_ms Per-probe timeout
 * @param a_out_rtt Output: RTT samples (ms), caller allocates array of size >= a_count
 * @param a_out_ok Output: number of successful probes
 * @return 0 if at least one probe succeeded, negative on total failure
 */
int dap_net_trans_measure_rtt(dap_net_trans_t *a_trans, const char *a_host, uint16_t a_port,
                              uint32_t a_count, uint32_t a_timeout_ms,
                              uint32_t *a_out_rtt, uint32_t *a_out_ok);

/**
 * @brief Measure throughput
 * @param a_trans Transport instance
 * @param a_host Remote hostname or IP
 * @param a_port Remote port
 * @param a_timeout_ms Measurement timeout
 * @param a_out_down_mbps Output: download Mbps (NULL to skip)
 * @param a_out_up_mbps Output: upload Mbps (NULL to skip)
 * @return 0 on success, negative on failure
 */
int dap_net_trans_measure_throughput(dap_net_trans_t *a_trans, const char *a_host, uint16_t a_port,
                                     uint32_t a_timeout_ms,
                                     float *a_out_down_mbps, float *a_out_up_mbps);

#ifdef __cplusplus
}
#endif
