/*
 * Megaphone - speak into the board's microphone, hear it on the speaker (launcher 0.34+).
 * By Abed Mihilia.
 *
 * The path: built-in mic -> ES8311 ADC -> I2S -> ESP32-P4 (this app) -> I2S -> ES8311 DAC
 * -> amplifier -> speaker. Mic and speaker share one I2S clock, so the app reads the mic at
 * the output rate (48 kHz) and writes every block straight back: no resampling, ~70 ms.
 *
 * Screen: LIVE (big button) = on / off. MIC = microphone gain (dB), VOLUME = loudness.
 * NORMAL / ECHO / ROBOT = voice effect, GATE = silence between words (less hiss).
 * The two bars show the mic level and what goes to the speaker. If the speaker howls
 * into the mic (feedback), the app turns the volume down by itself. X = exit.
 */
#include "papp/papp.h"
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

PAPP_MANIFEST(.id = "abed.megaphone", .name = "Megaphone", .version = PAPP_APP_VERSION, .main_stack = 16384);

#define W 800
#define H 480

/* â•â• settings shared by the UI and the audio thread â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â• */
enum { FX_NORMAL, FX_ECHO, FX_ROBOT };

static volatile int  g_live = 1;          /* sound goes to the speaker */
static volatile int  g_mic_db = 24;       /* 0..42 */
static volatile int  g_volume = 30;       /* 0..100 -> 0..4x */
static volatile int  g_fx = FX_NORMAL;
static volatile int  g_gate = 1;
static volatile int  g_quit;
static volatile int  g_level_in, g_level_out;     /* 0..1000, peak of the last block */
static volatile int  g_feedback_ms;               /* > 0: show the feedback warning */
static volatile int  g_status;                    /* 0 ok, 1 no mic, 2 no speaker */

/* â•â• audio â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â• */
#define BLK        240                    /* 5 ms at 48 kHz */
#define ECHO_MS    280
#define CUSHION    720                    /* frames of silence ahead of the first block */

