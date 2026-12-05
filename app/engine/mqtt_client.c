#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <pthread.h>
#include <syslog.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <netdb.h>
#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/x509v3.h>
#include <glib.h>

#include "event_log.h"
#include "certs.h"
#include "mqtt_client.h"

#define LOG(fmt, args...)      syslog(LOG_INFO,    "mqtt: " fmt, ## args)
#define LOG_WARN(fmt, args...) EventLog_Syslog(LOG_WARNING, "mqtt", fmt, ## args)

/* =====================================================
 * MQTT 3.1.1 packet constants
 * ===================================================== */
#define MQTT_PKT_CONNECT     0x10
#define MQTT_PKT_CONNACK     0x20
#define MQTT_PKT_PUBLISH     0x30
#define MQTT_PKT_PUBACK      0x40
#define MQTT_PKT_SUBSCRIBE   0x82  /* type 0x80 | reserved 0x02 */
#define MQTT_PKT_SUBACK      0x90
#define MQTT_PKT_UNSUBSCRIBE 0xA2  /* type 0xA0 | reserved 0x02 */
#define MQTT_PKT_UNSUBACK    0xB0
#define MQTT_PKT_PINGREQ     0xC0
#define MQTT_PKT_PINGRESP    0xD0
#define MQTT_PKT_DISCONNECT  0xE0

#define CONNECT_TIMEOUT_SEC  10
#define RECV_TIMEOUT_SEC      5
#define RECONNECT_DELAY_MIN   2
#define RECONNECT_DELAY_MAX  60
#define MAX_SUBSCRIPTIONS    32
#define MQTT_BUF_SIZE      4096
/* Largest packet we are willing to assemble for sending. Sparkplug birth
 * certificates are the biggest thing we produce and stay far below this. */
#define MQTT_MAX_PACKET    (1024 * 1024)
#define MQTT_WILL_MAX      1024
#define MQTT_MAX_INFLIGHT    64   /* unacknowledged QoS 1 publishes held for resend */
#define MQTT_ACK_TIMEOUT_SEC  5
#define MQTT_MAX_RETRIES      3

/* =====================================================
 * Internal state
 * ===================================================== */
static MQTT_Config          cfg;
static MQTT_Message_Callback msg_cb   = NULL;
static void*                 msg_udata = NULL;
static MQTT_State_Callback   state_cb    = NULL;
static void*                 state_udata = NULL;
static int                   sockfd    = -1;
static SSL*                  ssl_conn  = NULL;
static SSL_CTX*              tls_ctx   = NULL;
static int                   connected = 0;
static char                  proxy_host[256] = "";
static int                   proxy_port      = 0;
static uint16_t              packet_id = 1;
static pthread_t             worker_thread;
static int                   thread_running = 0;
static int                   shutdown_pipe[2] = {-1, -1};
/* Written by other threads to ask the worker to drop and rebuild its connection.
 * Closing the socket from outside the worker is not safe: select() does not
 * reliably notice, and once the fd number is recycled by another thread the
 * worker would keep talking to an unrelated socket. */
static int                   wake_pipe[2] = {-1, -1};
static pthread_mutex_t       send_lock = PTHREAD_MUTEX_INITIALIZER;
static char                  subscriptions[MAX_SUBSCRIPTIONS][256];
/* Several owners (rule triggers, Sparkplug commands) may want the same filter,
 * so a filter stays subscribed until the last of them releases it. */
static int                   sub_refs[MAX_SUBSCRIPTIONS];
static int                   sub_count = 0;
static pthread_mutex_t       sub_lock  = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t       will_lock = PTHREAD_MUTEX_INITIALIZER;
static char                  will_topic[256] = "";
static uint8_t               will_payload[MQTT_WILL_MAX];
static int                   will_len    = 0;
static int                   will_qos    = 0;
static int                   will_retain = 0;

/* Index into cfg.servers of the broker currently being used, and a snapshot of
 * it for status reporting. `cfg`, `server_index` and the active host are shared
 * between the worker thread and the settings/status callers, so every access
 * outside MQTT_Init goes through cfg_lock. */
static pthread_mutex_t       cfg_lock = PTHREAD_MUTEX_INITIALIZER;
/* Bumped (under cfg_lock) by every reconnect request. The worker remembers
 * the value it connected with, so a wake whose change it already picked up
 * does not drop a fresh session. */
static unsigned              cfg_gen  = 0;
static int                   server_index = 0;
static char                  active_host[256] = "";
static int                   active_port = 0;

/* QoS 1 publishes awaiting a PUBACK. The whole serialised packet is kept so a
 * resend only has to set the DUP flag. Clean sessions cannot be resumed, so the
 * queue is dropped on disconnect rather than replayed. */
typedef struct {
    uint16_t pid;
    uint8_t* packet;
    int      len;
    time_t   sent_at;
    int      retries;
    int      used;
} InflightMsg;

static InflightMsg     inflight[MQTT_MAX_INFLIGHT];
static int             inflight_count = 0;
static pthread_mutex_t inflight_lock  = PTHREAD_MUTEX_INITIALIZER;

/* =====================================================
 * Buffer helpers
 * ===================================================== */
typedef struct {
    uint8_t* data;
    int      len;
    int      cap;
    int      failed;   /* sticky: set when an allocation could not be satisfied */
} Buf;

static void buf_init(Buf* b) {
    b->data = malloc(64);
    b->cap = b->data ? 64 : 0;
    b->len = 0;
    b->failed = b->data ? 0 : 1;
}
static void buf_free(Buf* b) { free(b->data); b->data = NULL; b->len = b->cap = 0; b->failed = 0; }

static void buf_append(Buf* b, const uint8_t* src, int n) {
    if (b->failed || n < 0) return;
    if (n > MQTT_MAX_PACKET || b->len > MQTT_MAX_PACKET - n) { b->failed = 1; return; }
    if (b->len + n > b->cap) {
        int cap = b->len + n + 64;
        uint8_t* grown = realloc(b->data, cap);
        if (!grown) { b->failed = 1; return; }   /* b->data still valid, freed by buf_free */
        b->data = grown;
        b->cap  = cap;
    }
    memcpy(b->data + b->len, src, n);
    b->len += n;
}

static void buf_append_u8(Buf* b, uint8_t v) { buf_append(b, &v, 1); }

static void wake_worker(void) {
    if (wake_pipe[1] < 0) return;
    uint8_t byte = 1;
    ssize_t ignored = write(wake_pipe[1], &byte, 1);
    (void)ignored;
}

static void request_reconnect(void) {
    pthread_mutex_lock(&cfg_lock);
    cfg_gen++;
    pthread_mutex_unlock(&cfg_lock);
    wake_worker();
}

