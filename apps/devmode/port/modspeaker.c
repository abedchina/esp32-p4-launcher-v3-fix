/*
 * p4.speaker for Developer Mode: WAV files from the SD card and simple tones on the board's speaker.
 * It plays in its own thread, so the program goes on while it talks (the launcher mixes it with
 * the siren of p4.zone).
 *
 *   import p4
 *   p4.speaker.play("/sd/sounds/coffee.wav")   # starts at once, returns the length in seconds
 *   p4.speaker.play("hi.wav", wait=True)        # a path without /sd is in /sd/python; waits to the end
 *   p4.speaker.playing()                        # True while a file or a tone plays
 *   p4.speaker.wait()                           # until it ends (Stop in Thonny still works)
 *   p4.speaker.stop()
 *   p4.speaker.volume(70)                       # 0..100 (start: 100); volume() -> the value
 *   p4.speaker.tone(880, 200)                   # Hz, ms - in the background too (wait=True to wait)
 *   p4.speaker.beep()                           # a short beep
 *
 * WAV: PCM 8 / 16 / 24 / 32 bit, mono or stereo, any rate 4000..192000. MP3 / M4A from a phone:
 * convert to WAV first (the course's SD tool does it).
 */
#include <math.h>
#include <string.h>
#include "py/runtime.h"
#include "py/mphal.h"
#include "papp/papp.h"
#include "devmode.h"

typedef struct {
    char path[160];
    long data_off, data_len;
    uint32_t rate;
    int channels, bits;
    int freq, ms;                       /* a tone when path[0] == 0 */
} job_t;

static job_t s_job;
static papp_thread_t *s_th;
static volatile bool s_run, s_busy;
static volatile int s_vol = 100;
static papp_audio_stream_t *volatile s_st;

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t le16(const uint8_t *p) { return p[0] | p[1] << 8; }

/* drain what is queued, then close (or clear at once on stop) */
static void finish(papp_audio_stream_t *st)
{
    papp_audio_stats_t ss;
    while (s_run) {
        papp_audio_stats(st, &ss);
        if (!ss.queued_frames) break;
        papp_delay_ms(10);
    }
    if (!s_run) papp_audio_clear(st);
    s_st = NULL;
    papp_audio_close(st);
}

static papp_audio_stream_t *open_stream(uint32_t rate, int ch, int fmt)
{
    papp_audio_cfg_t cfg = { .rate = rate, .channels = (uint8_t)ch, .format = (uint8_t)fmt, .latency_ms = 120 };
    papp_audio_stream_t *st = papp_audio_open(&cfg);
    if (st) { papp_audio_set_gain(st, s_vol); s_st = st; }
    return st;
}

/* write all frames (write() returns fewer on its timeout); false = stopped */
static bool put(papp_audio_stream_t *st, const uint8_t *buf, size_t frames, size_t fb)
{
    while (frames && s_run) {
        size_t w = papp_audio_write(st, buf, frames, 50);
        buf += w * fb;
        frames -= w;
    }
    return s_run;
}

static void play_wav(void)
{
    const papp_if_fs_t *fs = papp_fs();
    papp_file_t *f = fs ? fs->open(s_job.path, "rb") : NULL;
    if (!f) return;
    int ch = s_job.channels, bits = s_job.bits, in_b = bits / 8;
    int fmt = bits == 8 ? PAPP_AUDIO_U8 : PAPP_AUDIO_S16, out_b = bits == 8 ? 1 : 2;
    papp_audio_stream_t *st = open_stream(s_job.rate, ch, fmt);
    if (!st) { fs->close(f); return; }
    fs->seek(f, s_job.data_off, 0);
    static uint8_t buf[4800];                          /* a multiple of 1, 2, 3, 4 bytes x 1 or 2 ch */
    long left = s_job.data_len;
    size_t fin = (size_t)(in_b * ch);
    while (left > 0 && s_run) {
        size_t want = sizeof buf / fin * fin;
        if ((long)want > left) want = (size_t)left / fin * fin;
        if (!want) break;
        size_t n = fs->read(f, buf, want) / fin * fin;
        if (!n) break;
        left -= (long)n;
        size_t frames = n / fin;
        if (in_b > 2) {                                /* 24 / 32 bit -> 16 bit: keep the top 2 bytes */
            for (size_t i = 0; i < frames * ch; i++)
                memcpy(buf + i * 2, buf + i * in_b + in_b - 2, 2);
        }
        if (!put(st, buf, frames, (size_t)(out_b * ch))) break;
    }
    fs->close(f);
    finish(st);
}

