/*
 * Launcher 0.36+ hardware for Developer Mode (PAPP_IF_IO v3):
 *   esp32.RMT        pulse trains with an optional carrier (IR remotes), as on an ESP32
 *   esp32.pulses_in  record a pulse train (IR receiver, 433 MHz modules, ...) in hardware
 *   machine.Counter  pulse counter (PCNT), machine.Encoder quadrature encoder (PCNT)
 *   machine.WDT      watchdog: the board restarts when feed() stops
 */
#include <stddef.h>
#include <string.h>
#include "py/runtime.h"
#include "py/mperrno.h"
#include "papp/papp.h"
#include "devmode.h"

int dm_pin_gpio(mp_obj_t o);
void dm_check(int r, int gpio);
const papp_if_io_t *dm_io2(void);

static const papp_if_io_t *io3(void)
{
    const papp_if_io_t *p = dm_io2();
    if (p->hdr.version < 3 || p->hdr.size < offsetof(papp_if_io_t, i2s_open))
        mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("update the launcher (0.36 or newer)"));
    return p;
}

/* ══ esp32.RMT ═════════════════════════════════════════════════════════════ */
#define RMT_SRC_HZ 80000000

typedef struct {
    mp_obj_base_t base;
    int channel, gpio, clock_div;
    uint32_t carrier_hz;
    int carrier_duty;
} rmt_obj_t;