static void drain_pipe(int fd) {
    uint8_t scratch[64];
    while (fd >= 0 && read(fd, scratch, sizeof(scratch)) > 0) { }
}

static void buf_append_u16(Buf* b, uint16_t v) {
    uint8_t tmp[2] = { (uint8_t)(v >> 8), (uint8_t)(v & 0xFF) };
    buf_append(b, tmp, 2);
}

static void buf_append_str(Buf* b, const char* s) {
    uint16_t len = s ? (uint16_t)strlen(s) : 0;
    buf_append_u16(b, len);
    if (len) buf_append(b, (const uint8_t*)s, len);
}

/* Length-prefixed binary blob (MQTT "binary data" encoding) */
static void buf_append_bytes(Buf* b, const uint8_t* data, int n) {
    if (n < 0) n = 0;
    buf_append_u16(b, (uint16_t)n);
    if (n) buf_append(b, data, n);
}

static int encode_remaining_length(uint8_t* out, int length) {
    int idx = 0;
    do {
        uint8_t byte = (uint8_t)(length % 128);
        length /= 128;
        if (length > 0) byte |= 0x80;
        out[idx++] = byte;
    } while (length > 0 && idx < 4);
    return idx;
}

static int decode_remaining_length(const uint8_t* buf, int buf_len, int* out_len) {
    int multiplier = 1, value = 0, idx = 0;
    uint8_t byte;
    do {
        if (idx >= buf_len || idx >= 4) return -1;
        byte = buf[idx++];
        value += (byte & 0x7F) * multiplier;
        multiplier *= 128;
    } while (byte & 0x80);
    *out_len = value;
    return idx;
}

/* =====================================================
 * TCP helpers
 * ===================================================== */
static int recv_exact(int fd, SSL* ssl, uint8_t* buf, int n, int timeout_sec);

static void log_tls_error(const char* context) {
    unsigned long err = ERR_get_error();
    if (!err) {
        LOG_WARN("%s failed", context);
        return;
    }
    char buf[256] = "";
    ERR_error_string_n(err, buf, sizeof(buf));
    LOG_WARN("%s failed: %s", context, buf);
}

static int tls_init(void) {
    if (tls_ctx) return 1;
    OPENSSL_init_ssl(0, NULL);
    ERR_clear_error();
    tls_ctx = SSL_CTX_new(TLS_client_method());
    if (!tls_ctx) {
        log_tls_error("SSL_CTX_new");
        return 0;
    }
    SSL_CTX_set_min_proto_version(tls_ctx, TLS1_2_VERSION);
    SSL_CTX_set_verify(tls_ctx, SSL_VERIFY_PEER, NULL);
    if (SSL_CTX_set_default_verify_paths(tls_ctx) != 1) {
        log_tls_error("SSL_CTX_set_default_verify_paths");
        SSL_CTX_free(tls_ctx);
        tls_ctx = NULL;
        return 0;
    }
    return 1;
}

static SSL* tls_connect(int fd, const char* host, int insecure, const char* profile) {
    SSL* ssl = NULL;
    ERR_clear_error();
    if (profile && profile[0]) {
        char err[256] = "";
        int profile_insecure = 0;
        SSL_CTX* ctx = Certs_New_SSL_CTX(profile, &profile_insecure, err, sizeof(err));
        if (!ctx) {
            LOG_WARN("%s", err);
            return NULL;
        }
        if (profile_insecure) insecure = 1;
        ssl = SSL_new(ctx);
        SSL_CTX_free(ctx);   /* the connection holds its own reference */
    } else {
        if (!tls_init()) return NULL;
        ssl = SSL_new(tls_ctx);
    }
    if (!ssl) {
        log_tls_error("SSL_new");
        return NULL;
    }

    SSL_set_verify(ssl, insecure ? SSL_VERIFY_NONE : SSL_VERIFY_PEER, NULL);
    Certs_Set_SNI(ssl, host);

    if (SSL_set_fd(ssl, fd) != 1) {
        log_tls_error("SSL_set_fd");
        SSL_free(ssl);
        return NULL;
    }
    if (SSL_connect(ssl) != 1) {
        long vr = SSL_get_verify_result(ssl);
        if (!insecure && vr != X509_V_OK)
            LOG_WARN("TLS certificate verification failed for %s: %s", host ? host : "broker",
                     X509_verify_cert_error_string(vr));
        else
            log_tls_error("SSL_connect");
        SSL_free(ssl);
        return NULL;
    }
    if (!insecure && SSL_get_verify_result(ssl) != X509_V_OK) {
        LOG_WARN("TLS certificate verification failed for %s", host ? host : "broker");
        SSL_free(ssl);
        return NULL;
    }
    if (!insecure && !Certs_Check_Server_Identity(ssl, host)) {
        LOG_WARN("TLS certificate of the broker does not match %s", host ? host : "the broker address");
        SSL_free(ssl);
        return NULL;
    }
    return ssl;
}

static void tls_close(SSL** ssl_ptr) {
    if (!ssl_ptr || !*ssl_ptr) return;
    SSL_shutdown(*ssl_ptr);
    SSL_free(*ssl_ptr);
    *ssl_ptr = NULL;
}

static int tcp_connect_raw(const char* host, int port) {
    struct addrinfo hints, *res, *rp;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%d", port);
    if (getaddrinfo(host, port_str, &hints, &res) != 0) {
        LOG_WARN("getaddrinfo failed for %s", host);
        return -1;
    }

    int fd = -1;
    for (rp = res; rp; rp = rp->ai_next) {
        fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd < 0) continue;

        struct timeval tv = { CONNECT_TIMEOUT_SEC, 0 };
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        int flag = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &flag, sizeof(flag));

        if (connect(fd, rp->ai_addr, rp->ai_addrlen) == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}

/* SOCKS5 CONNECT handshake — fd is already connected to the proxy.
 * Asks the proxy to tunnel to target_host:target_port.
 * Returns 0 on success, -1 on failure. */
