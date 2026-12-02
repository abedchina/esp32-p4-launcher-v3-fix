/*
 * "p4.sound" for Developer Mode / Sound Python: the board's microphone + a sound model (YAMNet, 521 sounds)
 * from Python. Models: /sd/models_sound/<name>.espdl + .txt + .labels (the Sound AI app downloads them).
 *
 *   import p4
 *   p4.sound.listen()                  # NO CODE: prints what it hears every 2 s (the SOUND button does this)
 *   p4.sound.load()                    # "yamnet": microphone + AI start (listens 2 s, then decides)
 *   p4.sound.load("yamnet", 3)         # ... decide every 3 seconds
 *   p4.sound.new()                     # True ONCE per new decision (use it to wait for the next one)
 *   p4.sound.top()                     # ("Dog", "כלב", 0.81) - the sound heard most, or None
 *   p4.sound.result(5)                 # the 5 strongest: [("Dog", "כלב", 0.81), ("Bark", "נביחה", 0.64), ...]
 *   p4.sound.heard("Baby cry")         # True when the last decision has it (>= conf, 0.3)
 *   p4.sound.heard("כלב", 0.5)         # English or Hebrew name; "Baby cry" also finds "Baby cry, infant cry"
 *   p4.sound.score("Siren")            # 0.0 .. 1.0 in the last decision
 *   p4.sound.alert()                   # an alert sound (baby cry, siren, glass, dog, knock ...) or None
 *   p4.sound.level()                   # microphone level now, 0 .. 100
 *   p4.sound.window(2)  p4.sound.gain(30)  p4.sound.conf(0.3)  p4.sound.labels()  p4.sound.models()
 *   p4.sound.ms()  p4.sound.stop()
 *
 * Threads: the microphone thread makes the log-mel "picture of the sound" (as the Sound AI app), the AI
 * thread runs the model every 0.24 s and collects the results of one window; at the end of the window
 * it publishes one decision: score = (average + highest) / 2. Python only reads the last decision.
 * The model uses AI slot 2, so p4.ai (camera, slots 0/1) can run at the same time (dm_ai_lock).
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <strings.h>
#include "py/runtime.h"
#include "py/mperrno.h"
#include "py/mphal.h"
#include "papp/papp.h"
#include "devmode.h"
#include "../../sound_ai/sound_tab.h"
#include "../../sound_ai/font_he.h"

#define MODELS "/sd/models_sound"
#define SLOT 2
#define MAXCLS 600
#define NF 96
#define NB 64
#define HOP 160
#define WIN 400
#define NFFT 512

typedef struct { char en[48], he[40]; char flag; } label_t;
static label_t *L;
static int nl;
static char s_name[48];
static float enc_min = ENC_MIN, enc_max = ENC_MAX, alert_level = 0.35f;
static volatile float s_conf = 0.3f;
static volatile int s_window = 2, s_gain = 30;

static const papp_if_ai_t *ai;
static volatile bool s_loaded, s_run, s_in_draw;
static papp_thread_t *th_mic, *th_ai;
static float (*melring)[NB];                  /* NF x NB, newest at mel_i - 1 */
static volatile int mel_i, mel_total, s_level;
static float (*patch)[NB];
static volatile int patch_state;              /* 0 free, 1 ready, 2 AI busy */
static uint16_t *img;
static float *raw, *acc_sum, *acc_max;
static uint8_t *acc_hits;
static int acc_n;
static int64_t win_start;
static float *dec[2];                         /* decisions, double buffer */
static volatile int dec_i, dec_alert[2] = { -1, -1 };
static volatile uint32_t dec_seq;
static uint32_t dec_taken;
static volatile int s_ms;
static int64_t s_win_t0;                      /* for the progress bar */

bool dm_sound_active(void) { return s_loaded; }

/* ── front end (same as apps/sound_ai) ──────────────────────────────────── */
static float hann[WIN], cosT[NFFT / 2], sinT[NFFT / 2];
static uint16_t bitrev[NFFT];
static bool fft_ready;

static void fft_init(void)
{
    if (fft_ready) return;
    for (int i = 0; i < WIN; i++) hann[i] = 0.5f - 0.5f * cosf(2.0f * 3.14159265f * i / WIN);
    for (int i = 0; i < NFFT / 2; i++) { cosT[i] = cosf(2.0f * 3.14159265f * i / NFFT); sinT[i] = -sinf(2.0f * 3.14159265f * i / NFFT); }
    for (int i = 0; i < NFFT; i++) {
        int r = 0;
        for (int b = 0; b < 9; b++) if (i & (1 << b)) r |= 1 << (8 - b);
        bitrev[i] = (uint16_t)r;
    }
    fft_ready = true;
}
static void fft(float *re, float *im)
{
    for (int i = 0; i < NFFT; i++) {
        int j = bitrev[i];
        if (j > i) { float t = re[i]; re[i] = re[j]; re[j] = t; t = im[i]; im[i] = im[j]; im[j] = t; }
    }
    for (int len = 2; len <= NFFT; len <<= 1) {
        int half = len >> 1, step = NFFT / len;
        for (int i = 0; i < NFFT; i += len)
            for (int k = 0; k < half; k++) {
                float wr = cosT[k * step], wi = sinT[k * step];
                float *ar = &re[i + k], *aI = &im[i + k], *br = &re[i + k + half], *bi = &im[i + k + half];
                float tr = *br * wr - *bi * wi, ti = *br * wi + *bi * wr;
                *br = *ar - tr; *bi = *aI - ti;
                *ar += tr; *aI += ti;
            }
    }
}

