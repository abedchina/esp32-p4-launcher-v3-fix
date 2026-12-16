/*
 * p4.gamepad for Developer Mode: a USB gamepad / joystick on the board's USB host port.
 * The launcher already reads every USB gamepad (standard layout, Xbox names); this hands
 * its state to Python. The friendly class is lib/gamepad.py; this is the raw part:
 *
 *   import p4
 *   p4.gamepad.connected()        # True / False (player 0; up to 4 pads: connected(1) ...)
 *   p4.gamepad.name()             # "Xbox 360 Controller" ...
 *   p4.gamepad.read()             # None, or (buttons, lx, ly, rx, ry, lt, rt)
 *                                 #   buttons: bits, see BTN_*; sticks -32768..32767 (+y = down);
 *                                 #   triggers 0..65535 (0 on pads with digital triggers)
 *   p4.gamepad.BTN_A ...          # the bit of each button
 */
#include <string.h>
#include "py/runtime.h"
#include "papp/papp.h"

static int player_of(size_t n_args, const mp_obj_t *args)
{
    int p = n_args ? mp_obj_get_int(args[0]) : 0;
    if (p < 0 || p >= PAPP_MAX_PLAYERS) mp_raise_ValueError(MP_ERROR_TEXT("player is 0..3"));
    return p;
}

static bool get(int p, papp_gamepad_t *g)
{
    memset(g, 0, sizeof *g);
    return papp_input_gamepad(p, g) && g->connected;
}

static mp_obj_t pad_connected(size_t n_args, const mp_obj_t *args)
{
    papp_gamepad_t g;
    return mp_obj_new_bool(get(player_of(n_args, args), &g));
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(pad_connected_obj, 0, 1, pad_connected);

static mp_obj_t pad_name(size_t n_args, const mp_obj_t *args)
{
    papp_gamepad_t g;
    if (!get(player_of(n_args, args), &g)) return mp_const_none;
    g.name[sizeof g.name - 1] = 0;
    return mp_obj_new_str(g.name, strlen(g.name));
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(pad_name_obj, 0, 1, pad_name);

static mp_obj_t pad_read(size_t n_args, const mp_obj_t *args)
{
    papp_gamepad_t g;
    if (!get(player_of(n_args, args), &g)) return mp_const_none;
    mp_obj_t t[7] = {
        mp_obj_new_int_from_uint(g.buttons),
        MP_OBJ_NEW_SMALL_INT(g.lx), MP_OBJ_NEW_SMALL_INT(g.ly),
        MP_OBJ_NEW_SMALL_INT(g.rx), MP_OBJ_NEW_SMALL_INT(g.ry),
        MP_OBJ_NEW_SMALL_INT(g.lt), MP_OBJ_NEW_SMALL_INT(g.rt),
    };
    return mp_obj_new_tuple(7, t);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(pad_read_obj, 0, 1, pad_read);

static const mp_rom_map_elem_t pad_globals_table[] = {
    { MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_gamepad) },
    { MP_ROM_QSTR(MP_QSTR_connected), MP_ROM_PTR(&pad_connected_obj) },
    { MP_ROM_QSTR(MP_QSTR_name), MP_ROM_PTR(&pad_name_obj) },
    { MP_ROM_QSTR(MP_QSTR_read), MP_ROM_PTR(&pad_read_obj) },
    { MP_ROM_QSTR(MP_QSTR_BTN_A), MP_ROM_INT(PAPP_BTN_A) },
    { MP_ROM_QSTR(MP_QSTR_BTN_B), MP_ROM_INT(PAPP_BTN_B) },
    { MP_ROM_QSTR(MP_QSTR_BTN_X), MP_ROM_INT(PAPP_BTN_X) },
    { MP_ROM_QSTR(MP_QSTR_BTN_Y), MP_ROM_INT(PAPP_BTN_Y) },
    { MP_ROM_QSTR(MP_QSTR_BTN_L1), MP_ROM_INT(PAPP_BTN_L1) },
    { MP_ROM_QSTR(MP_QSTR_BTN_R1), MP_ROM_INT(PAPP_BTN_R1) },
    { MP_ROM_QSTR(MP_QSTR_BTN_L2), MP_ROM_INT(PAPP_BTN_L2) },
    { MP_ROM_QSTR(MP_QSTR_BTN_R2), MP_ROM_INT(PAPP_BTN_R2) },
    { MP_ROM_QSTR(MP_QSTR_BTN_SELECT), MP_ROM_INT(PAPP_BTN_SELECT) },
    { MP_ROM_QSTR(MP_QSTR_BTN_START), MP_ROM_INT(PAPP_BTN_START) },
    { MP_ROM_QSTR(MP_QSTR_BTN_L3), MP_ROM_INT(PAPP_BTN_L3) },
    { MP_ROM_QSTR(MP_QSTR_BTN_R3), MP_ROM_INT(PAPP_BTN_R3) },
    { MP_ROM_QSTR(MP_QSTR_BTN_HOME), MP_ROM_INT(PAPP_BTN_HOME) },
    { MP_ROM_QSTR(MP_QSTR_BTN_UP), MP_ROM_INT(PAPP_BTN_UP) },
    { MP_ROM_QSTR(MP_QSTR_BTN_DOWN), MP_ROM_INT(PAPP_BTN_DOWN) },
    { MP_ROM_QSTR(MP_QSTR_BTN_LEFT), MP_ROM_INT(PAPP_BTN_LEFT) },
    { MP_ROM_QSTR(MP_QSTR_BTN_RIGHT), MP_ROM_INT(PAPP_BTN_RIGHT) },
};
static MP_DEFINE_CONST_DICT(pad_globals, pad_globals_table);
const mp_obj_module_t dm_p4_gamepad_module = { .base = { &mp_type_module }, .globals = (mp_obj_dict_t *)&pad_globals };
