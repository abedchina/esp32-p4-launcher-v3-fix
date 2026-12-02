/*
 * Sound AI - by Abed Mihilia (launcher 0.34+: microphone + AI service).
 * The board listens with its microphone and a sound model (YAMNet, 521 sounds) says what it hears:
 * baby crying, dog, siren, glass breaking, knocking, speech, music ... in Hebrew and English.
 *
 * Models live in /sd/models_sound (separate from the picture models in /sd/models) and come from
 * the "sound" folder of the AI-Models repository on GitHub ("Download sound models").
 * A sound model = <name>.espdl + <name>.txt + <name>.labels
 *   <name>.txt     name=..., task=yamnet, min=-6.92, max=5.5 (log-mel range of the encoding), alert=0.35
 *   <name>.labels  one line per class:  English|Hebrew|flag    (flag ! = alert sound, - = never shown)
 *
 * How the sound gets into the AI service (it only takes pictures):
 *   mic 16 kHz -> every 10 ms a 25 ms window (Hann) -> FFT 512 -> 64 mel bands -> log
 *   -> 96 frames (0.96 s) = a 64 x 96 "picture of the sound", a new one every 0.24 s.
 *   Each log-mel value becomes one pixel: R + G + B (all 8 bit) = 0..765 is the value (660 levels),
 *   and the model's first layer adds the three colours back. See C:/ecm/ai/yamnet/yam_torch.py.
 *
 * /sd/config/sound_ai.txt (written the first time):  alert_pin=28  -> the pin is high while an alert
 * sound is heard (LED, buzzer, relay on the trainer board), gain=30 (mic dB), alert=0.35.
 * X (top right) exits, < (top left) goes back to the menu, - / + = microphone sensitivity.
 */
#include "papp/papp.h"
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sound_tab.h"

PAPP_MANIFEST(.id = "abed.soundai", .name = "Sound AI", .version = PAPP_APP_VERSION, .main_stack = 32768);

#define W 800
#define H 480
#define MODELS "/sd/models_sound"
#define CONFIG "/sd/config/sound_ai.txt"
#define MAXCLS 600
#define NF 96                       /* frames per patch (0.96 s) */
#define NB 64                       /* mel bands */
#define HOP 160                     /* 10 ms at 16 kHz */
#define WIN 400                     /* 25 ms */
#define NFFT 512

static uint16_t *px;
static int stride;

/* ══ drawing ═════════════════════════════════════════════════════════════ */
static inline uint16_t rgb(int r, int g, int b) { return PAPP_RGB565(r, g, b); }
static inline uint16_t blend(uint16_t d, uint16_t s, int a)   /* a = 0..32 */
{
    uint32_t dd = (d | ((uint32_t)d << 16)) & 0x07E0F81F, ss = (s | ((uint32_t)s << 16)) & 0x07E0F81F;
    uint32_t r = ((((ss - dd) * a) >> 5) + dd) & 0x07E0F81F;
    return (uint16_t)(r | (r >> 16));
}
static void rect(int x, int y, int w, int h, uint16_t c)
{
    int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y, x1 = x + w > W ? W : x + w, y1 = y + h > H ? H : y + h;
    for (int j = y0; j < y1; j++) {
        uint16_t *r = &px[j * stride];
        for (int i = x0; i < x1; i++) r[i] = c;
    }
}
static void rrect(int x, int y, int w, int h, int rad, uint16_t c)   /* rounded */
{
    for (int j = 0; j < h; j++) {
        int in = 0;
        int dy = j < rad ? rad - j : j >= h - rad ? j - (h - rad - 1) : 0;
        if (dy) in = rad - (int)sqrtf((float)(rad * rad - dy * dy));
        rect(x + in, y + j, w - 2 * in, 1, c);
    }
}