static int audio_thread(void *arg)
{
    (void)arg;
    uint32_t rate = papp_audio_output_rate();
    if (!rate) { g_status = 2; return 1; }
    if (!papp_mic_open(0, g_mic_db)) { g_status = 1; return 1; }

    papp_audio_cfg_t cfg = { .rate = rate, .channels = 1, .format = PAPP_AUDIO_S16, .latency_ms = 60 };
    papp_audio_stream_t *out = papp_audio_open(&cfg);
    if (!out) { papp_mic_close(); g_status = 2; return 1; }

    int echo_len = (int)(rate * ECHO_MS / 1000);
    int16_t *echo = papp_alloc(echo_len * sizeof(int16_t), PAPP_MEM_LARGE, 4);
    if (echo) memset(echo, 0, echo_len * sizeof(int16_t));
    int echo_pos = 0;

    static int16_t in[BLK], buf[BLK], zero[CUSHION];
    float hp_x = 0, hp_y = 0;             /* DC / rumble filter */
    float env = 0, gate_gain = 1;
    float robot_phase = 0, robot_step = 2.0f * 3.14159265f * 55.0f / rate;
    int mic_db = g_mic_db, was_live = 0, hot_ms = 0;
    uint32_t underruns = 0;
    const float atk = 1.0f - expf(-1.0f / (0.002f * rate)), rel = 1.0f - expf(-1.0f / (0.120f * rate));
    const float gate_on = 0.012f, gate_off = 0.006f;

    while (!g_quit && !papp_exit_requested()) {
        size_t n = papp_mic_read(in, BLK, 50);
        if (!n) continue;
        if (mic_db != g_mic_db) { mic_db = g_mic_db; papp_mic_gain(mic_db); }

        int live = g_live, fx = g_fx, gate = g_gate;
        float vol = g_volume / 25.0f;     /* 0..4x */
        float pk_in = 0, pk_out = 0, pk_raw = 0;

        for (size_t i = 0; i < n; i++) {
            float x = in[i] / 32768.0f;
            hp_y = 0.995f * (hp_y + x - hp_x);      /* high-pass ~40 Hz */
            hp_x = x;
            x = hp_y;
            float a = fabsf(x);
            if (a > pk_in) pk_in = a;
            env += (a - env) * (a > env ? atk : rel);

            if (gate) {                             /* open fast, close slowly */
                float target = env > gate_on ? 1.0f : env < gate_off ? 0.0f : gate_gain;
                gate_gain += (target - gate_gain) * (target > gate_gain ? 0.01f : 0.0005f);
                x *= gate_gain;
            }
            if (fx == FX_ROBOT) {
                x *= sinf(robot_phase) * 1.4f;
                robot_phase += robot_step;
                if (robot_phase > 6.2831853f) robot_phase -= 6.2831853f;
            }
            if (fx == FX_ECHO && echo) {
                float d = echo[echo_pos] / 32768.0f;
                x += d * 0.5f;
                float s = x * 0.9f;
                echo[echo_pos] = (int16_t)(s > 1 ? 32767 : s < -1 ? -32768 : s * 32767);
                if (++echo_pos >= echo_len) echo_pos = 0;
            }
            x *= vol;
            float r = fabsf(x);
            if (r > pk_raw) pk_raw = r;
            if (r > 0.6f) x = (x > 0 ? 1 : -1) * (0.6f + 0.4f * tanhf((r - 0.6f) / 0.4f));   /* soft limit */
            if (fabsf(x) > pk_out) pk_out = fabsf(x);
            buf[i] = (int16_t)(x * 32767);
        }
        g_level_in = (int)(pk_in * 1000);
        g_level_out = live ? (int)(pk_out * 1000) : 0;

        /* feedback guard: the limiter working hard for 0.6 s without a break = howling */
        int blk_ms = (int)(n * 1000 / rate);
        if (live && pk_raw > 1.2f) hot_ms += blk_ms;
        else if (pk_raw < 0.5f) hot_ms = 0;
        if (hot_ms > 600) {
            g_volume = g_volume * 2 / 3;
            g_feedback_ms = 2500;
            hot_ms = 0;
            papp_log("feedback: volume down to %d", g_volume);
        }

        if (!live) {                              /* nothing to the speaker */
            if (was_live) papp_audio_clear(out);
            was_live = 0;
            continue;
        }
        papp_audio_stats_t st;
        papp_audio_stats(out, &st);
        if (!was_live || st.underruns != underruns) {
            papp_audio_write(out, zero, CUSHION, 50);   /* a small cushion: no clicks */
            underruns = st.underruns;
        } else if (st.queued_frames > rate / 25) {
            papp_audio_clear(out);                      /* > 40 ms queued: catch up */
            papp_audio_write(out, zero, CUSHION, 50);
        }
        was_live = 1;
        papp_audio_write(out, buf, n, 100);
    }

    papp_audio_close(out);
    papp_mic_close();
    if (echo) papp_free(echo);
    return 0;
}

/* â•â• drawing â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â• */
static uint16_t *px;
static int stride;

#define C_BG     PAPP_RGB565(16, 22, 34)
#define C_PANEL  PAPP_RGB565(30, 40, 58)
#define C_TEXT   PAPP_RGB565(230, 236, 245)
#define C_DIM    PAPP_RGB565(120, 135, 160)
#define C_ACCENT PAPP_RGB565(60, 150, 255)
#define C_GREEN  PAPP_RGB565(50, 210, 100)
#define C_YELLOW PAPP_RGB565(240, 200, 40)
#define C_RED    PAPP_RGB565(235, 60, 60)