static int mic_thread(void *arg)
{
    (void)arg;
    static int16_t in[HOP];
    static float win[WIN], re[NFFT], im[NFFT], mag[NFFT / 2 + 1];
    int have = 0, since = 0, gain = s_gain;
    float pk = 0;
    memset(win, 0, sizeof win);
    while (s_run) {
        if (gain != s_gain) { gain = s_gain; papp_mic_gain(gain); }
        size_t n = papp_mic_read(in + have, HOP - have, 100);
        if (!n) continue;
        have += (int)n;
        if (have < HOP) continue;
        have = 0;
        memmove(win, win + HOP, (WIN - HOP) * sizeof(float));
        for (int i = 0; i < HOP; i++) {
            float x = in[i] / 32768.0f;
            win[WIN - HOP + i] = x;
            if (fabsf(x) > pk) pk = fabsf(x);
        }
        for (int i = 0; i < NFFT; i++) { re[i] = i < WIN ? win[i] * hann[i] : 0; im[i] = 0; }
        fft(re, im);
        for (int k = 0; k <= NFFT / 2; k++) mag[k] = sqrtf(re[k] * re[k] + im[k] * im[k]);
        float *row = melring[mel_i];
        const float *w = mel_w;
        for (int b = 0; b < NB; b++) {
            float s = 0;
            const float *m = &mag[mel_start[b]];
            for (int j = 0; j < mel_count[b]; j++) s += w[j] * m[j];
            w += mel_count[b];
            row[b] = logf(s + 0.001f);
        }
        mel_i = (mel_i + 1) % NF;
        mel_total++;
        if (++since >= 10) { s_level = (int)(pk * 100); pk = 0; since = 0; }
        if (mel_total >= NF && mel_total % (NF / 4) == 0 && patch_state == 0) {
            for (int f = 0; f < NF; f++) memcpy(patch[f], melring[(mel_i + f) % NF], sizeof patch[f]);
            patch_state = 1;
        }
    }
    return 0;
}

static int ai_thread(void *arg)
{
    (void)arg;
    const float k = 1023.0f / (enc_max - enc_min);
    int t0 = (int)lroundf(-enc_min * k);
    uint16_t edge = enc_px[t0 < 0 ? 0 : t0 > 1023 ? 1023 : t0];
    while (s_run) {
        if (patch_state != 1) { papp_delay_ms(5); continue; }
        patch_state = 2;
        for (int f = 0; f < NF; f++) {
            uint16_t *r = &img[f * (NB + 1)];
            for (int b = 0; b < NB; b++) {
                int t = (int)lroundf((patch[f][b] - enc_min) * k);
                r[b] = enc_px[t < 0 ? 0 : t > 1023 ? 1023 : t];
            }
            r[NB] = edge;
        }
        for (int b = 0; b <= NB; b++) img[NF * (NB + 1) + b] = edge;
        patch_state = 0;
        dm_ai_lock();
        ai->select(SLOT);
        int64_t us = ai->run(img, NB + 1, NF + 1, NB + 1, 1.0f / 128.0f, -1.0f, 0);
        int n = us >= 0 ? ai->read(0, raw, MAXCLS) : 0;
        dm_ai_unlock();
        if (us < 0) continue;
        s_ms = (int)(us / 1000);
        for (int i = 0; i < nl && i < n; i++) {
            float p = 1.0f / (1.0f + expf(-raw[i]));
            acc_sum[i] += p;
            if (p > acc_max[i]) acc_max[i] = p;
            if (p >= alert_level && acc_hits[i] < 255) acc_hits[i]++;
        }
        acc_n++;
        int64_t now = papp_time_us();
        if (now - win_start >= (int64_t)s_window * 1000000) {      /* the window is full: one decision */
            int nx = dec_i ^ 1, best = -1, need = acc_n >= 2 ? 2 : 1;
            float *d = dec[nx];
            for (int i = 0; i < nl; i++) {
                d[i] = 0.5f * (acc_sum[i] / acc_n) + 0.5f * acc_max[i];
                if (L[i].flag == '!' && d[i] >= alert_level && acc_hits[i] >= need && (best < 0 || d[i] > d[best])) best = i;
            }
            dec_alert[nx] = best;
            dec_i = nx;
            dec_seq++;
            memset(acc_sum, 0, sizeof(float) * MAXCLS); memset(acc_max, 0, sizeof(float) * MAXCLS);
            memset(acc_hits, 0, MAXCLS);
            acc_n = 0;
            win_start = now;
            s_win_t0 = now;
        }
    }
    return 0;
}

/* ── load / stop ────────────────────────────────────────────────────────── */
static void trim(char *s)
{
    char *e = s + strlen(s);
    while (e > s && (e[-1] == '\r' || e[-1] == '\n' || e[-1] == ' ')) *--e = 0;
}

static char *read_file(const char *path, size_t *len)
{
    papp_file_t *f = papp_fs()->open(path, "rb");
    if (!f) return NULL;
    long sz = papp_fs()->size(path);
    if (sz <= 0) sz = 64 * 1024;
    char *b = papp_alloc((size_t)sz + 1, PAPP_MEM_ANY, 0);
    if (!b) { papp_fs()->close(f); return NULL; }
    size_t n = papp_fs()->read(f, b, (size_t)sz);
    papp_fs()->close(f);
    b[n] = 0;
    if (len) *len = n;
    return b;
}

