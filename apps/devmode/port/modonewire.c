/*
 * "_onewire" for Developer Mode: the low level that lib/onewire.py (and ds18x20.py) use.
 * The launcher times each slot (launcher 0.35+); same functions as MicroPython's _onewire.
 */
#include "py/runtime.h"
#include "papp/papp.h"
#include "devmode.h"

int dm_pin_gpio(mp_obj_t o);
const papp_if_io_t *dm_io2(void);
void dm_check(int r, int gpio);

static int ow(int r, int gpio) { dm_check(r, gpio); return r; }

static mp_obj_t onewire_reset(mp_obj_t pin)
{
    int g = dm_pin_gpio(pin);
    return mp_obj_new_bool(ow(dm_io2()->ow_reset(g), g));
}
static MP_DEFINE_CONST_FUN_OBJ_1(onewire_reset_obj, onewire_reset);

static mp_obj_t onewire_readbit(mp_obj_t pin)
{
    int g = dm_pin_gpio(pin);
    return MP_OBJ_NEW_SMALL_INT(ow(dm_io2()->ow_bit(g, 1), g));
}
static MP_DEFINE_CONST_FUN_OBJ_1(onewire_readbit_obj, onewire_readbit);

static mp_obj_t onewire_readbyte(mp_obj_t pin)
{
    int g = dm_pin_gpio(pin);
    return MP_OBJ_NEW_SMALL_INT(ow(dm_io2()->ow_byte(g, 0xFF), g));
}
static MP_DEFINE_CONST_FUN_OBJ_1(onewire_readbyte_obj, onewire_readbyte);

static mp_obj_t onewire_writebit(mp_obj_t pin, mp_obj_t v)
{
    int g = dm_pin_gpio(pin);
    ow(dm_io2()->ow_bit(g, mp_obj_is_true(v)), g);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(onewire_writebit_obj, onewire_writebit);

static mp_obj_t onewire_writebyte(mp_obj_t pin, mp_obj_t v)
{
    int g = dm_pin_gpio(pin);
    ow(dm_io2()->ow_byte(g, mp_obj_get_int(v) & 0xFF), g);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(onewire_writebyte_obj, onewire_writebyte);

/* Dallas/Maxim CRC-8 (x^8 + x^5 + x^4 + 1): 0 over data + its CRC byte = good */
static mp_obj_t onewire_crc8(mp_obj_t data)
{
    mp_buffer_info_t b;
    mp_get_buffer_raise(data, &b, MP_BUFFER_READ);
    uint8_t crc = 0;
    const uint8_t *p = b.buf;
    for (size_t i = 0; i < b.len; i++) {
        uint8_t byte = p[i];
        for (int j = 0; j < 8; j++) {
            uint8_t mix = (crc ^ byte) & 1;
            crc >>= 1;
            if (mix) crc ^= 0x8C;
            byte >>= 1;
        }
    }
    return MP_OBJ_NEW_SMALL_INT(crc);
}
static MP_DEFINE_CONST_FUN_OBJ_1(onewire_crc8_obj, onewire_crc8);

static const mp_rom_map_elem_t onewire_globals_table[] = {
    { MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR__onewire) },
    { MP_ROM_QSTR(MP_QSTR_reset), MP_ROM_PTR(&onewire_reset_obj) },
    { MP_ROM_QSTR(MP_QSTR_readbit), MP_ROM_PTR(&onewire_readbit_obj) },
    { MP_ROM_QSTR(MP_QSTR_readbyte), MP_ROM_PTR(&onewire_readbyte_obj) },
    { MP_ROM_QSTR(MP_QSTR_writebit), MP_ROM_PTR(&onewire_writebit_obj) },
    { MP_ROM_QSTR(MP_QSTR_writebyte), MP_ROM_PTR(&onewire_writebyte_obj) },
    { MP_ROM_QSTR(MP_QSTR_crc8), MP_ROM_PTR(&onewire_crc8_obj) },
};
static MP_DEFINE_CONST_DICT(onewire_globals, onewire_globals_table);

const mp_obj_module_t dm_module_onewire = {
    .base = { &mp_type_module },
    .globals = (mp_obj_dict_t *)&onewire_globals,
};
MP_REGISTER_MODULE(MP_QSTR__onewire, dm_module_onewire);
