/* SPDX-License-Identifier: MPL-2.0
 * Copyright (C) 2026 fm1-base contributors */
/* The host simulator's WebSocket server: the FM-1 as a MIDI port on the network, so a page (a synth, a controller,
 * a test) can play it and hear what it plays, as if it were plugged into its USB port. Built into the host simulator
 * only (host/plat_host.c includes this file; PLAT_WEB never does), from `NAME_host --ws PORT [SCRIPT [OUTDIR]]`.
 *
 * Why here: the device's server will be a small platform server over Wi-Fi (JieLi's Wi-Fi stack and lwIP): one page,
 * the 640-byte USB SysEx limit, a few KiB of buffers, no TLS, no JSON, no panel. It is not JieLi's whole WebSocket
 * stack (NoPoll/Mongoose) and does not need to be. A page's MIDI is the FM-1's USB MIDI: what comes in is
 * plat_midi_in's USB port, what goes out is plat_midi_send's TO_USB (and plat_sysex_send's SysEx). The app needs no
 * WebSocket code, and the same app runs against the simulator and, later, the FM-1.
 *
 * The wire (RFC 6455, no TLS):
 *   server -> page  a binary frame: one whole MIDI message (a SysEx frame whole; running status made whole)
 *                   a text frame: {"t":"hello","app":"TEMPLATE","protocol":1} when the page connects
 *   page -> server  a binary frame: MIDI bytes, one or more whole messages (running status, SysEx too)
 *                   a text frame: JSON for the page's hands on the simulated panel and for tests:
 *                     {"t":"key","k":7,"down":1,"v":100,"p":0}   a key down (velocity, pressure; down 0: up)
 *                     {"t":"keys","mask":123}                     every key held, bit k = key k (velocity 100)
 *                     {"t":"btn","b":"PLAY","down":1}              a panel button (plat.h B_* names)
 *                     {"t":"buttons","mask":123}                  every button held, bit B_*
 *                     {"t":"enc","e":3,"n":1}                     an encoder (index, or "name":"K1")
 *                     {"t":"master","v":3000}                     MASTER, 0..4096
 *                     {"t":"midi","d":[144,60,100]}               MIDI, as an array of bytes
 *                     {"t":"expect","what":"note"}                the app's/platform's state, as "expect" reads it
 *                     {"t":"ping"}                                -> {"t":"pong"}
 *
 * The page's panel messages are a simulator affordance (a real FM-1's hands are its keys); they let one browser tab
 * play the simulated FM-1 while another runs the synth. `expect` is the simulator's, not the device's.
 *
 * A connection is a USB connection: plat_midi_out_link changes when one arrives, so an app that greets a computer
 * does so for a page too. Bind: every interface by default (the page may be on a phone); FM1B_WS_BIND=127.0.0.1
 * keeps it local. Anyone who can reach the port can play the panel. An HTTPS page reaches a private/loopback IP
 * through Local Network Access (Chrome 147+/Firefox 154+), from a user gesture; see docs/WS.md. */
#undef __attribute__                            /* (host/plat_host.c empties it; glibc's socket headers need
                                                 * __attribute__((transparent_union)) for bind and accept) */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <strings.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#define __attribute__(x)

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0                          /* (macOS: SO_NOSIGPIPE, set on the socket) */
#endif

#define WS_MAX_CLIENTS 4u                       /* (the FM-1's own: one; two lets a page play and a synth listen) */
#define WS_IN_MAX 4096u                         /* a client's bytes waiting to be read: HTTP, then frames */
#define WS_MSG_MAX 2048u                        /* a whole message (a WebSocket one, or a SysEx frame) */
#define WS_OUT_MAX 8192u                        /* what waits for a slow client: more is dropped (a simulator) */
#define WS_HTTP_MAX 8192u
#define WS_GUID "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"

/* a midi packet's data bytes by its CIN, as USB-MIDI lays them out (host/plat_host.c mk_pkt, the emulator's midi_worklet) */
static const uint8_t ws_cin_bytes[16] = {0, 0, 2, 3, 3, 1, 2, 3, 3, 3, 3, 3, 2, 2, 3, 1};

typedef struct {
    int fd;
    uint8_t open;                               /* the handshake is done */
    uint8_t closing;                            /* a close frame went; the socket closes when it is flushed */
    uint8_t in[WS_IN_MAX];
    uint32_t in_n;
    uint8_t out[WS_OUT_MAX];
    uint32_t out_n, out_at;
    uint8_t frag[WS_MSG_MAX];                   /* a message in fragments: what has come */
    uint32_t frag_n;
    uint8_t frag_op;                            /* 1 text, 2 binary */
    uint32_t drops;                             /* frames this client could not take (out buffer full) */
} ws_client_t;

static ws_client_t ws_clients[WS_MAX_CLIENTS];
static int ws_fd = -1;
static const char *ws_bind_addr = "0.0.0.0";
static uint32_t ws_in_drops;                    /* MIDI packets dropped: the app's queue was full */
static uint8_t ws_usb_session;                  /* the pages hold the USB session (hsx_session: no cable before) */
static volatile sig_atomic_t ws_stop;