static void rect(int x, int y, int w, int h, uint16_t c)
{
    int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y, x1 = x + w > W ? W : x + w, y1 = y + h > H ? H : y + h;
    for (int j = y0; j < y1; j++) {
        uint16_t *r = &px[j * stride];
        for (int i = x0; i < x1; i++) r[i] = c;
    }
}
static void frame_rect(int x, int y, int w, int h, int t, uint16_t c)
{
    rect(x, y, w, t, c); rect(x, y + h - t, w, t, c);
    rect(x, y, t, h, c); rect(x + w - t, y, t, h, c);
}
static void disc(int cx, int cy, int r, uint16_t c)
{
    for (int dy = -r; dy <= r; dy++) {
        int y = cy + dy;
        if (y < 0 || y >= H) continue;
        int dx = (int)sqrtf((float)(r * r - dy * dy));
        rect(cx - dx, y, dx * 2 + 1, 1, c);
    }
}

/* 5x7 font (same glyphs as IO Lab) */
static const char FC[] = " 0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ:-!'.x/*<>%_,()";
static const uint8_t FG[][7] = {
    {0, 0, 0, 0, 0, 0, 0},
    {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}, {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E},
    {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}, {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E},
    {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}, {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E},
    {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}, {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08},
    {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}, {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C},
    {0x0E, 0x11, 0x11, 0x11, 0x1F, 0x11, 0x11}, {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E},
    {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E}, {0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C},
    {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F}, {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10},
    {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F}, {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11},
    {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E}, {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C},
    {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}, {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F},
    {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11}, {0x11, 0x11, 0x19, 0x15, 0x13, 0x11, 0x11},
    {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}, {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10},
    {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D}, {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11},
    {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E}, {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04},
    {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}, {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04},
    {0x11, 0x11, 0x11, 0x15, 0x15, 0x15, 0x0A}, {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11},
    {0x11, 0x11, 0x11, 0x0A, 0x04, 0x04, 0x04}, {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F},
    {0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00}, {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00},
    {0x04, 0x04, 0x04, 0x04, 0x04, 0x00, 0x04}, {0x0C, 0x04, 0x08, 0x00, 0x00, 0x00, 0x00},
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C}, {0x00, 0x00, 0x11, 0x0A, 0x04, 0x0A, 0x11},
    {0x00, 0x01, 0x02, 0x04, 0x08, 0x10, 0x00}, {0x04, 0x15, 0x0E, 0x1B, 0x0E, 0x15, 0x04},
    {0x02, 0x04, 0x08, 0x10, 0x08, 0x04, 0x02}, {0x08, 0x04, 0x02, 0x01, 0x02, 0x04, 0x08},
    {0x18, 0x19, 0x02, 0x04, 0x08, 0x13, 0x03}, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1F},
    {0x00, 0x00, 0x00, 0x00, 0x0C, 0x04, 0x08}, {0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02},
    {0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08},
};
static void ch(int x, int y, char c, uint16_t col, int sc)
{
    c = (char)toupper((unsigned char)c);
    const char *p = strchr(FC, c);
    if (!p || !c) return;
    const uint8_t *g = FG[p - FC];
    for (int r = 0; r < 7; r++)
        for (int k = 0; k < 5; k++)
            if (g[r] & (0x10 >> k)) rect(x + k * sc, y + r * sc, sc, sc, col);
}
static int tw(const char *s, int sc) { return (int)strlen(s) * 6 * sc - sc; }
static void text(int x, int y, const char *s, uint16_t col, int sc)
{
    for (; *s; s++, x += 6 * sc) ch(x, y, *s, col, sc);
}
static void text_c(int cx, int y, const char *s, uint16_t col, int sc) { text(cx - tw(s, sc) / 2, y, s, col, sc); }

/* â•â• layout â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â• */
#define LIVE_X 190
#define LIVE_Y 255
#define LIVE_R 130
#define PX     400                         /* right panel */
#define PW     380
#define TRACK_X (PX + 20)
#define TRACK_W (PW - 40)
#define MIC_Y  220                         /* slider rows: label at y, track at y + 34 */
#define VOL_Y  305
#define BTN_Y  400
#define BTN_H  60

