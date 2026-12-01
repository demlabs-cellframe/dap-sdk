/* Full product-FSM probe for carrier_dap transports (trojan/anytls/xhttp/
 * shadowtls/reality): drives dap_client through ENC -> CTL -> STREAM against
 * a live fronted node. Usage:
 *   carrier_e2e_probe <proto> <host> <port> <secret> [pin] [sni] [iface]
 * secret: password (trojan/anytls/shadowtls), VLESS UUID (xhttp),
 *         uuid:pubkey_b64url:short_id (reality). pin: SPKI sha256 hex.
 */
#define LOG_TAG "carrier_e2e"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <sys/stat.h>
#include "dap_common.h"
#include "dap_enc.h"
#include "dap_events.h"
#include "dap_cert.h"
#include "dap_config.h"
#include "dap_stream.h"
#include "dap_stream_ch.h"
#include "dap_stream_ch_proc.h"
#include "dap_stream_ch_pkt.h"
#include "dap_client.h"
#include "dap_net_trans.h"

extern int dap_net_trans_http_stream_register(void);
extern int dap_net_trans_udp_stream_register_client(void);
extern int dap_net_trans_websocket_stream_register(void);
extern int dap_net_trans_dns_stream_register(void);
extern int dap_net_trans_reality_register(void);
extern int dap_net_trans_trojan_register(void);
extern int dap_net_trans_anytls_register(void);
extern int dap_net_trans_xhttp_register(void);
extern int dap_net_trans_shadowtls_register(void);
extern int dap_stream_ctl_init(void);

static volatile int g_streaming = 0;
static volatile int g_failed = 0;
static volatile unsigned g_rx = 0;

static void s_ch_new(dap_stream_ch_t *ch, void *arg) { (void)ch;(void)arg; log_it(L_NOTICE, "CH 'S' new"); }
static void s_ch_del(dap_stream_ch_t *ch, void *arg) { (void)ch;(void)arg; log_it(L_NOTICE, "CH 'S' delete"); }
static bool s_ch_in(dap_stream_ch_t *ch, void *arg) {
    (void)ch;(void)arg;
    g_rx++;
    log_it(L_NOTICE, "CH 'S' RX callback (total %u)", g_rx);
    return true;
}
static bool s_ch_out(dap_stream_ch_t *ch, void *arg) { (void)ch;(void)arg; return true; }

static void s_stage_cb(dap_client_t *c, void *arg) {
    (void)arg;
    dap_client_stage_t st = dap_client_get_stage(c);
    dap_client_stage_status_t ss = dap_client_get_stage_status(c);
    log_it(L_NOTICE, "STAGE %-18s status=%-12s err=%s",
           dap_client_get_stage_str(c), dap_client_get_stage_status_str(c),
           dap_client_get_error_str(c));
    if (ss == STAGE_STATUS_ERROR) { g_failed = 1; }
    if (st == STAGE_STREAM_STREAMING && (ss == STAGE_STATUS_DONE || ss == STAGE_STATUS_COMPLETE)) {
        g_streaming = 1;
        log_it(L_NOTICE, "=== STREAMING reached: sending test packet on 'S' ===");
        const char msg[] = "carrier-e2e-probe";
        dap_stream_ch_t *ch = dap_client_get_stream_ch_unsafe(c, 'S');
        if (ch) {
            size_t w = dap_stream_ch_pkt_write_unsafe(ch, 0x01, msg, sizeof(msg));
            log_it(L_NOTICE, "test packet write=%zu", w);
        } else log_it(L_ERROR, "no 'S' channel to write");
    }
}

static void *watchdog(void *arg) {
    int secs = (int)(intptr_t)arg;
    for (int i = 0; i < secs; i++) {
        if (g_streaming || g_failed) return NULL;
        sleep(1);
    }
    if (!g_streaming && !g_failed) {
        log_it(L_ERROR, "WATCHDOG: no STREAMING/ERROR after %ds — stuck", secs);
        _exit(3);
    }
    return NULL;
}