/* --------------------------------------------------------------- SHA-1, base 64 --- */
/* the handshake's Sec-WebSocket-Accept: base64(SHA-1(key + the protocol's GUID)), RFC 6455 1.3 */
typedef struct {
    uint32_t h[5];
    uint64_t len;
    uint8_t buf[64];
    uint32_t n;
} ws_sha1_t;

static uint32_t ws_rol(uint32_t v, int n) { return (v << n) | (v >> (32 - n)); }

static void ws_sha1_block(ws_sha1_t *s, const uint8_t *p)
{
    uint32_t w[80], a, b, c, d, e, i, f, k, t;
    for (i = 0; i < 16u; i++)
        w[i] = (uint32_t)p[4u * i] << 24 | (uint32_t)p[4u * i + 1u] << 16 | (uint32_t)p[4u * i + 2u] << 8 | p[4u * i + 3u];
    for (i = 16; i < 80u; i++)
        w[i] = ws_rol(w[i - 3u] ^ w[i - 8u] ^ w[i - 14u] ^ w[i - 16u], 1);
    a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3], e = s->h[4];
    for (i = 0; i < 80u; i++) {
        if (i < 20u) {
            f = (b & c) | (~b & d), k = 0x5A827999u;
        } else if (i < 40u) {
            f = b ^ c ^ d, k = 0x6ED9EBA1u;
        } else if (i < 60u) {
            f = (b & c) | (b & d) | (c & d), k = 0x8F1BBCDCu;
        } else {
            f = b ^ c ^ d, k = 0xCA62C1D6u;
        }
        t = ws_rol(a, 5) + f + e + k + w[i];
        e = d, d = c, c = ws_rol(b, 30), b = a, a = t;
    }
    s->h[0] += a, s->h[1] += b, s->h[2] += c, s->h[3] += d, s->h[4] += e;
}

static void ws_sha1_init(ws_sha1_t *s)
{
    s->h[0] = 0x67452301u, s->h[1] = 0xEFCDAB89u, s->h[2] = 0x98BADCFEu, s->h[3] = 0x10325476u,
    s->h[4] = 0xC3D2E1F0u, s->len = 0, s->n = 0;
}

static void ws_sha1_update(ws_sha1_t *s, const void *p, uint32_t n)
{
    const uint8_t *b = p;
    s->len += n;
    while (n--) {
        s->buf[s->n++] = *b++;
        if (s->n == 64u)
            ws_sha1_block(s, s->buf), s->n = 0;
    }
}

static void ws_sha1_final(ws_sha1_t *s, uint8_t out[20])
{
    uint64_t bits = s->len * 8u;
    uint8_t pad = 0x80, zero = 0, len[8];
    uint32_t i;
    for (i = 0; i < 8u; i++)
        len[i] = (uint8_t)(bits >> (56u - 8u * i));
    ws_sha1_update(s, &pad, 1);
    while (s->n != 56u)
        ws_sha1_update(s, &zero, 1);
    ws_sha1_update(s, len, 8);
    for (i = 0; i < 5u; i++) {
        out[4u * i] = (uint8_t)(s->h[i] >> 24), out[4u * i + 1u] = (uint8_t)(s->h[i] >> 16),
        out[4u * i + 2u] = (uint8_t)(s->h[i] >> 8), out[4u * i + 3u] = (uint8_t)s->h[i];
    }
}

static const char ws_b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static void ws_base64(const uint8_t *p, uint32_t n, char *out)
{
    uint32_t i = 0, o = 0;
    while (i + 3u <= n) {
        uint32_t v = (uint32_t)p[i] << 16 | (uint32_t)p[i + 1u] << 8 | p[i + 2u];
        out[o++] = ws_b64[v >> 18 & 63u], out[o++] = ws_b64[v >> 12 & 63u], out[o++] = ws_b64[v >> 6 & 63u],
        out[o++] = ws_b64[v & 63u];
        i += 3u;
    }
    if (i + 1u == n) {
        uint32_t v = (uint32_t)p[i] << 16;
        out[o++] = ws_b64[v >> 18 & 63u], out[o++] = ws_b64[v >> 12 & 63u], out[o++] = '=', out[o++] = '=';
    } else if (i + 2u == n) {
        uint32_t v = (uint32_t)p[i] << 16 | (uint32_t)p[i + 1u] << 8;
        out[o++] = ws_b64[v >> 18 & 63u], out[o++] = ws_b64[v >> 12 & 63u], out[o++] = ws_b64[v >> 6 & 63u],
        out[o++] = '=';
    }
    out[o] = 0;
}

/* --------------------------------------------------------------- clients and frames --- */
static uint32_t ws_open_count(void)
{
    uint32_t i, n = 0;
    for (i = 0; i < WS_MAX_CLIENTS; i++)
        n += ws_clients[i].fd >= 0 && ws_clients[i].open;
    return n;
}

static void ws_client_close(ws_client_t *c)
{
    int was_open;
    if (c->fd < 0)
        return;
    was_open = c->open;
    close(c->fd);
    c->fd = -1;
    c->open = c->closing = 0;
    c->in_n = c->out_n = c->out_at = c->frag_n = 0;
    if (ws_usb_session && !ws_open_count()) {   /* the last page went: the cable is out again */
        hsx_session = 0;
        ws_usb_session = 0;
    }
    if (was_open) {
        printf("ws: a page left (%u)\n", (unsigned)ws_open_count());
        fflush(stdout);
    }
}