static int socks5_handshake(int fd, const char* target_host, int target_port) {
    uint8_t buf[512];
    size_t host_len = strlen(target_host);
    if (host_len > 255) return -1;

    /* Greeting: VER=5, NMETHODS=1, METHOD=0 (no auth) */
    buf[0] = 0x05; buf[1] = 0x01; buf[2] = 0x00;
    if (send(fd, buf, 3, MSG_NOSIGNAL) != 3) return -1;

    /* Server choice */
    if (recv_exact(fd, NULL, buf, 2, CONNECT_TIMEOUT_SEC) != 2) return -1;
    if (buf[0] != 0x05 || buf[1] != 0x00) {
        LOG_WARN("SOCKS5: server rejected no-auth (method 0x%02x)", buf[1]);
        return -1;
    }

    /* CONNECT request: VER=5, CMD=1 (CONNECT), RSV=0, ATYP=3 (hostname) */
    int idx = 0;
    buf[idx++] = 0x05;
    buf[idx++] = 0x01;
    buf[idx++] = 0x00;
    buf[idx++] = 0x03;                         /* ATYP: domain name */
    buf[idx++] = (uint8_t)host_len;
    memcpy(buf + idx, target_host, host_len); idx += (int)host_len;
    buf[idx++] = (uint8_t)(target_port >> 8);
    buf[idx++] = (uint8_t)(target_port & 0xFF);
    if (send(fd, buf, idx, MSG_NOSIGNAL) != idx) return -1;

    /* Response: VER, REP, RSV, ATYP, BNDADDR, BNDPORT */
    if (recv_exact(fd, NULL, buf, 4, CONNECT_TIMEOUT_SEC) != 4) return -1;
    if (buf[0] != 0x05 || buf[1] != 0x00) {
        LOG_WARN("SOCKS5: CONNECT failed, REP=0x%02x", buf[1]);
        return -1;
    }
    /* Drain bound address */
    int drain = 0;
    if      (buf[3] == 0x01) drain = 4 + 2;   /* IPv4 + port */
    else if (buf[3] == 0x03) {
        uint8_t alen;
        if (recv_exact(fd, NULL, &alen, 1, CONNECT_TIMEOUT_SEC) != 1) return -1;
        drain = alen + 2;
    }
    else if (buf[3] == 0x04) drain = 16 + 2;  /* IPv6 + port */
    while (drain > 0) {
        int chunk = drain > (int)sizeof(buf) ? (int)sizeof(buf) : drain;
        if (recv_exact(fd, NULL, buf, chunk, CONNECT_TIMEOUT_SEC) != chunk) return -1;
        drain -= chunk;
    }
    return 0;
}

static int tcp_connect(const char* host, int port) {
    if (proxy_host[0]) {
        int fd = tcp_connect_raw(proxy_host, proxy_port);
        if (fd < 0) {
            LOG_WARN("SOCKS5 proxy connect failed (%s:%d)", proxy_host, proxy_port);
            return -1;
        }
        if (socks5_handshake(fd, host, port) != 0) {
            LOG_WARN("SOCKS5 handshake to %s:%d failed", host, port);
            close(fd);
            return -1;
        }
        LOG("SOCKS5 tunnel to %s:%d via %s:%d", host, port, proxy_host, proxy_port);
        return fd;
    }
    return tcp_connect_raw(host, port);
}

static int send_all(int fd, SSL* ssl, const uint8_t* data, int len) {
    int sent = 0;
    while (sent < len) {
        int n = ssl
            ? SSL_write(ssl, data + sent, len - sent)
            : (int)send(fd, data + sent, (size_t)(len - sent), MSG_NOSIGNAL);
        if (n <= 0) return -1;
        sent += n;
    }
    return sent;
}

/* Why the last recv_exact() failed; only the worker thread receives. */
static char recv_err[128] = "";

/* recv exactly n bytes with timeout — returns n on success, -1 on error/timeout */
static int recv_exact(int fd, SSL* ssl, uint8_t* buf, int n, int timeout_sec) {
    int received = 0;
    while (received < n) {
        /* OpenSSL reads whole TLS records, so the rest of a packet may already
         * be buffered in ssl with nothing left on the socket for select(). */
        if (!ssl || SSL_pending(ssl) <= 0) {
            fd_set fds;
            FD_ZERO(&fds); FD_SET(fd, &fds);
            struct timeval tv = { timeout_sec, 0 };
            int r = select(fd + 1, &fds, NULL, NULL, &tv);
            if (r <= 0) {
                if (r == 0) snprintf(recv_err, sizeof(recv_err), "no data for %ds mid-packet", timeout_sec);
                else snprintf(recv_err, sizeof(recv_err), "select failed: %s", strerror(errno));
                return -1;
            }
        }
        int got;
        if (ssl) {
            ERR_clear_error();
            errno = 0;
            got = SSL_read(ssl, buf + received, n - received);
            if (got <= 0) {
                int e = SSL_get_error(ssl, got);
                unsigned long q = ERR_peek_error();
                char detail[96] = "";
                if (q) ERR_error_string_n(q, detail, sizeof(detail));
                if (e == SSL_ERROR_ZERO_RETURN)
                    snprintf(recv_err, sizeof(recv_err), "broker closed the TLS session");
                else if (e == SSL_ERROR_SYSCALL && !q)
                    snprintf(recv_err, sizeof(recv_err), "connection closed by broker (%s)",
                             errno ? strerror(errno) : "EOF");
                else
                    snprintf(recv_err, sizeof(recv_err), "TLS read error %d %s", e, detail);
                return -1;
            }
        } else {
            got = (int)recv(fd, buf + received, (size_t)(n - received), 0);
            if (got <= 0) {
                if (got == 0) snprintf(recv_err, sizeof(recv_err), "connection closed by broker");
                else snprintf(recv_err, sizeof(recv_err), "read error: %s", strerror(errno));
                return -1;
            }
        }
        received += got;
    }
    return received;
}

/* =====================================================
 * MQTT packet builders
 * ===================================================== */
static int send_connect(int fd, SSL* ssl, const MQTT_Config* c) {
    Buf payload; buf_init(&payload);
    buf_append_str(&payload, "MQTT");           /* protocol name */
    buf_append_u8(&payload, 4);                 /* protocol level 3.1.1 */

    pthread_mutex_lock(&will_lock);
    int have_will = will_topic[0] ? 1 : 0;

    uint8_t connect_flags = 0x02;               /* clean session */
    if (have_will) {
        connect_flags |= 0x04;                              /* will flag */
        connect_flags |= (uint8_t)((will_qos & 0x03) << 3); /* will QoS */
        if (will_retain) connect_flags |= 0x20;
    }
    if (c->username[0]) connect_flags |= 0x80;
    if (c->username[0] && c->password[0]) connect_flags |= 0x40;
    buf_append_u8(&payload, connect_flags);
    buf_append_u16(&payload, (uint16_t)(c->keepalive > 0 ? c->keepalive : 60));
    buf_append_str(&payload, c->client_id[0] ? c->client_id : "acap_event_engine");
    if (have_will) {
        buf_append_str(&payload, will_topic);
        buf_append_bytes(&payload, will_payload, will_len);
    }
    pthread_mutex_unlock(&will_lock);

    if (c->username[0]) buf_append_str(&payload, c->username);
    if (c->username[0] && c->password[0]) buf_append_str(&payload, c->password);

    uint8_t rl[4];
    int rl_len = encode_remaining_length(rl, payload.len);

    Buf pkt; buf_init(&pkt);
    buf_append_u8(&pkt, MQTT_PKT_CONNECT);
    buf_append(&pkt, rl, rl_len);
    buf_append(&pkt, payload.data, payload.len);
    buf_free(&payload);

    if (pkt.failed) { LOG_WARN("could not build CONNECT packet"); buf_free(&pkt); return 0; }
    int ret = send_all(fd, ssl, pkt.data, pkt.len);
    buf_free(&pkt);
    return ret > 0 ? 1 : 0;
}

