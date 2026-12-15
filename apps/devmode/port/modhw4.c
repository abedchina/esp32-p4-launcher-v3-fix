/*
 * Launcher 0.37+ hardware for Developer Mode (PAPP_IF_IO v4):
 *   machine.I2S  external I2S, the MicroPython API (INMP441 microphone, MAX98357A amplifier, PCM5102 DAC)
 *                I2S(1, sck=, ws=, sd=, mck=None, mode=I2S.TX / I2S.RX, bits=16, format=I2S.MONO, rate=16000)
 *                readinto(buf) / write(buf) / deinit() / I2S.shift(buf=, bits=, shift=)
 *   machine.CAN  CAN 2.0 (TWAI) with a 3.3 V transceiver (SN65HVD230 ...)
 *                CAN(0, tx=, rx=, bitrate=500000, mode=CAN.NORMAL / LISTEN_ONLY / LOOPBACK)
 *                send(id, data, extframe=False, rtr=False, timeout=1000)
 *                recv(timeout=1000) -> (id, extframe, rtr, data) or None, any(), set_filter(id, mask),
 *                state(), info(), restart(), deinit()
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

static const papp_if_io_t *io4(void)
{
    const papp_if_io_t *p = dm_io2();
    if (p->hdr.version < 4 || p->hdr.size < sizeof(papp_if_io_t))
        mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("update the launcher (0.37 or newer)"));
    return p;
}

static void hw_check(int r)
{
    if (r >= 0) return;
    if (r == PAPP_E_ARG) mp_raise_ValueError(MP_ERROR_TEXT("bad pins / settings (header pins: 28-35, 49-52)"));
    if (r == PAPP_E_LIMIT) mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("no free channel"));
    if (r == PAPP_E_TIMEOUT) mp_raise_OSError(MP_ETIMEDOUT);
    if (r == PAPP_E_UNSUPPORTED) mp_raise_OSError(MP_EPERM);
    mp_raise_OSError(MP_EIO);
}

/* MicroPython objects that hold a launcher handle: closed at soft reset */
MP_REGISTER_ROOT_POINTER(mp_obj_t dm_i2s_obj[2]);

/* ══ machine.I2S ═══════════════════════════════════════════════════════════ */
enum { I2S_TX = 0, I2S_RX = 1, I2S_MONO = 0, I2S_STEREO = 1 };

typedef struct {
    mp_obj_base_t base;
    int id, h;                              /* h: launcher handle, -1 = closed */
    int sck, ws, sd, mck, mode, bits, format;
    uint32_t rate;
} i2s_obj_t;
const mp_obj_type_t dm_i2s_type;

static void i2s_close(i2s_obj_t *s)
{
    if (s->h < 0) return;
    io4()->i2s_close(s->h);
    for (int i = 0; i < 2; i++)
        if (MP_STATE_PORT(dm_i2s_obj)[i] == MP_OBJ_FROM_PTR(s)) MP_STATE_PORT(dm_i2s_obj)[i] = MP_OBJ_NULL;
    s->h = -1;
}