static void ws_out_compact(ws_client_t *c)
{
    if (c->out_at) {
        if (c->out_at < c->out_n)
            memmove(c->out, c->out + c->out_at, c->out_n - c->out_at);
        c->out_n -= c->out_at;
        c->out_at = 0;
    }
}

static void ws_flush(ws_client_t *c)
{
    if (c->fd < 0)
        return;
    while (c->out_at < c->out_n) {
        ssize_t w = send(c->fd, c->out + c->out_at, (size_t)(c->out_n - c->out_at), MSG_NOSIGNAL);
        if (w > 0)
            c->out_at += (uint32_t)w;
        else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return;
        else if (w < 0 && errno == EINTR)
            continue;
        else {
            ws_client_close(c);
            return;
        }
    }
    c->out_n = c->out_at = 0;
    if (c->closing)
        ws_client_close(c);
}

static int ws_put_raw(ws_client_t *c, const void *p, size_t n)
{
    if (c->fd < 0 || c->closing)
        return -1;
    ws_flush(c);
    if (c->fd < 0)
        return -1;
    ws_out_compact(c);
    if (n > WS_OUT_MAX - c->out_n) {
        c->drops++;
        return -1;
    }
    memcpy(c->out + c->out_n, p, n);
    c->out_n += (uint32_t)n;
    return 0;
}

static uint32_t ws_frame_head(uint8_t *h, int op, size_t n)
{
    h[0] = (uint8_t)(0x80 | (op & 0x0F));
    if (n < 126u) {
        h[1] = (uint8_t)n;
        return 2;
    }
    if (n <= 0xFFFFu) {
        h[1] = 126, h[2] = (uint8_t)(n >> 8), h[3] = (uint8_t)n;
        return 4;
    }
    h[1] = 127;
    for (int i = 0; i < 8; i++)
        h[2u + i] = (uint8_t)((uint64_t)n >> (56 - 8 * i));
    return 10;
}

static int ws_send(ws_client_t *c, int op, const void *p, size_t n)
{
    uint8_t h[10];
    uint32_t hl = ws_frame_head(h, op, n);
    if (c->fd < 0 || c->closing)
        return -1;
    ws_flush(c);
    if (c->fd < 0)
        return -1;
    ws_out_compact(c);
    if ((size_t)hl + n > WS_OUT_MAX - c->out_n) {
        c->drops++;
        return -1;
    }
    memcpy(c->out + c->out_n, h, hl);
    c->out_n += hl;
    if (n) {
        memcpy(c->out + c->out_n, p, n);
        c->out_n += (uint32_t)n;
    }
    return 0;
}

static void ws_broadcast(int op, const void *p, size_t n)
{
    uint32_t i;
    if (!ws_open_count())
        return;
    for (i = 0; i < WS_MAX_CLIENTS; i++)
        if (ws_clients[i].fd >= 0 && ws_clients[i].open && !ws_clients[i].closing)
            ws_send(&ws_clients[i], op, p, n);
}

static void ws_close_frame(ws_client_t *c)
{
    static const uint8_t code[2] = {0x03, 0xE8};   /* 1000: normal closure */
    if (c->fd < 0 || c->closing)
        return;
    if (!c->open) {
        ws_client_close(c);
        return;
    }
    (void)ws_send(c, 0x8, code, 2);
    c->closing = 1;
}

/* --------------------------------------------------------------- MIDI in and out --- */
/* the app's queue (host/plat_host.c), as the script's "midi" fills it: PORT_USB */
static void ws_pkt_in(uint32_t pkt)
{
    if (mi_w - mi_r >= MQ) {
        ws_in_drops++;
        return;
    }
    min_q[mi_w % MQ] = pkt & ~0xF0u;            /* (the cable number left out, as the host's USB does) */
    min_port[mi_w++ % MQ] = PORT_USB;
}

/* the bytes a page sends: Web MIDI's whole-message model, running status and real time anywhere, SysEx whole to the
 * app (hsx_frame: the device's USB interrupt path, app_sysex and the platform's own frames first) */
static uint8_t ws_in_msg[3];
static uint8_t ws_in_status;
static uint32_t ws_in_n;
static uint8_t ws_sx_in[WS_MSG_MAX];
static uint32_t ws_sx_in_n;

static uint32_t ws_data_bytes(uint8_t st)
{
    uint8_t hi = st & 0xF0u;
    if (hi == 0xC0u || hi == 0xD0u)
        return 1;
    if (st < 0xF0u)
        return 2;
    if (st == 0xF1u || st == 0xF3u)
        return 1;
    if (st == 0xF2u)
        return 2;
    return 0;                                   /* F6, F4, F5: none; F0 and F7 are not here */
}

static uint8_t ws_cin(uint8_t st)
{
    if (st < 0xF0u)
        return st >> 4;
    if (st == 0xF1u || st == 0xF3u)
        return 2;
    if (st == 0xF2u)
        return 3;
    return 0x0F;
}

static void ws_msg_emit(void)
{
    uint8_t st = ws_in_msg[0];
    ws_pkt_in((uint32_t)ws_cin(st) | (uint32_t)st << 8 | (uint32_t)ws_in_msg[1] << 16 |
              (uint32_t)ws_in_msg[2] << 24);
    if (st >= 0xF0u)                            /* (a system common has no running status) */
        ws_in_status = 0;
    ws_in_n = 0;
    ws_in_msg[1] = ws_in_msg[2] = 0;
}