static int recv_connack(int fd, SSL* ssl) {
    uint8_t buf[4];
    if (recv_exact(fd, ssl, buf, 4, CONNECT_TIMEOUT_SEC) != 4) return 0;
    if (buf[0] != MQTT_PKT_CONNACK || buf[1] != 2) return 0;
    if (buf[3] != 0) {
        LOG_WARN("CONNACK returned code %d", buf[3]);
        return 0;
    }
    return 1;
}

static int send_subscribe(int fd, SSL* ssl, const char* topic_filter) {
    pthread_mutex_lock(&send_lock);
    uint16_t pid = packet_id++;
    if (packet_id == 0) packet_id = 1;

    Buf payload; buf_init(&payload);
    buf_append_u16(&payload, pid);
    buf_append_str(&payload, topic_filter);
    buf_append_u8(&payload, 1);   /* Request QoS 1 */

    uint8_t rl[4];
    int rl_len = encode_remaining_length(rl, payload.len);
    Buf pkt; buf_init(&pkt);
    buf_append_u8(&pkt, MQTT_PKT_SUBSCRIBE);
    buf_append(&pkt, rl, rl_len);
    buf_append(&pkt, payload.data, payload.len);
    buf_free(&payload);

    if (pkt.failed) { buf_free(&pkt); pthread_mutex_unlock(&send_lock); return 0; }
    int ret = send_all(fd, ssl, pkt.data, pkt.len);
    buf_free(&pkt);
    pthread_mutex_unlock(&send_lock);
    return ret > 0 ? 1 : 0;
}

static int send_unsubscribe(int fd, SSL* ssl, const char* topic_filter) {
    pthread_mutex_lock(&send_lock);
    uint16_t pid = packet_id++;
    if (packet_id == 0) packet_id = 1;

    Buf payload; buf_init(&payload);
    buf_append_u16(&payload, pid);
    buf_append_str(&payload, topic_filter);

    uint8_t rl[4];
    int rl_len = encode_remaining_length(rl, payload.len);
    Buf pkt; buf_init(&pkt);
    buf_append_u8(&pkt, MQTT_PKT_UNSUBSCRIBE);
    buf_append(&pkt, rl, rl_len);
    buf_append(&pkt, payload.data, payload.len);
    buf_free(&payload);

    if (pkt.failed) { buf_free(&pkt); pthread_mutex_unlock(&send_lock); return 0; }
    int ret = send_all(fd, ssl, pkt.data, pkt.len);
    buf_free(&pkt);
    pthread_mutex_unlock(&send_lock);
    return ret > 0 ? 1 : 0;
}

static void send_puback(int fd, SSL* ssl, uint16_t pid) {
    uint8_t pkt[4] = { MQTT_PKT_PUBACK, 2,
                       (uint8_t)(pid >> 8), (uint8_t)(pid & 0xFF) };
    pthread_mutex_lock(&send_lock);
    send_all(fd, ssl, pkt, 4);
    pthread_mutex_unlock(&send_lock);
}

static int send_pingreq(int fd, SSL* ssl) {
    uint8_t pkt[2] = { MQTT_PKT_PINGREQ, 0 };
    return send_all(fd, ssl, pkt, 2) > 0 ? 1 : 0;
}

static int send_disconnect(int fd, SSL* ssl) {
    uint8_t pkt[2] = { MQTT_PKT_DISCONNECT, 0 };
    return send_all(fd, ssl, pkt, 2) > 0 ? 1 : 0;
}

/* =====================================================
 * QoS 1 in-flight tracking
 *
 * Lock order is always send_lock -> inflight_lock. inflight_lock may be taken
 * on its own, but send_lock must never be taken while holding it.
 * ===================================================== */
static void inflight_add(uint16_t pid, const uint8_t* packet, int len) {
    pthread_mutex_lock(&inflight_lock);
    int slot = -1;
    for (int i = 0; i < MQTT_MAX_INFLIGHT; i++)
        if (!inflight[i].used) { slot = i; break; }

    if (slot < 0) {
        LOG_WARN("QoS 1 queue full (%d) — not tracking packet %u for resend",
                 MQTT_MAX_INFLIGHT, (unsigned)pid);
        pthread_mutex_unlock(&inflight_lock);
        return;
    }
    uint8_t* copy = malloc((size_t)len);
    if (!copy) {
        pthread_mutex_unlock(&inflight_lock);
        return;
    }
    memcpy(copy, packet, (size_t)len);
    inflight[slot].pid     = pid;
    inflight[slot].packet  = copy;
    inflight[slot].len     = len;
    inflight[slot].sent_at = time(NULL);
    inflight[slot].retries = 0;
    inflight[slot].used    = 1;
    inflight_count++;
    pthread_mutex_unlock(&inflight_lock);
}

static void inflight_release(int i) {
    free(inflight[i].packet);
    memset(&inflight[i], 0, sizeof(inflight[i]));
    if (inflight_count > 0) inflight_count--;
}

static void inflight_ack(uint16_t pid) {
    pthread_mutex_lock(&inflight_lock);
    for (int i = 0; i < MQTT_MAX_INFLIGHT; i++)
        if (inflight[i].used && inflight[i].pid == pid) { inflight_release(i); break; }
    pthread_mutex_unlock(&inflight_lock);
}

static void inflight_clear(const char* reason) {
    pthread_mutex_lock(&inflight_lock);
    int dropped = 0;
    for (int i = 0; i < MQTT_MAX_INFLIGHT; i++)
        if (inflight[i].used) { inflight_release(i); dropped++; }
    pthread_mutex_unlock(&inflight_lock);
    if (dropped) LOG_WARN("dropped %d unacknowledged QoS 1 message(s): %s", dropped, reason);
}

/* Caller must hold send_lock. */
static void inflight_retransmit(int fd, SSL* ssl) {
    time_t now = time(NULL);
    pthread_mutex_lock(&inflight_lock);
    for (int i = 0; i < MQTT_MAX_INFLIGHT; i++) {
        if (!inflight[i].used) continue;
        if ((now - inflight[i].sent_at) < MQTT_ACK_TIMEOUT_SEC) continue;

        if (inflight[i].retries >= MQTT_MAX_RETRIES) {
            LOG_WARN("QoS 1 packet %u unacknowledged after %d retries — giving up",
                     (unsigned)inflight[i].pid, MQTT_MAX_RETRIES);
            inflight_release(i);
            continue;
        }
        inflight[i].packet[0] |= 0x08;   /* DUP */
        inflight[i].retries++;
        inflight[i].sent_at = now;
        if (send_all(fd, ssl, inflight[i].packet, inflight[i].len) <= 0) {
            pthread_mutex_unlock(&inflight_lock);
            return;   /* connection is going down; the receive loop will notice */
        }
        LOG("resent QoS 1 packet %u (attempt %d)", (unsigned)inflight[i].pid, inflight[i].retries + 1);
    }
    pthread_mutex_unlock(&inflight_lock);
}

