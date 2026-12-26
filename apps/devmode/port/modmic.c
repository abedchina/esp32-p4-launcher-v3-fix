/*
 * p4.mic for Developer Mode: records the board's microphone to a WAV file on the SD card
 * (16-bit mono PCM), in its own thread. The sound goes to PSRAM first and is written when the
 * recording ends, so a slow card never drops a word.
 *
 *   import p4
 *   p4.mic.record("/sd/q.wav", 5)               # 5 s, waits to the end; returns the seconds recorded
 *   p4.mic.record("q.wav", 10, silence=1.5)     # ends early after 1.5 s of quiet once you spoke
 *   p4.mic.record("q.wav", 5, wait=False)       # starts and returns at once (returns 0)
 *   p4.mic.recording()                          # True until the file is written
 *   p4.mic.wait()                               # until then -> the seconds recorded
 *   p4.mic.stop()                               # ends now: what was heard is still a good WAV
 *   p4.mic.level()                              # loudness 0..100 of the last 0.1 s (while recording)
 *   p4.mic.gain(30)                             # 0..42 dB (start: 30); gain() -> the value
 *
 * record(path, seconds, rate=16000, silence=0, threshold=8, wait=True): seconds 0.5..60,
 * rate 8000..48000 (16000 for speech), silence = seconds of quiet that end it after the first
 * sound louder than threshold (a level 0..100). A path without /sd is in /sd/python.
 * The microphone is the one p4.sound listens with: not both at once.
 */
#include <string.h>
#include "py/runtime.h"
#include "py/mphal.h"
#include "papp/papp.h"
#include "devmode.h"

static papp_thread_t *s_th;
static volatile bool s_run, s_busy;
static volatile int s_state;                    /* thread start: 0 wait, 1 recording, -1 no microphone */
static volatile int s_level, s_gain = 30;
static volatile uint32_t s_frames;              /* recorded so far */
static int16_t *s_buf;
static uint32_t s_rate, s_max, s_quiet_max;     /* frames */
static int s_threshold;
static char s_path[160];