static void ws_midi_bytes(const uint8_t *p, uint32_t n)
{
    uint32_t i;
    for (i = 0; i < n; i++) {
        uint8_t b = p[i];
        if (b >= 0xF8u) {                       /* real time: at once, anywhere */
            ws_pkt_in(0x0Fu | (uint32_t)b << 8);
            continue;
        }
        if (b == 0xF0u) {                       /* SysEx: collected to F7, then the app's */
            ws_sx_in_n = 0;
            ws_sx_in[ws_sx_in_n++] = b;
            ws_in_status = 0, ws_in_n = 0;
            continue;
        }
        if (ws_sx_in_n) {
            if (b < 0x80u || b == 0xF7u) {
                if (ws_sx_in_n < WS_MSG_MAX)
                    ws_sx_in[ws_sx_in_n++] = b;
                if (b == 0xF7u) {
                    if (ws_sx_in_n <= WS_MSG_MAX)
                        (void)hsx_frame(ws_sx_in, ws_sx_in_n);
                    ws_sx_in_n = 0;
                }
                continue;
            }
            ws_sx_in_n = 0;                     /* (a status inside: the frame is lost, the status taken) */
        }
        if (b & 0x80u) {
            if (b == 0xF7u)
                continue;
            if (b >= 0xF0u) {
                if (b == 0xF4u || b == 0xF5u) {  /* undefined: ignored */
                    ws_in_status = 0, ws_in_n = 0;
                    continue;
                }
                ws_in_status = b, ws_in_msg[0] = b, ws_in_msg[1] = ws_in_msg[2] = 0, ws_in_n = 1;
                if (ws_data_bytes(b) == 0) {
                    ws_msg_emit();
                }
            } else {
                ws_in_status = b, ws_in_msg[0] = b, ws_in_msg[1] = ws_in_msg[2] = 0, ws_in_n = 1;
                if (ws_data_bytes(b) == 0)      /* (a status with no data: none) */
                    ws_in_n = 0;
            }
            continue;
        }
        if (!ws_in_status)
            continue;
        if (ws_in_n == 0)
            ws_in_msg[0] = ws_in_status, ws_in_msg[1] = ws_in_msg[2] = 0, ws_in_n = 1;
        if (ws_in_n < 3u)
            ws_in_msg[ws_in_n++] = b;
        if (ws_in_n == 1u + ws_data_bytes(ws_in_msg[0]))
            ws_msg_emit();
    }
}

/* the app's MIDI out (host/plat_host.c plat_midi_send, TO_USB): whole messages to every page */
static uint8_t ws_out_sx[WS_MSG_MAX];
static uint32_t ws_out_sx_n;
static uint8_t ws_out_msg[3];

static void ws_midi_out(uint32_t pkt)
{
    uint32_t cin = pkt & 0x0Fu, n = ws_cin_bytes[cin], i;
    if (!ws_open_count())
        return;
    ws_out_msg[0] = (uint8_t)(pkt >> 8), ws_out_msg[1] = (uint8_t)(pkt >> 16), ws_out_msg[2] = (uint8_t)(pkt >> 24);
    if (cin >= 4u && cin <= 7u) {              /* SysEx packets: collected to F7, then one frame */
        for (i = 0; i < n; i++) {
            uint8_t b = ws_out_msg[i];
            if (b == 0xF0u)
                ws_out_sx_n = 0;
            if (ws_out_sx_n < WS_MSG_MAX)
                ws_out_sx[ws_out_sx_n++] = b;
            if (b == 0xF7u) {
                ws_broadcast(0x2, ws_out_sx, ws_out_sx_n);
                ws_out_sx_n = 0;
            }
        }
        return;
    }
    if (n)
        ws_broadcast(0x2, ws_out_msg, n);
}

/* the app's SysEx (host/plat_host.c hsx_keep: plat_sysex_send, streams, the platform's answers): whole frames */
static uint8_t ws_sx_out[WS_MSG_MAX];
static uint32_t ws_sx_out_n;

static void ws_sysex_keep(const uint8_t *p, uint32_t n)
{
    uint32_t i;
    if (!ws_open_count())
        return;
    for (i = 0; i < n; i++) {
        uint8_t b = p[i];
        if (b == 0xF0u)
            ws_sx_out_n = 0;
        if (ws_sx_out_n < WS_MSG_MAX)
            ws_sx_out[ws_sx_out_n++] = b;
        if (b == 0xF7u) {
            ws_broadcast(0x2, ws_sx_out, ws_sx_out_n);
            ws_sx_out_n = 0;
        }
    }
}

/* --------------------------------------------------------------- the page's panel and checks --- */
static void ws_key(ws_client_t *c, int k, int down, int vel, int press)
{
    (void)c;
    if (k < 0 || k >= NKEYS)
        return;
    if (down)
        held_keys |= 1u << k;
    else
        held_keys &= ~(1u << k);
#ifdef APP_KEY_SENSE
    app_host_key((uint32_t)k, down ? (vel > 0 ? (uint32_t)vel : 100u) : 0u, down && press > 0 ? (uint32_t)press : 0u);
#else
    (void)vel, (void)press;
#endif
}

