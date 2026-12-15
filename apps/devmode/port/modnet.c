/*
 * Wi-Fi for Developer Mode on the launcher's NET service (the C6 radio):
 *   network  WLAN(STA_IF / AP_IF): connect(), isconnected(), ifconfig(), scan(), status(), config()
 *            network.wifi_setup(): the launcher's Wi-Fi picker on the screen
 *   socket   TCP / UDP sockets (stream: read / readline / write, select.poll, asyncio)
 *   ssl      wrap_socket(sock, server_hostname=...) / SSLContext: TLS by the launcher (mbedTLS)
 *   _net     http(): the launcher's HTTP(S) client, used by the frozen "requests"
 * With no WLAN.connect() the board's saved network (Settings > Wi-Fi) is joined on first use.
 */
#include <string.h>
#include <stdio.h>
#include "py/runtime.h"
#include "py/stream.h"
#include "py/mperrno.h"
#include "py/objstr.h"
#include "papp/papp.h"
#include "devmode.h"

#define NSOCK 8
MP_REGISTER_ROOT_POINTER(mp_obj_t dm_socks[8]);

static const papp_if_net_t *net(void)
{
    const papp_if_net_t *n = papp_net();
    if (!n) mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("no Wi-Fi on this launcher (0.29 or newer)"));
    return n;
}

static NORETURN void net_raise(int r)
{
    switch (r) {
    case PAPP_E_TIMEOUT:       mp_raise_OSError(MP_ETIMEDOUT);
    case PAPP_E_NOMEM:         mp_raise_OSError(MP_ENOMEM);
    case PAPP_E_LIMIT:         mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("too many sockets (8; close the old ones)"));
    case PAPP_E_NOT_CONNECTED: mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("no Wi-Fi: network.wifi_setup() or WLAN().connect(ssid, password)"));
    case PAPP_E_REFUSED:       mp_raise_OSError(MP_ECONNREFUSED);
    case PAPP_E_RESET:         mp_raise_OSError(MP_ECONNRESET);
    case PAPP_E_DNS:           mp_raise_OSError(-202);                       /* as getaddrinfo on an ESP32 */
    case PAPP_E_TLS:           mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("TLS handshake failed"));
    case PAPP_E_CERT:          mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("TLS: server certificate not trusted"));
    case PAPP_E_ARG:           mp_raise_OSError(MP_EINVAL);
    case PAPP_E_UNSUPPORTED:   mp_raise_OSError(MP_EOPNOTSUPP);
    case PAPP_E_HTTP:          mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("bad HTTP reply"));
    case PAPP_E_EXIT:          mp_raise_type(&mp_type_KeyboardInterrupt);
    default:                   mp_raise_OSError(MP_EIO);
    }
}

/* the saved network, joined once on first use (a student's script can skip WLAN) */
static void ensure_up(void)
{
    papp_net_info_t i;
    net()->info(&i);
    if (i.state == PAPP_NET_CONNECTED) return;
    int r = net()->up(15000);
    if (r < 0) net_raise(r);
}