int main(int argc, char **argv) {
    if (argc < 5) {
        fprintf(stderr, "usage: %s <proto> <host> <port> <secret> [pin] [sni] [iface]\n", argv[0]);
        return 2;
    }
    const char *proto = argv[1];
    const char *host = argv[2];
    int port = atoi(argv[3]);
    const char *secret = argv[4];
    const char *pin = argc > 5 ? argv[5] : "";
    const char *sni = argc > 6 ? argv[6] : "www.samsung.com";
    const char *iface = argc > 7 ? argv[7] : NULL;

    dap_net_trans_type_t l_type;
    if (!strcmp(proto, "trojan")) l_type = DAP_NET_TRANS_TROJAN;
    else if (!strcmp(proto, "anytls")) l_type = DAP_NET_TRANS_ANYTLS;
    else if (!strcmp(proto, "xhttp")) l_type = DAP_NET_TRANS_XHTTP;
    else if (!strcmp(proto, "shadowtls")) l_type = DAP_NET_TRANS_SHADOWTLS;
    else if (!strcmp(proto, "reality")) l_type = DAP_NET_TRANS_REALITY;
    else { fprintf(stderr, "unknown proto %s\n", proto); return 2; }

    pthread_t wd; intptr_t to = 45;
    pthread_create(&wd, NULL, watchdog, (void*)to);

    dap_common_init("carrier-e2e", "/tmp/carrier-e2e.log");
    if (iface && iface[0]) {
        mkdir("/tmp/carrier-e2e-cfg", 0755);
        FILE *f = fopen("/tmp/carrier-e2e-cfg/carrier.cfg", "w");
        if (f) {
            fprintf(f, "[%s:%s:%d]\niface=%s\n", proto, host, port, iface);
            fclose(f);
            g_config = dap_config_open("/tmp/carrier-e2e-cfg/carrier.cfg");
        }
    }
    dap_enc_init();
    dap_events_init(1, 0);
    dap_events_start();
    dap_cert_init();
    dap_cert_add_folder("/tmp/carrier-e2e-certs");
    dap_net_trans_init();
    dap_net_trans_http_stream_register();
    dap_net_trans_udp_stream_register_client();
    dap_net_trans_websocket_stream_register();
    dap_net_trans_dns_stream_register();
    dap_net_trans_reality_register();
    dap_net_trans_trojan_register();
    dap_net_trans_anytls_register();
    dap_net_trans_xhttp_register();
    dap_net_trans_shadowtls_register();
    dap_stream_init(NULL);
    dap_stream_ctl_init();
    dap_client_init();

    dap_stream_ch_proc_add('S', s_ch_new, s_ch_del, s_ch_in, s_ch_out);

    dap_client_t *c = dap_client_new(s_stage_cb, NULL);
    if (!c) { log_it(L_ERROR, "dap_client_new failed"); return 2; }
    c->no_transport_fallback = true;
    dap_client_set_trans_type(c, l_type);
    switch (l_type) {
    case DAP_NET_TRANS_TROJAN:
        strncpy(c->trojan_password, secret, sizeof(c->trojan_password) - 1);
        strncpy(c->tls13_spki_sha256, pin, sizeof(c->tls13_spki_sha256) - 1);
        strncpy(c->tls13_server_name, sni, sizeof(c->tls13_server_name) - 1);
        break;
    case DAP_NET_TRANS_ANYTLS:
        strncpy(c->anytls_password, secret, sizeof(c->anytls_password) - 1);
        strncpy(c->tls13_spki_sha256, pin, sizeof(c->tls13_spki_sha256) - 1);
        strncpy(c->tls13_server_name, sni, sizeof(c->tls13_server_name) - 1);
        break;
    case DAP_NET_TRANS_XHTTP:
        strncpy(c->xhttp_uuid, secret, sizeof(c->xhttp_uuid) - 1);
        strncpy(c->tls13_spki_sha256, pin, sizeof(c->tls13_spki_sha256) - 1);
        strncpy(c->tls13_server_name, sni, sizeof(c->tls13_server_name) - 1);
        break;
    case DAP_NET_TRANS_SHADOWTLS:
        strncpy(c->shadowtls_password, secret, sizeof(c->shadowtls_password) - 1);
        strncpy(c->tls13_server_name, sni, sizeof(c->tls13_server_name) - 1);
        break;
    case DAP_NET_TRANS_REALITY: {
        char l_buf[256];
        strncpy(l_buf, secret, sizeof(l_buf) - 1); l_buf[sizeof(l_buf) - 1] = 0;
        char *l_pub = strchr(l_buf, ':');
        if (!l_pub) { log_it(L_ERROR, "reality secret = uuid:pubkey:short_id"); return 2; }
        *l_pub++ = 0;
        char *l_sid = strchr(l_pub, ':');
        if (!l_sid) { log_it(L_ERROR, "reality secret = uuid:pubkey:short_id"); return 2; }
        *l_sid++ = 0;
        strncpy(c->reality_uuid, l_buf, sizeof(c->reality_uuid) - 1);
        strncpy(c->reality_public_key, l_pub, sizeof(c->reality_public_key) - 1);
        strncpy(c->reality_short_id, l_sid, sizeof(c->reality_short_id) - 1);
        strncpy(c->reality_sni, sni, sizeof(c->reality_sni) - 1);
        break;
    }
    default: break;
    }
    dap_stream_node_addr_t node = {0};
    dap_client_set_uplink_unsafe(c, &node, host, (uint16_t)port);
    dap_client_set_active_channels_unsafe(c, "S");
    log_it(L_NOTICE, "=== connecting %s:%d transport=%s sni=%s ===", host, port, proto, sni);
    dap_client_go_stage(c, STAGE_STREAM_STREAMING, s_stage_cb);

    while (!g_streaming && !g_failed) usleep(100000);
    if (g_streaming) {
        log_it(L_NOTICE, "=== holding session 6s to verify downstream keepalive ===");
        for (int i = 0; i < 6 && !g_failed; i++) sleep(1);
    }
    log_it(L_NOTICE, "RESULT: streaming=%d failed=%d rx=%u final_stage=%s err=%s",
           g_streaming, g_failed, g_rx, dap_client_get_stage_str(c), dap_client_get_error_str(c));
    return (g_streaming && !g_failed) ? 0 : 1;
}