static void ws_keys(ws_client_t *c, uint32_t mask)
{
    uint32_t was = held_keys, i;
    (void)c;
    held_keys = mask;
#ifdef APP_KEY_SENSE
    for (i = 0; i < NKEYS; i++)
        if ((was ^ mask) & (1u << i))
            app_host_key(i, mask & (1u << i) ? 100u : 0u, 0);
#endif
}

static void ws_buttons(ws_client_t *c, uint32_t mask)
{
    (void)c;
    held_btn = mask;
}

static const char *ws_jval(const char *j, const char *key)
{
    size_t kl = strlen(key);
    const char *p = j;
    while ((p = strchr(p, '"')) != NULL) {
        if (!strncmp(p + 1, key, kl) && p[1 + kl] == '"') {
            const char *q = p + 2 + kl;
            while (*q == ' ' || *q == '\t')
                q++;
            if (*q == ':') {
                q++;
                while (*q == ' ' || *q == '\t')
                    q++;
                return q;
            }
        }
        p++;
    }
    return NULL;
}

static int ws_jint(const char *j, const char *key, int *out)
{
    const char *v = ws_jval(j, key);
    char *e;
    long n;
    if (!v)
        return 0;
    errno = 0;
    n = strtol(v, &e, 10);
    if (e == v || errno)
        return 0;
    *out = (int)n;
    return 1;
}

static int ws_jstr(const char *j, const char *key, char *out, size_t n)
{
    const char *v = ws_jval(j, key);
    size_t i = 0;
    if (!v || *v != '"')
        return 0;
    v++;
    while (v[i] && v[i] != '"' && i + 1 < n) {
        out[i] = v[i];
        i++;
    }
    out[i] = 0;
    return 1;
}

static int ws_jbytes(const char *j, const char *key, uint8_t *out, uint32_t max)
{
    const char *v = ws_jval(j, key);
    uint32_t n = 0;
    if (!v || *v != '[')
        return 0;
    v++;
    while (*v && *v != ']' && n < max) {
        char *e;
        long x;
        while (*v == ' ' || *v == '\t' || *v == ',')
            v++;
        if (*v == ']' || !*v)
            break;
        errno = 0;
        x = strtol(v, &e, 10);
        if (e == v || errno || x < 0 || x > 255)
            return 0;
        out[n++] = (uint8_t)x;
        v = e;
    }
    return (int)n;
}

/* what "expect" can read here: the app's own (APP_HOST_EXPECT) and the platform's few a page needs */
static int ws_expect_value(const char *what, int *got)
{
    if (!strcmp(what, "ms"))
        *got = (int)now_ms;
    else if (!strcmp(what, "keys"))
        *got = (int)plat_keys();
    else if (!strcmp(what, "buttons"))
        *got = (int)plat_buttons();
    else if (!strcmp(what, "master"))
        *got = (int)plat_master();
    else if (!strcmp(what, "ws_clients"))
        *got = (int)ws_open_count();
    else if (!strcmp(what, "midi_out"))
        *got = (int)midi_out_count;
    else if (!strcmp(what, "midi_in_usb") || !strcmp(what, "midi_in"))
        *got = (int)plat_midi_count(PORT_USB, 0);
    else if (!strcmp(what, "clocks_out"))
        *got = (int)clock_out_count;
    else if (!strcmp(what, "midi_in_from"))
        *got = (int)plat_midi_in_from();
#ifdef APP_HOST_EXPECT
    else if (app_expect(what, got))
        ;
#endif
    else
        return 0;
    return 1;
}

static void ws_state(ws_client_t *c, const char *what)
{
    char line[160], clean[80];
    uint32_t i;
    int got = 0, ok;
    for (i = 0; what[i] && i + 1 < sizeof clean; i++)
        clean[i] = (char)((what[i] >= 'a' && what[i] <= 'z') || (what[i] >= 'A' && what[i] <= 'Z') ||
                          (what[i] >= '0' && what[i] <= '9') || what[i] == '_' || what[i] == '.' || what[i] == '-'
                              ? what[i] : '?');
    clean[i] = 0;
    ok = ws_expect_value(what, &got);
    snprintf(line, sizeof line, "{\"t\":\"state\",\"what\":\"%s\",\"value\":%d,\"ok\":%s}", clean, ok ? got : -1,
             ok ? "true" : "false");
    ws_send(c, 0x1, line, strlen(line));
}

