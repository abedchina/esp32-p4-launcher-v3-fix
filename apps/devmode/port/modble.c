/*
 * "bluetooth" for Developer Mode: MicroPython's BLE API on the launcher's BLE service
 * (NimBLE on the P4, the radio on the C6 - the board's own Bluetooth).
 *   ble = bluetooth.BLE(); ble.active(True); ble.irq(handler)       handler(event, data)
 *   gap_advertise, gap_scan, gap_connect, gap_disconnect,
 *   gatts_register_services / gatts_read / gatts_write / gatts_notify / gatts_indicate,
 *   gattc_discover_services / characteristics / descriptors, gattc_read / gattc_write,
 *   gattc_exchange_mtu, config('mac' / gap_name=...).
 * Events come from the launcher's queue and run as scheduled callbacks (like a soft irq).
 * Differences: the services can be registered once per Developer Mode run (the same
 * definition again after a soft reset is fine); no pairing / bonding.
 */
#include <string.h>
#include <stdio.h>
#include "py/runtime.h"
#include "py/objstr.h"
#include "py/mperrno.h"
#include "papp/papp.h"
#include "devmode.h"

MP_REGISTER_ROOT_POINTER(mp_obj_t dm_ble_irq);
MP_REGISTER_ROOT_POINTER(mp_obj_t dm_ble_queue);       /* events made here (discovery, reads) */
MP_REGISTER_ROOT_POINTER(mp_obj_t dm_ble_vals);        /* handle -> value (gatts_read) */

/* MicroPython IRQ numbers */
enum {
    IRQ_CENTRAL_CONNECT = 1, IRQ_CENTRAL_DISCONNECT = 2, IRQ_GATTS_WRITE = 3, IRQ_GATTS_READ_REQUEST = 4,
    IRQ_SCAN_RESULT = 5, IRQ_SCAN_DONE = 6, IRQ_PERIPHERAL_CONNECT = 7, IRQ_PERIPHERAL_DISCONNECT = 8,
    IRQ_GATTC_SERVICE_RESULT = 9, IRQ_GATTC_SERVICE_DONE = 10, IRQ_GATTC_CHARACTERISTIC_RESULT = 11,
    IRQ_GATTC_CHARACTERISTIC_DONE = 12, IRQ_GATTC_DESCRIPTOR_RESULT = 13, IRQ_GATTC_DESCRIPTOR_DONE = 14,
    IRQ_GATTC_READ_RESULT = 15, IRQ_GATTC_READ_DONE = 16, IRQ_GATTC_WRITE_DONE = 17, IRQ_GATTC_NOTIFY = 18,
    IRQ_GATTC_INDICATE = 19, IRQ_GATTS_INDICATE_DONE = 20, IRQ_MTU_EXCHANGED = 21,
};
enum { FLAG_READ = 0x0002, FLAG_WRITE_NO_RESPONSE = 0x0004, FLAG_WRITE = 0x0008, FLAG_NOTIFY = 0x0010, FLAG_INDICATE = 0x0020 };

static const papp_if_ble_t *ble(void)
{
    const papp_if_ble_t *b = papp_ble();
    if (!b) mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("no Bluetooth in this launcher (0.29 or newer)"));
    return b;
}

static void ble_check(int r)
{
    if (r >= 0) return;
    if (r == PAPP_E_TIMEOUT) mp_raise_OSError(MP_ETIMEDOUT);
    if (r == PAPP_E_EXIT) mp_raise_type(&mp_type_KeyboardInterrupt);
    if (r == PAPP_E_UNSUPPORTED) mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("no Bluetooth (C6 firmware)"));
    if (r == PAPP_E_LIMIT) mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("BLE limit (3 connections / services once per run)"));
    if (r == PAPP_E_ARG) mp_raise_OSError(MP_EINVAL);
    if (r == PAPP_E_NOT_CONNECTED) mp_raise_OSError(MP_ENOTCONN);
    mp_raise_OSError(MP_EIO);
}

/* ══ UUID ══════════════════════════════════════════════════════════════════ */
typedef struct { mp_obj_base_t base; papp_ble_uuid_t u; } uuid_obj_t;
const mp_obj_type_t dm_uuid_type;

static mp_obj_t uuid_new(const papp_ble_uuid_t *u)
{
    uuid_obj_t *o = mp_obj_malloc(uuid_obj_t, &dm_uuid_type);
    o->u = *u;
    return MP_OBJ_FROM_PTR(o);
}

static void uuid_from_obj(mp_obj_t v, papp_ble_uuid_t *u)
{
    memset(u, 0, sizeof *u);
    if (mp_obj_is_type(v, &dm_uuid_type)) { *u = ((uuid_obj_t *)MP_OBJ_TO_PTR(v))->u; return; }
    if (mp_obj_is_int(v)) {
        mp_int_t x = mp_obj_get_int(v);
        if (x < 0 || x > 0xFFFF) mp_raise_ValueError(MP_ERROR_TEXT("UUID: 16-bit number or a 128-bit string"));
        u->len = 2; u->u[0] = x & 0xFF; u->u[1] = x >> 8;
        return;
    }
    if (mp_obj_is_str(v)) {
        if (!papp_ble_uuid_parse(mp_obj_str_get_str(v), u)) mp_raise_ValueError(MP_ERROR_TEXT("bad UUID string"));
        return;
    }
    mp_buffer_info_t b;                     /* bytes: little endian, as on air */
    mp_get_buffer_raise(v, &b, MP_BUFFER_READ);
    if (b.len != 2 && b.len != 4 && b.len != 16) mp_raise_ValueError(MP_ERROR_TEXT("UUID: 2, 4 or 16 bytes"));
    u->len = (uint8_t)b.len;
    memcpy(u->u, b.buf, b.len);
}