static void put32(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
static void put16(uint8_t *p, uint16_t v) { p[0] = v; p[1] = v >> 8; }

static void wav_header(uint8_t *h, uint32_t rate, uint32_t frames)
{
    uint32_t bytes = frames * 2;
    memcpy(h, "RIFF", 4); put32(h + 4, 36 + bytes); memcpy(h + 8, "WAVEfmt ", 8);
    put32(h + 16, 16); put16(h + 20, 1); put16(h + 22, 1);            /* PCM, mono */
    put32(h + 24, rate); put32(h + 28, rate * 2); put16(h + 32, 2); put16(h + 34, 16);
    memcpy(h + 36, "data", 4); put32(h + 40, bytes);
}

static int recorder(void *arg)
{
    (void)arg;
    if (!papp_mic_open(s_rate, s_gain)) { s_state = -1; s_busy = false; return 0; }
    s_state = 1;
    int gain = s_gain;
    uint32_t hop = s_rate / 10, quiet = 0;      /* 0.1 s blocks for the level */
    bool heard = false;
    while (s_run && s_frames < s_max) {
        if (gain != s_gain) { gain = s_gain; papp_mic_gain(gain); }
        uint32_t want = s_max - s_frames;
        if (want > hop) want = hop;
        int16_t *p = s_buf + s_frames;
        size_t got = 0;
        while (got < want && s_run)
            got += papp_mic_read(p + got, want - got, 100);
        int peak = 0;
        for (size_t i = 0; i < got; i++) {
            int v = p[i] < 0 ? -p[i] : p[i];
            if (v > peak) peak = v;
        }
        s_level = peak * 100 / 32767;
        s_frames += got;
        if (s_quiet_max) {                      /* silence=: end after the quiet that follows a sound */
            if (s_level >= s_threshold) { heard = true; quiet = 0; }
            else if (heard && (quiet += got) >= s_quiet_max) break;
        }
    }
    papp_mic_close();
    s_level = 0;
    const papp_if_fs_t *fs = papp_fs();         /* the header is written in record(): it opened */
    papp_file_t *f = fs ? fs->open(s_path, "r+b") : NULL;
    if (f) {
        uint8_t h[44];
        wav_header(h, s_rate, s_frames);
        fs->write(f, h, sizeof h);
        const uint8_t *d = (const uint8_t *)s_buf;
        size_t left = (size_t)s_frames * 2;
        while (left) {
            size_t n = left > 32768 ? 32768 : left;
            size_t w = fs->write(f, d, n);
            if (!w) break;
            d += w;
            left -= w;
        }
        fs->close(f);
    }
    papp_free(s_buf);                           /* the PSRAM back as soon as the file is written */
    s_buf = NULL;
    s_busy = false;
    return 0;
}

void dm_mic_stop(void)
{
    s_run = false;
    if (s_th) papp_thread_join(s_th, 15000, NULL);  /* it still writes what it heard */
    s_th = NULL;
    s_busy = false;
    if (s_buf) { papp_free(s_buf); s_buf = NULL; }
}

static float seconds(void) { return s_rate ? (float)s_frames / s_rate : 0.0f; }

static void wait_end(void)
{
    while (s_busy) {
        mp_hal_delay_ms(10);
        mp_handle_pending(true);
    }
}

static mp_obj_t mic_record(size_t n_args, const mp_obj_t *pos, mp_map_t *kw)
{
    enum { ARG_path, ARG_seconds, ARG_rate, ARG_silence, ARG_threshold, ARG_wait };
    static const mp_arg_t allowed[] = {
        { MP_QSTR_path, MP_ARG_REQUIRED | MP_ARG_OBJ, { .u_obj = MP_OBJ_NULL } },
        { MP_QSTR_seconds, MP_ARG_REQUIRED | MP_ARG_OBJ, { .u_obj = MP_OBJ_NULL } },
        { MP_QSTR_rate, MP_ARG_INT, { .u_int = 16000 } },
        { MP_QSTR_silence, MP_ARG_OBJ, { .u_obj = MP_OBJ_NULL } },
        { MP_QSTR_threshold, MP_ARG_INT, { .u_int = 8 } },
        { MP_QSTR_wait, MP_ARG_BOOL, { .u_bool = true } },
    };
    mp_arg_val_t a[MP_ARRAY_SIZE(allowed)];
    mp_arg_parse_all(n_args, pos, kw, MP_ARRAY_SIZE(allowed), allowed, a);
    float secs = mp_obj_get_float(a[ARG_seconds].u_obj);
    float sil = a[ARG_silence].u_obj == MP_OBJ_NULL ? 0.0f : mp_obj_get_float(a[ARG_silence].u_obj);
    int rate = a[ARG_rate].u_int, thr = a[ARG_threshold].u_int;
    if (secs < 0.5f || secs > 60.0f) mp_raise_ValueError(MP_ERROR_TEXT("record: 0.5 .. 60 seconds"));
    if (rate < 8000 || rate > 48000) mp_raise_ValueError(MP_ERROR_TEXT("record: rate 8000 .. 48000 (16000 for speech)"));
    if (sil < 0.0f || sil > 10.0f) mp_raise_ValueError(MP_ERROR_TEXT("record: silence 0 .. 10 seconds"));
    if (thr < 1 || thr > 100) mp_raise_ValueError(MP_ERROR_TEXT("record: threshold 1 .. 100"));
    if (dm_sound_active())
        mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("the microphone is busy: p4.sound.stop() first"));

    dm_mic_stop();                              /* one recording at a time */
    dm_path(mp_obj_str_get_str(a[ARG_path].u_obj), s_path, sizeof s_path);
    const papp_if_fs_t *fs = papp_fs();
    papp_file_t *f = fs ? fs->open(s_path, "wb") : NULL;
    if (!f) mp_raise_msg_varg(&mp_type_OSError, MP_ERROR_TEXT("can't write %s (is the folder there?)"), s_path);
    uint8_t h[44];
    wav_header(h, (uint32_t)rate, 0);           /* a valid empty WAV until the end */
    fs->write(f, h, sizeof h);
    fs->close(f);

    s_rate = (uint32_t)rate;
    s_max = (uint32_t)(secs * rate);
    s_quiet_max = (uint32_t)(sil * rate);
    s_threshold = thr;
    s_frames = 0;
    s_buf = papp_alloc((size_t)s_max * 2, PAPP_MEM_LARGE, 0);
    if (!s_buf) mp_raise_msg(&mp_type_MemoryError, MP_ERROR_TEXT("record: not enough memory (fewer seconds / a lower rate)"));

    s_state = 0;
    s_run = true;
    s_busy = true;
    papp_thread_cfg_t tc = { .name = "mic_rec", .stack_size = 6144, .prio = PAPP_PRIO_HIGH, .core = -1 };
    s_th = papp_thread_create(recorder, NULL, &tc);
    if (!s_th) { s_busy = false; dm_mic_stop(); mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("mic: no thread")); }
    while (!s_state) mp_hal_delay_ms(2);
    if (s_state < 0) {
        dm_mic_stop();
        mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("no microphone on this board (or it is busy)"));
    }
    if (!a[ARG_wait].u_bool) return mp_obj_new_float(0.0f);
    wait_end();
    return mp_obj_new_float(seconds());
}
static MP_DEFINE_CONST_FUN_OBJ_KW(mic_record_obj, 2, mic_record);