static void ws_text(ws_client_t *c, const uint8_t *p, uint32_t n)
{
    static char js[WS_MSG_MAX + 1];
    char cmd[32], name[32];
    if (n > WS_MSG_MAX) {
        ws_close_frame(c);
        return;
    }
    memcpy(js, p, n);
    js[n] = 0;
    if (!ws_jstr(js, "t", cmd, sizeof cmd)) {
        ws_send(c, 0x1, "{\"t\":\"error\",\"what\":\"no command\"}", sizeof "{\"t\":\"error\",\"what\":\"no command\"}" - 1);
        return;
    }
    if (!strcmp(cmd, "key")) {
        int k = 0, down = 0, vel = 0, press = 0;
        (void)ws_jint(js, "k", &k);
        if (!ws_jint(js, "down", &down))
            (void)ws_jint(js, "up", &down), down = !down;
        (void)ws_jint(js, "v", &vel);
        (void)ws_jint(js, "p", &press);
        ws_key(c, k, down, vel, press);
    } else if (!strcmp(cmd, "keys")) {
        int mask = 0;
        if (ws_jint(js, "mask", &mask))
            ws_keys(c, (uint32_t)mask);
    } else if (!strcmp(cmd, "btn")) {
        int down = 0, b;
        if (!ws_jint(js, "down", &down))
            (void)ws_jint(js, "up", &down), down = !down;
        if (ws_jstr(js, "b", name, sizeof name) && (b = find_name(BTN_N, NB, name)) >= 0) {
            if (down)
                held_btn |= 1u << b;
            else
                held_btn &= ~(1u << b);
        }
    } else if (!strcmp(cmd, "buttons")) {
        int mask = 0;
        if (ws_jint(js, "mask", &mask))
            ws_buttons(c, (uint32_t)mask);
    } else if (!strcmp(cmd, "enc")) {
        int e = -1, det = 0;
        if (!ws_jint(js, "e", &e) && ws_jstr(js, "name", name, sizeof name))
            e = find_name(ENC_N, NE, name);
        (void)ws_jint(js, "n", &det);
        if (e >= 0 && e < NE)
            enc_acc[e] += det;
    } else if (!strcmp(cmd, "master")) {
        int v = 0;
        if (ws_jint(js, "v", &v))
            master = (uint32_t)clamp(v, 0, 4096);
    } else if (!strcmp(cmd, "midi")) {
        uint8_t b[WS_MSG_MAX];
        int got = ws_jbytes(js, "d", b, sizeof b);
        if (got > 0)
            ws_midi_bytes(b, (uint32_t)got);
    } else if (!strcmp(cmd, "expect")) {
        if (ws_jstr(js, "what", name, sizeof name))
            ws_state(c, name);
    } else if (!strcmp(cmd, "ping")) {
        ws_send(c, 0x1, "{\"t\":\"pong\"}", sizeof "{\"t\":\"pong\"}" - 1);
    } else if (!strcmp(cmd, "hello")) {
        char line[96];
        int len = snprintf(line, sizeof line, "{\"t\":\"hello\",\"app\":\"%s\",\"protocol\":1}", APP_NAME);
        ws_send(c, 0x1, line, (size_t)len);
    } else {
        char line[128];
        int len = snprintf(line, sizeof line, "{\"t\":\"error\",\"what\":\"%s\"}", cmd);
        ws_send(c, 0x1, line, (size_t)len);
    }
}

/* --------------------------------------------------------------- frames --- */
static uint32_t ws_be16(const uint8_t *p) { return (uint32_t)p[0] << 8 | p[1]; }

static void ws_frame(ws_client_t *c, int op, const uint8_t *p, uint32_t n, int fin)
{
    if (op == 0x9) {                            /* ping */
        if (n > 125u)
            ws_close_frame(c);
        else
            (void)ws_send(c, 0xA, p, n);
        return;
    }
    if (op == 0xA)                              /* pong */
        return;
    if (op == 0x8) {                            /* close */
        ws_close_frame(c);
        return;
    }
    if (op != 0x0 && op != 0x1 && op != 0x2) {
        ws_close_frame(c);
        return;
    }
    if (op == 0x0) {                            /* continuation */
        if (!c->frag_op) {
            ws_close_frame(c);
            return;
        }
        if (n > WS_MSG_MAX - c->frag_n) {
            ws_close_frame(c);
            return;
        }
        memcpy(c->frag + c->frag_n, p, n);
        c->frag_n += n;
        if (fin) {
            int fop = c->frag_op;
            c->frag_op = 0;
            ws_frame(c, fop, c->frag, c->frag_n, 1);
        }
        return;
    }
    if (c->frag_op) {                           /* a new message inside one: not allowed */
        ws_close_frame(c);
        return;
    }
    if (!fin) {
        if (n > WS_MSG_MAX) {
            ws_close_frame(c);
            return;
        }
        c->frag_op = (uint8_t)op, c->frag_n = n;
        memcpy(c->frag, p, n);
        return;
    }
    if (op == 0x2)
        ws_midi_bytes(p, n);
    else
        ws_text(c, p, n);
}

/* a client's stream: the HTTP handshake first, then a frame at a time */
static void ws_frames(ws_client_t *c)
{
    static uint8_t payload[WS_MSG_MAX];
    uint32_t at = 0;
    while (c->fd >= 0 && c->in_n - at >= 2u) {
        const uint8_t *h = c->in + at;
        uint32_t fin = h[0] & 0x80u, op = h[0] & 0x0Fu, masked = h[1] & 0x80u, len = h[1] & 0x7Fu, hl = 2;
        uint64_t big = len;
        if (h[0] & 0x70u) {                     /* no extension is negotiated */
            ws_close_frame(c);
            return;
        }
        if (len == 126u) {
            if (c->in_n - at < 4u)
                break;
            big = ws_be16(h + 2), hl = 4;
        } else if (len == 127u) {
            uint32_t i;
            if (c->in_n - at < 10u)
                break;
            big = 0;
            for (i = 0; i < 8u; i++)
                big = big << 8 | h[2u + i];
            hl = 10;
        }
        if (big > WS_MSG_MAX || ((op & 0x8u) && big > 125u)) {
            ws_close_frame(c);
            return;
        }
        if (!masked) {                          /* a client's frames are always masked */
            ws_close_frame(c);
            return;
        }
        if (c->in_n - at < hl + 4u + (uint32_t)big)
            break;
        for (uint32_t i = 0; i < big; i++)
            payload[i] = h[hl + 4u + i] ^ h[hl + (i & 3u)];
        at += hl + 4u + (uint32_t)big;
        ws_frame(c, (int)op, payload, (uint32_t)big, (int)fin);
        if (c->fd < 0)
            return;
    }
    if (at && c->in_n > at) {
        memmove(c->in, c->in + at, c->in_n - at);
        c->in_n -= at;
    } else if (at) {
        c->in_n = 0;
    }
}