static mp_obj_t uuid_make_new(const mp_obj_type_t *type, size_t n_args, size_t n_kw, const mp_obj_t *args)
{
    (void)type;
    mp_arg_check_num(n_args, n_kw, 1, 1, false);
    papp_ble_uuid_t u;
    uuid_from_obj(args[0], &u);
    return uuid_new(&u);
}

static void uuid_print(const mp_print_t *print, mp_obj_t self_in, mp_print_kind_t kind)
{
    (void)kind;
    const papp_ble_uuid_t *u = &((uuid_obj_t *)MP_OBJ_TO_PTR(self_in))->u;
    if (u->len == 2) { mp_printf(print, "UUID(0x%04x)", u->u[0] | u->u[1] << 8); return; }
    if (u->len == 4) { mp_printf(print, "UUID(0x%08x)", (unsigned)(u->u[0] | u->u[1] << 8 | u->u[2] << 16 | (uint32_t)u->u[3] << 24)); return; }
    mp_printf(print, "UUID('");
    for (int i = 15; i >= 0; i--) {
        mp_printf(print, "%02x", u->u[i]);
        if (i == 12 || i == 10 || i == 8 || i == 6) mp_printf(print, "-");
    }
    mp_printf(print, "')");
}

static mp_obj_t uuid_binary_op(mp_binary_op_t op, mp_obj_t lhs, mp_obj_t rhs)
{
    if (op != MP_BINARY_OP_EQUAL || !mp_obj_is_type(rhs, &dm_uuid_type)) return MP_OBJ_NULL;
    const papp_ble_uuid_t *a = &((uuid_obj_t *)MP_OBJ_TO_PTR(lhs))->u, *b = &((uuid_obj_t *)MP_OBJ_TO_PTR(rhs))->u;
    return mp_obj_new_bool(a->len == b->len && !memcmp(a->u, b->u, a->len));
}

static mp_obj_t uuid_unary_op(mp_unary_op_t op, mp_obj_t self_in)
{
    if (op != MP_UNARY_OP_HASH) return MP_OBJ_NULL;
    const papp_ble_uuid_t *u = &((uuid_obj_t *)MP_OBJ_TO_PTR(self_in))->u;
    return MP_OBJ_NEW_SMALL_INT(qstr_compute_hash(u->u, u->len));
}

static mp_int_t uuid_get_buffer(mp_obj_t self_in, mp_buffer_info_t *b, mp_uint_t flags)
{
    if (flags & MP_BUFFER_WRITE) return 1;
    uuid_obj_t *o = MP_OBJ_TO_PTR(self_in);
    b->buf = o->u.u;
    b->len = o->u.len;
    b->typecode = 'B';
    return 0;
}

MP_DEFINE_CONST_OBJ_TYPE(dm_uuid_type, MP_QSTR_UUID, MP_TYPE_FLAG_NONE,
    make_new, uuid_make_new, print, uuid_print, binary_op, uuid_binary_op, unary_op, uuid_unary_op,
    buffer, uuid_get_buffer);

/* ══ helpers ═══════════════════════════════════════════════════════════════ */
static mp_obj_t addr_bytes(const papp_ble_addr_t *a)      /* MicroPython: most significant byte first */
{
    uint8_t b[6];
    for (int i = 0; i < 6; i++) b[i] = a->a[5 - i];
    return mp_obj_new_bytes(b, 6);
}

static void addr_from(mp_int_t type, mp_obj_t bytes, papp_ble_addr_t *a)
{
    mp_buffer_info_t b;
    mp_get_buffer_raise(bytes, &b, MP_BUFFER_READ);
    if (b.len != 6) mp_raise_ValueError(MP_ERROR_TEXT("address: 6 bytes"));
    a->type = (uint8_t)type;
    for (int i = 0; i < 6; i++) a->a[i] = ((const uint8_t *)b.buf)[5 - i];
}

static void queue_event(int ev, size_t n, const mp_obj_t *items)
{
    if (MP_STATE_PORT(dm_ble_queue) == MP_OBJ_NULL) MP_STATE_PORT(dm_ble_queue) = mp_obj_new_list(0, NULL);
    mp_obj_t t[2] = { MP_OBJ_NEW_SMALL_INT(ev), mp_obj_new_tuple(n, items) };
    mp_obj_list_append(MP_STATE_PORT(dm_ble_queue), mp_obj_new_tuple(2, t));
}

/* connections this board opened (gap_connect): their events are the PERIPHERAL_* ones */
#define NOUT 4
static uint16_t s_out[NOUT] = { 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF };
static bool is_out(uint16_t c) { for (int i = 0; i < NOUT; i++) if (s_out[i] == c) return true; return false; }
static void out_add(uint16_t c) { for (int i = 0; i < NOUT; i++) if (s_out[i] == 0xFFFF) { s_out[i] = c; return; } }
static void out_del(uint16_t c) { for (int i = 0; i < NOUT; i++) if (s_out[i] == c) s_out[i] = 0xFFFF; }

/* discovery results of the last gattc_discover_services (per connection) */
#define DSVC 12
#define DCHR 40
static papp_ble_found_svc_t s_dsvc[DSVC];
static papp_ble_found_chr_t s_dchr[DCHR];
static int s_ndsvc, s_ndchr;
static uint16_t s_dconn = 0xFFFF;

/* services registered this run (the launcher takes them once): same layout again = same handles */
static uint32_t s_reg_sig;
static uint16_t s_reg_handles[PAPP_BLE_MAX_CHRS];
static int s_reg_n;
static bool s_reg_done;