/* =====================================================
 * Dispatch incoming PUBLISH to the GMainLoop
 * ===================================================== */
typedef struct {
    char* topic;
    char* payload;
    int   payload_len;
} IncomingMsg;

static gboolean dispatch_message(gpointer data) {
    IncomingMsg* m = (IncomingMsg*)data;
    if (msg_cb) msg_cb(m->topic, m->payload, m->payload_len, msg_udata);
    free(m->topic);
    free(m->payload);
    free(m);
    return G_SOURCE_REMOVE;
}

/* Parse and dispatch a PUBLISH packet. buf holds the variable header + payload
 * (remaining_len bytes); for QoS 1 a PUBACK is sent back on fd. */
static void handle_publish(const uint8_t* buf, int remaining_len, uint8_t qos, int fd, SSL* ssl) {
    if (remaining_len < 2) return;
    int pos = 0;
    uint16_t topic_len = ((uint16_t)buf[pos] << 8) | buf[pos + 1];
    pos += 2;
    if (pos + topic_len > remaining_len) return;

    char* topic = malloc(topic_len + 1);
    if (!topic) return;
    memcpy(topic, buf + pos, topic_len);
    topic[topic_len] = '\0';
    pos += topic_len;

    /* QoS 1: variable header contains a 2-byte packet ID after the topic */
    if (qos == 1) {
        if (pos + 2 > remaining_len) { free(topic); return; }
        uint16_t pid = ((uint16_t)buf[pos] << 8) | buf[pos + 1];
        pos += 2;
        send_puback(fd, ssl, pid);
    }

    int payload_len = remaining_len - pos;
    char* payload = malloc(payload_len + 1);
    if (!payload) { free(topic); return; }
    memcpy(payload, buf + pos, payload_len);
    payload[payload_len] = '\0';

    IncomingMsg* m = malloc(sizeof(IncomingMsg));
    if (!m) { free(topic); free(payload); return; }
    m->topic       = topic;
    m->payload     = payload;
    m->payload_len = payload_len;
    g_idle_add_full(G_PRIORITY_DEFAULT, dispatch_message, m, NULL); /* not starved by a slow tick */
}

/* =====================================================
 * Worker thread — connect, receive loop, keepalive
 * ===================================================== */
/* Advance to the next broker in the list after a failed attempt.
 * Returns 1 when the list wrapped back to the primary. */
static int next_server(int count) {
    if (count <= 1) return 1;
    pthread_mutex_lock(&cfg_lock);
    server_index = (server_index + 1) % count;
    int wrapped = (server_index == 0);
    pthread_mutex_unlock(&cfg_lock);
    return wrapped;
}

/* Sleep between connection attempts, but wake immediately when the settings
 * change so a corrected broker address is not stuck behind a long backoff. */
static void wait_before_retry(int secs) {
    if (wake_pipe[0] < 0 || shutdown_pipe[0] < 0) { sleep(secs); return; }
    fd_set rfds; FD_ZERO(&rfds);
    FD_SET(wake_pipe[0], &rfds);
    FD_SET(shutdown_pipe[0], &rfds);
    int maxfd = wake_pipe[0] > shutdown_pipe[0] ? wake_pipe[0] : shutdown_pipe[0];
    struct timeval tv = { secs, 0 };
    /* shutdown_pipe is only polled here; the outer loop consumes it. */
    if (select(maxfd + 1, &rfds, NULL, NULL, &tv) > 0 && FD_ISSET(wake_pipe[0], &rfds))
        drain_pipe(wake_pipe[0]);
}

static int do_subscribe_all(int fd, SSL* ssl) {
    pthread_mutex_lock(&sub_lock);
    for (int i = 0; i < sub_count; i++) {
        if (!send_subscribe(fd, ssl, subscriptions[i])) {
            LOG_WARN("subscribe failed for '%s'", subscriptions[i]);
        }
    }
    pthread_mutex_unlock(&sub_lock);
    return 1;
}