#include "font_he.h"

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
        if ((unsigned)yy >= H) continue;
        for (int i = 0; i < g->w; i++) {
            int a = b[j * g->w + i];
            int xx = x + g->x + i;
            if (!a || (unsigned)xx >= W) continue;
            uint16_t *p = &px[yy * stride + xx];
            *p = a >= 250 ? c : blend(*p, c, (a * 33) >> 8);
        }
    }
}
/* 1 = Hebrew (right to left), 2 = Latin letter / digit, 0 = neutral */
static int cls(uint32_t cp)
{
    if ((cp >= 0x5D0 && cp <= 0x5EA) || cp == 0x5F3) return 1;
    if ((cp >= '0' && cp <= '9') || (cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z')) return 2;
    return 0;
}
#define MAXCP 96
static int u8decode(const char *s, uint32_t *cp)
{
    int n = 0;
    while (*s && n < MAXCP) cp[n++] = utf8_next(&s);
    return n;
}
static int htext_w(const font_t *f, const char *s)
{
    uint32_t cp[MAXCP];
    int n = u8decode(s, cp), w = 0;
    for (int i = 0; i < n; i++) { const glyph_t *g = glyph(f, cp[i]); if (g) w += g->adv; }
    return w;
}
/* draws s with its RIGHT edge at xr; a line with Hebrew goes right to left, runs of Latin/digits keep
   their order. A line without Hebrew is plain left to right. */
static void htext(const font_t *f, int xr, int y, const char *s, uint16_t c)
{
    uint32_t cp[MAXCP];
    int k[MAXCP];
    int n = u8decode(s, cp), heb = 0;
    for (int i = 0; i < n; i++) { k[i] = cls(cp[i]); heb |= k[i] == 1; }
    if (!heb) {                                    /* English only */
        int x = xr - htext_w(f, s);
        for (int i = 0; i < n; i++) { const glyph_t *g = glyph(f, cp[i]); if (g) { draw_glyph(f, g, x, y, c); x += g->adv; } }
        return;
    }
    for (int i = 1; i < n; i++)
        if (!k[i] && k[i - 1] == 2 && (cp[i] == '%' || cp[i] == '.')) k[i] = 2;
    for (int i = 0; i < n; i++) {
        if (k[i]) continue;
        int a = 0, b = 0;
        for (int j = i - 1; j >= 0; j--) if (k[j]) { a = k[j]; break; }
        for (int j = i + 1; j < n; j++) if (cls(cp[j])) { b = cls(cp[j]); break; }
        k[i] = (a == 2 && b == 2) ? 2 : 1;
    }
    int x = xr;
    for (int i = 0; i < n;) {
        if (k[i] == 1) {
            uint32_t ch = cp[i] == '(' ? ')' : cp[i] == ')' ? '(' : cp[i];
            const glyph_t *g = glyph(f, ch);
            if (g) { x -= g->adv; draw_glyph(f, g, x, y, c); }
            i++;
        } else {
            int j = i, w = 0;
            while (j < n && k[j] == 2) { const glyph_t *g = glyph(f, cp[j]); if (g) w += g->adv; j++; }
            int lx = x - w;
            for (int m = i; m < j; m++) { const glyph_t *g = glyph(f, cp[m]); if (g) { draw_glyph(f, g, lx, y, c); lx += g->adv; } }
            x -= w;
            i = j;
        }
    }
}
static void htext_left(const font_t *f, int x, int y, const char *s, uint16_t c) { htext(f, x + htext_w(f, s), y, s, c); }
static void htext_center(const font_t *f, int cx, int y, const char *s, uint16_t c) { htext(f, cx + htext_w(f, s) / 2, y, s, c); }
/* shorten to fit max_w (keeps the start) */
static void fit(const font_t *f, char *s, int max_w)
{
    while (htext_w(f, s) > max_w && strlen(s) > 3) {
        size_t l = strlen(s);
        do l--; while (l > 0 && ((unsigned char)s[l] & 0xC0) == 0x80);
        s[l] = 0;
    }
}

#define C_BG     rgb(11, 18, 32)
#define C_CARD   rgb(22, 32, 52)
#define C_LINE   rgb(45, 60, 88)
#define C_INK    rgb(226, 232, 240)
#define C_MUTED  rgb(130, 145, 170)
#define C_TEAL   rgb(20, 184, 166)
#define C_GOOD   rgb(34, 197, 94)
#define C_WARN   rgb(245, 158, 11)
#define C_BAD    rgb(239, 68, 68)

static void btn_x(void)
{
    rrect(W - 54, 8, 46, 46, 10, C_CARD);
    for (int k = 0; k < 22; k++) { rect(W - 43 + k, 20 + k, 3, 3, C_INK); rect(W - 43 + k, 41 - k, 3, 3, C_INK); }
}
static void btn_back(void)
{
    rrect(8, 8, 46, 46, 10, C_CARD);
    for (int k = 0; k < 12; k++) { rect(24 + k, 31 - k, 3, 3, C_INK); rect(24 + k, 31 + k, 3, 3, C_INK); }
}
static void message(const char *a, const char *b)
{
    rect(0, 0, W, H, C_BG);
    htext_center(&font_big, W / 2, 170, a, C_INK);
    if (b) htext_center(&font_mid, W / 2, 260, b, C_MUTED);
    btn_x();
}

/* ══ model ═══════════════════════════════════════════════════════════════ */
typedef struct { char en[48], he[40]; char flag; } label_t;
static label_t *labels;
static int nlabels;
static char model_file[128], model_name[48], model_base[48];
static float enc_min = ENC_MIN, enc_max = ENC_MAX, alert_level = 0.35f;
static int alert_pin = -1, mic_gain = 30, window_s = 2;

static void trim(char *s)
{
    char *e = s + strlen(s);
    while (e > s && (e[-1] == '\r' || e[-1] == '\n' || e[-1] == ' ')) *--e = 0;
}

static void read_kv(const char *path, void (*fn)(const char *k, const char *v))
{
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[200];
    while (fgets(line, sizeof line, f)) {
        trim(line);
        char *s = line;
        if ((unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBB) s += 3;   /* UTF-8 BOM */
        if (!*s || *s == '#') continue;
        char *v = strchr(s, '=');
        if (!v) continue;
        *v++ = 0;
        fn(s, v);
    }
    fclose(f);
}
static void kv_model(const char *k, const char *v)
{
    if (!strcmp(k, "name")) snprintf(model_name, sizeof model_name, "%s", v);
    else if (!strcmp(k, "min")) enc_min = strtof(v, NULL);
    else if (!strcmp(k, "max")) enc_max = strtof(v, NULL);
    else if (!strcmp(k, "alert")) alert_level = strtof(v, NULL);
}
static void kv_config(const char *k, const char *v)
{
    if (!strcmp(k, "alert_pin")) alert_pin = (int)strtol(v, NULL, 10);
    else if (!strcmp(k, "gain")) mic_gain = (int)strtol(v, NULL, 10);
    else if (!strcmp(k, "window")) window_s = (int)strtol(v, NULL, 10);
    else if (!strcmp(k, "alert")) alert_level = strtof(v, NULL);
}

static const char CONFIG_EXAMPLE[] =
    "# Sound AI settings\n"
    "# alert_pin = a header pin that goes high while an alert sound is heard (28-35, 49-52; -1 = none)\n"
    "alert_pin=-1\n"
    "# microphone sensitivity in dB (0-42)\n"
    "gain=30\n"
    "# listen this many seconds, then decide (1, 2, 3 or 5; tap the big card to change)\n"
    "window=2\n"
    "# how sure the model must be before an alert (0.1 - 0.9)\n"
    "# alert=0.35\n";

static bool load_model_desc(const char *path)
{
    snprintf(model_file, sizeof model_file, "%s", path);
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    size_t l = strlen(base);
    if (l < 7 || strcasecmp(base + l - 6, ".espdl")) return false;
    snprintf(model_base, sizeof model_base, "%.*s", (int)(l - 6), base);
    snprintf(model_name, sizeof model_name, "%s", model_base);
    enc_min = ENC_MIN; enc_max = ENC_MAX; alert_level = 0.35f;
    char p[160];
    snprintf(p, sizeof p, "%.*s.txt", (int)(strlen(path) - 6), path);
    read_kv(p, kv_model);
    /* the user's settings win over the model's */
    FILE *f = fopen(CONFIG, "r");
    if (!f) { papp_fs()->mkdir("/sd/config"); f = fopen(CONFIG, "w"); if (f) fputs(CONFIG_EXAMPLE, f); }
    if (f) fclose(f);
    read_kv(CONFIG, kv_config);
    /* labels */
    if (!labels) labels = calloc(MAXCLS, sizeof(label_t));
    nlabels = 0;
    snprintf(p, sizeof p, "%.*s.labels", (int)(strlen(path) - 6), path);
    f = fopen(p, "r");
    if (f && labels) {
        char line[200];
        while (nlabels < MAXCLS && fgets(line, sizeof line, f)) {
            trim(line);
            char *s = line;
            if ((unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBB) s += 3;
            label_t *L = &labels[nlabels++];
            char *a = strchr(s, '|'), *b = a ? strchr(a + 1, '|') : NULL;
            if (a) *a++ = 0;
            if (b) *b++ = 0;
            snprintf(L->en, sizeof L->en, "%s", s);
            snprintf(L->he, sizeof L->he, "%s", a ? a : "");
            L->flag = b ? b[0] : 0;
        }
    }
    if (f) fclose(f);
    return true;
}

/* ══ sound -> log-mel (audio thread) ═════════════════════════════════════ */
static const papp_if_ai_t *ai;
static volatile int g_quit, g_status, g_level, g_gain_now;    /* status: 1 = no microphone */
static float melring[NF][NB];                 /* newest frame at mel_w_i - 1 */
static volatile int mel_i, mel_total;
static float patch[NF][NB];
static volatile int patch_state;              /* 0 free, 1 ready for the AI, 2 AI busy */
static float hann[WIN], cosT[NFFT / 2], sinT[NFFT / 2];
static uint16_t bitrev[NFFT];

static void fft_init(void)
{
    for (int i = 0; i < WIN; i++) hann[i] = 0.5f - 0.5f * cosf(2.0f * 3.14159265f * i / WIN);   /* periodic */
    for (int i = 0; i < NFFT / 2; i++) { cosT[i] = cosf(2.0f * 3.14159265f * i / NFFT); sinT[i] = -sinf(2.0f * 3.14159265f * i / NFFT); }
    for (int i = 0; i < NFFT; i++) {
        int r = 0;
        for (int b = 0; b < 9; b++) if (i & (1 << b)) r |= 1 << (8 - b);
        bitrev[i] = (uint16_t)r;
    }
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
                float *ar = &re[i + k], *ai_ = &im[i + k], *br = &re[i + k + half], *bi = &im[i + k + half];
                float tr = *br * wr - *bi * wi, ti = *br * wi + *bi * wr;
                *br = *ar - tr; *bi = *ai_ - ti;
                *ar += tr; *ai_ += ti;
            }
    }
}

static int audio_thread(void *arg)
{
    (void)arg;
    if (!papp_mic_open(16000, mic_gain)) { g_status = 1; return 1; }
    g_gain_now = mic_gain;
    static int16_t in[HOP];
    static float win[WIN], re[NFFT], im[NFFT], mag[NFFT / 2 + 1];
    int have = 0, since = 0;
    float pk = 0;
    memset(win, 0, sizeof win);
    while (!g_quit && !papp_exit_requested()) {
        if (g_gain_now != mic_gain) { g_gain_now = mic_gain; papp_mic_gain(mic_gain); }
        size_t n = papp_mic_read(in + have, HOP - have, 100);
        if (!n) continue;
        have += (int)n;
        if (have < HOP) continue;
        have = 0;
        /* slide the 25 ms window by 10 ms */
        memmove(win, win + HOP, (WIN - HOP) * sizeof(float));
        for (int i = 0; i < HOP; i++) {
            float x = in[i] / 32768.0f;
            win[WIN - HOP + i] = x;
            float a = fabsf(x);
            if (a > pk) pk = a;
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
        if (++since >= 10) {                         /* level meter: peak of the last 0.1 s */
            g_level = (int)(pk * 1000);
            pk = 0; since = 0;
        }
        /* every 24 frames (0.24 s) a new patch of the last 96 frames (the AI needs ~75 ms) */
        if (mel_total >= NF && mel_total % (NF / 4) == 0 && patch_state == 0) {
            for (int f = 0; f < NF; f++) memcpy(patch[f], melring[(mel_i + f) % NF], sizeof patch[f]);
            patch_state = 1;
        }
    }
    papp_mic_close();
    return 0;
}

/* ══ AI thread ═══════════════════════════════════════════════════════════ */
static uint16_t img[(NF + 1) * (NB + 1)];
static float probs[2][MAXCLS];
static volatile int res_i, ai_ms, ai_err;
static volatile uint32_t res_seq;
static volatile bool ai_run;

static int ai_thread(void *arg)
{
    (void)arg;
    const float k = 1023.0f / (enc_max - enc_min);
    int t0 = (int)lroundf(-enc_min * k);                  /* m = 0: the edge row / column */
    uint16_t edge = enc_px[t0 < 0 ? 0 : t0 > 1023 ? 1023 : t0];
    static float raw[MAXCLS];
    while (ai_run) {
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
        int64_t us = ai->run(img, NB + 1, NF + 1, NB + 1, 1.0f / 128.0f, -1.0f, 0);
        if (us < 0) { ai_err = (int)us; continue; }
        int n = ai->read(0, raw, MAXCLS);
        int nx = res_i ^ 1;
        for (int i = 0; i < MAXCLS; i++) probs[nx][i] = i < n ? 1.0f / (1.0f + expf(-raw[i])) : 0;
        res_i = nx;
        res_seq++;
        ai_ms = (int)(us / 1000);
    }
    return 0;
}

/* ══ the listen screen ═══════════════════════════════════════════════════ */
/* decision window: all AI results of window_s seconds are collected, then one decision:
   score = (average + highest) / 2  -> a long sound (siren) and a short one (glass, knock) both count.
   An alert needs the sound in at least 2 results of the window (no alert from one wrong result). */
static float shown[MAXCLS];                   /* the last decision */
static float acc_sum[MAXCLS], acc_max[MAXCLS];
static uint8_t acc_hits[MAXCLS];
static int acc_n;
static int64_t win_start;
static uint16_t heat[256];

static void heat_init(void)
{
    /* dark blue -> purple -> orange -> yellow */
    static const int P[5][3] = { {8, 12, 40}, {70, 20, 120}, {190, 40, 110}, {250, 130, 30}, {255, 240, 120} };
    for (int i = 0; i < 256; i++) {
        float t = i / 255.0f * 4;
        int a = (int)t; if (a > 3) a = 3;
        float u = t - a;
        heat[i] = rgb((int)(P[a][0] + (P[a + 1][0] - P[a][0]) * u), (int)(P[a][1] + (P[a + 1][1] - P[a][1]) * u),
                      (int)(P[a][2] + (P[a + 1][2] - P[a][2]) * u));
    }
}

#define SP_X 16
#define SP_Y 92
#define SP_W 384                              /* 96 frames x 4 */
#define SP_H 256                              /* 64 bands x 4 */
#define GAIN_Y 392

static void draw_spectrogram(void)
{
    rrect(SP_X - 6, SP_Y - 40, SP_W + 12, SP_H + 50, 12, C_CARD);
    htext(&font_small, SP_X + SP_W, SP_Y - 32, "תמונת הקול (מה שה-AI רואה)  Sound picture", C_MUTED);
    int newest = mel_i;
    for (int f = 0; f < NF; f++) {
        const float *row = melring[(newest + f) % NF];
        for (int b = 0; b < NB; b++) {
            float v = (row[b] + 7.0f) / 11.0f;               /* about -7 .. +4 */
            int c = v < 0 ? 0 : v > 1 ? 255 : (int)(v * 255);
            rect(SP_X + f * 4, SP_Y + (NB - 1 - b) * 4, 4, 4, heat[c]);
        }
    }
}

static void draw_meter(void)
{
    rrect(SP_X - 6, GAIN_Y - 10, SP_W + 12, 80, 12, C_CARD);
    htext(&font_small, SP_X + SP_W, GAIN_Y - 2, "מיקרופון  Microphone", C_MUTED);
    int lv = g_level, bw = SP_W - 130, bx = SP_X + 120;
    rect(bx, GAIN_Y + 30, bw, 18, C_LINE);
    int fill = lv * bw / 1000;
    for (int i = 0; i < fill; i += 6) rect(bx + i, GAIN_Y + 32, 4, 14, i < bw * 6 / 10 ? C_GOOD : i < bw * 85 / 100 ? C_WARN : C_BAD);
    /* - gain + */
    rrect(SP_X, GAIN_Y + 22, 40, 34, 8, C_LINE);
    rect(SP_X + 11, GAIN_Y + 37, 18, 4, C_INK);
    rrect(SP_X + 74, GAIN_Y + 22, 40, 34, 8, C_LINE);
    rect(SP_X + 85, GAIN_Y + 37, 18, 4, C_INK); rect(SP_X + 92, GAIN_Y + 30, 4, 18, C_INK);
    char b[8];
    snprintf(b, sizeof b, "%d", mic_gain);
    htext_center(&font_small, SP_X + 57, GAIN_Y + 30, b, C_INK);
}

static int top_list(int *idx, int k)
{
    int n = 0;
    for (int i = 0; i < nlabels && i < MAXCLS; i++) {
        if (labels[i].flag == '-') continue;
        float s = shown[i];
        if (n < k) { idx[n++] = i; }
        else if (s > shown[idx[k - 1]]) idx[k - 1] = i;
        else continue;
        for (int j = n - 1; j > 0 && shown[idx[j]] > shown[idx[j - 1]]; j--) { int t = idx[j]; idx[j] = idx[j - 1]; idx[j - 1] = t; }
    }
    return n;
}

static const char *he_or_en(int i) { return labels[i].he[0] ? labels[i].he : labels[i].en; }

#define CARD_X 424
#define CARD_Y 52
#define CARD_H 170

static void draw_results(int64_t now, int alert_i)
{
    const int X = CARD_X, R = W - 16, CW = R - X;
    int idx[6];
    int n = top_list(idx, 6);
    char b[64];
    /* main card */
    bool hot = alert_i >= 0;
    uint16_t card = hot ? ((now / 300000) % 2 ? rgb(150, 20, 30) : rgb(110, 15, 25)) : C_CARD;
    rrect(X, CARD_Y, CW, CARD_H, 14, card);
    /* the window: how long it listens before the next decision */
    float prog = (float)(now - win_start) / (window_s * 1e6f);
    if (prog > 1) prog = 1;
    rect(X + 14, CARD_Y + CARD_H - 12, CW - 28, 4, hot ? rgb(90, 10, 20) : C_LINE);
    rect(X + 14, CARD_Y + CARD_H - 12, (int)((CW - 28) * prog), 4, hot ? rgb(255, 200, 200) : C_TEAL);
    snprintf(b, sizeof b, "חלון %d ש׳  %d s", window_s, window_s);
    htext_left(&font_small, X + 14, CARD_Y + 8, b, hot ? rgb(255, 210, 210) : C_MUTED);
    int top = hot ? alert_i : n ? idx[0] : -1;
    if (top >= 0 && shown[top] >= 0.15f) {
        htext(&font_small, R - 14, 60, hot ? "!התראה  ALERT" : "החלטה: אני שומע  I hear", hot ? rgb(255, 210, 210) : C_TEAL);
        snprintf(b, sizeof b, "%s", he_or_en(top));
        fit(&font_big, b, CW - 28);
        htext(&font_big, R - 14, 86, b, C_INK);
        snprintf(b, sizeof b, "%s", labels[top].en);
        fit(&font_mid, b, CW - 110);
        htext_left(&font_mid, X + 14, 160, b, hot ? rgb(255, 220, 220) : C_MUTED);
        snprintf(b, sizeof b, "%d%%", (int)(shown[top] * 100 + 0.5f));
        htext(&font_mid, R - 14, 160, b, C_INK);
    } else {
        htext(&font_small, R - 14, 60, "מקשיב ומחליט...  Listening", C_TEAL);
        htext(&font_big, R - 14, 96, "...", C_MUTED);
    }
    /* the next sounds */
    int y = 236;
    for (int r = 0, shown_n = 0; r < n && shown_n < 3; r++) {
        int i = idx[r];
        if (i == top) continue;
        shown_n++;
        rrect(X, y, CW, 54, 10, C_CARD);
        int pw = (int)(shown[i] * (CW - 4));
        if (pw > 0) rrect(X + 2, y + 2, pw, 50, 9, labels[i].flag == '!' ? rgb(90, 30, 40) : rgb(20, 70, 76));
        snprintf(b, sizeof b, "%s", he_or_en(i));
        fit(&font_mid, b, CW - 90);
        htext(&font_mid, R - 12, y + 4, b, C_INK);
        snprintf(b, sizeof b, "%s", labels[i].en);
        fit(&font_small, b, CW - 90);
        htext(&font_small, R - 12, y + 32, labels[i].he[0] ? b : "", C_MUTED);
        snprintf(b, sizeof b, "%d%%", (int)(shown[i] * 100 + 0.5f));
        htext_left(&font_mid, X + 12, y + 14, b, C_INK);
        y += 60;
    }
}

/* ══ download sound models from GitHub ═══════════════════════════════════ */
/* Every <name>.espdl (+ .txt + .labels) in the "sound" folder of abedchina/AI-Models. */
#define MODELS_API "https://api.github.com/repos/abedchina/AI-Models/contents/sound"
#define MAXR 12
#define TOKEN_FILE "/sd/config/github_token.txt"
static uint8_t dlbuf[16384];
static char listing[32 * 1024];
static char hdr_json[300], hdr_raw[300];

static bool load_token(void)
{
    char tok[200] = "";
    static const char *const paths[] = { TOKEN_FILE, TOKEN_FILE ".txt", "/sd/github_token.txt", "/sd/github_token.txt.txt",
                                         "/sd/config/github_token", "/sd/github_token" };
    for (unsigned i = 0; i < sizeof paths / sizeof paths[0] && !tok[0]; i++) {
        FILE *f = fopen(paths[i], "r");
        if (f) { if (!fgets(tok, sizeof tok, f)) tok[0] = 0; fclose(f); }
    }
    if ((unsigned char)tok[0] == 0xEF && (unsigned char)tok[1] == 0xBB && (unsigned char)tok[2] == 0xBF)
        memmove(tok, tok + 3, strlen(tok + 3) + 1);
    trim(tok);
    char *t = tok;
    while (*t == ' ' || *t == '\t') t++;
    const char *ua = "User-Agent: p4-sound-ai\r\nX-GitHub-Api-Version: 2022-11-28\r\n";
    if (*t) {
        snprintf(hdr_json, sizeof hdr_json, "%sAuthorization: Bearer %s\r\nAccept: application/vnd.github+json\r\n", ua, t);
        snprintf(hdr_raw, sizeof hdr_raw, "%sAuthorization: Bearer %s\r\nAccept: application/vnd.github.raw\r\n", ua, t);
    } else {
        snprintf(hdr_json, sizeof hdr_json, "%sAccept: application/vnd.github+json\r\n", ua);
        snprintf(hdr_raw, sizeof hdr_raw, "%sAccept: application/vnd.github.raw\r\n", ua);
    }
    return *t != 0;
}

static void progress(papp_surface_t *s, const char *title, long got, long total)
{
    px = papp_disp_lock(s, &stride);
    rect(0, 0, W, H, C_BG);
    htext_center(&font_mid, W / 2, 150, "מוריד מודל קול  Downloading", C_INK);
    htext_center(&font_small, W / 2, 192, title, C_MUTED);
    rrect(80, 240, W - 160, 34, 8, C_LINE);
    if (total > 0) rrect(84, 244, (int)((W - 168) * (double)got / total), 26, 7, C_TEAL);
    char b[48];
    if (total > 0) snprintf(b, sizeof b, "%ld.%ld / %ld.%ld MB", got / 1000000, got / 100000 % 10, total / 1000000, total / 100000 % 10);
    else snprintf(b, sizeof b, "%ld KB", got / 1000);
    htext_center(&font_small, W / 2, 290, b, C_INK);
    papp_disp_present(s);
}

static long http_get(const papp_if_net_t *net, const char *url, const char *path, char *mem, long memlen,
                     papp_surface_t *s, const char *title)
{
    papp_http_req_t rq = { .url = url, .timeout_ms = 20000, .headers = path ? hdr_raw : hdr_json };
    int st = 0;
    papp_http_t *h = net->http_open(&rq, &st);
    if (!h || st != 200) { if (h) net->http_close(h); return -1; }
    long total = net->http_length(h), got = 0, shown_at = -1;
    FILE *f = path ? fopen(path, "wb") : NULL;
    if (path && !f) { net->http_close(h); return -2; }
    int n;
    while ((n = net->http_read(h, dlbuf, sizeof dlbuf)) > 0) {
        if (f) fwrite(dlbuf, 1, n, f);
        else if (got + n < memlen) memcpy(mem + got, dlbuf, n);
        got += n;
        if (s && got - shown_at >= 64 * 1024) { progress(s, title, got, total); shown_at = got; }
        if (papp_exit_requested()) { n = -1; break; }
    }
    net->http_close(h);
    if (f) fclose(f);
    if (!path) mem[got < memlen ? got : memlen - 1] = 0;
    if (n < 0 || (total > 0 && got != total)) { if (path) remove(path); return -3; }
    return got;
}

typedef struct { char base[48], url[200]; long size; bool have; } remote_t;
static remote_t rm[MAXR];

static int parse_listing(void)
{
    int n = 0;
    char *p = listing;
    while ((p = strstr(p, "\"name\":\"")) && n < MAXR) {
        p += 8;
        char *e = strchr(p, '"');
        if (!e) break;
        int len = (int)(e - p);
        char name[96];
        snprintf(name, sizeof name, "%.*s", len < 95 ? len : 95, p);
        char *obj_end = strstr(e, "\"name\":\"");
        char *sz = strstr(e, "\"size\":"), *du = strstr(e, "\"url\":\"");
        p = e;
        if (!sz || !du || (obj_end && du > obj_end)) continue;
        size_t nl = strlen(name);
        if (nl < 7 || strcasecmp(name + nl - 6, ".espdl")) continue;
        remote_t *r = &rm[n];
        snprintf(r->base, sizeof r->base, "%.*s", (int)(nl - 6), name);
        r->size = atol(sz + 7);
        du += 7;
        char *de = strchr(du, '"');
        if (!de) continue;
        snprintf(r->url, sizeof r->url, "%.*s", (int)(de - du), du);
        char path[128];
        snprintf(path, sizeof path, MODELS "/%s.espdl", r->base);
        r->have = papp_fs()->size(path) == r->size;
        n++;
    }
    return n;
}

static bool fetch_model(const papp_if_net_t *net, const remote_t *r, papp_surface_t *s, const char *title)
{
    char *ext = strstr(r->url, ".espdl");
    if (!ext) return false;
    static const char *const side[] = { ".txt", ".labels" };      /* small files first */
    for (int i = 0; i < 2; i++) {
        char url[220], path[128];
        snprintf(url, sizeof url, "%.*s%s%s", (int)(ext - r->url), r->url, side[i], ext + 6);
        snprintf(path, sizeof path, MODELS "/%s%s", r->base, side[i]);
        http_get(net, url, path, NULL, 0, NULL, NULL);
    }
    char path[128];
    snprintf(path, sizeof path, MODELS "/%s.espdl", r->base);
    return http_get(net, r->url, path, NULL, 0, s, title) == r->size;
}

static void download_models(papp_surface_t *s)
{
    const papp_if_net_t *net = papp_net();
    if (!net) { papp_ui_message("Sound AI", "Update the launcher (Settings - Update) to download models."); return; }
    px = papp_disp_lock(s, &stride);
    message("מתחבר...  Connecting", "Wi-Fi + GitHub");
    papp_disp_present(s);
    if (net->up(15000) < 0 && papp_ui_wifi() != 1) return;
    bool key = load_token();
    if (http_get(net, MODELS_API, NULL, listing, sizeof listing, NULL, NULL) < 0) {
        papp_ui_message("Sound AI", key ? "Could not read the sound models on GitHub. Check the Wi-Fi and the key in /sd/config/github_token.txt."
                                        : "The models are private: put your GitHub key in /sd/config/github_token.txt (one line).");
        return;
    }
    papp_fs()->mkdir(MODELS);
    for (;;) {
        int n = parse_listing(), missing = 0;
        if (!n) { papp_ui_message("Sound AI", "The sound folder on GitHub is empty."); return; }
        static char item[MAXR + 1][72];
        const char *items[MAXR + 1];
        for (int i = 0; i < n; i++) missing += !rm[i].have;
        int k0 = 0;
        if (missing) { snprintf(item[0], sizeof item[0], "Download all new sound models (%d)", missing); items[0] = item[0]; k0 = 1; }
        for (int i = 0; i < n && k0 + i < 7; i++) {
            snprintf(item[k0 + i], sizeof item[0], "%s (%ld.%ld MB) - %s", rm[i].base, rm[i].size / 1000000,
                     rm[i].size / 100000 % 10, rm[i].have ? "on the card" : "new");
            items[k0 + i] = item[k0 + i];
        }
        int cnt = k0 + n > 7 ? 7 : k0 + n;
        int k = papp_ui_menu(missing ? "Sound models on GitHub" : "All sound models are on the card", items, cnt, 0);
        if (k < 0) return;
        if (missing && k == 0) {
            int done = 0, i_new = 0;
            for (int i = 0; i < n; i++) {
                if (rm[i].have) continue;
                char t[80];
                snprintf(t, sizeof t, "%d/%d %s", ++i_new, missing, rm[i].base);
                done += fetch_model(net, &rm[i], s, t);
            }
            char msg[96];
            snprintf(msg, sizeof msg, "%d of %d new sound models are on the card now.", done, missing);
            papp_ui_message("Sound AI", msg);
            continue;
        }
        remote_t *r = &rm[k - k0];
        if (r->have) { papp_ui_message("Sound AI", "This model is already on the card."); continue; }
        papp_ui_message("Sound AI", fetch_model(net, r, s, r->base) ? "The model is on the card. Choose \"Listen\" to use it."
                                                                    : "The download failed. Check the Wi-Fi and try again.");
    }
}

/* ══ main ════════════════════════════════════════════════════════════════ */
static void save_config(void)
{
    /* keep the other lines, replace gain= and window= */
    static char buf[2048];
    size_t n = 0;
    FILE *f = fopen(CONFIG, "r");
    if (f) {
        char line[200];
        while (fgets(line, sizeof line, f) && n + strlen(line) < sizeof buf - 48)
            if (strncmp(line, "gain=", 5) && strncmp(line, "window=", 7)) { strcpy(buf + n, line); n += strlen(line); }
        fclose(f);
    }
    n += (size_t)snprintf(buf + n, sizeof buf - n, "gain=%d\nwindow=%d\n", mic_gain, window_s);
    f = fopen(CONFIG, "w");
    if (f) { fwrite(buf, 1, n, f); fclose(f); }
}

int main(int argc, char **argv)
{
    papp_surface_cfg_t cfg = { .width = W, .height = H, .format = PAPP_PIXFMT_RGB565, .scale = PAPP_SCALE_FIT_ASPECT, .buffers = 2 };
    papp_surface_t *s = papp_disp_surface_create(&cfg);
    if (!s) return 2;
    ai = papp_ai();
    fft_init();
    heat_init();
    const char *auto_path = argc > 1 ? argv[1] : NULL;    /* "-- /sd/models_sound/yamnet.espdl" (DevLink tests) */
    papp_thread_t *th_audio = NULL, *th_ai = NULL;
    bool listening = false, was_touch = false;
    uint32_t seen_seq = 0;
    int64_t alert_until = 0;
    int alert_i = -1, gain_dirty = 0;

    while (!papp_exit_requested()) {
        papp_touch_point_t tp[2];
        int nt = papp_disp_touch(s, tp, 2);
        bool tap = nt > 0 && !was_touch;
        was_touch = nt > 0;
        int tx = nt ? tp[0].x : 0, ty = nt ? tp[0].y : 0;
        if (tap && tx > W - 64 && ty < 64) break;

        if (!ai) {
            px = papp_disp_lock(s, &stride);
            message("צריך לעדכן את הלאנשר", "Settings - Update (0.34 or newer)");
            papp_disp_present(s);
            papp_delay_ms(100);
            continue;
        }
        if (!listening) {
            char path[256] = "";
            if (auto_path) { snprintf(path, sizeof path, "%s", auto_path); auto_path = NULL; }
            else {
                static const char *const menu[] = { "Listen (sound recognition)", "Download sound models from GitHub", "Exit" };
                px = papp_disp_lock(s, &stride);
                message("זיהוי קולות  Sound AI", "Abed Mihilia");
                papp_disp_present(s);
                int m = papp_ui_menu("Sound AI", menu, 3, 0);
                if (m < 0 || m == 2) break;
                if (m == 1) { download_models(s); continue; }
                papp_fs()->mkdir(MODELS);
                papp_pick_cfg_t pc = { .title = "Sound models", .root = MODELS, .extensions = ".espdl" };
                papp_pick_result_t pr;
                if (papp_ui_pick_file(&pc, &pr) == PAPP_PICK_CANCEL) continue;
                snprintf(path, sizeof path, "%s", pr.path);
            }
            if (!load_model_desc(path)) continue;
            px = papp_disp_lock(s, &stride);
            message("טוען...  Loading", model_name);
            papp_disp_present(s);
            papp_ai_shape_t is;
            if (ai->load(model_file) < 0 || ai->input(&is) < 0 || is.ndim != 4 || is.dims[1] != NF + 1 || is.dims[2] != NB + 1) {
                ai->unload();
                px = papp_disp_lock(s, &stride);
                message("זה לא מודל קול", "Not a sound model (input must be 97 x 65)");
                papp_disp_present(s);
                papp_delay_ms(2500);
                continue;
            }
            if (alert_pin >= 0 && (!papp_io() || papp_pin_mode(alert_pin, PAPP_IO_OUTPUT) < 0)) alert_pin = -1;
            if (alert_pin >= 0) papp_pin_write(alert_pin, 0);
            memset(shown, 0, sizeof shown);
            memset(acc_sum, 0, sizeof acc_sum); memset(acc_max, 0, sizeof acc_max); memset(acc_hits, 0, sizeof acc_hits);
            acc_n = 0;
            if (window_s < 1) window_s = 1;
            if (window_s > 10) window_s = 10;
            win_start = papp_time_us() + 960000;                 /* the first 0.96 s fill the sound picture */
            memset(melring, 0, sizeof melring);
            for (int f = 0; f < NF; f++) for (int b = 0; b < NB; b++) melring[f][b] = -6.9f;
            mel_i = 0; mel_total = 0; patch_state = 0; g_quit = 0; g_status = 0; ai_err = 0; ai_ms = 0;
            alert_i = -1; alert_until = 0;
            ai_run = true;
            papp_thread_cfg_t ta = { .name = "mic", .stack_size = 8192, .prio = PAPP_PRIO_HIGH, .core = 0 };
            th_audio = papp_thread_create(audio_thread, NULL, &ta);
            papp_thread_cfg_t tc = { .name = "ai", .stack_size = 16384, .prio = PAPP_PRIO_LOW, .core = 1 };
            th_ai = papp_thread_create(ai_thread, NULL, &tc);
            if (!th_ai) { tc.flags |= PAPP_THREAD_STACK_PSRAM; th_ai = papp_thread_create(ai_thread, NULL, &tc); }
            listening = true;
            continue;
        }

        /* ── listening ── */
        if (tap && tx < 64 && ty < 64) {                        /* < back to the menu */
            g_quit = 1; ai_run = false;
            if (th_audio) papp_thread_join(th_audio, 3000, NULL);
            if (th_ai) papp_thread_join(th_ai, 5000, NULL);
            th_audio = th_ai = NULL;
            ai->unload();
            if (alert_pin >= 0) papp_pin_write(alert_pin, 0);
            if (gain_dirty) { save_config(); gain_dirty = 0; }
            listening = false;
            continue;
        }
        if (tap && ty > GAIN_Y + 14 && ty < GAIN_Y + 64) {      /* - / + sensitivity */
            if (tx >= SP_X && tx < SP_X + 48 && mic_gain > 0) { mic_gain -= 3; gain_dirty = 1; }
            if (tx >= SP_X + 68 && tx < SP_X + 122 && mic_gain < 42) { mic_gain += 3; gain_dirty = 1; }
            if (mic_gain < 0) mic_gain = 0;
            if (mic_gain > 42) mic_gain = 42;
        }
        if (tap && tx >= CARD_X && ty >= CARD_Y && ty < CARD_Y + CARD_H) {   /* the big card: window 1/2/3/5 s */
            window_s = window_s == 1 ? 2 : window_s == 2 ? 3 : window_s == 3 ? 5 : 1;
            gain_dirty = 1;
        }
        int64_t now = papp_time_us();
        if (res_seq != seen_seq) {                             /* a new AI result: collect it */
            seen_seq = res_seq;
            const float *p = probs[res_i];
            for (int i = 0; i < nlabels && i < MAXCLS; i++) {
                acc_sum[i] += p[i];
                if (p[i] > acc_max[i]) acc_max[i] = p[i];
                if (p[i] >= alert_level && acc_hits[i] < 255) acc_hits[i]++;
            }
            acc_n++;
        }
        if (acc_n && now - win_start >= (int64_t)window_s * 1000000) {   /* the window is full: decide */
            int best_alert = -1, need = acc_n >= 2 ? 2 : 1;
            for (int i = 0; i < nlabels && i < MAXCLS; i++) {
                shown[i] = 0.5f * (acc_sum[i] / acc_n) + 0.5f * acc_max[i];
                if (labels[i].flag == '!' && shown[i] >= alert_level && acc_hits[i] >= need &&
                    (best_alert < 0 || shown[i] > shown[best_alert])) best_alert = i;
            }
            if (best_alert >= 0) {
                if (alert_i != best_alert)
                    papp_log("ALERT %s (%s) %d%%\n", labels[best_alert].en, labels[best_alert].he, (int)(shown[best_alert] * 100));
                alert_i = best_alert;
                alert_until = now + (int64_t)window_s * 1000000 + 1500000;   /* until the next decision says otherwise */
                if (alert_pin >= 0) papp_pin_write(alert_pin, 1);
            }
            memset(acc_sum, 0, sizeof acc_sum); memset(acc_max, 0, sizeof acc_max); memset(acc_hits, 0, sizeof acc_hits);
            acc_n = 0;
            win_start = now;
        }
        if (alert_i >= 0 && now > alert_until) {
            alert_i = -1;
            if (alert_pin >= 0) papp_pin_write(alert_pin, 0);
        }

        px = papp_disp_lock(s, &stride);
        rect(0, 0, W, H, C_BG);
        btn_back();
        btn_x();
        htext_center(&font_mid, W / 2, 14, "זיהוי קולות  Sound AI", C_INK);
        if (g_status == 1) {
            htext_center(&font_mid, W / 2, 200, "אין מיקרופון  No microphone", C_BAD);
            htext_center(&font_small, W / 2, 250, "Launcher 0.34 or newer", C_MUTED);
        } else {
            draw_spectrogram();
            draw_meter();
            draw_results(now, alert_i);
            char b[80];
            if (ai_err) snprintf(b, sizeof b, "AI error %d", ai_err);
            else snprintf(b, sizeof b, "%s   AI %d ms%s", model_name, ai_ms, alert_pin >= 0 ? "   alert pin ON" : "");
            htext_left(&font_small, 424, H - 26, b, C_MUTED);
        }
        papp_disp_present(s);
        papp_delay_ms(33);
    }
    g_quit = 1; ai_run = false;
    if (th_audio) papp_thread_join(th_audio, 3000, NULL);
    if (th_ai) papp_thread_join(th_ai, 5000, NULL);
    if (ai) ai->unload();
    if (alert_pin >= 0) papp_pin_write(alert_pin, 0);
    if (gain_dirty) save_config();
    free(labels);
    papp_disp_surface_destroy(s);
    return 0;
}