static mp_obj_t mic_recording(void) { return mp_obj_new_bool(s_busy); }
static MP_DEFINE_CONST_FUN_OBJ_0(mic_recording_obj, mic_recording);

static mp_obj_t mic_wait(void) { wait_end(); return mp_obj_new_float(seconds()); }
static MP_DEFINE_CONST_FUN_OBJ_0(mic_wait_obj, mic_wait);

/* ends the recording now; the file keeps what was heard */
static mp_obj_t mic_stop(void)
{
    s_run = false;
    wait_end();
    return mp_obj_new_float(seconds());
}
static MP_DEFINE_CONST_FUN_OBJ_0(mic_stop_obj, mic_stop);

static mp_obj_t mic_level(void) { return MP_OBJ_NEW_SMALL_INT(s_busy ? s_level : 0); }
static MP_DEFINE_CONST_FUN_OBJ_0(mic_level_obj, mic_level);

static mp_obj_t mic_gain(size_t n_args, const mp_obj_t *args)
{
    if (n_args) {
        int g = mp_obj_get_int(args[0]);
        if (g < 0 || g > 42) mp_raise_ValueError(MP_ERROR_TEXT("gain is 0 .. 42 dB (30 is a good start)"));
        s_gain = g;
    }
    return MP_OBJ_NEW_SMALL_INT(s_gain);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(mic_gain_obj, 0, 1, mic_gain);

static const mp_rom_map_elem_t mic_globals_table[] = {
    { MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_mic) },
    { MP_ROM_QSTR(MP_QSTR_record), MP_ROM_PTR(&mic_record_obj) },
    { MP_ROM_QSTR(MP_QSTR_recording), MP_ROM_PTR(&mic_recording_obj) },
    { MP_ROM_QSTR(MP_QSTR_wait), MP_ROM_PTR(&mic_wait_obj) },
    { MP_ROM_QSTR(MP_QSTR_stop), MP_ROM_PTR(&mic_stop_obj) },
    { MP_ROM_QSTR(MP_QSTR_level), MP_ROM_PTR(&mic_level_obj) },
    { MP_ROM_QSTR(MP_QSTR_gain), MP_ROM_PTR(&mic_gain_obj) },
};
static MP_DEFINE_CONST_DICT(mic_globals, mic_globals_table);
const mp_obj_module_t dm_p4_mic_module = { .base = { &mp_type_module }, .globals = (mp_obj_dict_t *)&mic_globals };