/* --------------------------------------------------------------- HTTP handshake --- */
static const char *ws_header(const char *req, const char *name, char *out, size_t n)
{
    size_t nl = strlen(name);
    const char *p = req;
    while (*p) {
        const char *e = strstr(p, "\r\n");
        if (!e)
            break;
        if ((size_t)(e - p) > nl && !strncasecmp(p, name, nl) && p[nl] == ':') {
            const char *v = p + nl + 1;
            size_t k = 0;
            while (*v == ' ' || *v == '\t')
                v++;
            while (v + k < e && k + 1 < n) {
                out[k] = v[k];
                k++;
            }
            out[k] = 0;
            return out;
        }
        p = e + 2;
    }
    return NULL;
}

static void ws_accept(ws_client_t *c)
{
    char req[WS_HTTP_MAX + 1], key[256], accept[64], resp[512];
    char sha[20];
    ws_sha1_t s;
    const char *end = NULL;
    uint32_t i, hlen = 0;
    for (i = 0; i + 4u <= c->in_n; i++)
        if (!memcmp(c->in + i, "\r\n\r\n", 4)) {
            end = (const char *)c->in + i + 4u;
            hlen = i + 4u;
            break;
        }
    if (!end) {
        if (c->in_n > WS_HTTP_MAX)
            ws_client_close(c);
        return;
    }
    if (hlen > sizeof req) {
        ws_client_close(c);
        return;
    }
    memcpy(req, c->in, hlen);
    req[hlen] = 0;
    if (strncmp(req, "GET ", 4) || !ws_header(req, "Sec-WebSocket-Key", key, sizeof key)) {
        static const char no[] = "HTTP/1.1 400 Bad Request\r\nConnection: close\r\n\r\n";
        (void)ws_put_raw(c, no, sizeof no - 1);
        c->closing = 1;
        ws_flush(c);
        return;
    }
    if (strlen(key) < 16u || strlen(key) >= sizeof key / 2u) {   /* (not a key: not a WebSocket) */
        static const char no[] = "HTTP/1.1 400 Bad Request\r\nConnection: close\r\n\r\n";
        (void)ws_put_raw(c, no, sizeof no - 1);
        c->closing = 1;
        ws_flush(c);
        return;
    }
    ws_sha1_init(&s);
    ws_sha1_update(&s, key, (uint32_t)strlen(key));
    ws_sha1_update(&s, WS_GUID, (uint32_t)strlen(WS_GUID));
    ws_sha1_final(&s, (uint8_t *)sha);
    ws_base64((const uint8_t *)sha, 20, accept);
    snprintf(resp, sizeof resp,
             "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
             "Sec-WebSocket-Accept: %s\r\n\r\n",
             accept);
    if (ws_put_raw(c, resp, strlen(resp))) {
        ws_client_close(c);
        return;
    }
    c->open = 1;
    usb_links++;                                /* (a new USB connection: plat_midi_out_link changes) */
    if (!hsx_session) {                         /* (the pages are a computer: no cable, a new session) */
        hsx_session = ++hsx_plugs;
        ws_usb_session = 1;
    }
    {
        char line[96];
        int len = snprintf(line, sizeof line, "{\"t\":\"hello\",\"app\":\"%s\",\"protocol\":1}", APP_NAME);
        ws_send(c, 0x1, line, (size_t)len);
    }
    if (c->in_n > hlen) {
        memmove(c->in, c->in + hlen, c->in_n - hlen);
        c->in_n -= hlen;
    } else {
        c->in_n = 0;
    }
    ws_flush(c);
    printf("ws: a page connected (%u)\n", (unsigned)ws_open_count());
    fflush(stdout);
    ws_frames(c);
}

static void ws_client_read(ws_client_t *c)
{
    for (;;) {
        ssize_t n;
        if (c->in_n >= WS_IN_MAX) {
            ws_client_close(c);
            return;
        }
        n = recv(c->fd, c->in + c->in_n, (size_t)(WS_IN_MAX - c->in_n), 0);
        if (n > 0) {
            c->in_n += (uint32_t)n;
            if (!c->open)
                ws_accept(c);
            else
                ws_frames(c);
            if (c->fd < 0)
                return;
            if (c->closing) {                   /* (the close frame, or a bad handshake's answer, goes now) */
                ws_flush(c);
                return;
            }
        } else if (n == 0) {
            ws_client_close(c);
            return;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break;
        } else if (errno == EINTR) {
            continue;
        } else {
            ws_client_close(c);
            return;
        }
    }
    ws_flush(c);
}