static void play_tone(void)
{
    uint32_t rate = 16000;
    papp_audio_stream_t *st = open_stream(rate, 1, PAPP_AUDIO_S16);
    if (!st) return;
    static int16_t buf[320];
    long total = (long)rate * s_job.ms / 1000, fade = rate / 200, done = 0;   /* 5 ms fades: no click */
    float ph = 0, dp = 6.2831853f * s_job.freq / rate;
    while (done < total && s_run) {
        int n = 0;
        for (; n < 320 && done < total; n++, done++) {
            float a = 1.0f;
            if (done < fade) a = (float)done / fade;
            else if (total - done < fade) a = (float)(total - done) / fade;
            buf[n] = (int16_t)(sinf(ph) * 16000 * a);
            ph += dp;
            if (ph > 6.2831853f) ph -= 6.2831853f;
        }
        if (!put(st, (const uint8_t *)buf, (size_t)n, 2)) break;
    }
    finish(st);
}

static int player(void *arg)
{
    (void)arg;
    if (s_job.path[0]) play_wav(); else play_tone();
    s_busy = false;
    return 0;
}

void dm_speaker_stop(void)
{
    s_run = false;
    if (s_th) papp_thread_join(s_th, 2000, NULL);
    s_th = NULL;
    s_busy = false;
}

static void start(void)
{
    dm_speaker_stop();
    s_run = true;
    s_busy = true;
    papp_thread_cfg_t tc = { .name = "speaker", .stack_size = 6144, .prio = PAPP_PRIO_NORMAL, .core = -1 };
    s_th = papp_thread_create(player, NULL, &tc);
    if (!s_th) { s_busy = false; mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("speaker: no thread")); }
}

static void need_speaker(void)
{
    if (!papp_audio_output_rate()) mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("this board has no speaker"));
}

static void wait_end(void)
{
    while (s_busy) {
        mp_hal_delay_ms(10);
        mp_handle_pending(true);
    }
}

/* read the WAV header in the caller's thread, so a bad file raises in Python */
static void parse_wav(const char *path, job_t *j)
{
    const papp_if_fs_t *fs = papp_fs();
    papp_file_t *f = fs ? fs->open(path, "rb") : NULL;
    if (!f) mp_raise_msg_varg(&mp_type_OSError, MP_ERROR_TEXT("no such file: %s"), path);
    uint8_t h[40];
    bool ok = fs->read(f, h, 12) == 12 && !memcmp(h, "RIFF", 4) && !memcmp(h + 8, "WAVE", 4);
    long pos = 12;
    int afmt = 0;
    j->data_len = -1;
    while (ok) {
        if (fs->read(f, h, 8) != 8) { ok = false; break; }
        uint32_t sz = le32(h + 4);
        pos += 8;
        if (!memcmp(h, "fmt ", 4)) {
            size_t n = sz < sizeof h ? sz : sizeof h;
            if (sz < 16 || fs->read(f, h, n) != n) { ok = false; break; }
            afmt = le16(h);
            j->channels = le16(h + 2);
            j->rate = le32(h + 4);
            j->bits = le16(h + 14);
            if (afmt == 0xFFFE && n >= 26) afmt = le16(h + 24);       /* WAVE_FORMAT_EXTENSIBLE */
        } else if (!memcmp(h, "data", 4)) {
            j->data_off = pos;
            j->data_len = sz;
            long fsz = fs->size(path);
            if (fsz > 0 && j->data_off + j->data_len > fsz) j->data_len = fsz - j->data_off;
            break;
        }
        pos += sz + (sz & 1);
        if (fs->seek(f, pos, 0) != 0) { ok = false; break; }
    }
    fs->close(f);
    if (!ok || j->data_len < 0)
        mp_raise_ValueError(MP_ERROR_TEXT("not a WAV file (MP3 / M4A: convert it to WAV first)"));
    if (afmt != 1)
        mp_raise_ValueError(MP_ERROR_TEXT("WAV must be PCM (not compressed / float): save it as 16-bit PCM"));
    if (j->channels < 1 || j->channels > 2 || (j->bits != 8 && j->bits != 16 && j->bits != 24 && j->bits != 32))
        mp_raise_ValueError(MP_ERROR_TEXT("WAV: 1 or 2 channels, 8 / 16 / 24 / 32 bit"));
    if (j->rate < 4000 || j->rate > 192000)
        mp_raise_ValueError(MP_ERROR_TEXT("WAV: rate 4000..192000"));
}