static void i2s_init_helper(i2s_obj_t *s, size_t n_args, const mp_obj_t *args, mp_map_t *kw)
{
    enum { ARG_sck, ARG_ws, ARG_sd, ARG_mck, ARG_mode, ARG_bits, ARG_format, ARG_rate, ARG_ibuf };
    static const mp_arg_t allowed[] = {
        { MP_QSTR_sck, MP_ARG_KW_ONLY | MP_ARG_REQUIRED | MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
        { MP_QSTR_ws, MP_ARG_KW_ONLY | MP_ARG_REQUIRED | MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
        { MP_QSTR_sd, MP_ARG_KW_ONLY | MP_ARG_REQUIRED | MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
        { MP_QSTR_mck, MP_ARG_KW_ONLY | MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
        { MP_QSTR_mode, MP_ARG_KW_ONLY | MP_ARG_REQUIRED | MP_ARG_INT, { .u_int = I2S_TX } },
        { MP_QSTR_bits, MP_ARG_KW_ONLY | MP_ARG_REQUIRED | MP_ARG_INT, { .u_int = 16 } },
        { MP_QSTR_format, MP_ARG_KW_ONLY | MP_ARG_REQUIRED | MP_ARG_INT, { .u_int = I2S_MONO } },
        { MP_QSTR_rate, MP_ARG_KW_ONLY | MP_ARG_REQUIRED | MP_ARG_INT, { .u_int = 16000 } },
        { MP_QSTR_ibuf, MP_ARG_KW_ONLY | MP_ARG_INT, { .u_int = 20000 } },   /* accepted: the launcher sizes DMA */
    };
    mp_arg_val_t a[MP_ARRAY_SIZE(allowed)];
    mp_arg_parse_all(n_args, args, kw, MP_ARRAY_SIZE(allowed), allowed, a);
    i2s_close(s);
    s->sck = dm_pin_gpio(a[ARG_sck].u_obj);
    s->ws = dm_pin_gpio(a[ARG_ws].u_obj);
    s->sd = dm_pin_gpio(a[ARG_sd].u_obj);
    s->mck = a[ARG_mck].u_obj == mp_const_none ? -1 : dm_pin_gpio(a[ARG_mck].u_obj);
    s->mode = (int)a[ARG_mode].u_int;
    s->bits = (int)a[ARG_bits].u_int;
    s->format = (int)a[ARG_format].u_int;
    s->rate = (uint32_t)a[ARG_rate].u_int;
    if (s->mode != I2S_TX && s->mode != I2S_RX) mp_raise_ValueError(MP_ERROR_TEXT("mode: I2S.TX or I2S.RX"));
    if (s->bits != 16 && s->bits != 24 && s->bits != 32) mp_raise_ValueError(MP_ERROR_TEXT("bits: 16, 24 or 32"));
    if (s->format != I2S_MONO && s->format != I2S_STEREO) mp_raise_ValueError(MP_ERROR_TEXT("format: I2S.MONO or I2S.STEREO"));
    int h = io4()->i2s_open(s->mode == I2S_TX ? PAPP_IO_I2S_TX : PAPP_IO_I2S_RX, s->sck, s->ws, s->sd, s->mck,
                            s->rate, s->bits, s->format == I2S_STEREO);
    hw_check(h);
    s->h = h;
    MP_STATE_PORT(dm_i2s_obj)[h & 1] = MP_OBJ_FROM_PTR(s);
}

static mp_obj_t i2s_make_new(const mp_obj_type_t *type, size_t n_args, size_t n_kw, const mp_obj_t *args)
{
    mp_arg_check_num(n_args, n_kw, 1, MP_OBJ_FUN_ARGS_MAX, true);
    i2s_obj_t *s = mp_obj_malloc(i2s_obj_t, type);
    s->id = mp_obj_get_int(args[0]);
    s->h = -1;
    mp_map_t kw;
    mp_map_init_fixed_table(&kw, n_kw, args + n_args);
    i2s_init_helper(s, n_args - 1, args + 1, &kw);
    return MP_OBJ_FROM_PTR(s);
}

static mp_obj_t i2s_init(size_t n_args, const mp_obj_t *args, mp_map_t *kw)
{
    i2s_init_helper(MP_OBJ_TO_PTR(args[0]), n_args - 1, args + 1, kw);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_KW(i2s_init_obj, 1, i2s_init);

static void i2s_print(const mp_print_t *print, mp_obj_t self_in, mp_print_kind_t kind)
{
    (void)kind;
    i2s_obj_t *s = MP_OBJ_TO_PTR(self_in);
    mp_printf(print, "I2S(id=%d, sck=%d, ws=%d, sd=%d, mck=%d, mode=%s, bits=%d, format=%s, rate=%u)",
              s->id, s->sck, s->ws, s->sd, s->mck, s->mode == I2S_TX ? "TX" : "RX", s->bits,
              s->format == I2S_STEREO ? "STEREO" : "MONO", (unsigned)s->rate);
}

static mp_obj_t i2s_deinit(mp_obj_t self)
{
    i2s_close(MP_OBJ_TO_PTR(self));
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(i2s_deinit_obj, i2s_deinit);

static i2s_obj_t *i2s_open_self(mp_obj_t self)
{
    i2s_obj_t *s = MP_OBJ_TO_PTR(self);
    if (s->h < 0) mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("I2S is closed (deinit)"));
    return s;
}

/* blocking, in 100 ms waits so Ctrl+C / STOP and callbacks keep working */
static mp_obj_t i2s_readinto(mp_obj_t self, mp_obj_t buf)
{
    i2s_obj_t *s = i2s_open_self(self);
    if (s->mode != I2S_RX) mp_raise_ValueError(MP_ERROR_TEXT("readinto: mode=I2S.RX"));
    mp_buffer_info_t b;
    mp_get_buffer_raise(buf, &b, MP_BUFFER_WRITE);
    size_t done = 0;
    while (done < b.len) {
        int r = io4()->i2s_read(s->h, (uint8_t *)b.buf + done, b.len - done, 100);
        hw_check(r);
        done += (size_t)r;
        mp_handle_pending(true);
    }
    return MP_OBJ_NEW_SMALL_INT(done);
}
static MP_DEFINE_CONST_FUN_OBJ_2(i2s_readinto_obj, i2s_readinto);

static mp_obj_t i2s_write(mp_obj_t self, mp_obj_t buf)
{
    i2s_obj_t *s = i2s_open_self(self);
    if (s->mode != I2S_TX) mp_raise_ValueError(MP_ERROR_TEXT("write: mode=I2S.TX"));
    mp_buffer_info_t b;
    mp_get_buffer_raise(buf, &b, MP_BUFFER_READ);
    size_t done = 0;
    while (done < b.len) {
        int r = io4()->i2s_write(s->h, (const uint8_t *)b.buf + done, b.len - done, 100);
        hw_check(r);
        done += (size_t)r;
        mp_handle_pending(true);
    }
    return MP_OBJ_NEW_SMALL_INT(done);
}
static MP_DEFINE_CONST_FUN_OBJ_2(i2s_write_obj, i2s_write);

static mp_obj_t i2s_irq(mp_obj_t self, mp_obj_t handler)
{
    (void)self; (void)handler;
    mp_raise_msg(&mp_type_NotImplementedError, MP_ERROR_TEXT("I2S.irq: use blocking readinto / write (small buffers keep it responsive)"));
}
static MP_DEFINE_CONST_FUN_OBJ_2(i2s_irq_obj, i2s_irq);

/* I2S.shift(buf=, bits=, shift=): volume, as in MicroPython (shift > 0 louder, < 0 quieter) */
static mp_obj_t i2s_shift(size_t n_args, const mp_obj_t *args, mp_map_t *kw)
{
    enum { ARG_buf, ARG_bits, ARG_shift };
    static const mp_arg_t allowed[] = {
        { MP_QSTR_buf, MP_ARG_KW_ONLY | MP_ARG_REQUIRED | MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
        { MP_QSTR_bits, MP_ARG_KW_ONLY | MP_ARG_REQUIRED | MP_ARG_INT, { .u_int = 16 } },
        { MP_QSTR_shift, MP_ARG_KW_ONLY | MP_ARG_REQUIRED | MP_ARG_INT, { .u_int = 0 } },
    };
    mp_arg_val_t a[MP_ARRAY_SIZE(allowed)];
    mp_arg_parse_all(n_args, args, kw, MP_ARRAY_SIZE(allowed), allowed, a);
    mp_buffer_info_t b;
    mp_get_buffer_raise(a[ARG_buf].u_obj, &b, MP_BUFFER_RW);
    int sh = (int)a[ARG_shift].u_int;
    if (a[ARG_bits].u_int == 16) {
        int16_t *p = b.buf;
        for (size_t i = 0; i < b.len / 2; i++) p[i] = sh >= 0 ? (int16_t)(p[i] << sh) : (int16_t)(p[i] >> -sh);
    } else if (a[ARG_bits].u_int == 32) {
        int32_t *p = b.buf;
        for (size_t i = 0; i < b.len / 4; i++) p[i] = sh >= 0 ? (int32_t)((uint32_t)p[i] << sh) : p[i] >> -sh;
    } else {
        mp_raise_ValueError(MP_ERROR_TEXT("bits: 16 or 32"));
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_KW(i2s_shift_fun_obj, 0, i2s_shift);
static MP_DEFINE_CONST_STATICMETHOD_OBJ(i2s_shift_obj, MP_ROM_PTR(&i2s_shift_fun_obj));

static const mp_rom_map_elem_t i2s_locals_table[] = {
    { MP_ROM_QSTR(MP_QSTR_init), MP_ROM_PTR(&i2s_init_obj) },
    { MP_ROM_QSTR(MP_QSTR_deinit), MP_ROM_PTR(&i2s_deinit_obj) },
    { MP_ROM_QSTR(MP_QSTR_readinto), MP_ROM_PTR(&i2s_readinto_obj) },
    { MP_ROM_QSTR(MP_QSTR_write), MP_ROM_PTR(&i2s_write_obj) },
    { MP_ROM_QSTR(MP_QSTR_irq), MP_ROM_PTR(&i2s_irq_obj) },
    { MP_ROM_QSTR(MP_QSTR_shift), MP_ROM_PTR(&i2s_shift_obj) },
    { MP_ROM_QSTR(MP_QSTR_RX), MP_ROM_INT(I2S_RX) },
    { MP_ROM_QSTR(MP_QSTR_TX), MP_ROM_INT(I2S_TX) },
    { MP_ROM_QSTR(MP_QSTR_MONO), MP_ROM_INT(I2S_MONO) },
    { MP_ROM_QSTR(MP_QSTR_STEREO), MP_ROM_INT(I2S_STEREO) },
};
static MP_DEFINE_CONST_DICT(i2s_locals, i2s_locals_table);

MP_DEFINE_CONST_OBJ_TYPE(dm_i2s_type, MP_QSTR_I2S, MP_TYPE_FLAG_NONE,
    make_new, i2s_make_new, print, i2s_print, locals_dict, &i2s_locals);

/* ══ machine.CAN ═══════════════════════════════════════════════════════════ */
enum { CAN_NORMAL = 0, CAN_LISTEN_ONLY = 1, CAN_LOOPBACK = 2 };

typedef struct {
    mp_obj_base_t base;
    int tx, rx, mode;
    uint32_t bitrate;
    bool open;
} can_obj_t;
const mp_obj_type_t dm_can_type;
static can_obj_t *s_can_open;               /* one CAN controller for apps */

static void can_init_helper(can_obj_t *c, size_t n_args, const mp_obj_t *args, mp_map_t *kw)
{
    enum { ARG_tx, ARG_rx, ARG_bitrate, ARG_mode, ARG_baudrate };
    static const mp_arg_t allowed[] = {
        { MP_QSTR_tx, MP_ARG_KW_ONLY | MP_ARG_REQUIRED | MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
        { MP_QSTR_rx, MP_ARG_KW_ONLY | MP_ARG_REQUIRED | MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
        { MP_QSTR_bitrate, MP_ARG_KW_ONLY | MP_ARG_INT, { .u_int = 500000 } },
        { MP_QSTR_mode, MP_ARG_KW_ONLY | MP_ARG_INT, { .u_int = CAN_NORMAL } },
        { MP_QSTR_baudrate, MP_ARG_KW_ONLY | MP_ARG_INT, { .u_int = 0 } },
    };
    mp_arg_val_t a[MP_ARRAY_SIZE(allowed)];
    mp_arg_parse_all(n_args, args, kw, MP_ARRAY_SIZE(allowed), allowed, a);
    c->tx = dm_pin_gpio(a[ARG_tx].u_obj);
    c->rx = dm_pin_gpio(a[ARG_rx].u_obj);
    c->bitrate = (uint32_t)(a[ARG_baudrate].u_int ? a[ARG_baudrate].u_int : a[ARG_bitrate].u_int);
    c->mode = (int)a[ARG_mode].u_int;
    if (c->mode < CAN_NORMAL || c->mode > CAN_LOOPBACK) mp_raise_ValueError(MP_ERROR_TEXT("mode: CAN.NORMAL, LISTEN_ONLY or LOOPBACK"));
    hw_check(io4()->can_open(c->tx, c->rx, c->bitrate, c->mode));
    if (s_can_open && s_can_open != c) s_can_open->open = false;
    s_can_open = c;
    c->open = true;
}

static mp_obj_t can_make_new(const mp_obj_type_t *type, size_t n_args, size_t n_kw, const mp_obj_t *args)
{
    mp_arg_check_num(n_args, n_kw, 1, MP_OBJ_FUN_ARGS_MAX, true);
    if (mp_obj_get_int(args[0]) != 0) mp_raise_ValueError(MP_ERROR_TEXT("CAN(0, tx=, rx=, bitrate=)"));
    can_obj_t *c = mp_obj_malloc(can_obj_t, type);
    c->open = false;
    mp_map_t kw;
    mp_map_init_fixed_table(&kw, n_kw, args + n_args);
    can_init_helper(c, n_args - 1, args + 1, &kw);
    return MP_OBJ_FROM_PTR(c);
}

static mp_obj_t can_init(size_t n_args, const mp_obj_t *args, mp_map_t *kw)
{
    can_init_helper(MP_OBJ_TO_PTR(args[0]), n_args - 1, args + 1, kw);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_KW(can_init_obj, 1, can_init);

static void can_print(const mp_print_t *print, mp_obj_t self_in, mp_print_kind_t kind)
{
    (void)kind;
    can_obj_t *c = MP_OBJ_TO_PTR(self_in);
    static const char *const modes[] = { "NORMAL", "LISTEN_ONLY", "LOOPBACK" };
    mp_printf(print, "CAN(0, tx=%d, rx=%d, bitrate=%u, mode=CAN.%s)%s", c->tx, c->rx, (unsigned)c->bitrate,
              modes[c->mode], c->open ? "" : " closed");
}

static can_obj_t *can_self(mp_obj_t self)
{
    can_obj_t *c = MP_OBJ_TO_PTR(self);
    if (!c->open) mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("CAN is closed (deinit)"));
    return c;
}

static mp_obj_t can_deinit(mp_obj_t self)
{
    can_obj_t *c = MP_OBJ_TO_PTR(self);
    if (c->open) io4()->can_close();
    c->open = false;
    if (s_can_open == c) s_can_open = NULL;
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(can_deinit_obj, can_deinit);

/* send(id, data, extframe=False, rtr=False, timeout=1000) */
static mp_obj_t can_send(size_t n_args, const mp_obj_t *args, mp_map_t *kw)
{
    enum { ARG_self, ARG_id, ARG_data, ARG_ext, ARG_rtr, ARG_timeout };
    static const mp_arg_t allowed[] = {
        { MP_QSTR_self, MP_ARG_REQUIRED | MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
        { MP_QSTR_id, MP_ARG_REQUIRED | MP_ARG_INT, { .u_int = 0 } },
        { MP_QSTR_data, MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
        { MP_QSTR_extframe, MP_ARG_KW_ONLY | MP_ARG_BOOL, { .u_bool = false } },
        { MP_QSTR_rtr, MP_ARG_KW_ONLY | MP_ARG_BOOL, { .u_bool = false } },
        { MP_QSTR_timeout, MP_ARG_KW_ONLY | MP_ARG_INT, { .u_int = 1000 } },
    };
    mp_arg_val_t a[MP_ARRAY_SIZE(allowed)];
    mp_arg_parse_all(n_args, args, kw, MP_ARRAY_SIZE(allowed), allowed, a);
    can_self(a[ARG_self].u_obj);
    papp_can_msg_t m = { .id = (uint32_t)a[ARG_id].u_int,
                         .flags = (a[ARG_ext].u_bool ? PAPP_CAN_EXT : 0) | (a[ARG_rtr].u_bool ? PAPP_CAN_RTR : 0) };
    mp_obj_t d = a[ARG_data].u_obj;
    if (mp_obj_is_int(d)) {                 /* rtr: the length asked for */
        m.len = (uint8_t)mp_obj_get_int(d);
    } else if (d != mp_const_none) {
        mp_buffer_info_t b;
        mp_get_buffer_raise(d, &b, MP_BUFFER_READ);
        if (b.len > 8) mp_raise_ValueError(MP_ERROR_TEXT("CAN data: max 8 bytes"));
        memcpy(m.data, b.buf, b.len);
        m.len = (uint8_t)b.len;
    }
    if (m.len > 8) mp_raise_ValueError(MP_ERROR_TEXT("CAN data: max 8 bytes"));
    mp_int_t tmo = a[ARG_timeout].u_int;
    int r;
    do {                                    /* longer timeouts in 1 s steps (the launcher caps a wait) */
        r = io4()->can_send(&m, tmo > 1000 ? 1000 : (uint32_t)(tmo < 0 ? 1000 : tmo));
        mp_handle_pending(true);
        if (tmo > 0) tmo -= 1000;
    } while (r == PAPP_E_TIMEOUT && (tmo > 0 || a[ARG_timeout].u_int < 0));
    if (r == PAPP_E_TIMEOUT)
        mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("CAN send timed out: no ACK (another node and the transceiver connected?)"));
    hw_check(r);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_KW(can_send_obj, 2, can_send);

/* recv(timeout=1000) -> (id, extframe, rtr, data) or None; timeout -1 waits for ever */
static mp_obj_t can_recv(size_t n_args, const mp_obj_t *args, mp_map_t *kw)
{
    enum { ARG_self, ARG_timeout };
    static const mp_arg_t allowed[] = {
        { MP_QSTR_self, MP_ARG_REQUIRED | MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
        { MP_QSTR_timeout, MP_ARG_INT, { .u_int = 1000 } },
    };
    mp_arg_val_t a[MP_ARRAY_SIZE(allowed)];
    mp_arg_parse_all(n_args, args, kw, MP_ARRAY_SIZE(allowed), allowed, a);
    can_self(a[ARG_self].u_obj);
    mp_int_t tmo = a[ARG_timeout].u_int;
    papp_can_msg_t m;
    for (;;) {
        uint32_t step = tmo < 0 || tmo > 100 ? 100 : (uint32_t)tmo;
        int r = io4()->can_recv(&m, step);
        hw_check(r);
        if (r == 1) break;
        mp_handle_pending(true);
        if (tmo >= 0) {
            tmo -= step;
            if (tmo <= 0) return mp_const_none;
        }
    }
    mp_obj_t t[4] = { mp_obj_new_int_from_uint(m.id), mp_obj_new_bool(m.flags & PAPP_CAN_EXT),
                      mp_obj_new_bool(m.flags & PAPP_CAN_RTR),
                      mp_obj_new_bytes(m.data, (m.flags & PAPP_CAN_RTR) ? 0 : m.len) };
    return mp_obj_new_tuple(4, t);
}
static MP_DEFINE_CONST_FUN_OBJ_KW(can_recv_obj, 1, can_recv);

static mp_obj_t can_any(mp_obj_t self)
{
    can_self(self);
    int pending = 0;
    io4()->can_info(NULL, NULL, &pending);
    return MP_OBJ_NEW_SMALL_INT(pending);
}
static MP_DEFINE_CONST_FUN_OBJ_1(can_any_obj, can_any);

/* set_filter(id, mask, extframe=False): frames where (frame_id ^ id) & mask == 0; mask 0 = all */
static mp_obj_t can_set_filter(size_t n_args, const mp_obj_t *args)
{
    can_self(args[0]);
    hw_check(io4()->can_filter((uint32_t)mp_obj_get_int(args[1]), (uint32_t)mp_obj_get_int(args[2]),
                               n_args > 3 && mp_obj_is_true(args[3])));
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(can_set_filter_obj, 3, 4, can_set_filter);

static mp_obj_t can_state(mp_obj_t self)
{
    can_self(self);
    int r = io4()->can_info(NULL, NULL, NULL);
    hw_check(r);
    return MP_OBJ_NEW_SMALL_INT(r);
}
static MP_DEFINE_CONST_FUN_OBJ_1(can_state_obj, can_state);

/* info() -> (state, tx_errors, rx_errors, frames_waiting) */
static mp_obj_t can_info(mp_obj_t self)
{
    can_self(self);
    int te = 0, re = 0, pend = 0;
    int r = io4()->can_info(&te, &re, &pend);
    hw_check(r);
    mp_obj_t t[4] = { MP_OBJ_NEW_SMALL_INT(r), MP_OBJ_NEW_SMALL_INT(te), MP_OBJ_NEW_SMALL_INT(re), MP_OBJ_NEW_SMALL_INT(pend) };
    return mp_obj_new_tuple(4, t);
}
static MP_DEFINE_CONST_FUN_OBJ_1(can_info_obj, can_info);

static mp_obj_t can_restart(mp_obj_t self)
{
    can_self(self);
    hw_check(io4()->can_recover());
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(can_restart_obj, can_restart);

static const mp_rom_map_elem_t can_locals_table[] = {
    { MP_ROM_QSTR(MP_QSTR_init), MP_ROM_PTR(&can_init_obj) },
    { MP_ROM_QSTR(MP_QSTR_deinit), MP_ROM_PTR(&can_deinit_obj) },
    { MP_ROM_QSTR(MP_QSTR_send), MP_ROM_PTR(&can_send_obj) },
    { MP_ROM_QSTR(MP_QSTR_recv), MP_ROM_PTR(&can_recv_obj) },
    { MP_ROM_QSTR(MP_QSTR_any), MP_ROM_PTR(&can_any_obj) },
    { MP_ROM_QSTR(MP_QSTR_set_filter), MP_ROM_PTR(&can_set_filter_obj) },
    { MP_ROM_QSTR(MP_QSTR_state), MP_ROM_PTR(&can_state_obj) },
    { MP_ROM_QSTR(MP_QSTR_info), MP_ROM_PTR(&can_info_obj) },
    { MP_ROM_QSTR(MP_QSTR_restart), MP_ROM_PTR(&can_restart_obj) },
    { MP_ROM_QSTR(MP_QSTR_NORMAL), MP_ROM_INT(CAN_NORMAL) },
    { MP_ROM_QSTR(MP_QSTR_LISTEN_ONLY), MP_ROM_INT(CAN_LISTEN_ONLY) },
    { MP_ROM_QSTR(MP_QSTR_LOOPBACK), MP_ROM_INT(CAN_LOOPBACK) },
    { MP_ROM_QSTR(MP_QSTR_ERROR_ACTIVE), MP_ROM_INT(PAPP_IO_CAN_ACTIVE) },
    { MP_ROM_QSTR(MP_QSTR_ERROR_WARNING), MP_ROM_INT(PAPP_IO_CAN_WARNING) },
    { MP_ROM_QSTR(MP_QSTR_ERROR_PASSIVE), MP_ROM_INT(PAPP_IO_CAN_PASSIVE) },
    { MP_ROM_QSTR(MP_QSTR_BUS_OFF), MP_ROM_INT(PAPP_IO_CAN_BUS_OFF) },
};
static MP_DEFINE_CONST_DICT(can_locals, can_locals_table);

MP_DEFINE_CONST_OBJ_TYPE(dm_can_type, MP_QSTR_CAN, MP_TYPE_FLAG_NONE,
    make_new, can_make_new, print, can_print, locals_dict, &can_locals);

/* soft reset: the launcher closes I2S / CAN in all_off(); forget the objects */
void dm_hw4_reset(void)
{
    for (int i = 0; i < 2; i++) {
        mp_obj_t o = MP_STATE_PORT(dm_i2s_obj)[i];
        if (o != MP_OBJ_NULL) ((i2s_obj_t *)MP_OBJ_TO_PTR(o))->h = -1;
        MP_STATE_PORT(dm_i2s_obj)[i] = MP_OBJ_NULL;
    }
    if (s_can_open) s_can_open->open = false;
    s_can_open = NULL;
}