static mp_obj_t ip_str(const uint8_t *ip)
{
    char b[16];
    int n = snprintf(b, sizeof b, "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
    return mp_obj_new_str(b, n);
}

static bool parse_ip(const char *s, uint8_t *ip)
{
    unsigned a, b, c, d;
    char tail;
    if (sscanf(s, "%u.%u.%u.%u%c", &a, &b, &c, &d, &tail) != 4 || a > 255 || b > 255 || c > 255 || d > 255) return false;
    ip[0] = a; ip[1] = b; ip[2] = c; ip[3] = d;
    return true;
}

/* ("host or a.b.c.d", port) -> address */
static void get_addr(mp_obj_t tuple, papp_addr_t *a, char *host, size_t hn)
{
    size_t n;
    mp_obj_t *t;
    mp_obj_get_array(tuple, &n, &t);
    if (n < 2) mp_raise_TypeError(MP_ERROR_TEXT("address: (host, port)"));
    const char *h = mp_obj_str_get_str(t[0]);
    memset(a, 0, sizeof *a);
    a->family = PAPP_AF_INET;
    if (host) { strncpy(host, h, hn - 1); host[hn - 1] = 0; }
    if (!*h || !strcmp(h, "0.0.0.0")) {
        /* any */
    } else if (!parse_ip(h, a->ip)) {
        ensure_up();
        int r = net()->resolve(h, a, 10000);
        if (r < 0) net_raise(r);
    }
    a->family = PAPP_AF_INET;
    a->port = (uint16_t)mp_obj_get_int(t[1]);
}

static mp_obj_t addr_tuple(const papp_addr_t *a)
{
    mp_obj_t t[2] = { ip_str(a->ip), MP_OBJ_NEW_SMALL_INT(a->port) };
    return mp_obj_new_tuple(2, t);
}

/* ══ socket ════════════════════════════════════════════════════════════════ */
enum { AF_INET = 2, SOCK_STREAM = 1, SOCK_DGRAM = 2, SOCK_RAW = 3 };
#define SOL_SOCKET    0xfff
#define SO_REUSEADDR  0x0004
#define SO_KEEPALIVE  0x0008
#define SO_BROADCAST  0x0020
#define IPPROTO_IP    0
#define IPPROTO_TCP   6
#define IPPROTO_UDP   17
#define TCP_NODELAY   1
#define IP_ADD_MEMBERSHIP  3
#define IP_DROP_MEMBERSHIP 4

typedef struct {
    mp_obj_base_t base;
    papp_sock_t *s;
    int type;
    int timeout_ms;                         /* -1 blocking, 0 non-blocking */
    int slot;
    bool tls;
    uint16_t port;                          /* peer, for ssl.wrap_socket */
    char host[64];
} sock_obj_t;

const mp_obj_type_t dm_socket_type;

static int slot_add(sock_obj_t *o)
{
    for (int i = 0; i < NSOCK; i++)
        if (MP_STATE_PORT(dm_socks)[i] == MP_OBJ_NULL) { MP_STATE_PORT(dm_socks)[i] = MP_OBJ_FROM_PTR(o); return i; }
    return -1;
}

static void sock_drop(sock_obj_t *o)
{
    if (o->s) { net()->close(o->s); o->s = NULL; }
    if (o->slot >= 0) { MP_STATE_PORT(dm_socks)[o->slot] = MP_OBJ_NULL; o->slot = -1; }
}

void dm_net_reset(void)                      /* soft reset: close what the script left open */
{
    for (int i = 0; i < NSOCK; i++) {
        mp_obj_t o = MP_STATE_PORT(dm_socks)[i];
        if (o != MP_OBJ_NULL) {
            sock_obj_t *s = MP_OBJ_TO_PTR(o);
            if (s->s && papp_net()) papp_net()->close(s->s);
            s->s = NULL;
            s->slot = -1;
        }
        MP_STATE_PORT(dm_socks)[i] = MP_OBJ_NULL;
    }
}

static sock_obj_t *sock_new(papp_sock_t *ps, int type)
{
    sock_obj_t *o = mp_obj_malloc(sock_obj_t, &dm_socket_type);
    o->s = ps;
    o->type = type;
    o->timeout_ms = -1;
    o->tls = false;
    o->port = 0;
    o->host[0] = 0;
    o->slot = slot_add(o);
    if (o->slot < 0) { net()->close(ps); o->s = NULL; net_raise(PAPP_E_LIMIT); }
    return o;
}

static sock_obj_t *sock_get(mp_obj_t self)
{
    sock_obj_t *o = MP_OBJ_TO_PTR(self);
    if (!o->s) mp_raise_OSError(MP_EBADF);
    return o;
}

/* wait in 100 ms steps so Ctrl+C / STOP and callbacks keep working */
#define STEP_MS 100
static int wait_left(sock_obj_t *o, int64_t end)
{
    if (o->timeout_ms < 0) return STEP_MS;
    int64_t left = (end - papp_time_us()) / 1000;
    if (left <= 0) return 0;
    return left > STEP_MS ? STEP_MS : (int)left;
}

static mp_obj_t socket_make_new(const mp_obj_type_t *type, size_t n_args, size_t n_kw, const mp_obj_t *args)
{
    (void)type;
    mp_arg_check_num(n_args, n_kw, 0, 4, false);
    int st = n_args > 1 ? mp_obj_get_int(args[1]) : SOCK_STREAM;
    if (n_args > 0 && mp_obj_get_int(args[0]) != AF_INET) mp_raise_OSError(MP_EAFNOSUPPORT);
    if (st != SOCK_STREAM && st != SOCK_DGRAM) mp_raise_OSError(MP_EOPNOTSUPP);
    int err = 0;
    papp_sock_t *ps = net()->socket(st == SOCK_STREAM ? PAPP_SOCK_TCP : PAPP_SOCK_UDP, &err);
    if (!ps) net_raise(err ? err : PAPP_E_IO);
    return MP_OBJ_FROM_PTR(sock_new(ps, st));
}

static mp_obj_t socket_connect(mp_obj_t self, mp_obj_t addr)
{
    sock_obj_t *o = sock_get(self);
    papp_addr_t a;
    get_addr(addr, &a, o->host, sizeof o->host);
    ensure_up();
    int r = net()->connect(o->s, &a, o->timeout_ms > 0 ? (uint32_t)o->timeout_ms : 10000);
    if (r < 0) net_raise(r);
    o->port = a.port;
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(socket_connect_obj, socket_connect);

static mp_obj_t socket_bind(mp_obj_t self, mp_obj_t addr)
{
    sock_obj_t *o = sock_get(self);
    papp_addr_t a;
    get_addr(addr, &a, NULL, 0);
    int r = net()->bind(o->s, a.port);
    if (r < 0) net_raise(r);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(socket_bind_obj, socket_bind);

static mp_obj_t socket_listen(size_t n_args, const mp_obj_t *args)
{
    sock_obj_t *o = sock_get(args[0]);
    int r = net()->listen(o->s, n_args > 1 ? mp_obj_get_int(args[1]) : 2);
    if (r < 0) net_raise(r);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(socket_listen_obj, 1, 2, socket_listen);

static mp_obj_t socket_accept(mp_obj_t self)
{
    sock_obj_t *o = sock_get(self);
    int64_t end = papp_time_us() + (int64_t)o->timeout_ms * 1000;
    for (;;) {
        papp_addr_t from;
        int err = 0;
        int w = wait_left(o, end);
        papp_sock_t *c = net()->accept(o->s, &from, (uint32_t)w, &err);
        if (c) {
            sock_obj_t *n = sock_new(c, SOCK_STREAM);
            mp_obj_t t[2] = { MP_OBJ_FROM_PTR(n), addr_tuple(&from) };
            return mp_obj_new_tuple(2, t);
        }
        if (err && err != PAPP_E_TIMEOUT) net_raise(err);
        if (o->timeout_ms == 0) mp_raise_OSError(MP_EAGAIN);
        if (o->timeout_ms > 0 && wait_left(o, end) == 0) mp_raise_OSError(MP_ETIMEDOUT);
        mp_handle_pending(true);
    }
}
static MP_DEFINE_CONST_FUN_OBJ_1(socket_accept_obj, socket_accept);

/* stream read: blocking / timeout / non-blocking like lwIP sockets on an ESP32 */
static mp_uint_t sock_read(mp_obj_t self, void *buf, mp_uint_t size, int *errcode)
{
    sock_obj_t *o = MP_OBJ_TO_PTR(self);
    if (!o->s) { *errcode = MP_EBADF; return MP_STREAM_ERROR; }
    if (!size) return 0;
    int64_t end = papp_time_us() + (int64_t)o->timeout_ms * 1000;
    for (;;) {
        int r = net()->recv(o->s, buf, size, o->timeout_ms == 0 ? 0 : (uint32_t)wait_left(o, end));
        if (r >= 0) return (mp_uint_t)r;
        if (r != PAPP_E_TIMEOUT) {
            if (r == PAPP_E_RESET) return 0;          /* closed by the peer */
            if (r == PAPP_E_EXIT) mp_raise_type(&mp_type_KeyboardInterrupt);
            *errcode = MP_EIO;
            return MP_STREAM_ERROR;
        }
        if (o->timeout_ms == 0) { *errcode = MP_EAGAIN; return MP_STREAM_ERROR; }
        if (o->timeout_ms > 0 && wait_left(o, end) == 0) { *errcode = MP_ETIMEDOUT; return MP_STREAM_ERROR; }
        mp_handle_pending(true);
    }
}

static mp_uint_t sock_write(mp_obj_t self, const void *buf, mp_uint_t size, int *errcode)
{
    sock_obj_t *o = MP_OBJ_TO_PTR(self);
    if (!o->s) { *errcode = MP_EBADF; return MP_STREAM_ERROR; }
    int64_t end = papp_time_us() + (int64_t)(o->timeout_ms > 0 ? o->timeout_ms : 30000) * 1000;
    for (;;) {
        int w = o->timeout_ms == 0 ? 0 : (int)((end - papp_time_us()) / 1000);
        if (w < 0) w = 0;
        int r = net()->send(o->s, buf, size, (uint32_t)(w > STEP_MS ? STEP_MS : w));
        if (r > 0) return (mp_uint_t)r;
        if (r < 0 && r != PAPP_E_TIMEOUT) {
            if (r == PAPP_E_EXIT) mp_raise_type(&mp_type_KeyboardInterrupt);
            *errcode = r == PAPP_E_RESET ? MP_ECONNRESET : MP_EIO;
            return MP_STREAM_ERROR;
        }
        if (o->timeout_ms == 0) { *errcode = MP_EAGAIN; return MP_STREAM_ERROR; }
        if (papp_time_us() >= end && o->timeout_ms > 0) { *errcode = MP_ETIMEDOUT; return MP_STREAM_ERROR; }
        mp_handle_pending(true);
    }
}

static mp_uint_t sock_ioctl(mp_obj_t self, mp_uint_t request, uintptr_t arg, int *errcode)
{
    sock_obj_t *o = MP_OBJ_TO_PTR(self);
    if (request == MP_STREAM_CLOSE) {
        sock_drop(o);
        return 0;
    }
    if (request == MP_STREAM_POLL) {
        if (!o->s) return MP_STREAM_POLL_NVAL;
        papp_poll_t p = { o->s, 0, 0 };
        if (arg & MP_STREAM_POLL_RD) p.want |= PAPP_POLL_IN;
        if (arg & MP_STREAM_POLL_WR) p.want |= PAPP_POLL_OUT;
        int r = net()->poll(&p, 1, 0);
        mp_uint_t ret = 0;
        if (r > 0) {
            if (p.got & PAPP_POLL_IN) ret |= MP_STREAM_POLL_RD;
            if (p.got & PAPP_POLL_OUT) ret |= MP_STREAM_POLL_WR;
            if (p.got & PAPP_POLL_ERR) ret |= MP_STREAM_POLL_ERR;
        }
        return ret & (arg | MP_STREAM_POLL_ERR | MP_STREAM_POLL_HUP);
    }
    *errcode = MP_EINVAL;
    return MP_STREAM_ERROR;
}

static mp_obj_t socket_send(mp_obj_t self, mp_obj_t data)
{
    mp_buffer_info_t b;
    mp_get_buffer_raise(data, &b, MP_BUFFER_READ);
    int err = 0;
    mp_uint_t r = sock_write(self, b.buf, b.len, &err);
    if (r == MP_STREAM_ERROR) mp_raise_OSError(err);
    return MP_OBJ_NEW_SMALL_INT(r);
}
static MP_DEFINE_CONST_FUN_OBJ_2(socket_send_obj, socket_send);

static mp_obj_t socket_sendall(mp_obj_t self, mp_obj_t data)
{
    mp_buffer_info_t b;
    mp_get_buffer_raise(data, &b, MP_BUFFER_READ);
    size_t off = 0;
    while (off < b.len) {
        int err = 0;
        mp_uint_t r = sock_write(self, (const uint8_t *)b.buf + off, b.len - off, &err);
        if (r == MP_STREAM_ERROR) mp_raise_OSError(err);
        off += r;
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(socket_sendall_obj, socket_sendall);

static mp_obj_t socket_recv(mp_obj_t self, mp_obj_t n)
{
    mp_int_t len = mp_obj_get_int(n);
    vstr_t v;
    vstr_init_len(&v, len);
    int err = 0;
    mp_uint_t r = sock_read(self, v.buf, len, &err);
    if (r == MP_STREAM_ERROR) { vstr_clear(&v); mp_raise_OSError(err); }
    v.len = r;
    return mp_obj_new_bytes_from_vstr(&v);
}
static MP_DEFINE_CONST_FUN_OBJ_2(socket_recv_obj, socket_recv);

static mp_obj_t socket_sendto(mp_obj_t self, mp_obj_t data, mp_obj_t addr)
{
    sock_obj_t *o = sock_get(self);
    mp_buffer_info_t b;
    mp_get_buffer_raise(data, &b, MP_BUFFER_READ);
    papp_addr_t a;
    get_addr(addr, &a, NULL, 0);
    ensure_up();
    int r = net()->sendto(o->s, b.buf, b.len, &a);
    if (r < 0) net_raise(r);
    return MP_OBJ_NEW_SMALL_INT(r);
}
static MP_DEFINE_CONST_FUN_OBJ_3(socket_sendto_obj, socket_sendto);

static mp_obj_t socket_recvfrom(mp_obj_t self, mp_obj_t n)
{
    sock_obj_t *o = sock_get(self);
    mp_int_t len = mp_obj_get_int(n);
    vstr_t v;
    vstr_init_len(&v, len);
    papp_addr_t from;
    int64_t end = papp_time_us() + (int64_t)o->timeout_ms * 1000;
    for (;;) {
        int r = net()->recvfrom(o->s, v.buf, len, &from, o->timeout_ms == 0 ? 0 : (uint32_t)wait_left(o, end));
        if (r >= 0) {
            v.len = r;
            mp_obj_t t[2] = { mp_obj_new_bytes_from_vstr(&v), addr_tuple(&from) };
            return mp_obj_new_tuple(2, t);
        }
        if (r != PAPP_E_TIMEOUT) { vstr_clear(&v); net_raise(r); }
        if (o->timeout_ms == 0) { vstr_clear(&v); mp_raise_OSError(MP_EAGAIN); }
        if (o->timeout_ms > 0 && wait_left(o, end) == 0) { vstr_clear(&v); mp_raise_OSError(MP_ETIMEDOUT); }
        mp_handle_pending(true);
    }
}
static MP_DEFINE_CONST_FUN_OBJ_2(socket_recvfrom_obj, socket_recvfrom);

static mp_obj_t socket_settimeout(mp_obj_t self, mp_obj_t t)
{
    sock_obj_t *o = MP_OBJ_TO_PTR(self);
    if (t == mp_const_none) o->timeout_ms = -1;
    else {
        mp_float_t f = mp_obj_get_float(t);
        o->timeout_ms = f <= 0 ? 0 : (int)(f * 1000 + 0.5f);
        if (f > 0 && o->timeout_ms == 0) o->timeout_ms = 1;
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(socket_settimeout_obj, socket_settimeout);

static mp_obj_t socket_setblocking(mp_obj_t self, mp_obj_t b)
{
    ((sock_obj_t *)MP_OBJ_TO_PTR(self))->timeout_ms = mp_obj_is_true(b) ? -1 : 0;
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(socket_setblocking_obj, socket_setblocking);

static mp_obj_t socket_setsockopt(size_t n_args, const mp_obj_t *args)
{
    (void)n_args;
    sock_obj_t *o = sock_get(args[0]);
    mp_int_t level = mp_obj_get_int(args[1]), opt = mp_obj_get_int(args[2]);
    int r = 0;
    if (level == SOL_SOCKET && opt == SO_REUSEADDR) r = net()->set_opt(o->s, PAPP_SO_REUSEADDR, mp_obj_is_true(args[3]));
    else if (level == SOL_SOCKET && opt == SO_BROADCAST) r = net()->set_opt(o->s, PAPP_SO_BROADCAST, mp_obj_is_true(args[3]));
    else if (level == SOL_SOCKET && opt == SO_KEEPALIVE) r = net()->set_opt(o->s, PAPP_SO_KEEPALIVE, mp_obj_is_true(args[3]) ? 60 : 0);
    else if (level == IPPROTO_TCP && opt == TCP_NODELAY) r = net()->set_opt(o->s, PAPP_SO_NODELAY, mp_obj_is_true(args[3]));
    else if (level == IPPROTO_IP && (opt == IP_ADD_MEMBERSHIP || opt == IP_DROP_MEMBERSHIP)) {
        mp_buffer_info_t b;                 /* inet_aton(group) + inet_aton(interface) */
        mp_get_buffer_raise(args[3], &b, MP_BUFFER_READ);
        if (b.len < 4) mp_raise_ValueError(NULL);
        const uint8_t *g = b.buf;
        int grp = g[0] | g[1] << 8 | g[2] << 16 | g[3] << 24;
        r = net()->set_opt(o->s, opt == IP_ADD_MEMBERSHIP ? PAPP_SO_MCAST_JOIN : PAPP_SO_MCAST_LEAVE, grp);
    }
    if (r < 0) net_raise(r);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(socket_setsockopt_obj, 4, 4, socket_setsockopt);

static mp_obj_t socket_makefile(size_t n_args, const mp_obj_t *args)
{
    (void)n_args;
    return args[0];
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(socket_makefile_obj, 1, 3, socket_makefile);

static mp_obj_t socket_exit(size_t n_args, const mp_obj_t *args)
{
    (void)n_args;
    sock_drop(MP_OBJ_TO_PTR(args[0]));
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(socket_exit_obj, 4, 4, socket_exit);

static void socket_print(const mp_print_t *print, mp_obj_t self_in, mp_print_kind_t kind)
{
    (void)kind;
    sock_obj_t *o = MP_OBJ_TO_PTR(self_in);
    mp_printf(print, "<socket %s%s%s>", o->type == SOCK_STREAM ? "TCP" : "UDP", o->tls ? " TLS" : "", o->s ? "" : " closed");
}

static const mp_rom_map_elem_t socket_locals_table[] = {
    { MP_ROM_QSTR(MP_QSTR_connect), MP_ROM_PTR(&socket_connect_obj) },
    { MP_ROM_QSTR(MP_QSTR_bind), MP_ROM_PTR(&socket_bind_obj) },
    { MP_ROM_QSTR(MP_QSTR_listen), MP_ROM_PTR(&socket_listen_obj) },
    { MP_ROM_QSTR(MP_QSTR_accept), MP_ROM_PTR(&socket_accept_obj) },
    { MP_ROM_QSTR(MP_QSTR_send), MP_ROM_PTR(&socket_send_obj) },
    { MP_ROM_QSTR(MP_QSTR_sendall), MP_ROM_PTR(&socket_sendall_obj) },
    { MP_ROM_QSTR(MP_QSTR_recv), MP_ROM_PTR(&socket_recv_obj) },
    { MP_ROM_QSTR(MP_QSTR_sendto), MP_ROM_PTR(&socket_sendto_obj) },
    { MP_ROM_QSTR(MP_QSTR_recvfrom), MP_ROM_PTR(&socket_recvfrom_obj) },
    { MP_ROM_QSTR(MP_QSTR_settimeout), MP_ROM_PTR(&socket_settimeout_obj) },
    { MP_ROM_QSTR(MP_QSTR_setblocking), MP_ROM_PTR(&socket_setblocking_obj) },
    { MP_ROM_QSTR(MP_QSTR_setsockopt), MP_ROM_PTR(&socket_setsockopt_obj) },
    { MP_ROM_QSTR(MP_QSTR_makefile), MP_ROM_PTR(&socket_makefile_obj) },
    { MP_ROM_QSTR(MP_QSTR_read), MP_ROM_PTR(&mp_stream_read_obj) },
    { MP_ROM_QSTR(MP_QSTR_readinto), MP_ROM_PTR(&mp_stream_readinto_obj) },
    { MP_ROM_QSTR(MP_QSTR_readline), MP_ROM_PTR(&mp_stream_unbuffered_readline_obj) },
    { MP_ROM_QSTR(MP_QSTR_write), MP_ROM_PTR(&mp_stream_write_obj) },
    { MP_ROM_QSTR(MP_QSTR_close), MP_ROM_PTR(&mp_stream_close_obj) },
    { MP_ROM_QSTR(MP_QSTR___enter__), MP_ROM_PTR(&mp_identity_obj) },
    { MP_ROM_QSTR(MP_QSTR___exit__), MP_ROM_PTR(&socket_exit_obj) },
};
static MP_DEFINE_CONST_DICT(socket_locals, socket_locals_table);

static const mp_stream_p_t socket_stream_p = { .read = sock_read, .write = sock_write, .ioctl = sock_ioctl };

MP_DEFINE_CONST_OBJ_TYPE(dm_socket_type, MP_QSTR_socket, MP_TYPE_FLAG_ITER_IS_STREAM,
    make_new, socket_make_new, print, socket_print, protocol, &socket_stream_p, locals_dict, &socket_locals);

/* getaddrinfo(host, port, af=0, type=0, proto=0, flags=0) */
static mp_obj_t socket_getaddrinfo(size_t n_args, const mp_obj_t *args)
{
    mp_obj_t t2[2] = { args[0], args[1] };
    papp_addr_t a;
    get_addr(mp_obj_new_tuple(2, t2), &a, NULL, 0);
    int st = n_args > 3 && mp_obj_get_int(args[3]) ? mp_obj_get_int(args[3]) : SOCK_STREAM;
    mp_obj_t e[5] = { MP_OBJ_NEW_SMALL_INT(AF_INET), MP_OBJ_NEW_SMALL_INT(st),
                      MP_OBJ_NEW_SMALL_INT(st == SOCK_STREAM ? IPPROTO_TCP : IPPROTO_UDP),
                      MP_OBJ_NEW_QSTR(MP_QSTR_), addr_tuple(&a) };
    mp_obj_t item = mp_obj_new_tuple(5, e);
    return mp_obj_new_list(1, &item);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(socket_getaddrinfo_obj, 2, 6, socket_getaddrinfo);

static mp_obj_t socket_inet_aton(mp_obj_t s)       /* used by multicast setsockopt */
{
    uint8_t ip[4];
    if (!parse_ip(mp_obj_str_get_str(s), ip)) mp_raise_OSError(MP_EINVAL);
    return mp_obj_new_bytes(ip, 4);
}
static MP_DEFINE_CONST_FUN_OBJ_1(socket_inet_aton_obj, socket_inet_aton);

static const mp_rom_map_elem_t socket_globals_table[] = {
    { MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_socket) },
    { MP_ROM_QSTR(MP_QSTR_socket), MP_ROM_PTR(&dm_socket_type) },
    { MP_ROM_QSTR(MP_QSTR_getaddrinfo), MP_ROM_PTR(&socket_getaddrinfo_obj) },
    { MP_ROM_QSTR(MP_QSTR_inet_aton), MP_ROM_PTR(&socket_inet_aton_obj) },
    { MP_ROM_QSTR(MP_QSTR_AF_INET), MP_ROM_INT(AF_INET) },
    { MP_ROM_QSTR(MP_QSTR_SOCK_STREAM), MP_ROM_INT(SOCK_STREAM) },
    { MP_ROM_QSTR(MP_QSTR_SOCK_DGRAM), MP_ROM_INT(SOCK_DGRAM) },
    { MP_ROM_QSTR(MP_QSTR_SOCK_RAW), MP_ROM_INT(SOCK_RAW) },
    { MP_ROM_QSTR(MP_QSTR_SOL_SOCKET), MP_ROM_INT(SOL_SOCKET) },
    { MP_ROM_QSTR(MP_QSTR_SO_REUSEADDR), MP_ROM_INT(SO_REUSEADDR) },
    { MP_ROM_QSTR(MP_QSTR_SO_BROADCAST), MP_ROM_INT(SO_BROADCAST) },
    { MP_ROM_QSTR(MP_QSTR_SO_KEEPALIVE), MP_ROM_INT(SO_KEEPALIVE) },
    { MP_ROM_QSTR(MP_QSTR_IPPROTO_IP), MP_ROM_INT(IPPROTO_IP) },
    { MP_ROM_QSTR(MP_QSTR_IPPROTO_TCP), MP_ROM_INT(IPPROTO_TCP) },
    { MP_ROM_QSTR(MP_QSTR_IPPROTO_UDP), MP_ROM_INT(IPPROTO_UDP) },
    { MP_ROM_QSTR(MP_QSTR_TCP_NODELAY), MP_ROM_INT(TCP_NODELAY) },
    { MP_ROM_QSTR(MP_QSTR_IP_ADD_MEMBERSHIP), MP_ROM_INT(IP_ADD_MEMBERSHIP) },
    { MP_ROM_QSTR(MP_QSTR_IP_DROP_MEMBERSHIP), MP_ROM_INT(IP_DROP_MEMBERSHIP) },
};
static MP_DEFINE_CONST_DICT(socket_globals, socket_globals_table);
const mp_obj_module_t dm_module_socket = { .base = { &mp_type_module }, .globals = (mp_obj_dict_t *)&socket_globals };
MP_REGISTER_MODULE(MP_QSTR_socket, dm_module_socket);

/* ══ ssl ═══════════════════════════════════════════════════════════════════
 * The launcher makes TLS connections itself (host, port): wrap_socket() takes the
 * host / port the TCP socket was connected to and opens the TLS one in its place. */
enum { CERT_NONE = 0, CERT_OPTIONAL = 1, CERT_REQUIRED = 2, PROTOCOL_TLS_CLIENT = 0, PROTOCOL_TLS_SERVER = 1 };

static mp_obj_t tls_wrap(mp_obj_t sock, mp_obj_t hostname, bool verify, mp_obj_t cadata)
{
    sock_obj_t *o = sock_get(sock);
    if (o->type != SOCK_STREAM || !o->port) mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("wrap_socket: connect() the socket first"));
    char host[64];
    if (hostname != mp_const_none) {
        strncpy(host, mp_obj_str_get_str(hostname), sizeof host - 1);
        host[sizeof host - 1] = 0;
    } else {
        memcpy(host, o->host, sizeof host);
    }
    papp_tls_cfg_t cfg = { .timeout_ms = 15000, .insecure = verify ? 0 : 1 };
    mp_buffer_info_t ca;
    if (cadata != mp_const_none) {
        mp_get_buffer_raise(cadata, &ca, MP_BUFFER_READ);
        cfg.ca_pem = ca.buf;
        cfg.ca_len = ca.len;
    }
    net()->close(o->s);                     /* the launcher connects again, with TLS */
    o->s = NULL;
    int err = 0;
    papp_sock_t *t = net()->tls_connect(host, o->port, &cfg, &err);
    if (!t) { sock_drop(o); net_raise(err ? err : PAPP_E_TLS); }
    o->s = t;
    o->tls = true;
    return sock;
}

static mp_obj_t ssl_wrap_socket(size_t n_args, const mp_obj_t *args, mp_map_t *kw)
{
    enum { ARG_sock, ARG_server_side, ARG_key, ARG_cert, ARG_cert_reqs, ARG_cadata, ARG_server_hostname, ARG_do_handshake };
    static const mp_arg_t allowed[] = {
        { MP_QSTR_sock, MP_ARG_REQUIRED | MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
        { MP_QSTR_server_side, MP_ARG_KW_ONLY | MP_ARG_BOOL, { .u_bool = false } },
        { MP_QSTR_key, MP_ARG_KW_ONLY | MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
        { MP_QSTR_cert, MP_ARG_KW_ONLY | MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
        { MP_QSTR_cert_reqs, MP_ARG_KW_ONLY | MP_ARG_INT, { .u_int = CERT_NONE } },
        { MP_QSTR_cadata, MP_ARG_KW_ONLY | MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
        { MP_QSTR_server_hostname, MP_ARG_KW_ONLY | MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
        { MP_QSTR_do_handshake, MP_ARG_KW_ONLY | MP_ARG_BOOL, { .u_bool = true } },
    };
    mp_arg_val_t a[MP_ARRAY_SIZE(allowed)];
    mp_arg_parse_all(n_args, args, kw, MP_ARRAY_SIZE(allowed), allowed, a);
    if (a[ARG_server_side].u_bool) mp_raise_NotImplementedError(MP_ERROR_TEXT("TLS server"));
    return tls_wrap(a[ARG_sock].u_obj, a[ARG_server_hostname].u_obj, a[ARG_cert_reqs].u_int != CERT_NONE,
                    a[ARG_cadata].u_obj);
}
static MP_DEFINE_CONST_FUN_OBJ_KW(ssl_wrap_socket_obj, 1, ssl_wrap_socket);

typedef struct { mp_obj_base_t base; int verify_mode; mp_obj_t cadata; } sslctx_obj_t;

static mp_obj_t sslctx_make_new(const mp_obj_type_t *type, size_t n_args, size_t n_kw, const mp_obj_t *args)
{
    mp_arg_check_num(n_args, n_kw, 0, 1, false);
    sslctx_obj_t *c = mp_obj_malloc(sslctx_obj_t, type);
    c->verify_mode = CERT_NONE;             /* as MicroPython; ctx.verify_mode = ssl.CERT_REQUIRED checks */
    c->cadata = mp_const_none;
    return MP_OBJ_FROM_PTR(c);
}

static void sslctx_attr(mp_obj_t self_in, qstr attr, mp_obj_t *dest)
{
    sslctx_obj_t *c = MP_OBJ_TO_PTR(self_in);
    if (attr == MP_QSTR_verify_mode) {
        if (dest[0] == MP_OBJ_NULL) dest[0] = MP_OBJ_NEW_SMALL_INT(c->verify_mode);
        else if (dest[1] != MP_OBJ_NULL) { c->verify_mode = mp_obj_get_int(dest[1]); dest[0] = MP_OBJ_NULL; }
    } else if (dest[0] == MP_OBJ_NULL) {
        dest[1] = MP_OBJ_SENTINEL;          /* methods from locals_dict */
    }
}

static mp_obj_t sslctx_wrap_socket(size_t n_args, const mp_obj_t *args, mp_map_t *kw)
{
    sslctx_obj_t *c = MP_OBJ_TO_PTR(args[0]);
    mp_map_elem_t *e = mp_map_lookup(kw, MP_OBJ_NEW_QSTR(MP_QSTR_server_hostname), MP_MAP_LOOKUP);
    if (n_args < 2) mp_raise_TypeError(NULL);
    return tls_wrap(args[1], e ? e->value : mp_const_none, c->verify_mode != CERT_NONE, c->cadata);
}
static MP_DEFINE_CONST_FUN_OBJ_KW(sslctx_wrap_socket_obj, 2, sslctx_wrap_socket);

static mp_obj_t sslctx_load_verify_locations(size_t n_args, const mp_obj_t *args, mp_map_t *kw)
{
    sslctx_obj_t *c = MP_OBJ_TO_PTR(args[0]);
    mp_map_elem_t *e = mp_map_lookup(kw, MP_OBJ_NEW_QSTR(MP_QSTR_cadata), MP_MAP_LOOKUP);
    c->cadata = e ? e->value : (n_args > 2 ? args[2] : mp_const_none);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_KW(sslctx_load_verify_locations_obj, 1, sslctx_load_verify_locations);

static const mp_rom_map_elem_t sslctx_locals_table[] = {
    { MP_ROM_QSTR(MP_QSTR_wrap_socket), MP_ROM_PTR(&sslctx_wrap_socket_obj) },
    { MP_ROM_QSTR(MP_QSTR_load_verify_locations), MP_ROM_PTR(&sslctx_load_verify_locations_obj) },
};
static MP_DEFINE_CONST_DICT(sslctx_locals, sslctx_locals_table);
MP_DEFINE_CONST_OBJ_TYPE(dm_sslctx_type, MP_QSTR_SSLContext, MP_TYPE_FLAG_NONE,
    make_new, sslctx_make_new, attr, sslctx_attr, locals_dict, &sslctx_locals);

static const mp_rom_map_elem_t ssl_globals_table[] = {
    { MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_ssl) },
    { MP_ROM_QSTR(MP_QSTR_wrap_socket), MP_ROM_PTR(&ssl_wrap_socket_obj) },
    { MP_ROM_QSTR(MP_QSTR_SSLContext), MP_ROM_PTR(&dm_sslctx_type) },
    { MP_ROM_QSTR(MP_QSTR_CERT_NONE), MP_ROM_INT(CERT_NONE) },
    { MP_ROM_QSTR(MP_QSTR_CERT_OPTIONAL), MP_ROM_INT(CERT_OPTIONAL) },
    { MP_ROM_QSTR(MP_QSTR_CERT_REQUIRED), MP_ROM_INT(CERT_REQUIRED) },
    { MP_ROM_QSTR(MP_QSTR_PROTOCOL_TLS_CLIENT), MP_ROM_INT(PROTOCOL_TLS_CLIENT) },
    { MP_ROM_QSTR(MP_QSTR_PROTOCOL_TLS_SERVER), MP_ROM_INT(PROTOCOL_TLS_SERVER) },
};
static MP_DEFINE_CONST_DICT(ssl_globals, ssl_globals_table);
const mp_obj_module_t dm_module_ssl = { .base = { &mp_type_module }, .globals = (mp_obj_dict_t *)&ssl_globals };
MP_REGISTER_MODULE(MP_QSTR_ssl, dm_module_ssl);

/* ══ network ═══════════════════════════════════════════════════════════════ */
enum { STA_IF = 0, AP_IF = 1 };
enum { STAT_IDLE = 1000, STAT_CONNECTING = 1001, STAT_GOT_IP = 1010, STAT_CONNECT_FAIL = 203 };

typedef struct { mp_obj_base_t base; int itf; } wlan_obj_t;
static char s_ap_ssid[33] = "ESP32-P4", s_ap_pass[65];
static int s_ap_channel, s_ap_max = 4;

static mp_obj_t wlan_make_new(const mp_obj_type_t *type, size_t n_args, size_t n_kw, const mp_obj_t *args)
{
    mp_arg_check_num(n_args, n_kw, 0, 1, false);
    wlan_obj_t *w = mp_obj_malloc(wlan_obj_t, type);
    w->itf = n_args ? mp_obj_get_int(args[0]) : STA_IF;
    net();
    return MP_OBJ_FROM_PTR(w);
}

static mp_obj_t wlan_active(size_t n_args, const mp_obj_t *args)
{
    wlan_obj_t *w = MP_OBJ_TO_PTR(args[0]);
    papp_net_info_t i;
    if (n_args > 1) {
        if (w->itf == AP_IF) {
            if (mp_obj_is_true(args[1])) {
                int r = net()->ap_start(s_ap_ssid, s_ap_pass, (uint8_t)s_ap_channel, (uint8_t)s_ap_max);
                if (r < 0) net_raise(r);
            } else {
                net()->ap_stop();
            }
        } else {
            net()->info(&i);                /* any NET call turns the radio on for the run */
        }
        return mp_const_none;
    }
    net()->info(&i);
    return mp_obj_new_bool(w->itf == AP_IF ? i.ap_running : i.state != PAPP_NET_OFF);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(wlan_active_obj, 1, 2, wlan_active);

/* connect(): the board's saved network; connect(ssid, key): another one for this run.
 * Waits up to 15 s (on an ESP32 it returns at once: isconnected() works the same). */
static mp_obj_t wlan_connect(size_t n_args, const mp_obj_t *args, mp_map_t *kw)
{
    enum { ARG_self, ARG_ssid, ARG_key, ARG_bssid };
    static const mp_arg_t allowed[] = {
        { MP_QSTR_self, MP_ARG_REQUIRED | MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
        { MP_QSTR_ssid, MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
        { MP_QSTR_key, MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
        { MP_QSTR_bssid, MP_ARG_KW_ONLY | MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
    };
    mp_arg_val_t a[MP_ARRAY_SIZE(allowed)];
    mp_arg_parse_all(n_args, args, kw, MP_ARRAY_SIZE(allowed), allowed, a);
    int r;
    if (a[ARG_ssid].u_obj == mp_const_none) r = net()->up(15000);
    else r = net()->join(mp_obj_str_get_str(a[ARG_ssid].u_obj),
                         a[ARG_key].u_obj == mp_const_none ? "" : mp_obj_str_get_str(a[ARG_key].u_obj), 15000);
    if (r == PAPP_E_EXIT) mp_raise_type(&mp_type_KeyboardInterrupt);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_KW(wlan_connect_obj, 1, wlan_connect);

static mp_obj_t wlan_disconnect(mp_obj_t self) { (void)self; return mp_const_none; }
static MP_DEFINE_CONST_FUN_OBJ_1(wlan_disconnect_obj, wlan_disconnect);

static mp_obj_t wlan_isconnected(mp_obj_t self)
{
    wlan_obj_t *w = MP_OBJ_TO_PTR(self);
    papp_net_info_t i;
    net()->info(&i);
    return mp_obj_new_bool(w->itf == AP_IF ? i.ap_clients > 0 : i.state == PAPP_NET_CONNECTED);
}
static MP_DEFINE_CONST_FUN_OBJ_1(wlan_isconnected_obj, wlan_isconnected);

static mp_obj_t wlan_status(size_t n_args, const mp_obj_t *args)
{
    papp_net_info_t i;
    net()->info(&i);
    if (n_args > 1) {
        qstr q = mp_obj_str_get_qstr(args[1]);
        if (q == MP_QSTR_rssi) return MP_OBJ_NEW_SMALL_INT(i.rssi);
        if (q == MP_QSTR_stations) return MP_OBJ_NEW_SMALL_INT(i.ap_clients);
        mp_raise_ValueError(MP_ERROR_TEXT("status('rssi') or status('stations')"));
    }
    int s = i.state == PAPP_NET_CONNECTED ? STAT_GOT_IP : i.state == PAPP_NET_CONNECTING ? STAT_CONNECTING
          : i.state == PAPP_NET_FAILED ? STAT_CONNECT_FAIL : STAT_IDLE;
    return MP_OBJ_NEW_SMALL_INT(s);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(wlan_status_obj, 1, 2, wlan_status);

static mp_obj_t wlan_ifconfig(size_t n_args, const mp_obj_t *args)
{
    wlan_obj_t *w = MP_OBJ_TO_PTR(args[0]);
    if (n_args > 1) mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("the address comes from the router (DHCP)"));
    papp_net_info_t i;
    net()->info(&i);
    static const uint8_t ap_mask[4] = { 255, 255, 255, 0 };
    mp_obj_t t[4];
    if (w->itf == AP_IF) {
        t[0] = ip_str(i.ap_ip); t[1] = ip_str(ap_mask); t[2] = ip_str(i.ap_ip); t[3] = ip_str(i.ap_ip);
    } else {
        t[0] = ip_str(i.ip); t[1] = ip_str(i.mask); t[2] = ip_str(i.gateway); t[3] = ip_str(i.dns);
    }
    return mp_obj_new_tuple(4, t);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(wlan_ifconfig_obj, 1, 2, wlan_ifconfig);

static mp_obj_t wlan_scan(mp_obj_t self)
{
    (void)self;
    papp_net_ap_t *aps = m_new(papp_net_ap_t, 32);
    int n = net()->scan(aps, 32, 10000);
    if (n < 0) { m_del(papp_net_ap_t, aps, 32); net_raise(n); }
    mp_obj_t list = mp_obj_new_list(0, NULL);
    static const uint8_t zero[6] = { 0 };
    for (int k = 0; k < n; k++) {
        mp_obj_t t[6] = { mp_obj_new_bytes((const uint8_t *)aps[k].ssid, strlen(aps[k].ssid)), mp_obj_new_bytes(zero, 6),
                          MP_OBJ_NEW_SMALL_INT(aps[k].channel), MP_OBJ_NEW_SMALL_INT(aps[k].rssi),
                          MP_OBJ_NEW_SMALL_INT(aps[k].secure ? 3 : 0), mp_const_false };
        mp_obj_list_append(list, mp_obj_new_tuple(6, t));
    }
    m_del(papp_net_ap_t, aps, 32);
    return list;
}
static MP_DEFINE_CONST_FUN_OBJ_1(wlan_scan_obj, wlan_scan);

/* config('mac' / 'essid' / 'channel'); AP: config(essid=, password=, channel=, max_clients=) */
static mp_obj_t wlan_config(size_t n_args, const mp_obj_t *args, mp_map_t *kw)
{
    wlan_obj_t *w = MP_OBJ_TO_PTR(args[0]);
    papp_net_info_t i;
    net()->info(&i);
    if (n_args == 2) {
        qstr q = mp_obj_str_get_qstr(args[1]);
        if (q == MP_QSTR_mac) return mp_obj_new_bytes(i.mac, 6);
        if (q == MP_QSTR_essid || q == MP_QSTR_ssid)
            return w->itf == AP_IF ? mp_obj_new_str(s_ap_ssid, strlen(s_ap_ssid)) : mp_obj_new_str(i.ssid, strlen(i.ssid));
        if (q == MP_QSTR_channel) return MP_OBJ_NEW_SMALL_INT(i.channel);
        if (q == MP_QSTR_hostname) return MP_OBJ_NEW_QSTR(MP_QSTR_esp32p4);
        mp_raise_ValueError(MP_ERROR_TEXT("unknown config"));
    }
    for (size_t k = 0; k < kw->alloc; k++) {
        if (!mp_map_slot_is_filled(kw, k)) continue;
        qstr q = mp_obj_str_get_qstr(kw->table[k].key);
        mp_obj_t v = kw->table[k].value;
        if (q == MP_QSTR_essid || q == MP_QSTR_ssid) { strncpy(s_ap_ssid, mp_obj_str_get_str(v), 32); s_ap_ssid[32] = 0; }
        else if (q == MP_QSTR_password || q == MP_QSTR_key) { strncpy(s_ap_pass, mp_obj_str_get_str(v), 64); s_ap_pass[64] = 0; }
        else if (q == MP_QSTR_channel) s_ap_channel = mp_obj_get_int(v);
        else if (q == MP_QSTR_max_clients) s_ap_max = mp_obj_get_int(v);
        /* authmode, hostname, pm, txpower: accepted, the launcher decides */
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_KW(wlan_config_obj, 1, wlan_config);

static const mp_rom_map_elem_t wlan_locals_table[] = {
    { MP_ROM_QSTR(MP_QSTR_active), MP_ROM_PTR(&wlan_active_obj) },
    { MP_ROM_QSTR(MP_QSTR_connect), MP_ROM_PTR(&wlan_connect_obj) },
    { MP_ROM_QSTR(MP_QSTR_disconnect), MP_ROM_PTR(&wlan_disconnect_obj) },
    { MP_ROM_QSTR(MP_QSTR_isconnected), MP_ROM_PTR(&wlan_isconnected_obj) },
    { MP_ROM_QSTR(MP_QSTR_status), MP_ROM_PTR(&wlan_status_obj) },
    { MP_ROM_QSTR(MP_QSTR_ifconfig), MP_ROM_PTR(&wlan_ifconfig_obj) },
    { MP_ROM_QSTR(MP_QSTR_scan), MP_ROM_PTR(&wlan_scan_obj) },
    { MP_ROM_QSTR(MP_QSTR_config), MP_ROM_PTR(&wlan_config_obj) },
};
static MP_DEFINE_CONST_DICT(wlan_locals, wlan_locals_table);
MP_DEFINE_CONST_OBJ_TYPE(dm_wlan_type, MP_QSTR_WLAN, MP_TYPE_FLAG_NONE, make_new, wlan_make_new, locals_dict, &wlan_locals);

/* wifi_setup(): the launcher's network picker on the screen (saved as the board's network) */
static mp_obj_t network_wifi_setup(void)
{
    int r = papp_ui_wifi();
    if (r == PAPP_E_EXIT) mp_raise_type(&mp_type_KeyboardInterrupt);
    return mp_obj_new_bool(r == 1);
}
static MP_DEFINE_CONST_FUN_OBJ_0(network_wifi_setup_obj, network_wifi_setup);

static const mp_rom_map_elem_t network_globals_table[] = {
    { MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_network) },
    { MP_ROM_QSTR(MP_QSTR_WLAN), MP_ROM_PTR(&dm_wlan_type) },
    { MP_ROM_QSTR(MP_QSTR_wifi_setup), MP_ROM_PTR(&network_wifi_setup_obj) },
    { MP_ROM_QSTR(MP_QSTR_STA_IF), MP_ROM_INT(STA_IF) },
    { MP_ROM_QSTR(MP_QSTR_AP_IF), MP_ROM_INT(AP_IF) },
    { MP_ROM_QSTR(MP_QSTR_STAT_IDLE), MP_ROM_INT(STAT_IDLE) },
    { MP_ROM_QSTR(MP_QSTR_STAT_CONNECTING), MP_ROM_INT(STAT_CONNECTING) },
    { MP_ROM_QSTR(MP_QSTR_STAT_GOT_IP), MP_ROM_INT(STAT_GOT_IP) },
    { MP_ROM_QSTR(MP_QSTR_STAT_CONNECT_FAIL), MP_ROM_INT(STAT_CONNECT_FAIL) },
};
static MP_DEFINE_CONST_DICT(network_globals, network_globals_table);
const mp_obj_module_t dm_module_network = { .base = { &mp_type_module }, .globals = (mp_obj_dict_t *)&network_globals };
MP_REGISTER_MODULE(MP_QSTR_network, dm_module_network);

/* ══ _net.http(method, url, headers, body, timeout_ms) -> (status, content_type, body) ══ */
static mp_obj_t net_http(size_t n_args, const mp_obj_t *args)
{
    (void)n_args;
    ensure_up();
    papp_http_req_t req = { 0 };
    req.method = mp_obj_str_get_str(args[0]);
    req.url = mp_obj_str_get_str(args[1]);
    req.headers = args[2] == mp_const_none ? NULL : mp_obj_str_get_str(args[2]);
    mp_buffer_info_t body = { 0 };
    if (args[3] != mp_const_none) {
        mp_get_buffer_raise(args[3], &body, MP_BUFFER_READ);
        req.body = body.buf;
        req.body_len = body.len;
    }
    req.timeout_ms = (uint32_t)mp_obj_get_int(args[4]);
    int status = 0;
    papp_http_t *h = net()->http_open(&req, &status);
    if (!h) net_raise(status < 0 ? status : PAPP_E_HTTP);
    char ctype[96] = "";
    if (net()->http_header(h, "Content-Type", ctype, sizeof ctype) < 0) ctype[0] = 0;
    long len = net()->http_length(h);
    vstr_t v;
    vstr_init(&v, len > 0 && len < 1000000 ? (size_t)len + 1 : 1024);
    for (;;) {
        if (v.alloc - v.len < 512) vstr_hint_size(&v, v.alloc);   /* doubles */
        int r = net()->http_read(h, v.buf + v.len, v.alloc - v.len);
        if (r == 0) break;
        if (r < 0) { net()->http_close(h); vstr_clear(&v); net_raise(r); }
        v.len += r;
        mp_handle_pending(true);
    }
    net()->http_close(h);
    mp_obj_t t[3] = { MP_OBJ_NEW_SMALL_INT(status), mp_obj_new_str(ctype, strlen(ctype)), mp_obj_new_bytes_from_vstr(&v) };
    return mp_obj_new_tuple(3, t);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(net_http_obj, 5, 5, net_http);

static const mp_rom_map_elem_t _net_globals_table[] = {
    { MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR__net) },
    { MP_ROM_QSTR(MP_QSTR_http), MP_ROM_PTR(&net_http_obj) },
};
static MP_DEFINE_CONST_DICT(_net_globals, _net_globals_table);
const mp_obj_module_t dm_module__net = { .base = { &mp_type_module }, .globals = (mp_obj_dict_t *)&_net_globals };
MP_REGISTER_MODULE(MP_QSTR__net, dm_module__net);