static int in_box(int tx, int ty, int x, int y, int w, int h) { return tx >= x && tx < x + w && ty >= y && ty < y + h; }

static void meter(int y, const char *label, int level, int peak)
{
    text(PX + 20, y, label, C_DIM, 2);
    int bx = PX + 90, bw = PW - 110, bh = 26;
    rect(bx, y - 6, bw, bh, C_PANEL);
    int fill = level * bw / 1000;
    for (int i = 0; i < fill; i += 6) {
        uint16_t c = i < bw * 6 / 10 ? C_GREEN : i < bw * 85 / 100 ? C_YELLOW : C_RED;
        rect(bx + i, y - 4, 4, bh - 4, c);
    }
    int pk = peak * bw / 1000;
    if (pk > 2) rect(bx + pk - 3, y - 6, 3, bh, C_TEXT);
}

static void slider(int y, const char *label, const char *value, int pos, int max)
{
    text(PX + 20, y, label, C_TEXT, 3);
    text(PX + PW - 20 - tw(value, 3), y, value, C_ACCENT, 3);
    int ty = y + 40;
    rect(TRACK_X, ty, TRACK_W, 10, C_PANEL);
    int k = pos * TRACK_W / max;
    rect(TRACK_X, ty, k, 10, C_ACCENT);
    disc(TRACK_X + k, ty + 5, 14, C_TEXT);
}

static void button(int x, int y, int w, const char *label, int on)
{
    rect(x, y, w, BTN_H, on ? C_ACCENT : C_PANEL);
    if (!on) frame_rect(x, y, w, BTN_H, 2, C_DIM);
    text_c(x + w / 2, y + (BTN_H - 14) / 2, label, on ? 0xFFFF : C_DIM, 2);
}

static void draw(int peak_in, int peak_out, int64_t now)
{
    rect(0, 0, W, H, C_BG);

    /* title + X */
    text(24, 20, "MEGAPHONE", C_TEXT, 4);
    text(24 + tw("MEGAPHONE", 4) + 16, 34, "MIC -> SPEAKER", C_DIM, 2);
    for (int k = 0; k < 30; k++)
        for (int d = 0; d < 4; d++) {
            px[(16 + k) * stride + 752 + k + d] = C_TEXT;
            px[(16 + k) * stride + 782 - k + d] = C_TEXT;
        }

    /* LIVE button with a ring that follows the voice */
    int live = g_live;
    int glow = live ? g_level_out * 40 / 1000 : 0;
    if (glow > 2) disc(LIVE_X, LIVE_Y, LIVE_R + glow, PAPP_RGB565(120, 30, 30));
    disc(LIVE_X, LIVE_Y, LIVE_R, live ? C_RED : C_PANEL);
    disc(LIVE_X, LIVE_Y, LIVE_R - 10, live ? PAPP_RGB565(200, 40, 40) : PAPP_RGB565(40, 52, 74));
    text_c(LIVE_X, LIVE_Y - 30, live ? "LIVE" : "OFF", 0xFFFF, 6);
    text_c(LIVE_X, LIVE_Y + 36, live ? "TAP TO MUTE" : "TAP TO TALK", live ? PAPP_RGB565(255, 200, 200) : C_DIM, 2);

    /* meters */
    meter(100, "MIC", g_level_in, peak_in);
    meter(145, "OUT", g_level_out, peak_out);

    /* sliders */
    char v[16];
    snprintf(v, sizeof v, "%d DB", g_mic_db);
    slider(MIC_Y, "MIC", v, g_mic_db, 42);
    snprintf(v, sizeof v, "%d%%", g_volume);
    slider(VOL_Y, "VOLUME", v, g_volume, 100);

    /* effect + gate buttons */
    int bw = (PW - 20 - 3 * 8) / 4;
    const char *fx[3] = { "NORMAL", "ECHO", "ROBOT" };
    for (int i = 0; i < 3; i++) button(PX + 10 + i * (bw + 8), BTN_Y, bw, fx[i], g_fx == i);
    button(PX + 10 + 3 * (bw + 8), BTN_Y, bw, "GATE", g_gate);

    /* status line under the LIVE button */
    if (g_status == 1)
        text_c(LIVE_X, 420, "NO MICROPHONE", C_RED, 3), text_c(LIVE_X, 452, "NEEDS LAUNCHER 0.34", C_DIM, 2);
    else if (g_status == 2)
        text_c(LIVE_X, 430, "NO SPEAKER", C_RED, 3);
    else if (g_feedback_ms > 0 && (now / 250000) % 2)
        text_c(LIVE_X, 430, "FEEDBACK! VOLUME DOWN", C_YELLOW, 2);
}