static void* worker_fn(void* arg) {
    (void)arg;
    int reconnect_delay = RECONNECT_DELAY_MIN;
    unsigned backoff_gen = 0;   /* settings generation the backoff grew under */
    uint8_t recv_buf[MQTT_BUF_SIZE];
    int was_active = 0;   /* tried to connect since the last "stopped" entry */

    while (1) {
        fd_set check; FD_ZERO(&check); FD_SET(shutdown_pipe[0], &check);
        struct timeval tv_zero = {0, 0};
        if (select(shutdown_pipe[0] + 1, &check, NULL, NULL, &tv_zero) > 0) break;

        /* This attempt uses the current settings, so earlier reconnect
         * requests are satisfied. Drain before copying them: a request made
         * after the copy must still wake the next wait, or a corrected
         * password would sit behind the backoff. */
        drain_pipe(wake_pipe[0]);

        /* Take a private copy so a concurrent MQTT_Reconfigure cannot swap the
         * host out from under us mid-handshake. */
        MQTT_Config active;
        pthread_mutex_lock(&cfg_lock);
        memcpy(&active, &cfg, sizeof(active));
        unsigned active_gen = cfg_gen;
        pthread_mutex_unlock(&cfg_lock);

        /* New settings start a new backoff: failures with the old broker
         * address or password say nothing about the new ones. */
        if (active_gen != backoff_gen) {
            reconnect_delay = RECONNECT_DELAY_MIN;
            backoff_gen = active_gen;
        }

        if (!active.enabled || !active.host[0]) {
            if (was_active) {
                EventLog_System("mqtt", "info", "MQTT client stopped (%s)",
                                active.enabled ? "no broker configured" : "disabled in settings");
                was_active = 0;
            }
            wait_before_retry(2);
            continue;
        }
        was_active = 1;

        /* Pick the broker to try. Entry 0 is the primary; the list wraps. */
        int count = active.server_count > 0 ? active.server_count : 1;
        if (count > MQTT_MAX_SERVERS) count = MQTT_MAX_SERVERS;

        pthread_mutex_lock(&cfg_lock);
        if (server_index >= count) server_index = 0;
        int idx = server_index;
        pthread_mutex_unlock(&cfg_lock);

        char cur_host[256];
        int  cur_port;
        if (active.server_count > 0) {
            snprintf(cur_host, sizeof(cur_host), "%s", active.servers[idx].host);
            cur_port = active.servers[idx].port;
        } else {
            snprintf(cur_host, sizeof(cur_host), "%s", active.host);
            cur_port = active.port;
        }
        if (!cur_host[0]) { next_server(count); wait_before_retry(1); continue; }

        pthread_mutex_lock(&cfg_lock);
        snprintf(active_host, sizeof(active_host), "%s", cur_host);
        active_port = cur_port;
        pthread_mutex_unlock(&cfg_lock);

        char tls_note[128] = "";
        if (active.use_tls)
            snprintf(tls_note, sizeof(tls_note), " with TLS%s%s%s%s",
                     active.tls_profile[0] ? " (profile '" : "", active.tls_profile,
                     active.tls_profile[0] ? "')" : "",
                     active.tls_insecure ? " (certificate verification disabled)" : "");
        if (count > 1)
            LOG("connecting to %s:%d%s (broker %d of %d)", cur_host, cur_port,
                tls_note, idx + 1, count);
        else
            LOG("connecting to %s:%d%s", cur_host, cur_port, tls_note);
        int fd = tcp_connect(cur_host, cur_port);
        if (fd < 0) {
            int wrapped = next_server(count);
            LOG_WARN("TCP connect failed, retry in %ds", wrapped ? reconnect_delay : 1);
            wait_before_retry(wrapped ? reconnect_delay : 1);
            if (wrapped) reconnect_delay = reconnect_delay < RECONNECT_DELAY_MAX ? reconnect_delay * 2 : RECONNECT_DELAY_MAX;
            continue;
        }

        SSL* ssl = NULL;
        if (active.use_tls) {
            ssl = tls_connect(fd, cur_host, active.tls_insecure, active.tls_profile);
            if (!ssl) {
                close(fd);
                int wrapped = next_server(count);
                wait_before_retry(wrapped ? reconnect_delay : 1);
                if (wrapped) reconnect_delay = reconnect_delay < RECONNECT_DELAY_MAX ? reconnect_delay * 2 : RECONNECT_DELAY_MAX;
                continue;
            }
        }

        /* Last chance to register a will for the session about to start. */
        if (state_cb) state_cb(MQTT_STATE_PRECONNECT, state_udata);

        if (!send_connect(fd, ssl, &active) || !recv_connack(fd, ssl)) {
            LOG_WARN("MQTT handshake failed, retry in %ds", reconnect_delay);
            tls_close(&ssl);
            close(fd); fd = -1;
            server_index = (server_index + 1) % count;
            /* Woken by MQTT_Reconfigure, so corrected credentials apply at once. */
            wait_before_retry(reconnect_delay);
            reconnect_delay = reconnect_delay < RECONNECT_DELAY_MAX ? reconnect_delay * 2 : RECONNECT_DELAY_MAX;
            continue;
        }

        LOG("connected to %s:%d", cur_host, cur_port);
        EventLog_System("mqtt", "info", "Connected to %s:%d%s", cur_host, cur_port, tls_note);
        pthread_mutex_lock(&send_lock);
        sockfd    = fd;
        ssl_conn  = ssl;
        connected = 1;
        pthread_mutex_unlock(&send_lock);
        reconnect_delay = RECONNECT_DELAY_MIN;

        do_subscribe_all(fd, ssl);

        /* Subscriptions are restored first so a birth certificate published here
         * cannot race ahead of the command topics it announces. */
        if (state_cb) state_cb(MQTT_STATE_CONNECTED, state_udata);

        time_t last_ping = time(NULL);
        int keepalive = active.keepalive > 0 ? active.keepalive : 60;
        int forced_reconnect = 0;
        recv_err[0] = '\0';

        /* Receive loop */
        while (1) {
            fd_set rfds; FD_ZERO(&rfds);
            FD_SET(fd, &rfds);
            FD_SET(shutdown_pipe[0], &rfds);
            if (wake_pipe[0] >= 0) FD_SET(wake_pipe[0], &rfds);
            int maxfd = fd > shutdown_pipe[0] ? fd : shutdown_pipe[0];
            if (wake_pipe[0] > maxfd) maxfd = wake_pipe[0];
            /* Packets already decrypted into ssl's buffer never show up on the
             * socket, so don't wait for it and read them straight away. */
            int ssl_buffered = ssl && SSL_pending(ssl) > 0;
            struct timeval tv = { ssl_buffered ? 0 : 1, 0 };
            int r = select(maxfd + 1, &rfds, NULL, NULL, &tv);

            if (FD_ISSET(shutdown_pipe[0], &rfds)) goto cleanup;

            if (wake_pipe[0] >= 0 && FD_ISSET(wake_pipe[0], &rfds)) {
                drain_pipe(wake_pipe[0]);
                pthread_mutex_lock(&cfg_lock);
                int stale = cfg_gen == active_gen;
                pthread_mutex_unlock(&cfg_lock);
                if (stale) continue; /* this session already uses the change */
                LOG("reconnect requested");
                forced_reconnect = 1;
                break;
            }

            /* Keepalive */
            time_t now = time(NULL);
            if (keepalive > 0 && (now - last_ping) >= keepalive) {
                if (!send_pingreq(fd, ssl)) { LOG_WARN("pingreq failed"); break; }
                last_ping = now;
            }

            pthread_mutex_lock(&send_lock);
            inflight_retransmit(fd, ssl);
            pthread_mutex_unlock(&send_lock);

            if (!ssl_buffered && (r <= 0 || !FD_ISSET(fd, &rfds))) continue;

            uint8_t fhdr;
            if (recv_exact(fd, ssl, &fhdr, 1, RECV_TIMEOUT_SEC) != 1) break;

            /* Read remaining length (VLE) */
            int remaining_len = 0;
            int rl_complete = 0;
            for (int i = 0; i < 4; i++) {
                uint8_t b;
                if (recv_exact(fd, ssl, &b, 1, RECV_TIMEOUT_SEC) != 1) goto disconnect;
                remaining_len += (b & 0x7F) << (7 * i);
                if (!(b & 0x80)) { rl_complete = 1; break; }
            }
            if (!rl_complete) {
                /* A 4th byte with the continuation bit still set is malformed;
                 * the stream is no longer trustworthy. */
                LOG_WARN("malformed remaining length, dropping connection");
                goto disconnect;
            }

            /* Read variable header + payload */
            if (remaining_len > MQTT_BUF_SIZE) {
                /* Too big for our buffer: drain it so the stream stays framed
                 * rather than parsing past the end of recv_buf. */
                LOG_WARN("dropping oversized packet (%d bytes, limit %d)", remaining_len, MQTT_BUF_SIZE);
                int left = remaining_len;
                while (left > 0) {
                    int chunk = left < MQTT_BUF_SIZE ? left : MQTT_BUF_SIZE;
                    if (recv_exact(fd, ssl, recv_buf, chunk, RECV_TIMEOUT_SEC) != chunk) goto disconnect;
                    left -= chunk;
                }
                continue;
            }
            if (remaining_len > 0) {
                if (recv_exact(fd, ssl, recv_buf, remaining_len, RECV_TIMEOUT_SEC) != remaining_len) break;
            }

            uint8_t pkt_type = fhdr & 0xF0;
            if (pkt_type == MQTT_PKT_PUBLISH) {
                uint8_t qos_level = (fhdr >> 1) & 0x03;
                handle_publish(recv_buf, remaining_len, qos_level, fd, ssl);
            } else if (pkt_type == MQTT_PKT_PUBACK) {
                if (remaining_len >= 2)
                    inflight_ack((uint16_t)((recv_buf[0] << 8) | recv_buf[1]));
            }
            /* PINGRESP, SUBACK, UNSUBACK — no action needed */
            continue;

        disconnect:
            break;
        }

        if (forced_reconnect) {
            LOG("disconnected from %s: settings changed, reconnecting", active_host);
            EventLog_System("mqtt", "info", "Disconnected from %s: settings changed, reconnecting", active_host);
        } else {
            LOG_WARN("disconnected from %s%s%s", active_host, recv_err[0] ? ": " : "", recv_err);
        }
        pthread_mutex_lock(&send_lock);
        if (sockfd == fd) {
            sockfd = -1;
            ssl_conn = NULL;
            connected = 0;
        }
        pthread_mutex_unlock(&send_lock);
        tls_close(&ssl);
        close(fd); fd = -1;

        /* Clean sessions cannot be resumed, so anything unacknowledged is lost */
        inflight_clear("connection closed");

        if (state_cb) state_cb(MQTT_STATE_DISCONNECTED, state_udata);

        /* A deliberate reconnect should not wait out the failure backoff */
        if (forced_reconnect) {
            reconnect_delay = RECONNECT_DELAY_MIN;
            continue;
        }

        wait_before_retry(reconnect_delay);
        reconnect_delay = reconnect_delay < RECONNECT_DELAY_MAX ? reconnect_delay * 2 : RECONNECT_DELAY_MAX;
        continue;

    cleanup:
        pthread_mutex_lock(&send_lock);
        if (sockfd >= 0) {
            send_disconnect(sockfd, ssl_conn);
            tls_close(&ssl_conn);
            close(sockfd);
            sockfd = -1;
        }
        connected = 0;
        pthread_mutex_unlock(&send_lock);
        break;
    }
    return NULL;
}