static papp_ble_event_t s_hold;            /* the event being delivered */
static bool s_hold_full;
static bool s_pump_pending;
static int64_t s_pump_last;

void dm_ble_reset(void)                     /* soft reset */
{
    const papp_if_ble_t *b = papp_ble();
    if (b && MP_STATE_PORT(dm_ble_irq) != MP_OBJ_NULL) { b->adv_stop(); b->scan_stop(); }
    MP_STATE_PORT(dm_ble_irq) = MP_OBJ_NULL;
    MP_STATE_PORT(dm_ble_queue) = MP_OBJ_NULL;
    MP_STATE_PORT(dm_ble_vals) = MP_OBJ_NULL;
    s_hold_full = false;
    s_pump_pending = false;
}

/* ══ event delivery ════════════════════════════════════════════════════════ */
static mp_obj_t event_tuple(const papp_ble_event_t *e, bool *keep)
{
    mp_obj_t d[5];
    int ev = 0;
    size_t n = 0;
    *keep = true;
    switch (e->type) {
    case PAPP_BLE_EV_ADV:
        ev = IRQ_SCAN_RESULT;
        d[0] = MP_OBJ_NEW_SMALL_INT(e->addr.type); d[1] = addr_bytes(&e->addr);
        d[2] = MP_OBJ_NEW_SMALL_INT(e->code); d[3] = MP_OBJ_NEW_SMALL_INT(e->rssi);
        d[4] = mp_obj_new_bytes(e->data, e->len); n = 5;
        break;
    case PAPP_BLE_EV_SCAN_DONE:
        ev = IRQ_SCAN_DONE; n = 0;
        break;
    case PAPP_BLE_EV_CONNECTED:
        if (e->code || e->conn == PAPP_BLE_CONN_NONE) { *keep = false; return mp_const_none; }
        ev = is_out(e->conn) ? IRQ_PERIPHERAL_CONNECT : IRQ_CENTRAL_CONNECT;
        d[0] = MP_OBJ_NEW_SMALL_INT(e->conn); d[1] = MP_OBJ_NEW_SMALL_INT(e->addr.type); d[2] = addr_bytes(&e->addr); n = 3;
        break;
    case PAPP_BLE_EV_DISCONNECTED:
        ev = is_out(e->conn) ? IRQ_PERIPHERAL_DISCONNECT : IRQ_CENTRAL_DISCONNECT;
        out_del(e->conn);
        d[0] = MP_OBJ_NEW_SMALL_INT(e->conn); d[1] = MP_OBJ_NEW_SMALL_INT(e->addr.type); d[2] = addr_bytes(&e->addr); n = 3;
        break;
    case PAPP_BLE_EV_NOTIFY:
        ev = e->code ? IRQ_GATTC_INDICATE : IRQ_GATTC_NOTIFY;
        d[0] = MP_OBJ_NEW_SMALL_INT(e->conn); d[1] = MP_OBJ_NEW_SMALL_INT(e->handle); d[2] = mp_obj_new_bytes(e->data, e->len); n = 3;
        break;
    case PAPP_BLE_EV_WRITE:
        if (MP_STATE_PORT(dm_ble_vals) == MP_OBJ_NULL) MP_STATE_PORT(dm_ble_vals) = mp_obj_new_dict(4);
        mp_obj_dict_store(MP_STATE_PORT(dm_ble_vals), MP_OBJ_NEW_SMALL_INT(e->handle), mp_obj_new_bytes(e->data, e->len));
        ev = IRQ_GATTS_WRITE;
        d[0] = MP_OBJ_NEW_SMALL_INT(e->conn); d[1] = MP_OBJ_NEW_SMALL_INT(e->handle); n = 2;
        break;
    case PAPP_BLE_EV_MTU:
        ev = IRQ_MTU_EXCHANGED;
        d[0] = MP_OBJ_NEW_SMALL_INT(e->conn); d[1] = MP_OBJ_NEW_SMALL_INT(e->code); n = 2;
        break;
    default:                                /* subscribe, advertising done: no MicroPython event */
        *keep = false;
        return mp_const_none;
    }
    mp_obj_t t[2] = { MP_OBJ_NEW_SMALL_INT(ev), mp_obj_new_tuple(n, d) };
    return mp_obj_new_tuple(2, t);
}

/* Runs as a scheduled callback (a safe point: objects can be made, the handler can raise):
 * the events made here first, then up to 8 from the launcher, each to handler(event, data). */

static void call_handler(mp_obj_t ev_data)
{
    mp_obj_t h = MP_STATE_PORT(dm_ble_irq);
    if (h == MP_OBJ_NULL) return;
    mp_obj_t *t;
    size_t n;
    mp_obj_tuple_get(ev_data, &n, &t);
    mp_call_function_2(h, t[0], t[1]);
}