static mp_obj_t spk_play(size_t n_args, const mp_obj_t *pos, mp_map_t *kw)
{
    enum { ARG_path, ARG_wait };
    static const mp_arg_t allowed[] = {
        { MP_QSTR_path, MP_ARG_REQUIRED | MP_ARG_OBJ, { .u_obj = MP_OBJ_NULL } },
        { MP_QSTR_wait, MP_ARG_BOOL, { .u_bool = false } },
    };
    mp_arg_val_t a[MP_ARRAY_SIZE(allowed)];
    mp_arg_parse_all(n_args, pos, kw, MP_ARRAY_SIZE(allowed), allowed, a);
    need_speaker();
    job_t j;
    memset(&j, 0, sizeof j);
    dm_path(mp_obj_str_get_str(a[ARG_path].u_obj), j.path, sizeof j.path);
    parse_wav(j.path, &j);
    dm_speaker_stop();
    s_job = j;
    start();
    float secs = (float)j.data_len / (j.rate * j.channels * (j.bits / 8));
    if (a[ARG_wait].u_bool) wait_end();
    return mp_obj_new_float(secs);
}
static MP_DEFINE_CONST_FUN_OBJ_KW(spk_play_obj, 1, spk_play);

static mp_obj_t spk_tone(size_t n_args, const mp_obj_t *pos, mp_map_t *kw)
{
    enum { ARG_freq, ARG_ms, ARG_wait };
    static const mp_arg_t allowed[] = {
        { MP_QSTR_freq, MP_ARG_REQUIRED | MP_ARG_INT, { .u_int = 880 } },
        { MP_QSTR_ms, MP_ARG_INT, { .u_int = 200 } },
        { MP_QSTR_wait, MP_ARG_BOOL, { .u_bool = false } },
    };
    mp_arg_val_t a[MP_ARRAY_SIZE(allowed)];
    mp_arg_parse_all(n_args, pos, kw, MP_ARRAY_SIZE(allowed), allowed, a);
    need_speaker();
    int f = a[ARG_freq].u_int, ms = a[ARG_ms].u_int;
    if (f < 20 || f > 7900) mp_raise_ValueError(MP_ERROR_TEXT("tone: 20..7900 Hz"));
    if (ms < 1 || ms > 60000) mp_raise_ValueError(MP_ERROR_TEXT("tone: 1..60000 ms"));
    dm_speaker_stop();
    memset(&s_job, 0, sizeof s_job);
    s_job.freq = f;
    s_job.ms = ms;
    start();
    if (a[ARG_wait].u_bool) wait_end();
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_KW(spk_tone_obj, 1, spk_tone);

static mp_obj_t spk_beep(void)
{
    need_speaker();
    dm_speaker_stop();
    memset(&s_job, 0, sizeof s_job);
    s_job.freq = 1000;
    s_job.ms = 120;
    start();
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(spk_beep_obj, spk_beep);

static mp_obj_t spk_playing(void) { return mp_obj_new_bool(s_busy); }
static MP_DEFINE_CONST_FUN_OBJ_0(spk_playing_obj, spk_playing);

static mp_obj_t spk_wait(void) { wait_end(); return mp_const_none; }
static MP_DEFINE_CONST_FUN_OBJ_0(spk_wait_obj, spk_wait);

static mp_obj_t spk_stop(void) { dm_speaker_stop(); return mp_const_none; }
static MP_DEFINE_CONST_FUN_OBJ_0(spk_stop_obj, spk_stop);

static mp_obj_t spk_volume(size_t n_args, const mp_obj_t *args)
{
    if (n_args) {
        int v = mp_obj_get_int(args[0]);
        s_vol = v < 0 ? 0 : v > 100 ? 100 : v;
        papp_audio_stream_t *st = s_st;
        if (st) papp_audio_set_gain(st, s_vol);
    }
    return MP_OBJ_NEW_SMALL_INT(s_vol);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(spk_volume_obj, 0, 1, spk_volume);

static const mp_rom_map_elem_t spk_globals_table[] = {
    { MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_speaker) },
    { MP_ROM_QSTR(MP_QSTR_play), MP_ROM_PTR(&spk_play_obj) },
    { MP_ROM_QSTR(MP_QSTR_tone), MP_ROM_PTR(&spk_tone_obj) },
    { MP_ROM_QSTR(MP_QSTR_beep), MP_ROM_PTR(&spk_beep_obj) },
    { MP_ROM_QSTR(MP_QSTR_playing), MP_ROM_PTR(&spk_playing_obj) },
    { MP_ROM_QSTR(MP_QSTR_wait), MP_ROM_PTR(&spk_wait_obj) },
    { MP_ROM_QSTR(MP_QSTR_stop), MP_ROM_PTR(&spk_stop_obj) },
    { MP_ROM_QSTR(MP_QSTR_volume), MP_ROM_PTR(&spk_volume_obj) },
};
static MP_DEFINE_CONST_DICT(spk_globals, spk_globals_table);
const mp_obj_module_t dm_p4_speaker_module = { .base = { &mp_type_module }, .globals = (mp_obj_dict_t *)&spk_globals };