/* â•â• main â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â• */
int main(void)
{
    papp_surface_cfg_t cfg = { .width = W, .height = H, .format = PAPP_PIXFMT_RGB565,
                               .scale = PAPP_SCALE_FIT_ASPECT, .buffers = 2 };
    papp_surface_t *screen = papp_disp_surface_create(&cfg);
    if (!screen) return 1;

    papp_thread_cfg_t tc = { .name = "megaphone", .stack_size = 8192, .prio = PAPP_PRIO_HIGH, .core = -1 };
    papp_thread_t *audio = papp_thread_create(audio_thread, NULL, &tc);

    int touching = 0, drag = 0;               /* drag: 1 = MIC slider, 2 = VOLUME slider */
    int peak_in = 0, peak_out = 0;
    int64_t last = papp_time_us();

    while (!papp_exit_requested()) {
        int64_t now = papp_time_us();
        int dt = (int)((now - last) / 1000);
        last = now;
        if (g_feedback_ms > 0) g_feedback_ms -= dt;

        papp_touch_point_t t;
        int n = papp_disp_touch(screen, &t, 1);
        if (n > 0) {
            int tx = t.x, ty = t.y;
            if (!touching) {                  /* new press */
                drag = 0;
                if (tx > 730 && ty < 70) break;                                    /* X */
                int dx = tx - LIVE_X, dy = ty - LIVE_Y;
                if (dx * dx + dy * dy < LIVE_R * LIVE_R) g_live = !g_live;
                else if (in_box(tx, ty, PX, MIC_Y, PW, 70)) drag = 1;
                else if (in_box(tx, ty, PX, VOL_Y, PW, 70)) drag = 2;
                else if (in_box(tx, ty, PX, BTN_Y, PW, BTN_H)) {
                    int bw = (PW - 20 - 3 * 8) / 4, i = (tx - PX - 10) / (bw + 8);
                    if (i >= 0 && i < 3) g_fx = i;
                    else if (i == 3) g_gate = !g_gate;
                }
            }
            if (drag) {
                int k = tx - TRACK_X;
                k = k < 0 ? 0 : k > TRACK_W ? TRACK_W : k;
                if (drag == 1) g_mic_db = k * 42 / TRACK_W;
                else g_volume = k * 100 / TRACK_W;
            }
        } else {
            drag = 0;
        }
        touching = n > 0;

        /* peak markers fall slowly */
        int li = g_level_in, lo = g_level_out;
        peak_in = li > peak_in ? li : peak_in - 8 > 0 ? peak_in - 8 : 0;
        peak_out = lo > peak_out ? lo : peak_out - 8 > 0 ? peak_out - 8 : 0;

        px = papp_disp_lock(screen, &stride);
        draw(peak_in, peak_out, now);
        papp_disp_present(screen);
        papp_delay_ms(30);
    }

    g_quit = 1;
    if (audio) papp_thread_join(audio, 2000, NULL);
    papp_disp_surface_destroy(screen);
    return 0;
}