static mp_obj_t rmt_make_new(const mp_obj_type_t *type, size_t n_args, size_t n_kw, const mp_obj_t *args)
{
    enum { ARG_channel, ARG_pin, ARG_clock_div, ARG_idle_level, ARG_tx_carrier };
    static const mp_arg_t allowed[] = {
        { MP_QSTR_channel, MP_ARG_REQUIRED | MP_ARG_INT, { .u_int = 0 } },
        { MP_QSTR_pin, MP_ARG_KW_ONLY | MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
        { MP_QSTR_clock_div, MP_ARG_KW_ONLY | MP_ARG_INT, { .u_int = 8 } },
        { MP_QSTR_idle_level, MP_ARG_KW_ONLY | MP_ARG_BOOL, { .u_bool = false } },
        { MP_QSTR_tx_carrier, MP_ARG_KW_ONLY | MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
    };
    mp_arg_val_t a[MP_ARRAY_SIZE(allowed)];
    mp_map_t kw;
    mp_map_init_fixed_table(&kw, n_kw, args + n_args);
    mp_arg_parse_all(n_args, args, &kw, MP_ARRAY_SIZE(allowed), allowed, a);
    if (a[ARG_pin].u_obj == mp_const_none) mp_raise_ValueError(MP_ERROR_TEXT("pin= is needed"));
    if (a[ARG_clock_div].u_int < 1 || a[ARG_clock_div].u_int > 255) mp_raise_ValueError(MP_ERROR_TEXT("clock_div: 1..255"));
    io3();
    rmt_obj_t *r = mp_obj_malloc(rmt_obj_t, type);
    r->channel = (int)a[ARG_channel].u_int;
    r->gpio = dm_pin_gpio(a[ARG_pin].u_obj);
    r->clock_div = (int)a[ARG_clock_div].u_int;
    r->carrier_hz = 0;
    r->carrier_duty = 0;
    if (a[ARG_tx_carrier].u_obj != mp_const_none) {        /* (freq_hz, duty_percent, level) */
        size_t n;
        mp_obj_t *t;
        mp_obj_get_array(a[ARG_tx_carrier].u_obj, &n, &t);
        if (n < 2) mp_raise_ValueError(MP_ERROR_TEXT("tx_carrier=(freq, duty_percent, level)"));
        r->carrier_hz = (uint32_t)mp_obj_get_int(t[0]);
        r->carrier_duty = (int)mp_obj_get_int(t[1]);
    }
    dm_check(io3()->pulses_out(r->gpio, NULL, 0, 1, r->carrier_hz, r->carrier_duty), r->gpio);   /* claim the pin */
    return MP_OBJ_FROM_PTR(r);
}

static void rmt_print(const mp_print_t *print, mp_obj_t self_in, mp_print_kind_t kind)
{
    (void)kind;
    rmt_obj_t *r = MP_OBJ_TO_PTR(self_in);
    mp_printf(print, "RMT(channel=%d, pin=%d, source_freq=%d, clock_div=%d", r->channel, r->gpio, RMT_SRC_HZ, r->clock_div);
    if (r->carrier_hz) mp_printf(print, ", tx_carrier=(%u, %d, 1)", (unsigned)r->carrier_hz, r->carrier_duty);
    mp_printf(print, ")");
}

static uint16_t ticks_us(rmt_obj_t *r, mp_obj_t o)
{
    mp_int_t t = mp_obj_get_int(o);
    if (t < 0) mp_raise_ValueError(MP_ERROR_TEXT("durations must be >= 0"));
    uint64_t us = ((uint64_t)t * r->clock_div + RMT_SRC_HZ / 2000000) / (RMT_SRC_HZ / 1000000);
    return (uint16_t)(us < 1 ? 1 : us > 32767 ? 32767 : us);
}

/* write_pulses(duration, data=True): durations in ticks of clock_div / 80 MHz (clock_div=80 -> 1 us).
 * duration list + data bool: levels alternate from data. duration int + data list: one level per item.
 * both lists: duration[i] at level data[i]. Waits until sent. */
static mp_obj_t rmt_write_pulses(size_t n_args, const mp_obj_t *args)
{
    rmt_obj_t *r = MP_OBJ_TO_PTR(args[0]);
    mp_obj_t dur = args[1], data = n_args > 2 ? args[2] : mp_const_true;
    size_t nd = 0, nl = 0;
    mp_obj_t *d = NULL, *l = NULL;
    bool dlist = !mp_obj_is_int(dur), llist = !mp_obj_is_bool(data) && !mp_obj_is_int(data);
    if (dlist) mp_obj_get_array(dur, &nd, &d);
    if (llist) mp_obj_get_array(data, &nl, &l);
    size_t n = dlist ? nd : nl;
    if (dlist && llist && nd != nl) mp_raise_ValueError(MP_ERROR_TEXT("duration and data must be the same length"));
    if (!dlist && !llist) mp_raise_TypeError(MP_ERROR_TEXT("duration or data must be a list"));
    if (n > 1024) mp_raise_ValueError(MP_ERROR_TEXT("max 1024 pulses"));
    uint16_t *us = m_new(uint16_t, n ? n : 1);
    size_t k = 0;
    int first = 1, prev = -1;
    for (size_t i = 0; i < n; i++) {        /* runs of one level are merged: the launcher alternates */
        int lv = llist ? mp_obj_is_true(l[i]) : (mp_obj_is_true(data) ? !(i & 1) : (i & 1));
        uint16_t t = ticks_us(r, dlist ? d[i] : dur);
        if (k == 0) first = lv;
        if (lv == prev) {
            uint32_t s = (uint32_t)us[k - 1] + t;
            us[k - 1] = (uint16_t)(s > 32767 ? 32767 : s);
        } else {
            us[k++] = t;
        }
        prev = lv;
    }
    int rc = io3()->pulses_out(r->gpio, us, k, first, r->carrier_hz, r->carrier_duty);
    m_del(uint16_t, us, n ? n : 1);
    dm_check(rc, r->gpio);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(rmt_write_pulses_obj, 2, 3, rmt_write_pulses);

static mp_obj_t rmt_wait_done(size_t n_args, const mp_obj_t *args, mp_map_t *kw)
{
    (void)n_args; (void)args; (void)kw;
    return mp_const_true;                   /* write_pulses() returns when sent */
}
static MP_DEFINE_CONST_FUN_OBJ_KW(rmt_wait_done_obj, 1, rmt_wait_done);

static mp_obj_t rmt_loop(mp_obj_t self, mp_obj_t en)
{
    (void)self;
    if (mp_obj_is_true(en)) mp_raise_NotImplementedError(MP_ERROR_TEXT("RMT loop: call write_pulses() in a loop"));
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(rmt_loop_obj, rmt_loop);

static mp_obj_t rmt_source_freq(mp_obj_t self) { (void)self; return MP_OBJ_NEW_SMALL_INT(RMT_SRC_HZ); }
static MP_DEFINE_CONST_FUN_OBJ_1(rmt_source_freq_obj, rmt_source_freq);
static mp_obj_t rmt_clock_div(mp_obj_t self) { return MP_OBJ_NEW_SMALL_INT(((rmt_obj_t *)MP_OBJ_TO_PTR(self))->clock_div); }
static MP_DEFINE_CONST_FUN_OBJ_1(rmt_clock_div_obj, rmt_clock_div);

static mp_obj_t rmt_deinit(mp_obj_t self)
{
    rmt_obj_t *r = MP_OBJ_TO_PTR(self);
    io3()->release(r->gpio);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(rmt_deinit_obj, rmt_deinit);

static const mp_rom_map_elem_t rmt_locals_table[] = {
    { MP_ROM_QSTR(MP_QSTR_write_pulses), MP_ROM_PTR(&rmt_write_pulses_obj) },
    { MP_ROM_QSTR(MP_QSTR_wait_done), MP_ROM_PTR(&rmt_wait_done_obj) },
    { MP_ROM_QSTR(MP_QSTR_loop), MP_ROM_PTR(&rmt_loop_obj) },
    { MP_ROM_QSTR(MP_QSTR_source_freq), MP_ROM_PTR(&rmt_source_freq_obj) },
    { MP_ROM_QSTR(MP_QSTR_clock_div), MP_ROM_PTR(&rmt_clock_div_obj) },
    { MP_ROM_QSTR(MP_QSTR_deinit), MP_ROM_PTR(&rmt_deinit_obj) },
};
static MP_DEFINE_CONST_DICT(rmt_locals, rmt_locals_table);
MP_DEFINE_CONST_OBJ_TYPE(dm_rmt_type, MP_QSTR_RMT, MP_TYPE_FLAG_NONE,
    make_new, rmt_make_new, print, rmt_print, locals_dict, &rmt_locals);

/* esp32.pulses_in(pin, max=256, idle_us=10000, timeout_ms=1000) -> (first_level, [us, ...]) or None
 * Waits for a signal, records it until the line rests idle_us. An IR receiver idles high, so
 * first_level is 0 and the list starts with the first mark. */
static mp_obj_t esp32_pulses_in(size_t n_args, const mp_obj_t *args, mp_map_t *kw)
{
    enum { ARG_pin, ARG_max, ARG_idle_us, ARG_timeout_ms };
    static const mp_arg_t allowed[] = {
        { MP_QSTR_pin, MP_ARG_REQUIRED | MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
        { MP_QSTR_max, MP_ARG_INT, { .u_int = 256 } },
        { MP_QSTR_idle_us, MP_ARG_INT, { .u_int = 10000 } },
        { MP_QSTR_timeout_ms, MP_ARG_INT, { .u_int = 1000 } },
    };
    mp_arg_val_t a[MP_ARRAY_SIZE(allowed)];
    mp_arg_parse_all(n_args, args, kw, MP_ARRAY_SIZE(allowed), allowed, a);
    int gpio = dm_pin_gpio(a[ARG_pin].u_obj);
    mp_int_t max = a[ARG_max].u_int;
    if (max < 1 || max > 512) mp_raise_ValueError(MP_ERROR_TEXT("max: 1..512"));
    uint16_t *us = m_new(uint16_t, max);
    int first = 0;
    int n = io3()->pulses_in(gpio, us, (size_t)max, (uint32_t)a[ARG_idle_us].u_int,
                             (uint32_t)a[ARG_timeout_ms].u_int, &first);
    if (n < 0) { m_del(uint16_t, us, max); dm_check(n, gpio); }
    if (n == 0) { m_del(uint16_t, us, max); return mp_const_none; }
    mp_obj_t list = mp_obj_new_list(n, NULL);
    mp_obj_list_t *l = MP_OBJ_TO_PTR(list);
    for (int i = 0; i < n; i++) l->items[i] = MP_OBJ_NEW_SMALL_INT(us[i]);
    m_del(uint16_t, us, max);
    mp_obj_t t[2] = { MP_OBJ_NEW_SMALL_INT(first), list };
    return mp_obj_new_tuple(2, t);
}
static MP_DEFINE_CONST_FUN_OBJ_KW(esp32_pulses_in_obj, 1, esp32_pulses_in);

static const mp_rom_map_elem_t esp32_globals_table[] = {
    { MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_esp32) },
    { MP_ROM_QSTR(MP_QSTR_RMT), MP_ROM_PTR(&dm_rmt_type) },
    { MP_ROM_QSTR(MP_QSTR_pulses_in), MP_ROM_PTR(&esp32_pulses_in_obj) },
};
static MP_DEFINE_CONST_DICT(esp32_globals, esp32_globals_table);
const mp_obj_module_t dm_module_esp32 = {
    .base = { &mp_type_module },
    .globals = (mp_obj_dict_t *)&esp32_globals,
};
MP_REGISTER_MODULE(MP_QSTR_esp32, dm_module_esp32);

/* ══ machine.Counter / machine.Encoder (PCNT, 4 units) ═════════════════════ */
#define NCNT 4
static int s_cnt_h[NCNT] = { -1, -1, -1, -1 };    /* launcher handle of each id */

enum { CNT_RISING = 1, CNT_FALLING = 2 };

typedef struct {
    mp_obj_base_t base;
    int id, phases;                         /* phases 0 = Counter */
} cnt_obj_t;

void dm_hw3_reset(void) { for (int i = 0; i < NCNT; i++) s_cnt_h[i] = -1; }   /* all_off closed them */

static int cnt_id(mp_obj_t o)
{
    mp_int_t id = mp_obj_get_int(o);
    if (id < 0 || id >= NCNT) mp_raise_ValueError(MP_ERROR_TEXT("id: 0..3"));
    return (int)id;
}

static void cnt_close(int id)
{
    if (s_cnt_h[id] >= 0) { io3()->counter_close(s_cnt_h[id]); s_cnt_h[id] = -1; }
}

static int cnt_handle(cnt_obj_t *c)
{
    if (s_cnt_h[c->id] < 0) mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("counter is closed (deinit)"));
    return s_cnt_h[c->id];
}

static mp_obj_t cnt_value(size_t n_args, const mp_obj_t *args)
{
    cnt_obj_t *c = MP_OBJ_TO_PTR(args[0]);
    int h = cnt_handle(c);
    int32_t raw = 0;
    dm_check(io3()->counter_read(h, &raw), -1);
    mp_int_t v = raw;
    if (c->phases) {                        /* the launcher counts x4 */
        int64_t s = (int64_t)raw * c->phases;
        v = (mp_int_t)(s >= 0 ? s / 4 : -((-s + 3) / 4));
    }
    if (n_args > 1) {
        mp_int_t nv = mp_obj_get_int(args[1]);
        dm_check(io3()->counter_set(h, (int32_t)(c->phases ? nv * 4 / c->phases : nv)), -1);
    }
    return mp_obj_new_int(v);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(cnt_value_obj, 1, 2, cnt_value);

static mp_obj_t cnt_deinit(mp_obj_t self)
{
    cnt_close(((cnt_obj_t *)MP_OBJ_TO_PTR(self))->id);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(cnt_deinit_obj, cnt_deinit);

/* Counter(id, src, *, edge=Counter.RISING, filter_ns=0) */
static mp_obj_t counter_make_new(const mp_obj_type_t *type, size_t n_args, size_t n_kw, const mp_obj_t *args)
{
    enum { ARG_id, ARG_src, ARG_edge, ARG_filter_ns, ARG_direction };
    static const mp_arg_t allowed[] = {
        { MP_QSTR_id, MP_ARG_REQUIRED | MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
        { MP_QSTR_src, MP_ARG_REQUIRED | MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
        { MP_QSTR_edge, MP_ARG_KW_ONLY | MP_ARG_INT, { .u_int = CNT_RISING } },
        { MP_QSTR_filter_ns, MP_ARG_KW_ONLY | MP_ARG_INT, { .u_int = 0 } },
        { MP_QSTR_direction, MP_ARG_KW_ONLY | MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
    };
    mp_arg_val_t a[MP_ARRAY_SIZE(allowed)];
    mp_map_t kw;
    mp_map_init_fixed_table(&kw, n_kw, args + n_args);
    mp_arg_parse_all(n_args, args, &kw, MP_ARRAY_SIZE(allowed), allowed, a);
    int id = cnt_id(a[ARG_id].u_obj), gpio = dm_pin_gpio(a[ARG_src].u_obj);
    mp_int_t e = a[ARG_edge].u_int & 3;
    int mode = e == (CNT_RISING | CNT_FALLING) ? PAPP_IO_CNT_BOTH : e == CNT_FALLING ? PAPP_IO_CNT_FALLING : PAPP_IO_CNT_RISING;
    cnt_close(id);
    int h = io3()->counter_open(gpio, -1, mode, (uint32_t)a[ARG_filter_ns].u_int);
    dm_check(h, gpio);
    s_cnt_h[id] = h;
    cnt_obj_t *c = mp_obj_malloc(cnt_obj_t, type);
    c->id = id;
    c->phases = 0;
    return MP_OBJ_FROM_PTR(c);
}

/* Encoder(id, phase_a, phase_b, *, phases=1, filter_ns=0): value() in steps of 4 / phases edges */
static mp_obj_t encoder_make_new(const mp_obj_type_t *type, size_t n_args, size_t n_kw, const mp_obj_t *args)
{
    enum { ARG_id, ARG_a, ARG_b, ARG_phases, ARG_filter_ns };
    static const mp_arg_t allowed[] = {
        { MP_QSTR_id, MP_ARG_REQUIRED | MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
        { MP_QSTR_phase_a, MP_ARG_REQUIRED | MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
        { MP_QSTR_phase_b, MP_ARG_REQUIRED | MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
        { MP_QSTR_phases, MP_ARG_KW_ONLY | MP_ARG_INT, { .u_int = 1 } },
        { MP_QSTR_filter_ns, MP_ARG_KW_ONLY | MP_ARG_INT, { .u_int = 1000 } },
    };
    mp_arg_val_t a[MP_ARRAY_SIZE(allowed)];
    mp_map_t kw;
    mp_map_init_fixed_table(&kw, n_kw, args + n_args);
    mp_arg_parse_all(n_args, args, &kw, MP_ARRAY_SIZE(allowed), allowed, a);
    mp_int_t ph = a[ARG_phases].u_int;
    if (ph != 1 && ph != 2 && ph != 4) mp_raise_ValueError(MP_ERROR_TEXT("phases: 1, 2 or 4"));
    int id = cnt_id(a[ARG_id].u_obj);
    int ga = dm_pin_gpio(a[ARG_a].u_obj), gb = dm_pin_gpio(a[ARG_b].u_obj);
    cnt_close(id);
    int h = io3()->counter_open(ga, gb, PAPP_IO_CNT_ENCODER, (uint32_t)a[ARG_filter_ns].u_int);
    dm_check(h, ga);
    s_cnt_h[id] = h;
    cnt_obj_t *c = mp_obj_malloc(cnt_obj_t, type);
    c->id = id;
    c->phases = (int)ph;
    return MP_OBJ_FROM_PTR(c);
}

static void cnt_print(const mp_print_t *print, mp_obj_t self_in, mp_print_kind_t kind)
{
    (void)kind;
    cnt_obj_t *c = MP_OBJ_TO_PTR(self_in);
    mp_printf(print, "%s(%d)", c->phases ? "Encoder" : "Counter", c->id);
}

static const mp_rom_map_elem_t counter_locals_table[] = {
    { MP_ROM_QSTR(MP_QSTR_value), MP_ROM_PTR(&cnt_value_obj) },
    { MP_ROM_QSTR(MP_QSTR_deinit), MP_ROM_PTR(&cnt_deinit_obj) },
    { MP_ROM_QSTR(MP_QSTR_RISING), MP_ROM_INT(CNT_RISING) },
    { MP_ROM_QSTR(MP_QSTR_FALLING), MP_ROM_INT(CNT_FALLING) },
    { MP_ROM_QSTR(MP_QSTR_UP), MP_ROM_INT(1) },
};
static MP_DEFINE_CONST_DICT(counter_locals, counter_locals_table);
MP_DEFINE_CONST_OBJ_TYPE(dm_counter_type, MP_QSTR_Counter, MP_TYPE_FLAG_NONE,
    make_new, counter_make_new, print, cnt_print, locals_dict, &counter_locals);

static const mp_rom_map_elem_t encoder_locals_table[] = {
    { MP_ROM_QSTR(MP_QSTR_value), MP_ROM_PTR(&cnt_value_obj) },
    { MP_ROM_QSTR(MP_QSTR_deinit), MP_ROM_PTR(&cnt_deinit_obj) },
};
static MP_DEFINE_CONST_DICT(encoder_locals, encoder_locals_table);
MP_DEFINE_CONST_OBJ_TYPE(dm_encoder_type, MP_QSTR_Encoder, MP_TYPE_FLAG_NONE,
    make_new, encoder_make_new, print, cnt_print, locals_dict, &encoder_locals);

/* ══ machine.WDT ═══════════════════════════════════════════════════════════ */
typedef struct { mp_obj_base_t base; } wdt_obj_t;

/* WDT(id=0, timeout=5000): the board restarts unless feed() comes within timeout ms */
static mp_obj_t wdt_make_new(const mp_obj_type_t *type, size_t n_args, size_t n_kw, const mp_obj_t *args)
{
    enum { ARG_id, ARG_timeout };
    static const mp_arg_t allowed[] = {
        { MP_QSTR_id, MP_ARG_INT, { .u_int = 0 } },
        { MP_QSTR_timeout, MP_ARG_INT, { .u_int = 5000 } },
    };
    mp_arg_val_t a[MP_ARRAY_SIZE(allowed)];
    mp_map_t kw;
    mp_map_init_fixed_table(&kw, n_kw, args + n_args);
    mp_arg_parse_all(n_args, args, &kw, MP_ARRAY_SIZE(allowed), allowed, a);
    if (a[ARG_timeout].u_int < 1) mp_raise_ValueError(MP_ERROR_TEXT("timeout must be > 0 ms"));
    dm_check(io3()->wdt((uint32_t)a[ARG_timeout].u_int), -1);
    return MP_OBJ_FROM_PTR(mp_obj_malloc(wdt_obj_t, type));
}

static mp_obj_t wdt_feed(mp_obj_t self)
{
    (void)self;
    io3()->wdt_feed();
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(wdt_feed_obj, wdt_feed);

static const mp_rom_map_elem_t wdt_locals_table[] = {
    { MP_ROM_QSTR(MP_QSTR_feed), MP_ROM_PTR(&wdt_feed_obj) },
};
static MP_DEFINE_CONST_DICT(wdt_locals, wdt_locals_table);
MP_DEFINE_CONST_OBJ_TYPE(dm_wdt_type, MP_QSTR_WDT, MP_TYPE_FLAG_NONE,
    make_new, wdt_make_new, locals_dict, &wdt_locals);