static mp_obj_t ble_pump(mp_obj_t arg)
{
    (void)arg;
    s_pump_pending = false;
    const papp_if_ble_t *b = papp_ble();
    mp_obj_t q = MP_STATE_PORT(dm_ble_queue);
    if (q != MP_OBJ_NULL) {
        MP_STATE_PORT(dm_ble_queue) = MP_OBJ_NULL;     /* events queued by the handler go to the next round */
        mp_obj_list_t *l = MP_OBJ_TO_PTR(q);
        for (size_t i = 0; i < l->len; i++) call_handler(l->items[i]);
    }
    for (int k = 0; b && k < 8; k++) {
        if (!s_hold_full) {
            if (!b->poll_event(&s_hold)) break;
            s_hold_full = true;
        }
        s_hold_full = false;                /* taken even if the handler raises */
        bool keep;
        mp_obj_t t = event_tuple(&s_hold, &keep);
        if (keep) call_handler(t);
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(ble_pump_obj, ble_pump);

/* from dm_hw_poll (VM hook / waits): only schedules the pump, every 5 ms at most */
void dm_ble_poll(void)
{
    if (MP_STATE_PORT(dm_ble_irq) == MP_OBJ_NULL || s_pump_pending) return;
    int64_t now = papp_time_us();
    if (now - s_pump_last < 5000) return;
    s_pump_last = now;
    if (mp_sched_schedule(MP_OBJ_FROM_PTR(&ble_pump_obj), mp_const_none)) s_pump_pending = true;
}

/* ══ BLE ═══════════════════════════════════════════════════════════════════ */
typedef struct { mp_obj_base_t base; } ble_obj_t;
const mp_obj_type_t dm_ble_type;
static const ble_obj_t s_ble_obj = { { &dm_ble_type } };

static uint8_t s_adv[31], s_rsp[31];
static int s_adv_len, s_rsp_len;

static mp_obj_t ble_make_new(const mp_obj_type_t *type, size_t n_args, size_t n_kw, const mp_obj_t *args)
{
    (void)type; (void)args;
    mp_arg_check_num(n_args, n_kw, 0, 0, false);
    ble();
    return MP_OBJ_FROM_PTR(&s_ble_obj);
}

static mp_obj_t ble_active(size_t n_args, const mp_obj_t *args)
{
    if (n_args > 1) {
        if (mp_obj_is_true(args[1])) {
            if (!ble()->available()) mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("Bluetooth did not start (C6 firmware?)"));
        } else {
            ble()->adv_stop();
            ble()->scan_stop();
        }
        return mp_const_none;
    }
    return mp_obj_new_bool(ble()->available());
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(ble_active_obj, 1, 2, ble_active);

static mp_obj_t ble_config(size_t n_args, const mp_obj_t *args, mp_map_t *kw)
{
    if (n_args == 2) {
        qstr q = mp_obj_str_get_qstr(args[1]);
        if (q == MP_QSTR_mac) {
            papp_ble_addr_t a;
            ble_check(ble()->own_addr(&a));
            mp_obj_t t[2] = { MP_OBJ_NEW_SMALL_INT(a.type), addr_bytes(&a) };
            return mp_obj_new_tuple(2, t);
        }
        if (q == MP_QSTR_mtu) return MP_OBJ_NEW_SMALL_INT(247);
        mp_raise_ValueError(MP_ERROR_TEXT("config('mac') or config(gap_name='...')"));
    }
    for (size_t k = 0; k < kw->alloc; k++) {
        if (!mp_map_slot_is_filled(kw, k)) continue;
        qstr q = mp_obj_str_get_qstr(kw->table[k].key);
        if (q == MP_QSTR_gap_name) ble_check(ble()->set_name(mp_obj_str_get_str(kw->table[k].value)));
        /* mtu, rxbuf, io, bond, le_secure, mitm: accepted (the launcher decides) */
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_KW(ble_config_obj, 1, ble_config);

static mp_obj_t ble_irq(mp_obj_t self, mp_obj_t handler)
{
    (void)self;
    if (handler != mp_const_none && !mp_obj_is_callable(handler)) mp_raise_TypeError(MP_ERROR_TEXT("handler(event, data)"));
    ble()->available();
    MP_STATE_PORT(dm_ble_irq) = handler == mp_const_none ? MP_OBJ_NULL : handler;
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(ble_irq_obj, ble_irq);

static int copy_ad(mp_obj_t o, uint8_t *dst)
{
    mp_buffer_info_t b;
    mp_get_buffer_raise(o, &b, MP_BUFFER_READ);
    if (b.len > 31) mp_raise_ValueError(MP_ERROR_TEXT("advertising data: max 31 bytes"));
    memcpy(dst, b.buf, b.len);
    return (int)b.len;
}

/* gap_advertise(interval_us, adv_data=None, *, resp_data=None, connectable=True); None stops */
static mp_obj_t ble_gap_advertise(size_t n_args, const mp_obj_t *args, mp_map_t *kw)
{
    enum { ARG_self, ARG_interval, ARG_adv, ARG_rsp, ARG_conn };
    static const mp_arg_t allowed[] = {
        { MP_QSTR_self, MP_ARG_REQUIRED | MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
        { MP_QSTR_interval_us, MP_ARG_REQUIRED | MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
        { MP_QSTR_adv_data, MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
        { MP_QSTR_resp_data, MP_ARG_KW_ONLY | MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
        { MP_QSTR_connectable, MP_ARG_KW_ONLY | MP_ARG_BOOL, { .u_bool = true } },
    };
    mp_arg_val_t a[MP_ARRAY_SIZE(allowed)];
    mp_arg_parse_all(n_args, args, kw, MP_ARRAY_SIZE(allowed), allowed, a);
    if (a[ARG_interval].u_obj == mp_const_none) { ble()->adv_stop(); return mp_const_none; }
    if (a[ARG_adv].u_obj != mp_const_none) s_adv_len = copy_ad(a[ARG_adv].u_obj, s_adv);
    if (a[ARG_rsp].u_obj != mp_const_none) s_rsp_len = copy_ad(a[ARG_rsp].u_obj, s_rsp);
    mp_int_t us = mp_obj_get_int(a[ARG_interval].u_obj);
    papp_ble_adv_cfg_t c = { .adv = s_adv, .adv_len = (uint8_t)s_adv_len, .rsp = s_rsp_len ? s_rsp : NULL,
                             .rsp_len = (uint8_t)s_rsp_len, .connectable = a[ARG_conn].u_bool,
                             .interval_ms = (uint16_t)(us / 1000 < 20 ? 20 : us / 1000 > 10000 ? 10000 : us / 1000) };
    ble()->adv_stop();
    ble_check(ble()->adv_start(&c));
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_KW(ble_gap_advertise_obj, 2, ble_gap_advertise);

/* gap_scan(duration_ms, interval_us=1280000, window_us=11250, active=False); None stops; 0 = forever */
static mp_obj_t ble_gap_scan(size_t n_args, const mp_obj_t *args)
{
    if (n_args < 2 || args[1] == mp_const_none) { ble()->scan_stop(); return mp_const_none; }
    papp_ble_scan_cfg_t c = { 0 };
    c.duration_ms = (uint32_t)mp_obj_get_int(args[1]);
    if (n_args > 2) c.interval_ms = (uint16_t)(mp_obj_get_int(args[2]) / 1000);
    if (n_args > 3) c.window_ms = (uint16_t)(mp_obj_get_int(args[3]) / 1000);
    if (c.window_ms > c.interval_ms) c.window_ms = c.interval_ms;
    c.active = n_args > 4 && mp_obj_is_true(args[4]);
    ble()->scan_stop();
    ble_check(ble()->scan_start(&c));
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(ble_gap_scan_obj, 1, 5, ble_gap_scan);

/* gap_connect(addr_type, addr, scan_duration_ms=2000): returns when connected (or OSError);
 * the PERIPHERAL_CONNECT event follows as on an ESP32 */
static mp_obj_t ble_gap_connect(size_t n_args, const mp_obj_t *args)
{
    papp_ble_addr_t a;
    addr_from(mp_obj_get_int(args[1]), args[2], &a);
    uint32_t tmo = n_args > 3 ? (uint32_t)mp_obj_get_int(args[3]) : 2000;
    papp_ble_conn_t c = PAPP_BLE_CONN_NONE;
    ble()->scan_stop();
    int r = ble()->connect(&a, tmo < 1000 ? 1000 : tmo, &c);
    if (r >= 0 && c != PAPP_BLE_CONN_NONE) out_add(c);
    ble_check(r);
    return mp_const_true;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(ble_gap_connect_obj, 3, 7, ble_gap_connect);

static mp_obj_t ble_gap_disconnect(mp_obj_t self, mp_obj_t conn)
{
    (void)self;
    ble()->disconnect((papp_ble_conn_t)mp_obj_get_int(conn));
    return mp_const_true;
}
static MP_DEFINE_CONST_FUN_OBJ_2(ble_gap_disconnect_obj, ble_gap_disconnect);

/* gatts_register_services(((uuid, ((uuid, flags), ...)), ...)) -> ((handle, ...), ...) */
static mp_obj_t ble_gatts_register_services(mp_obj_t self, mp_obj_t defs)
{
    (void)self;
    static papp_ble_svc_t svcs[PAPP_BLE_MAX_SVCS];
    static papp_ble_chr_t chrs[PAPP_BLE_MAX_CHRS];
    static uint16_t handles[PAPP_BLE_MAX_CHRS];
    size_t ns, nc_total = 0;
    mp_obj_t *sv;
    mp_obj_get_array(defs, &ns, &sv);
    if (ns == 0 || ns > PAPP_BLE_MAX_SVCS) mp_raise_ValueError(MP_ERROR_TEXT("1..8 services"));
    uint32_t sig = 2166136261u;
    size_t counts[PAPP_BLE_MAX_SVCS];
    for (size_t s = 0; s < ns; s++) {
        size_t n2, nc;
        mp_obj_t *st, *cl;
        mp_obj_get_array(sv[s], &n2, &st);
        if (n2 < 2) mp_raise_ValueError(MP_ERROR_TEXT("service: (uuid, (characteristics...))"));
        uuid_from_obj(st[0], &svcs[s].uuid);
        mp_obj_get_array(st[1], &nc, &cl);
        if (nc_total + nc > PAPP_BLE_MAX_CHRS) mp_raise_ValueError(MP_ERROR_TEXT("max 32 characteristics"));
        svcs[s].chrs = &chrs[nc_total];
        svcs[s].chr_count = (uint8_t)nc;
        counts[s] = nc;
        for (size_t k = 0; k < svcs[s].uuid.len; k++) sig = (sig ^ svcs[s].uuid.u[k]) * 16777619u;
        for (size_t c = 0; c < nc; c++) {
            size_t n3;
            mp_obj_t *ct;
            mp_obj_get_array(cl[c], &n3, &ct);
            if (n3 < 2) mp_raise_ValueError(MP_ERROR_TEXT("characteristic: (uuid, flags)"));
            papp_ble_chr_t *ch = &chrs[nc_total + c];
            uuid_from_obj(ct[0], &ch->uuid);
            mp_int_t f = mp_obj_get_int(ct[1]);
            ch->flags = (f & FLAG_READ ? PAPP_BLE_READ : 0) | (f & FLAG_WRITE ? PAPP_BLE_WRITE : 0) |
                        (f & FLAG_WRITE_NO_RESPONSE ? PAPP_BLE_WRITE_NR : 0) | (f & FLAG_NOTIFY ? PAPP_BLE_NOTIFY : 0) |
                        (f & FLAG_INDICATE ? PAPP_BLE_INDICATE : 0);
            if (!ch->flags) ch->flags = PAPP_BLE_READ;
            ch->max_len = 244;
            ch->handle = &handles[nc_total + c];
            for (size_t k = 0; k < ch->uuid.len; k++) sig = (sig ^ ch->uuid.u[k]) * 16777619u;
            sig = (sig ^ (uint32_t)ch->flags) * 16777619u;
        }
        nc_total += nc;
    }
    if (s_reg_done) {
        if (sig != s_reg_sig || (int)nc_total != s_reg_n)
            mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("services are set once per run: exit Developer Mode (X) to change them"));
        memcpy(handles, s_reg_handles, sizeof(uint16_t) * nc_total);
    } else {
        ble_check(ble()->gatt_register(svcs, (int)ns));
        s_reg_done = true;
        s_reg_sig = sig;
        s_reg_n = (int)nc_total;
        memcpy(s_reg_handles, handles, sizeof(uint16_t) * nc_total);
    }
    mp_obj_t out = mp_obj_new_tuple(ns, NULL);
    size_t ci = 0;
    for (size_t s = 0; s < ns; s++) {
        mp_obj_t h = mp_obj_new_tuple(counts[s], NULL);
        for (size_t c = 0; c < counts[s]; c++, ci++) ((mp_obj_tuple_t *)MP_OBJ_TO_PTR(h))->items[c] = MP_OBJ_NEW_SMALL_INT(handles[ci]);
        ((mp_obj_tuple_t *)MP_OBJ_TO_PTR(out))->items[s] = h;
    }
    return out;
}
static MP_DEFINE_CONST_FUN_OBJ_2(ble_gatts_register_services_obj, ble_gatts_register_services);

static void val_store(mp_obj_t handle, mp_obj_t data)
{
    if (MP_STATE_PORT(dm_ble_vals) == MP_OBJ_NULL) MP_STATE_PORT(dm_ble_vals) = mp_obj_new_dict(4);
    mp_buffer_info_t b;
    mp_get_buffer_raise(data, &b, MP_BUFFER_READ);
    mp_obj_dict_store(MP_STATE_PORT(dm_ble_vals), handle, mp_obj_new_bytes(b.buf, b.len));
}

static mp_obj_t ble_gatts_read(mp_obj_t self, mp_obj_t handle)
{
    (void)self;
    if (MP_STATE_PORT(dm_ble_vals) == MP_OBJ_NULL) return mp_const_empty_bytes;
    mp_map_elem_t *e = mp_map_lookup(mp_obj_dict_get_map(MP_STATE_PORT(dm_ble_vals)), handle, MP_MAP_LOOKUP);
    return e ? e->value : mp_const_empty_bytes;
}
static MP_DEFINE_CONST_FUN_OBJ_2(ble_gatts_read_obj, ble_gatts_read);

/* gatts_write(handle, data, send_update=False) */
static mp_obj_t ble_gatts_write(size_t n_args, const mp_obj_t *args)
{
    mp_buffer_info_t b;
    mp_get_buffer_raise(args[2], &b, MP_BUFFER_READ);
    uint16_t h = (uint16_t)mp_obj_get_int(args[1]);
    val_store(args[1], args[2]);
    if (n_args > 3 && mp_obj_is_true(args[3])) ble_check(ble()->notify(PAPP_BLE_CONN_ALL, h, b.buf, b.len));
    else ble_check(ble()->set_value(h, b.buf, b.len));
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(ble_gatts_write_obj, 3, 4, ble_gatts_write);

/* gatts_notify(conn, handle, data=None) / gatts_indicate: data None = the stored value */
static mp_obj_t ble_gatts_notify(size_t n_args, const mp_obj_t *args)
{
    uint16_t c = (uint16_t)mp_obj_get_int(args[1]), h = (uint16_t)mp_obj_get_int(args[2]);
    mp_obj_t data = n_args > 3 && args[3] != mp_const_none ? args[3] : ble_gatts_read(args[0], args[2]);
    mp_buffer_info_t b;
    mp_get_buffer_raise(data, &b, MP_BUFFER_READ);
    if (n_args > 3 && args[3] != mp_const_none) val_store(args[2], data);
    int r = ble()->notify(c, h, b.buf, b.len);
    /* the launcher sends only to a client that turned notifications on (CCCD); on an ESP32 this
     * is no error either: the value is kept, the client reads it or subscribes later */
    if (r != PAPP_E_NOT_CONNECTED) ble_check(r);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(ble_gatts_notify_obj, 3, 4, ble_gatts_notify);

static mp_obj_t ble_gatts_set_buffer(size_t n_args, const mp_obj_t *args)
{
    (void)n_args; (void)args;               /* every value holds 244 bytes */
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(ble_gatts_set_buffer_obj, 3, 4, ble_gatts_set_buffer);

/* ── GATT client ───────────────────────────────────────────────────────── */
static void discover(uint16_t conn)
{
    int ns = 0, nc = 0;
    int r = ble()->discover(conn, s_dsvc, DSVC, &ns, s_dchr, DCHR, &nc, 10000);
    ble_check(r);
    s_ndsvc = ns;
    s_ndchr = nc;
    s_dconn = conn;
}

static mp_obj_t ble_gattc_discover_services(size_t n_args, const mp_obj_t *args)
{
    uint16_t conn = (uint16_t)mp_obj_get_int(args[1]);
    papp_ble_uuid_t want = { 0 };
    if (n_args > 2 && args[2] != mp_const_none) uuid_from_obj(args[2], &want);
    discover(conn);
    for (int i = 0; i < s_ndsvc; i++) {
        if (want.len && (want.len != s_dsvc[i].uuid.len || memcmp(want.u, s_dsvc[i].uuid.u, want.len))) continue;
        mp_obj_t d[4] = { MP_OBJ_NEW_SMALL_INT(conn), MP_OBJ_NEW_SMALL_INT(s_dsvc[i].start),
                          MP_OBJ_NEW_SMALL_INT(s_dsvc[i].end), uuid_new(&s_dsvc[i].uuid) };
        queue_event(IRQ_GATTC_SERVICE_RESULT, 4, d);
    }
    mp_obj_t d[2] = { MP_OBJ_NEW_SMALL_INT(conn), MP_OBJ_NEW_SMALL_INT(0) };
    queue_event(IRQ_GATTC_SERVICE_DONE, 2, d);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(ble_gattc_discover_services_obj, 2, 3, ble_gattc_discover_services);

static int chr_props(uint16_t f)
{
    return (f & PAPP_BLE_READ ? FLAG_READ : 0) | (f & PAPP_BLE_WRITE ? FLAG_WRITE : 0) |
           (f & PAPP_BLE_WRITE_NR ? FLAG_WRITE_NO_RESPONSE : 0) | (f & PAPP_BLE_NOTIFY ? FLAG_NOTIFY : 0) |
           (f & PAPP_BLE_INDICATE ? FLAG_INDICATE : 0);
}

/* gattc_discover_characteristics(conn, start, end, uuid=None) */
static mp_obj_t ble_gattc_discover_characteristics(size_t n_args, const mp_obj_t *args)
{
    uint16_t conn = (uint16_t)mp_obj_get_int(args[1]);
    mp_int_t start = mp_obj_get_int(args[2]), end = mp_obj_get_int(args[3]);
    papp_ble_uuid_t want = { 0 };
    if (n_args > 4 && args[4] != mp_const_none) uuid_from_obj(args[4], &want);
    if (s_dconn != conn) discover(conn);
    for (int i = 0; i < s_ndchr; i++) {
        papp_ble_found_chr_t *c = &s_dchr[i];
        if (c->handle < start || c->handle > end) continue;
        if (want.len && (want.len != c->uuid.len || memcmp(want.u, c->uuid.u, want.len))) continue;
        mp_obj_t d[5] = { MP_OBJ_NEW_SMALL_INT(conn), MP_OBJ_NEW_SMALL_INT(c->cccd ? c->cccd : c->handle),
                          MP_OBJ_NEW_SMALL_INT(c->handle), MP_OBJ_NEW_SMALL_INT(chr_props(c->flags)), uuid_new(&c->uuid) };
        queue_event(IRQ_GATTC_CHARACTERISTIC_RESULT, 5, d);
    }
    mp_obj_t d[2] = { MP_OBJ_NEW_SMALL_INT(conn), MP_OBJ_NEW_SMALL_INT(0) };
    queue_event(IRQ_GATTC_CHARACTERISTIC_DONE, 2, d);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(ble_gattc_discover_characteristics_obj, 4, 5, ble_gattc_discover_characteristics);

/* gattc_discover_descriptors(conn, start, end): the CCCDs (0x2902) the launcher found */
static mp_obj_t ble_gattc_discover_descriptors(size_t n_args, const mp_obj_t *args)
{
    (void)n_args;
    uint16_t conn = (uint16_t)mp_obj_get_int(args[1]);
    mp_int_t start = mp_obj_get_int(args[2]), end = mp_obj_get_int(args[3]);
    if (s_dconn != conn) discover(conn);
    static const papp_ble_uuid_t cccd_uuid = { 2, { 0x02, 0x29 } };
    for (int i = 0; i < s_ndchr; i++) {
        uint16_t h = s_dchr[i].cccd;
        if (!h || h < start || h > end) continue;
        mp_obj_t d[3] = { MP_OBJ_NEW_SMALL_INT(conn), MP_OBJ_NEW_SMALL_INT(h), uuid_new(&cccd_uuid) };
        queue_event(IRQ_GATTC_DESCRIPTOR_RESULT, 3, d);
    }
    mp_obj_t d[2] = { MP_OBJ_NEW_SMALL_INT(conn), MP_OBJ_NEW_SMALL_INT(0) };
    queue_event(IRQ_GATTC_DESCRIPTOR_DONE, 2, d);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(ble_gattc_discover_descriptors_obj, 4, 4, ble_gattc_discover_descriptors);

static mp_obj_t ble_gattc_read(mp_obj_t self, mp_obj_t conn_in, mp_obj_t handle_in)
{
    (void)self;
    uint16_t conn = (uint16_t)mp_obj_get_int(conn_in), h = (uint16_t)mp_obj_get_int(handle_in);
    uint8_t buf[244];
    int r = ble()->read(conn, h, buf, sizeof buf, 5000);
    if (r >= 0) {
        mp_obj_t d[3] = { conn_in, handle_in, mp_obj_new_bytes(buf, r) };
        queue_event(IRQ_GATTC_READ_RESULT, 3, d);
    }
    mp_obj_t d[3] = { conn_in, handle_in, MP_OBJ_NEW_SMALL_INT(r >= 0 ? 0 : 1) };
    queue_event(IRQ_GATTC_READ_DONE, 3, d);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_3(ble_gattc_read_obj, ble_gattc_read);

/* gattc_write(conn, handle, data, mode=0): mode 1 = with response (+ WRITE_DONE event).
 * Writing 1 / 2 to a CCCD subscribes (notify / indicate), as on any BLE stack. */
static mp_obj_t ble_gattc_write(size_t n_args, const mp_obj_t *args)
{
    uint16_t conn = (uint16_t)mp_obj_get_int(args[1]), h = (uint16_t)mp_obj_get_int(args[2]);
    mp_buffer_info_t b;
    mp_get_buffer_raise(args[3], &b, MP_BUFFER_READ);
    int mode = n_args > 4 ? mp_obj_get_int(args[4]) : 0;
    bool is_cccd = false;
    if (s_dconn == conn)
        for (int i = 0; i < s_ndchr; i++) if (s_dchr[i].cccd && s_dchr[i].cccd == h) is_cccd = true;
    int r;
    if (is_cccd && b.len >= 1) {
        uint8_t v = ((const uint8_t *)b.buf)[0];
        r = ble()->subscribe(conn, h, v & 2 ? 2 : v & 1 ? 1 : 0, 5000);
    } else {
        r = ble()->write(conn, h, b.buf, b.len, mode == 1, 5000);
    }
    if (mode == 1) {
        mp_obj_t d[3] = { args[1], args[2], MP_OBJ_NEW_SMALL_INT(r >= 0 ? 0 : 1) };
        queue_event(IRQ_GATTC_WRITE_DONE, 3, d);
    } else {
        ble_check(r);
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(ble_gattc_write_obj, 4, 5, ble_gattc_write);

static mp_obj_t ble_gattc_exchange_mtu(mp_obj_t self, mp_obj_t conn)
{
    (void)self;
    int r = ble()->mtu_exchange((papp_ble_conn_t)mp_obj_get_int(conn), 5000);
    ble_check(r);
    return mp_const_none;                   /* MTU_EXCHANGED comes as an event */
}
static MP_DEFINE_CONST_FUN_OBJ_2(ble_gattc_exchange_mtu_obj, ble_gattc_exchange_mtu);

static const mp_rom_map_elem_t ble_locals_table[] = {
    { MP_ROM_QSTR(MP_QSTR_active), MP_ROM_PTR(&ble_active_obj) },
    { MP_ROM_QSTR(MP_QSTR_config), MP_ROM_PTR(&ble_config_obj) },
    { MP_ROM_QSTR(MP_QSTR_irq), MP_ROM_PTR(&ble_irq_obj) },
    { MP_ROM_QSTR(MP_QSTR_gap_advertise), MP_ROM_PTR(&ble_gap_advertise_obj) },
    { MP_ROM_QSTR(MP_QSTR_gap_scan), MP_ROM_PTR(&ble_gap_scan_obj) },
    { MP_ROM_QSTR(MP_QSTR_gap_connect), MP_ROM_PTR(&ble_gap_connect_obj) },
    { MP_ROM_QSTR(MP_QSTR_gap_disconnect), MP_ROM_PTR(&ble_gap_disconnect_obj) },
    { MP_ROM_QSTR(MP_QSTR_gatts_register_services), MP_ROM_PTR(&ble_gatts_register_services_obj) },
    { MP_ROM_QSTR(MP_QSTR_gatts_read), MP_ROM_PTR(&ble_gatts_read_obj) },
    { MP_ROM_QSTR(MP_QSTR_gatts_write), MP_ROM_PTR(&ble_gatts_write_obj) },
    { MP_ROM_QSTR(MP_QSTR_gatts_notify), MP_ROM_PTR(&ble_gatts_notify_obj) },
    { MP_ROM_QSTR(MP_QSTR_gatts_indicate), MP_ROM_PTR(&ble_gatts_notify_obj) },
    { MP_ROM_QSTR(MP_QSTR_gatts_set_buffer), MP_ROM_PTR(&ble_gatts_set_buffer_obj) },
    { MP_ROM_QSTR(MP_QSTR_gattc_discover_services), MP_ROM_PTR(&ble_gattc_discover_services_obj) },
    { MP_ROM_QSTR(MP_QSTR_gattc_discover_characteristics), MP_ROM_PTR(&ble_gattc_discover_characteristics_obj) },
    { MP_ROM_QSTR(MP_QSTR_gattc_discover_descriptors), MP_ROM_PTR(&ble_gattc_discover_descriptors_obj) },
    { MP_ROM_QSTR(MP_QSTR_gattc_read), MP_ROM_PTR(&ble_gattc_read_obj) },
    { MP_ROM_QSTR(MP_QSTR_gattc_write), MP_ROM_PTR(&ble_gattc_write_obj) },
    { MP_ROM_QSTR(MP_QSTR_gattc_exchange_mtu), MP_ROM_PTR(&ble_gattc_exchange_mtu_obj) },
};
static MP_DEFINE_CONST_DICT(ble_locals, ble_locals_table);
MP_DEFINE_CONST_OBJ_TYPE(dm_ble_type, MP_QSTR_BLE, MP_TYPE_FLAG_NONE, make_new, ble_make_new, locals_dict, &ble_locals);

static const mp_rom_map_elem_t bluetooth_globals_table[] = {
    { MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_bluetooth) },
    { MP_ROM_QSTR(MP_QSTR_BLE), MP_ROM_PTR(&dm_ble_type) },
    { MP_ROM_QSTR(MP_QSTR_UUID), MP_ROM_PTR(&dm_uuid_type) },
    { MP_ROM_QSTR(MP_QSTR_FLAG_READ), MP_ROM_INT(FLAG_READ) },
    { MP_ROM_QSTR(MP_QSTR_FLAG_WRITE), MP_ROM_INT(FLAG_WRITE) },
    { MP_ROM_QSTR(MP_QSTR_FLAG_WRITE_NO_RESPONSE), MP_ROM_INT(FLAG_WRITE_NO_RESPONSE) },
    { MP_ROM_QSTR(MP_QSTR_FLAG_NOTIFY), MP_ROM_INT(FLAG_NOTIFY) },
    { MP_ROM_QSTR(MP_QSTR_FLAG_INDICATE), MP_ROM_INT(FLAG_INDICATE) },
};
static MP_DEFINE_CONST_DICT(bluetooth_globals, bluetooth_globals_table);
const mp_obj_module_t dm_module_bluetooth = { .base = { &mp_type_module }, .globals = (mp_obj_dict_t *)&bluetooth_globals };
MP_REGISTER_MODULE(MP_QSTR_bluetooth, dm_module_bluetooth);