/* =====================================================
 * Public API
 * ===================================================== */
int MQTT_Init(MQTT_Config* config, MQTT_Message_Callback cb, void* user_data) {
    memcpy(&cfg, config, sizeof(MQTT_Config));
    msg_cb    = cb;
    msg_udata = user_data;

    if (pipe(shutdown_pipe) < 0) {
        LOG_WARN("failed to create shutdown pipe");
        return 0;
    }
    if (pipe(wake_pipe) < 0) {
        LOG_WARN("failed to create wake pipe");
        close(shutdown_pipe[0]); close(shutdown_pipe[1]);
        shutdown_pipe[0] = shutdown_pipe[1] = -1;
        return 0;
    }
    fcntl(wake_pipe[0], F_SETFL, O_NONBLOCK);

    thread_running = 1;
    if (pthread_create(&worker_thread, NULL, worker_fn, NULL) != 0) {
        LOG_WARN("failed to start worker thread");
        thread_running = 0;
        return 0;
    }
    return 1;
}

void MQTT_Cleanup(void) {
    if (!thread_running) return;
    uint8_t sig = 1;
    ssize_t ignored = write(shutdown_pipe[1], &sig, 1);
    (void)ignored;
    pthread_join(worker_thread, NULL);
    thread_running = 0;
    close(shutdown_pipe[0]); close(shutdown_pipe[1]);
    shutdown_pipe[0] = shutdown_pipe[1] = -1;
    if (wake_pipe[0] >= 0) { close(wake_pipe[0]); close(wake_pipe[1]); }
    wake_pipe[0] = wake_pipe[1] = -1;
    inflight_clear("client shut down");
    if (tls_ctx) {
        SSL_CTX_free(tls_ctx);
        tls_ctx = NULL;
    }
}

int MQTT_Reconfigure(MQTT_Config* config) {
    pthread_mutex_lock(&cfg_lock);
    int host_changed = strcmp(cfg.host, config->host) != 0 || cfg.port != config->port ||
                       cfg.use_tls != config->use_tls || cfg.tls_insecure != config->tls_insecure ||
                       strcmp(cfg.tls_profile, config->tls_profile) != 0;
    int auth_changed  = strcmp(cfg.username, config->username) != 0 ||
                        strcmp(cfg.password, config->password) != 0 ||
                        strcmp(cfg.client_id, config->client_id) != 0;
    int enable_changed = cfg.enabled != config->enabled;
    int list_changed  = cfg.server_count != config->server_count;
    for (int i = 0; !list_changed && i < config->server_count && i < MQTT_MAX_SERVERS; i++)
        list_changed = strcmp(cfg.servers[i].host, config->servers[i].host) != 0 ||
                       cfg.servers[i].port != config->servers[i].port;

    memcpy(&cfg, config, sizeof(MQTT_Config));
    int restart = host_changed || auth_changed || list_changed || enable_changed;
    if (restart) {
        server_index = 0;   /* always come back to the primary broker */
        cfg_gen++;          /* with the copy, so a worker that takes it skips the wake */
    }
    pthread_mutex_unlock(&cfg_lock);

    /* Wake the worker whether or not it is currently connected: while it is
     * backing off it must pick up the corrected settings straight away. */
    if (restart) wake_worker();
    return 1;
}

void MQTT_TLS_Profile_Changed(const char* name) {
    if (!name) return;
    pthread_mutex_lock(&cfg_lock);
    int used = cfg.enabled && cfg.use_tls && strcmp(cfg.tls_profile, name) == 0;
    pthread_mutex_unlock(&cfg_lock);
    if (used) {
        LOG("TLS profile '%s' changed, reconnecting", name);
        request_reconnect();
    }
}

void MQTT_Set_Proxy(const char* ph, int pp) {
    int changed = (strcmp(proxy_host, ph ? ph : "") != 0 || proxy_port != pp);
    snprintf(proxy_host, sizeof(proxy_host), "%s", ph ? ph : "");
    proxy_port = pp;
    if (changed && connected) request_reconnect();
}

void MQTT_Set_State_Callback(MQTT_State_Callback cb, void* user_data) {
    state_cb    = cb;
    state_udata = user_data;
}