/* --------------------------------------------------------------- the server --- */
static int ws_listen(uint16_t port)
{
    struct sockaddr_in a;
    uint32_t i;
    int on = 1;
    if (ws_fd >= 0)
        return 0;
    for (i = 0; i < WS_MAX_CLIENTS; i++)
        ws_clients[i].fd = -1;
    if (getenv("FM1B_WS_BIND") && getenv("FM1B_WS_BIND")[0])
        ws_bind_addr = getenv("FM1B_WS_BIND");
    ws_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (ws_fd < 0)
        return -1;
    setsockopt(ws_fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
#ifdef SO_NOSIGPIPE
    setsockopt(ws_fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
#endif
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    if (!strcmp(ws_bind_addr, "0.0.0.0"))
        a.sin_addr.s_addr = htonl(INADDR_ANY);
    else if (!strcmp(ws_bind_addr, "localhost") || !strcmp(ws_bind_addr, "127.0.0.1"))
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    else if (inet_pton(AF_INET, ws_bind_addr, &a.sin_addr) != 1) {
        close(ws_fd);
        ws_fd = -1;
        return -1;
    }
    if (bind(ws_fd, (const struct sockaddr *)&a, sizeof a) || listen(ws_fd, 8)) {
        close(ws_fd);
        ws_fd = -1;
        return -1;
    }
    if (fcntl(ws_fd, F_SETFL, fcntl(ws_fd, F_GETFL, 0) | O_NONBLOCK) < 0) {
        close(ws_fd);
        ws_fd = -1;
        return -1;
    }
    return 0;
}

static void ws_poll(int timeout_ms)
{
    fd_set r;
    int maxfd = ws_fd, rc;
    struct timeval tv;
    uint32_t k;
    FD_ZERO(&r);
    if (ws_fd >= 0)
        FD_SET(ws_fd, &r);
    for (k = 0; k < WS_MAX_CLIENTS; k++)
        if (ws_clients[k].fd >= 0) {
            FD_SET(ws_clients[k].fd, &r);
            if (ws_clients[k].fd > maxfd)
                maxfd = ws_clients[k].fd;
        }
    if (maxfd < 0)
        return;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    rc = select(maxfd + 1, &r, NULL, NULL, &tv);
    if (rc < 0)
        return;                                 /* (EINTR: the live loop looks at ws_stop) */
    if (ws_fd >= 0 && FD_ISSET(ws_fd, &r)) {
        for (;;) {
            int fd = accept(ws_fd, (struct sockaddr *)0, (socklen_t *)0);
            ws_client_t *c = NULL;
            if (fd < 0)
                break;
#ifdef SO_NOSIGPIPE
            {
                int on = 1;
                setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
            }
#endif
            for (k = 0; k < WS_MAX_CLIENTS; k++)
                if (ws_clients[k].fd < 0) {
                    c = &ws_clients[k];
                    break;
                }
            if (!c) {
                close(fd);
                continue;
            }
            memset(c, 0, sizeof *c);
            c->fd = fd;
            fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
        }
    }
    for (k = 0; k < WS_MAX_CLIENTS; k++) {
        ws_client_t *c = &ws_clients[k];
        if (c->fd < 0)
            continue;
        if (FD_ISSET(c->fd, &r))
            ws_client_read(c);
        else
            ws_flush(c);
    }
}

static void ws_on_signal(int sig)
{
    (void)sig;
    ws_stop = 1;
}

/* the live loop: the app runs in real time, a millisecond at a time, while pages come and go */
static int ws_live(int port)
{
    double t0;
    uint64_t tick = 0;
    if (ws_listen((uint16_t)port)) {
        fprintf(stderr, "ws: cannot listen on %s:%d (%s)\n", ws_bind_addr, port, strerror(errno));
        return 2;
    }
    signal(SIGINT, ws_on_signal);
    signal(SIGTERM, ws_on_signal);
    printf("ws: listening on ws://%s:%d/ (Ctrl-C ends the run)\n", ws_bind_addr, port);
    if (!strcmp(ws_bind_addr, "0.0.0.0"))
        printf("ws: anyone on this network can play the simulated panel\n");
    fflush(stdout);
    t0 = now_ns();
    while (!ws_stop) {
        double now;
        ws_poll(1);
        if (ws_stop)
            break;
        now = now_ns();
        while (!ws_stop && now >= t0 + (double)(tick + 1u) * 1e6) {
            run_ms(1);
            tick++;
            now = now_ns();
        }
        if (now - (t0 + (double)tick * 1e6) > 1e9) {   /* (a render far behind: let the clock go) */
            t0 = now;
            tick = 0;
        }
    }
    for (uint32_t k = 0; k < WS_MAX_CLIENTS; k++)
        if (ws_clients[k].fd >= 0)
            ws_client_close(&ws_clients[k]);
    if (ws_fd >= 0) {
        close(ws_fd);
        ws_fd = -1;
    }
    printf("ws: stopped after %u ms simulated (%u MIDI packets dropped)\n", (unsigned)now_ms, (unsigned)ws_in_drops);
    fflush(stdout);
    return 0;
}