void dm_sound_stop(void)
{
    __atomic_store_n(&s_loaded, false, __ATOMIC_SEQ_CST);
    for (int i = 0; i < 200 && __atomic_load_n(&s_in_draw, __ATOMIC_SEQ_CST); i++) papp_delay_ms(5);
    bool was = s_run;
    s_run = false;
    if (th_mic) papp_thread_join(th_mic, 3000, NULL);
    if (th_ai) papp_thread_join(th_ai, 5000, NULL);
    th_mic = th_ai = NULL;
    if (was) papp_mic_close();
    if (ai && ai->hdr.version >= 2) { dm_ai_lock(); ai->select(SLOT); ai->unload(); ai->select(0); dm_ai_unlock(); }
    papp_free(L); L = NULL; nl = 0;
    papp_free(melring); melring = NULL;
    papp_free(patch); patch = NULL;
    papp_free(img); img = NULL;
    papp_free(raw); raw = NULL;
    papp_free(acc_sum); acc_sum = NULL;
    papp_free(acc_max); acc_max = NULL;
    papp_free(acc_hits); acc_hits = NULL;
    papp_free(dec[0]); papp_free(dec[1]); dec[0] = dec[1] = NULL;
    dec_seq = dec_taken = 0;
    s_ms = 0;
}

/* -> NULL on success, else the error text */
static const char *sound_start(const char *name, int window)
{
    ai = papp_ai();
    if (!ai || ai->hdr.version < 2) return "update the launcher (0.34 or newer)";
    dm_sound_stop();
    char base[64], path[128];
    snprintf(base, sizeof base, "%s", name);
    size_t bl = strlen(base);
    if (bl > 6 && !strcasecmp(base + bl - 6, ".espdl")) base[bl - 6] = 0;
    snprintf(path, sizeof path, MODELS "/%s.espdl", base);
    if (papp_fs()->size(path) < 0) return "no such sound model in /sd/models_sound - see p4.sound.models() (download it in the Sound AI app)";
    /* description */
    enc_min = ENC_MIN; enc_max = ENC_MAX; alert_level = 0.35f;
    snprintf(s_name, sizeof s_name, "%s", base);
    char txt[128];
    snprintf(txt, sizeof txt, MODELS "/%s.txt", base);
    char *t = read_file(txt, NULL);
    if (t) {
        for (char *line = strtok(t, "\n"); line; line = strtok(NULL, "\n")) {
            trim(line);
            char *v = strchr(line, '=');
            if (!v) continue;
            *v++ = 0;
            if (!strcmp(line, "min")) enc_min = strtof(v, NULL);
            else if (!strcmp(line, "max")) enc_max = strtof(v, NULL);
            else if (!strcmp(line, "alert")) alert_level = strtof(v, NULL);
            else if (!strcmp(line, "name")) snprintf(s_name, sizeof s_name, "%s", v);
        }
        papp_free(t);
    }
    /* labels */
    L = papp_alloc(sizeof(label_t) * MAXCLS, PAPP_MEM_ANY, 0);
    if (!L) return "not enough memory";
    memset(L, 0, sizeof(label_t) * MAXCLS);
    snprintf(txt, sizeof txt, MODELS "/%s.labels", base);
    t = read_file(txt, NULL);
    if (!t) { dm_sound_stop(); return "the model's .labels file is missing (download the model again)"; }
    char *p = t;
    if ((unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB) p += 3;
    while (*p && nl < MAXCLS) {
        char *e = strchr(p, '\n');
        if (e) *e = 0;
        trim(p);
        label_t *l = &L[nl++];
        char *a = strchr(p, '|'), *b = a ? strchr(a + 1, '|') : NULL;
        if (a) *a++ = 0;
        if (b) *b++ = 0;
        snprintf(l->en, sizeof l->en, "%s", p);
        snprintf(l->he, sizeof l->he, "%s", a ? a : "");
        l->flag = b ? b[0] : 0;
        if (!e) break;
        p = e + 1;
    }
    papp_free(t);
    /* buffers */
    melring = papp_alloc(sizeof(float) * NF * NB, PAPP_MEM_ANY, 0);
    patch = papp_alloc(sizeof(float) * NF * NB, PAPP_MEM_ANY, 0);
    img = papp_alloc(2 * (NF + 1) * (NB + 1), PAPP_MEM_ANY, 4);
    raw = papp_alloc(sizeof(float) * MAXCLS, PAPP_MEM_ANY, 0);
    acc_sum = papp_alloc(sizeof(float) * MAXCLS, PAPP_MEM_ANY, 0);
    acc_max = papp_alloc(sizeof(float) * MAXCLS, PAPP_MEM_ANY, 0);
    acc_hits = papp_alloc(MAXCLS, PAPP_MEM_ANY, 0);
    dec[0] = papp_alloc(sizeof(float) * MAXCLS, PAPP_MEM_ANY, 0);
    dec[1] = papp_alloc(sizeof(float) * MAXCLS, PAPP_MEM_ANY, 0);
    if (!melring || !patch || !img || !raw || !acc_sum || !acc_max || !acc_hits || !dec[0] || !dec[1]) {
        dm_sound_stop();
        return "not enough memory";
    }
    for (int f = 0; f < NF; f++) for (int b = 0; b < NB; b++) melring[f][b] = -6.9f;
    memset(acc_sum, 0, sizeof(float) * MAXCLS); memset(acc_max, 0, sizeof(float) * MAXCLS);
    memset(acc_hits, 0, MAXCLS);
    memset(dec[0], 0, sizeof(float) * MAXCLS); memset(dec[1], 0, sizeof(float) * MAXCLS);
    dec_alert[0] = dec_alert[1] = -1;
    acc_n = 0; mel_i = 0; mel_total = 0; patch_state = 0; s_level = 0;
    /* model in slot 2 */
    dm_ai_lock();
    ai->select(SLOT);
    papp_ai_shape_t is;
    int ok = ai->load(path) >= 0 && ai->input(&is) >= 0 && is.ndim == 4 && is.dims[1] == NF + 1 && is.dims[2] == NB + 1;
    if (!ok) ai->unload();
    ai->select(0);
    dm_ai_unlock();
    if (!ok) { dm_sound_stop(); return "this is not a sound model (input must be 97 x 65)"; }
    if (!papp_mic_open(16000, s_gain)) {
        dm_sound_stop();
        return "no microphone (launcher 0.34 or newer; another app may use it)";
    }
    fft_init();
    if (window > 0) s_window = window;
    win_start = s_win_t0 = papp_time_us() + 960000;          /* the first 0.96 s fill the sound picture */
    s_run = true;
    papp_thread_cfg_t tm = { .name = "mic", .stack_size = 8192, .prio = PAPP_PRIO_HIGH, .core = 0 };
    th_mic = papp_thread_create(mic_thread, NULL, &tm);
    papp_thread_cfg_t ta = { .name = "sound", .stack_size = 12288, .prio = PAPP_PRIO_LOW, .core = 1 };
    th_ai = papp_thread_create(ai_thread, NULL, &ta);
    if (!th_ai) { ta.flags |= PAPP_THREAD_STACK_PSRAM; th_ai = papp_thread_create(ai_thread, NULL, &ta); }
    if (!th_mic || !th_ai) { dm_sound_stop(); return "could not start the sound threads"; }
    s_loaded = true;
    return NULL;
}

/* Sound Python starts listening by itself (no error if there is no model yet) */
void dm_sound_autostart(void)
{
    if (s_loaded) return;
    const char *e = sound_start("yamnet", 0);
    if (e) {
        char b[200];
        int n = snprintf(b, sizeof b, "p4.sound: %s\r\n", e);
        dm_console_write(b, n > 0 ? (size_t)n : 0);
    }
}

/* ── Python ─────────────────────────────────────────────────────────────── */
static void need(void)
{
    if (!s_loaded) mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("start the microphone first: p4.sound.load()"));
}