int MQTT_Set_Will(const char* topic, const void* payload, int payload_len,
                  int qos, int retain) {
    if (payload_len < 0) payload_len = 0;
    if (payload_len > MQTT_WILL_MAX) {
        LOG_WARN("will payload too large (%d > %d)", payload_len, MQTT_WILL_MAX);
        return 0;
    }
    pthread_mutex_lock(&will_lock);
    if (!topic || !topic[0]) {
        will_topic[0] = '\0';
        will_len = will_qos = will_retain = 0;
    } else {
        snprintf(will_topic, sizeof(will_topic), "%s", topic);
        if (payload_len) memcpy(will_payload, payload, (size_t)payload_len);
        will_len    = payload_len;
        will_qos    = (qos < 0 || qos > 1) ? 0 : qos;
        will_retain = retain ? 1 : 0;
    }
    pthread_mutex_unlock(&will_lock);
    return 1;
}

void MQTT_Force_Reconnect(void) {
    if (connected) request_reconnect();
}

int MQTT_Publish_Binary(const char* topic, const void* payload, int payload_len,
                        int retain, int qos) {
    if (!topic || !connected) return 0;
    if (qos < 0 || qos > 1) qos = 0;
    if (payload_len < 0) payload_len = 0;
    if (!payload) payload_len = 0;

    pthread_mutex_lock(&send_lock);
    if (sockfd < 0) { pthread_mutex_unlock(&send_lock); return 0; }

    int topic_len = (int)strlen(topic);
    /* QoS 1 adds a 2-byte packet ID after the topic */
    int var_len = 2 + topic_len + (qos > 0 ? 2 : 0) + payload_len;

    uint16_t pid = 0;
    if (qos > 0) {
        pid = packet_id++;
        if (packet_id == 0) packet_id = 1;
    }

    Buf pkt; buf_init(&pkt);
    uint8_t fhdr = (uint8_t)(MQTT_PKT_PUBLISH | ((qos & 0x03) << 1) | (retain ? 0x01 : 0x00));
    buf_append_u8(&pkt, fhdr);
    uint8_t rl[4];
    int rl_len = encode_remaining_length(rl, var_len);
    buf_append(&pkt, rl, rl_len);
    buf_append_u16(&pkt, (uint16_t)topic_len);
    buf_append(&pkt, (const uint8_t*)topic, topic_len);
    if (qos > 0) buf_append_u16(&pkt, pid);
    if (payload_len) buf_append(&pkt, (const uint8_t*)payload, payload_len);

    if (pkt.failed) {
        LOG_WARN("could not build PUBLISH for '%s' (%d bytes)", topic, payload_len);
        buf_free(&pkt);
        pthread_mutex_unlock(&send_lock);
        return 0;
    }
    int ret = send_all(sockfd, ssl_conn, pkt.data, pkt.len);
    if (ret > 0 && qos > 0) inflight_add(pid, pkt.data, pkt.len);
    buf_free(&pkt);
    pthread_mutex_unlock(&send_lock);
    return ret > 0 ? 1 : 0;
}

int MQTT_Publish(const char* topic, const char* payload, int retain, int qos) {
    return MQTT_Publish_Binary(topic, payload, payload ? (int)strlen(payload) : 0,
                               retain, qos);
}

int MQTT_Subscribe(const char* topic_filter) {
    if (!topic_filter) return 0;
    pthread_mutex_lock(&sub_lock);
    for (int i = 0; i < sub_count; i++) {
        if (strcmp(subscriptions[i], topic_filter) == 0) {
            sub_refs[i]++;
            pthread_mutex_unlock(&sub_lock);
            return 1;
        }
    }
    if (sub_count >= MAX_SUBSCRIPTIONS) {
        pthread_mutex_unlock(&sub_lock);
        LOG_WARN("subscription table full (%d) — cannot subscribe '%s'", MAX_SUBSCRIPTIONS, topic_filter);
        return 0;
    }
    snprintf(subscriptions[sub_count], 256, "%s", topic_filter);
    sub_refs[sub_count] = 1;
    sub_count++;
    pthread_mutex_unlock(&sub_lock);

    pthread_mutex_lock(&send_lock);
    int fd = sockfd;
    SSL* ssl = ssl_conn;
    pthread_mutex_unlock(&send_lock);
    if (fd >= 0) send_subscribe(fd, ssl, topic_filter);
    return 1;
}

void MQTT_Unsubscribe(const char* topic_filter) {
    if (!topic_filter) return;
    int drop = 0;
    pthread_mutex_lock(&sub_lock);
    for (int i = 0; i < sub_count; i++) {
        if (strcmp(subscriptions[i], topic_filter) == 0) {
            if (--sub_refs[i] > 0) break;   /* another owner still wants it */
            if (i < sub_count - 1) {
                memcpy(subscriptions[i], subscriptions[sub_count - 1], 256);
                sub_refs[i] = sub_refs[sub_count - 1];
            }
            sub_count--;
            drop = 1;
            break;
        }
    }
    pthread_mutex_unlock(&sub_lock);
    if (!drop) return;

    pthread_mutex_lock(&send_lock);
    int fd = sockfd;
    SSL* ssl = ssl_conn;
    pthread_mutex_unlock(&send_lock);
    if (fd >= 0) send_unsubscribe(fd, ssl, topic_filter);
}

int MQTT_Is_Connected(void) {
    return connected;
}

cJSON* MQTT_Status(void) {
    cJSON* obj = cJSON_CreateObject();
    pthread_mutex_lock(&cfg_lock);
    cJSON_AddBoolToObject(obj,   "enabled",   cfg.enabled);
    cJSON_AddBoolToObject(obj,   "connected", connected);
    cJSON_AddBoolToObject(obj,   "use_tls",   cfg.use_tls);
    cJSON_AddBoolToObject(obj,   "tls_insecure", cfg.use_tls && cfg.tls_insecure);
    cJSON_AddStringToObject(obj, "tls_profile", cfg.use_tls ? cfg.tls_profile : "");
    cJSON_AddStringToObject(obj, "host",      cfg.host);
    cJSON_AddNumberToObject(obj, "port",      cfg.port);
    cJSON_AddStringToObject(obj, "active_host", active_host);
    cJSON_AddNumberToObject(obj, "active_port", active_port);
    cJSON_AddNumberToObject(obj, "broker_count", cfg.server_count > 0 ? cfg.server_count : 1);
    cJSON_AddStringToObject(obj, "client_id", cfg.client_id);
    pthread_mutex_unlock(&cfg_lock);
    cJSON_AddNumberToObject(obj, "subscriptions", sub_count);
    cJSON_AddNumberToObject(obj, "qos1_inflight", inflight_count);
    return obj;
}