static mp_obj_t tup(int i, float p)
{
    mp_obj_t t[3] = { mp_obj_new_str(L[i].en, strlen(L[i].en)), mp_obj_new_str(L[i].he, strlen(L[i].he)), mp_obj_new_float(p) };
    return mp_obj_new_tuple(3, t);
}

/* "Baby cry" -> 20 ("Baby cry, infant cry"); English (any comma part) or Hebrew, no case */
static int find_label(mp_obj_t o)
{
    const char *s = mp_obj_str_get_str(o);
    while (*s == ' ') s++;
    size_t sl = strlen(s);
    for (int i = 0; i < nl; i++) if (!strcasecmp(s, L[i].en) || (L[i].he[0] && !strcmp(s, L[i].he))) return i;
    for (int i = 0; i < nl; i++) {
        const char *p = L[i].en;
        while (*p) {
            const char *c = strchr(p, ',');
            size_t l = c ? (size_t)(c - p) : strlen(p);
            if (l == sl && !strncasecmp(p, s, sl)) return i;
            if (!c) break;
            p = c + 1;
            while (*p == ' ') p++;
        }
    }
    mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("no sound '%s' - see p4.sound.labels()"), s);
}

static mp_obj_t snd_load(size_t n_args, const mp_obj_t *args)
{
    const char *name = n_args > 0 ? mp_obj_str_get_str(args[0]) : "yamnet";
    int window = n_args > 1 ? mp_obj_get_int(args[1]) : 0;
    if (n_args > 1 && (window < 1 || window > 10)) mp_raise_ValueError(MP_ERROR_TEXT("window is 1 .. 10 seconds"));
    const char *e = sound_start(name, window);
    if (e) mp_raise_msg_varg(&mp_type_OSError, MP_ERROR_TEXT("%s"), e);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(snd_load_obj, 0, 2, snd_load);

static mp_obj_t snd_stop(void) { dm_sound_stop(); return mp_const_none; }
static MP_DEFINE_CONST_FUN_OBJ_0(snd_stop_obj, snd_stop);

static mp_obj_t snd_new(void)
{
    need();
    if (dec_taken == dec_seq) return mp_const_false;
    dec_taken = dec_seq;
    return mp_const_true;
}
static MP_DEFINE_CONST_FUN_OBJ_0(snd_new_obj, snd_new);

/* the strongest sounds of the last decision (room descriptions and "-" labels left out) */
static int strongest(const float *d, int *idx, int k)
{
    int n = 0;
    for (int i = 0; i < nl; i++) {
        if (L[i].flag == '-') continue;
        if (n < k) idx[n++] = i;
        else if (d[i] > d[idx[k - 1]]) idx[k - 1] = i;
        else continue;
        for (int j = n - 1; j > 0 && d[idx[j]] > d[idx[j - 1]]; j--) { int t = idx[j]; idx[j] = idx[j - 1]; idx[j - 1] = t; }
    }
    return n;
}

static mp_obj_t snd_top(void)
{
    need();
    if (!dec_seq) return mp_const_none;
    const float *d = dec[dec_i];
    int i;
    if (strongest(d, &i, 1) < 1 || d[i] < 0.1f) return mp_const_none;
    return tup(i, d[i]);
}
static MP_DEFINE_CONST_FUN_OBJ_0(snd_top_obj, snd_top);

static mp_obj_t snd_result(size_t n_args, const mp_obj_t *args)
{
    need();
    int k = n_args ? mp_obj_get_int(args[0]) : 5;
    if (k < 1) k = 1;
    if (k > 20) k = 20;
    mp_obj_t list = mp_obj_new_list(0, NULL);
    if (!dec_seq) return list;
    const float *d = dec[dec_i];
    int idx[20];
    int n = strongest(d, idx, k);
    for (int i = 0; i < n; i++) mp_obj_list_append(list, tup(idx[i], d[idx[i]]));
    return list;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(snd_result_obj, 0, 1, snd_result);

static mp_obj_t snd_score(mp_obj_t name)
{
    need();
    int i = find_label(name);
    return mp_obj_new_float(dec_seq ? dec[dec_i][i] : 0.0f);
}
static MP_DEFINE_CONST_FUN_OBJ_1(snd_score_obj, snd_score);

static mp_obj_t snd_heard(size_t n_args, const mp_obj_t *args)
{
    need();
    int i = find_label(args[0]);
    float c = n_args > 1 ? (float)mp_obj_get_float(args[1]) : s_conf;
    return mp_obj_new_bool(dec_seq && dec[dec_i][i] >= c);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(snd_heard_obj, 1, 2, snd_heard);

static mp_obj_t snd_alert(void)
{
    need();
    int i0 = dec_i, a = dec_alert[i0];
    if (!dec_seq || a < 0) return mp_const_none;
    return tup(a, dec[i0][a]);
}
static MP_DEFINE_CONST_FUN_OBJ_0(snd_alert_obj, snd_alert);

static mp_obj_t snd_level(void) { need(); return MP_OBJ_NEW_SMALL_INT(s_level > 100 ? 100 : s_level); }
static MP_DEFINE_CONST_FUN_OBJ_0(snd_level_obj, snd_level);

static mp_obj_t snd_ms(void) { return MP_OBJ_NEW_SMALL_INT(s_ms); }
static MP_DEFINE_CONST_FUN_OBJ_0(snd_ms_obj, snd_ms);

static mp_obj_t snd_window(size_t n_args, const mp_obj_t *args)
{
    if (!n_args) return MP_OBJ_NEW_SMALL_INT(s_window);
    int w = mp_obj_get_int(args[0]);
    if (w < 1 || w > 10) mp_raise_ValueError(MP_ERROR_TEXT("window is 1 .. 10 seconds"));
    s_window = w;
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(snd_window_obj, 0, 1, snd_window);

static mp_obj_t snd_gain(size_t n_args, const mp_obj_t *args)
{
    if (!n_args) return MP_OBJ_NEW_SMALL_INT(s_gain);
    int g = mp_obj_get_int(args[0]);
    if (g < 0 || g > 42) mp_raise_ValueError(MP_ERROR_TEXT("gain is 0 .. 42 dB (30 is a good start)"));
    s_gain = g;
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(snd_gain_obj, 0, 1, snd_gain);

static mp_obj_t snd_conf(size_t n_args, const mp_obj_t *args)
{
    if (!n_args) return mp_obj_new_float(s_conf);
    mp_float_t c = mp_obj_get_float(args[0]);
    if (c <= 0 || c >= 1) mp_raise_ValueError(MP_ERROR_TEXT("conf is between 0 and 1, e.g. 0.3"));
    s_conf = (float)c;
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(snd_conf_obj, 0, 1, snd_conf);

static mp_obj_t snd_labels(void)
{
    need();
    mp_obj_t list = mp_obj_new_list(0, NULL);
    for (int i = 0; i < nl; i++) {
        mp_obj_t t[2] = { mp_obj_new_str(L[i].en, strlen(L[i].en)), mp_obj_new_str(L[i].he, strlen(L[i].he)) };
        mp_obj_list_append(list, mp_obj_new_tuple(2, t));
    }
    return list;
}
static MP_DEFINE_CONST_FUN_OBJ_0(snd_labels_obj, snd_labels);

static mp_obj_t snd_models(void)
{
    mp_obj_t list = mp_obj_new_list(0, NULL);
    const papp_if_fs_t *fs = papp_fs();
    if (fs->hdr.version < 2) return list;
    papp_dir_t *d = fs->dir_open(MODELS);
    if (!d) return list;
    papp_dirent_t e;
    while (fs->dir_read(d, &e) == 1) {
        size_t el = strlen(e.name);
        if (e.is_dir || el < 7 || strcasecmp(e.name + el - 6, ".espdl")) continue;
        mp_obj_list_append(list, mp_obj_new_str(e.name, el - 6));
    }
    fs->dir_close(d);
    return list;
}
static MP_DEFINE_CONST_FUN_OBJ_0(snd_models_obj, snd_models);

/* listen(window=2): no code needed - prints every decision (English / Hebrew) until STOP / Ctrl+C.
   The SOUND button on the Developer Mode screen types "import p4; p4.sound.listen()" by itself. */
static void print_one(int i, float p, bool first)
{
    if (L[i].he[0]) mp_printf(&mp_plat_print, first ? "%s / %s  %d%%" : "%s / %s %d%%", L[i].en, L[i].he, (int)(p * 100 + 0.5f));
    else mp_printf(&mp_plat_print, first ? "%s  %d%%" : "%s %d%%", L[i].en, (int)(p * 100 + 0.5f));
}

static mp_obj_t snd_listen(size_t n_args, const mp_obj_t *args)
{
    int window = n_args ? mp_obj_get_int(args[0]) : 0;
    if (n_args && (window < 1 || window > 10)) mp_raise_ValueError(MP_ERROR_TEXT("window is 1 .. 10 seconds"));
    if (!s_loaded) {
        const char *e = sound_start("yamnet", window);
        if (e) mp_raise_msg_varg(&mp_type_OSError, MP_ERROR_TEXT("%s"), e);
    } else if (window) s_window = window;
    mp_printf(&mp_plat_print, "Listening - a decision every %d s. STOP (or Ctrl+C) ends.\n", s_window);
    mp_printf(&mp_plat_print, "מקשיב - החלטה כל %d שניות. STOP עוצר.\n", s_window);
    uint32_t seen = dec_seq;
    bool was_quiet = false;
    int64_t t0 = papp_time_us();
    for (;;) {
        mp_hal_delay_ms(40);                                  /* STOP / Ctrl+C stop here */
        if (!s_loaded) mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("the microphone stopped"));
        if (dec_seq == seen) continue;
        seen = dec_seq;
        int i0 = dec_i, a = dec_alert[i0];
        const float *d = dec[i0];
        int idx[3], n = strongest(d, idx, 3);
        int sec = (int)((papp_time_us() - t0) / 1000000);
        if (a < 0 && (n == 0 || d[idx[0]] < 0.15f)) {
            if (!was_quiet) mp_printf(&mp_plat_print, "[%3ds] ... quiet / שקט\n", sec);
            was_quiet = true;
            continue;
        }
        was_quiet = false;
        mp_printf(&mp_plat_print, "[%3ds] ", sec);
        if (a >= 0) { mp_printf(&mp_plat_print, "!!! ALERT / התראה: "); print_one(a, d[a], true); }
        else print_one(idx[0], d[idx[0]], true);
        for (int k = 0; k < n; k++) {
            if (idx[k] == (a >= 0 ? a : idx[0]) || d[idx[k]] < 0.1f) continue;
            mp_printf(&mp_plat_print, "   | ");
            print_one(idx[k], d[idx[k]], false);
        }
        mp_printf(&mp_plat_print, "\n");
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(snd_listen_obj, 0, 1, snd_listen);

static const mp_rom_map_elem_t snd_globals_table[] = {
    { MP_ROM_QSTR(MP_QSTR_listen), MP_ROM_PTR(&snd_listen_obj) },
    { MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_sound) },
    { MP_ROM_QSTR(MP_QSTR_load), MP_ROM_PTR(&snd_load_obj) },
    { MP_ROM_QSTR(MP_QSTR_stop), MP_ROM_PTR(&snd_stop_obj) },
    { MP_ROM_QSTR(MP_QSTR_new), MP_ROM_PTR(&snd_new_obj) },
    { MP_ROM_QSTR(MP_QSTR_top), MP_ROM_PTR(&snd_top_obj) },
    { MP_ROM_QSTR(MP_QSTR_result), MP_ROM_PTR(&snd_result_obj) },
    { MP_ROM_QSTR(MP_QSTR_heard), MP_ROM_PTR(&snd_heard_obj) },
    { MP_ROM_QSTR(MP_QSTR_score), MP_ROM_PTR(&snd_score_obj) },
    { MP_ROM_QSTR(MP_QSTR_alert), MP_ROM_PTR(&snd_alert_obj) },
    { MP_ROM_QSTR(MP_QSTR_level), MP_ROM_PTR(&snd_level_obj) },
    { MP_ROM_QSTR(MP_QSTR_ms), MP_ROM_PTR(&snd_ms_obj) },
    { MP_ROM_QSTR(MP_QSTR_window), MP_ROM_PTR(&snd_window_obj) },
    { MP_ROM_QSTR(MP_QSTR_gain), MP_ROM_PTR(&snd_gain_obj) },
    { MP_ROM_QSTR(MP_QSTR_conf), MP_ROM_PTR(&snd_conf_obj) },
    { MP_ROM_QSTR(MP_QSTR_labels), MP_ROM_PTR(&snd_labels_obj) },
    { MP_ROM_QSTR(MP_QSTR_models), MP_ROM_PTR(&snd_models_obj) },
};
static MP_DEFINE_CONST_DICT(snd_globals, snd_globals_table);
const mp_obj_module_t dm_p4_sound_module = { .base = { &mp_type_module }, .globals = (mp_obj_dict_t *)&snd_globals };

/* ── screen: sound picture + decision, Hebrew and English (640 x 480 left part) ── */
#define SW 640
#define SH 480
static uint16_t *g_px;
static int g_stride;

static inline uint16_t blend(uint16_t d, uint16_t s, int a)
{
    uint32_t dd = (d | ((uint32_t)d << 16)) & 0x07E0F81F, ss = (s | ((uint32_t)s << 16)) & 0x07E0F81F;
    uint32_t r = ((((ss - dd) * a) >> 5) + dd) & 0x07E0F81F;
    return (uint16_t)(r | (r >> 16));
}
static void box(int x, int y, int w, int h, uint16_t c)
{
    int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y, x1 = x + w > SW ? SW : x + w, y1 = y + h > SH ? SH : y + h;
    for (int j = y0; j < y1; j++) { uint16_t *r = &g_px[j * g_stride]; for (int i = x0; i < x1; i++) r[i] = c; }
}
static const glyph_t *glyph(const font_t *f, uint32_t cp)
{
    for (int i = 0; i < f->n; i++) if (f->g[i].cp == cp) return &f->g[i];
    return NULL;
}
static uint32_t utf8_next(const char **ps)
{
    const uint8_t *s = (const uint8_t *)*ps;
    uint32_t c = *s++;
    if (c >= 0xF0)      { c = (c & 7) << 18 | (s[0] & 63) << 12 | (s[1] & 63) << 6 | (s[2] & 63); s += 3; }
    else if (c >= 0xE0) { c = (c & 15) << 12 | (s[0] & 63) << 6 | (s[1] & 63); s += 2; }
    else if (c >= 0xC0) { c = (c & 31) << 6 | (s[0] & 63); s += 1; }
    *ps = (const char *)s;
    return c;
}
static void draw_glyph(const font_t *f, const glyph_t *g, int x, int y, uint16_t c)
{
    const uint8_t *b = f->bits + g->off;
    for (int j = 0; j < g->h; j++) {
        int yy = y + g->y + j;
        if ((unsigned)yy >= SH) continue;
        for (int i = 0; i < g->w; i++) {
            int a = b[j * g->w + i], xx = x + g->x + i;
            if (!a || (unsigned)xx >= SW) continue;
            uint16_t *p = &g_px[yy * g_stride + xx];
            *p = a >= 250 ? c : blend(*p, c, (a * 33) >> 8);
        }
    }
}
static int kind(uint32_t cp)
{
    if (cp >= 0x5D0 && cp <= 0x5EA) return 1;
    if ((cp >= '0' && cp <= '9') || (cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z')) return 2;
    return 0;
}
#define MAXCP 80
static int hw(const font_t *f, const char *s)
{
    int w = 0;
    while (*s) { const glyph_t *g = glyph(f, utf8_next(&s)); if (g) w += g->adv; }
    return w;
}
/* right edge at xr; Hebrew right to left, Latin/digit runs keep their order */
static void htext(const font_t *f, int xr, int y, const char *s, uint16_t c)
{
    uint32_t cp[MAXCP];
    int k[MAXCP], n = 0, heb = 0;
    while (*s && n < MAXCP) { cp[n] = utf8_next(&s); k[n] = kind(cp[n]); heb |= k[n] == 1; n++; }
    if (!heb) {
        int x = xr;
        for (int i = 0; i < n; i++) { const glyph_t *g = glyph(f, cp[i]); if (g) x -= g->adv; }
        for (int i = 0; i < n; i++) { const glyph_t *g = glyph(f, cp[i]); if (g) { draw_glyph(f, g, x, y, c); x += g->adv; } }
        return;
    }
    for (int i = 1; i < n; i++) if (!k[i] && k[i - 1] == 2 && (cp[i] == '%' || cp[i] == '.')) k[i] = 2;
    for (int i = 0; i < n; i++) {
        if (k[i]) continue;
        int a = 0, b = 0;
        for (int j = i - 1; j >= 0; j--) if (k[j]) { a = k[j]; break; }
        for (int j = i + 1; j < n; j++) if (kind(cp[j])) { b = kind(cp[j]); break; }
        k[i] = (a == 2 && b == 2) ? 2 : 1;
    }
    int x = xr;
    for (int i = 0; i < n;) {
        if (k[i] == 1) {
            const glyph_t *g = glyph(f, cp[i] == '(' ? ')' : cp[i] == ')' ? '(' : cp[i]);
            if (g) { x -= g->adv; draw_glyph(f, g, x, y, c); }
            i++;
        } else {
            int j = i, w = 0;
            while (j < n && k[j] == 2) { const glyph_t *g = glyph(f, cp[j]); if (g) w += g->adv; j++; }
            int lx = x - w;
            for (int m = i; m < j; m++) { const glyph_t *g = glyph(f, cp[m]); if (g) { draw_glyph(f, g, lx, y, c); lx += g->adv; } }
            x -= w; i = j;
        }
    }
}
static void ltext(const font_t *f, int x, int y, const char *s, uint16_t c) { htext(f, x + hw(f, s), y, s, c); }
static void cut(const font_t *f, char *s, int max_w)
{
    while (hw(f, s) > max_w && strlen(s) > 3) {
        size_t l = strlen(s);
        do l--; while (l > 0 && ((unsigned char)s[l] & 0xC0) == 0x80);
        s[l] = 0;
    }
}

static uint16_t heat[256];
static bool heat_ready;

#define INK   PAPP_RGB565(226, 232, 240)
#define MUTED PAPP_RGB565(130, 145, 170)
#define CARD  PAPP_RGB565(22, 32, 52)
#define TEAL  PAPP_RGB565(20, 184, 166)

static void draw_sound(int64_t now)
{
    if (!heat_ready) {
        static const int P[5][3] = { {8, 12, 40}, {70, 20, 120}, {190, 40, 110}, {250, 130, 30}, {255, 240, 120} };
        for (int i = 0; i < 256; i++) {
            float t = i / 255.0f * 4;
            int a = (int)t; if (a > 3) a = 3;
            float u = t - a;
            heat[i] = PAPP_RGB565((int)(P[a][0] + (P[a + 1][0] - P[a][0]) * u), (int)(P[a][1] + (P[a + 1][1] - P[a][1]) * u),
                                  (int)(P[a][2] + (P[a + 1][2] - P[a][2]) * u));
        }
        heat_ready = true;
    }
    box(0, 0, SW, SH, PAPP_RGB565(11, 18, 32));
    char b[64];
    /* top line: title, window progress, mic level */
    htext(&font_mid, SW - 12, 6, "p4.sound  זיהוי קולות", INK);
    snprintf(b, sizeof b, "%s  %d s  AI %d ms", s_name, s_window, s_ms);
    ltext(&font_small, 12, 12, b, MUTED);
    float prog = (float)(now - s_win_t0) / (s_window * 1e6f);
    prog = prog < 0 ? 0 : prog > 1 ? 1 : prog;
    box(12, 40, SW - 24, 4, PAPP_RGB565(45, 60, 88));
    box(12, 40, (int)((SW - 24) * prog), 4, TEAL);
    /* the sound picture: 96 frames x 6 px, 64 bands x 3 px */
    int newest = mel_i;
    for (int f = 0; f < NF; f++) {
        const float *row = melring[(newest + f) % NF];
        for (int bnd = 0; bnd < NB; bnd++) {
            float v = (row[bnd] + 7.0f) / 11.0f;
            box(32 + f * 6, 52 + (NB - 1 - bnd) * 3, 6, 3, heat[v < 0 ? 0 : v > 1 ? 255 : (int)(v * 255)]);
        }
    }
    int lv = s_level > 100 ? 100 : s_level;                       /* level bar left of the picture */
    box(12, 52, 12, 192, PAPP_RGB565(45, 60, 88));
    box(12, 52 + 192 - lv * 192 / 100, 12, lv * 192 / 100, lv > 85 ? PAPP_RGB565(239, 68, 68) : PAPP_RGB565(34, 197, 94));
    /* decision */
    int i0 = dec_i, alert = dec_alert[i0];
    const float *d = dec[i0];
    int idx[4], n = dec_seq ? strongest(d, idx, 4) : 0;
    bool hot = alert >= 0;
    box(12, 252, SW - 24, 104, hot ? ((now / 300000) % 2 ? PAPP_RGB565(150, 20, 30) : PAPP_RGB565(110, 15, 25)) : CARD);
    int top = hot ? alert : n ? idx[0] : -1;
    if (top >= 0 && d[top] >= 0.15f) {
        snprintf(b, sizeof b, "%s", L[top].he[0] ? L[top].he : L[top].en);
        cut(&font_big, b, SW - 150);
        htext(&font_big, SW - 26, 262, b, INK);
        snprintf(b, sizeof b, "%s", L[top].en);
        cut(&font_mid, b, SW - 200);
        ltext(&font_mid, 26, 320, b, hot ? PAPP_RGB565(255, 220, 220) : MUTED);
        snprintf(b, sizeof b, "%d%%", (int)(d[top] * 100 + 0.5f));
        ltext(&font_big, 26, 262, b, INK);
        if (hot) htext(&font_small, SW - 26, 330, "!התראה  ALERT", PAPP_RGB565(255, 210, 210));
    } else {
        htext(&font_mid, SW - 26, 290, dec_seq ? "שקט / לא בטוח  quiet" : "...מקשיב  listening", MUTED);
    }
    /* the next three */
    int y = 364;
    for (int r = 0, k = 0; r < n && k < 3; r++) {
        int i = idx[r];
        if (i == top) continue;
        k++;
        box(12, y, SW - 24, 34, CARD);
        int pw = (int)(d[i] * (SW - 24));
        if (pw > 0) box(12, y, pw, 34, L[i].flag == '!' ? PAPP_RGB565(90, 30, 40) : PAPP_RGB565(20, 70, 76));
        snprintf(b, sizeof b, "%s", L[i].he[0] ? L[i].he : L[i].en);
        cut(&font_mid, b, 260);
        htext(&font_mid, SW - 24, y + 2, b, INK);
        snprintf(b, sizeof b, "%d%%  %s", (int)(d[i] * 100 + 0.5f), L[i].en);
        cut(&font_small, b, 300);
        ltext(&font_small, 22, y + 8, b, PAPP_RGB565(200, 210, 225));
        y += 38;
    }
}

/* called by the screen thread when no camera model runs: 1 = drew */
int dm_sound_draw(uint16_t *px, int stride)
{
    __atomic_store_n(&s_in_draw, true, __ATOMIC_SEQ_CST);
    int r = 0;
    if (__atomic_load_n(&s_loaded, __ATOMIC_SEQ_CST)) { g_px = px; g_stride = stride; draw_sound(papp_time_us()); r = 1; }
    __atomic_store_n(&s_in_draw, false, __ATOMIC_SEQ_CST);
    return r;
}

/* camera + sound together: one line over the camera picture */
void dm_sound_overlay(uint16_t *px, int stride)
{
    __atomic_store_n(&s_in_draw, true, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&s_loaded, __ATOMIC_SEQ_CST) && dec_seq) {
        g_px = px; g_stride = stride;
        int i0 = dec_i, a = dec_alert[i0], i;
        const float *d = dec[i0];
        if (a < 0 && (strongest(d, &i, 1) < 1 || d[i] < 0.15f)) i = -1;
        if (a >= 0) i = a;
        if (i >= 0) {
            char b[96];
            snprintf(b, sizeof b, "%s  %s %d%%", L[i].he[0] ? L[i].he : "", L[i].en, (int)(d[i] * 100 + 0.5f));
            cut(&font_mid, b, SW - 40);
            int w = hw(&font_mid, b) + 24;
            box(SW - w - 8, 48, w, 36, a >= 0 ? PAPP_RGB565(160, 20, 30) : PAPP_RGB565(15, 60, 70));
            htext(&font_mid, SW - 20, 52, b, INK);
        }
    }
    __atomic_store_n(&s_in_draw, false, __ATOMIC_SEQ_CST);
}
