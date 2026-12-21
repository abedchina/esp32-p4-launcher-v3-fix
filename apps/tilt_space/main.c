/*
 * Tilt Space - by Abed Mihilia (launcher 0.33+, IO service).
 *
 * An MPU-6050 / GY-521 on the header's I2C (VCC 3.3V, GND, SCL, SDA; address 0x68 or 0x69)
 * flies a 3D ship through space: tilt the sensor to bank and steer, shake it to BOOST.
 * Stars stream past, a planet and a nebula drift with parallax, the engines glow.
 * Bottom left: roll / pitch / turn rate / g / temperature; right: an attitude indicator.
 * ZERO = the sensor's current position becomes level (and the gyro is re-zeroed),
 * FLIP X / FLIP Y = reverse a direction if the sensor is mounted the other way.
 * No sensor: a demo flight, and the sensor is searched for every 2 seconds.
 * X (top right) or B on a gamepad exits; A = ZERO.
 */
#include "papp/papp.h"
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

PAPP_MANIFEST(.id = "abed.tiltspace", .name = "Tilt Space", .version = PAPP_APP_VERSION, .main_stack = 32768);

#define W 800
#define H 480
#define PI 3.14159265f
#define DEG (PI / 180.0f)

static uint16_t *px;
static int stride;

/* â•â• drawing â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â• */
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
static void darken(int x, int y, int w, int h)          /* half brightness: glass panels */
{
    int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y, x1 = x + w > W ? W : x + w, y1 = y + h > H ? H : y + h;
    for (int j = y0; j < y1; j++) {
        uint16_t *r = &px[j * stride];
        for (int i = x0; i < x1; i++) r[i] = (r[i] >> 1) & 0x7BEF;
    }
}
static inline void addpx(int x, int y, int r, int g, int b)   /* additive light */
{
    if ((unsigned)x >= W || (unsigned)y >= H) return;
    uint16_t *p = &px[y * stride + x];
    int c = *p;
    int R = ((c >> 11) & 31) + (r >> 3), G = ((c >> 5) & 63) + (g >> 2), B = (c & 31) + (b >> 3);
    if (R > 31) R = 31;
    if (G > 63) G = 63;
    if (B > 31) B = 31;
    *p = (uint16_t)(R << 11 | G << 5 | B);
}
static void glow(float cx, float cy, float rad, int r, int g, int b)
{
    if (rad < 1) rad = 1;
    int x0 = (int)(cx - rad), x1 = (int)(cx + rad) + 1, y0 = (int)(cy - rad), y1 = (int)(cy + rad) + 1;
    float k = 1.0f / (rad * rad);
    for (int y = y0; y <= y1; y++)
        for (int x = x0; x <= x1; x++) {
            float dx = x - cx, dy = y - cy, f = 1.0f - (dx * dx + dy * dy) * k;
            if (f <= 0) continue;
            f *= f;
            addpx(x, y, (int)(r * f), (int)(g * f), (int)(b * f));
        }
}
static void line_add(int x0, int y0, int x1, int y1, int r, int g, int b)
{
    int dx = abs(x1 - x0), dy = -abs(y1 - y0), sx = x0 < x1 ? 1 : -1, sy = y0 < y1 ? 1 : -1, e = dx + dy;
    for (int n = 0; n < 2000; n++) {
        addpx(x0, y0, r, g, b);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * e;
        if (e2 >= dy) { e += dy; x0 += sx; }
        if (e2 <= dx) { e += dx; y0 += sy; }
    }
}
static void tri(float x0, float y0, float x1, float y1, float x2, float y2, uint16_t c)
{
    float t;
#define SWP(a, b) (t = a, a = b, b = t)
    if (y1 < y0) { SWP(x0, x1); SWP(y0, y1); }
    if (y2 < y0) { SWP(x0, x2); SWP(y0, y2); }
    if (y2 < y1) { SWP(x1, x2); SWP(y1, y2); }
#undef SWP
    if (y2 - y0 < 0.01f) return;
    int ys = (int)ceilf(y0), ye = (int)ceilf(y2);
    if (ys < 0) ys = 0;
    if (ye > H) ye = H;
    for (int y = ys; y < ye; y++) {
        float xa = x0 + (y - y0) * (x2 - x0) / (y2 - y0), xb;
        if (y < y1) xb = (y1 - y0 < 0.01f) ? x1 : x0 + (y - y0) * (x1 - x0) / (y1 - y0);
        else        xb = (y2 - y1 < 0.01f) ? x1 : x1 + (y - y1) * (x2 - x1) / (y2 - y1);
        if (xa > xb) { t = xa; xa = xb; xb = t; }
        int xl = (int)ceilf(xa), xr = (int)ceilf(xb);
        if (xl < 0) xl = 0;
        if (xr > W) xr = W;
        uint16_t *row = &px[y * stride];
        for (int x = xl; x < xr; x++) row[x] = c;
    }
}

/* 5x7 font (capitals, digits, a few signs) */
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
static void text(int x, int y, const char *s, uint16_t c, int sc)
{
    for (int i = 0; s[i]; i++) ch(x + i * 6 * sc, y, s[i], c, sc);
}
static void text_in(int x, int y, int w, int h, const char *s, uint16_t c, int sc)
{
    text(x + (w - tw(s, sc)) / 2, y + (h - 7 * sc) / 2, s, c, sc);
}

#define C_WHITE PAPP_RGB565(235, 240, 250)
#define C_CYAN  PAPP_RGB565(80, 220, 255)
#define C_DIM   PAPP_RGB565(140, 160, 190)
#define C_YEL   PAPP_RGB565(255, 210, 60)
#define C_RED   PAPP_RGB565(220, 40, 50)
#define C_GREEN PAPP_RGB565(80, 230, 120)

/* â•â• background: nebula (bigger than the screen, for parallax) + planet â•â•â• */
#define BGW 960
#define BGH 600
static uint16_t *bg;
#define PR 105                                  /* planet radius */
#define PS (2 * PR + 24)                        /* planet sprite size (with its halo) */
static uint16_t *planet;                        /* 0 = transparent */

static uint32_t rng = 12345;
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }
static float frand(float a, float b) { return a + (b - a) * (rnd() & 0xFFFF) / 65535.0f; }

static void make_background(void)
{
    struct { float x, y, s, r, g, b; } blob[] = {
        {250, 180, 260, 70, 20, 110}, {420, 300, 200, 30, 40, 120}, {700, 420, 280, 90, 20, 80},
        {820, 150, 180, 20, 70, 110}, {150, 470, 220, 40, 15, 90}, {560, 120, 150, 60, 30, 120},
        {480, 380, 120, 20, 90, 120},
    };
    int nb = sizeof blob / sizeof blob[0];
    for (int y = 0; y < BGH; y++) {
        float base = (float)y / BGH;
        for (int x = 0; x < BGW; x++) {
            float r = 4 + 6 * base, g = 4 + 3 * base, b = 16 + 14 * base;
            for (int i = 0; i < nb; i++) {
                float dx = x - blob[i].x, dy = (y - blob[i].y) * 1.3f, f = 1.0f - (dx * dx + dy * dy) / (blob[i].s * blob[i].s);
                if (f > 0) { f *= f; r += blob[i].r * f; g += blob[i].g * f; b += blob[i].b * f; }
            }
            int n = (int)(rnd() & 7) - 3;             /* a little grain */
            int R = (int)r + n, G = (int)g + n, B = (int)b + n;
            R = R < 0 ? 0 : R > 255 ? 255 : R; G = G < 0 ? 0 : G > 255 ? 255 : G; B = B < 0 ? 0 : B > 255 ? 255 : B;
            bg[y * BGW + x] = PAPP_RGB565(R, G, B);
        }
    }
    for (int i = 0; i < 900; i++) {                   /* far stars, fixed */
        int x = rnd() % BGW, y = rnd() % BGH, v = 90 + rnd() % 140;
        int tint = rnd() % 3;
        bg[y * BGW + x] = PAPP_RGB565(v - (tint == 2 ? 30 : 0), v, v + (tint == 1 ? 0 : 20) > 255 ? 255 : v + (tint == 1 ? 0 : 20));
        if (v > 200 && x + 1 < BGW) bg[y * BGW + x + 1] = PAPP_RGB565(v / 2, v / 2, v / 2 + 20);
    }
}

static void make_planet(void)
{
    const float lx = -0.55f, ly = -0.45f, lz = 0.70f;     /* light from the upper left */
    for (int y = 0; y < PS; y++)
        for (int x = 0; x < PS; x++) {
            float dx = (x - PS / 2 + 0.5f) / PR, dy = (y - PS / 2 + 0.5f) / PR, d2 = dx * dx + dy * dy;
            uint16_t c = 0;
            if (d2 < 1.0f) {
                float nz = sqrtf(1.0f - d2), l = dx * lx + dy * ly + nz * lz;
                if (l < 0) l = 0;
                float band = 0.5f + 0.5f * sinf(dy * 11.0f + 1.6f * sinf(dx * 3.0f + dy * 5.0f));
                float r = 200 - 60 * band, g = 120 + 40 * band, b = 80 + 70 * band;
                float k = 0.08f + 0.92f * l;
                float rim = powf(1.0f - nz, 3.0f) * 0.9f;               /* atmosphere */
                int R = (int)(r * k + 90 * rim), G = (int)(g * k + 150 * rim), B = (int)(b * k + 255 * rim);
                R = R > 255 ? 255 : R; G = G > 255 ? 255 : G; B = B > 255 ? 255 : B;
                c = PAPP_RGB565(R, G, B) | 0x0021;
            } else if (d2 < 1.22f) {                                     /* halo */
                float f = (1.22f - d2) / 0.22f;
                f = f * f * 0.5f;
                c = PAPP_RGB565((int)(60 * f), (int)(130 * f), (int)(255 * f)) | 0x0001;
                if (f < 0.02f) c = 0;
            }
            planet[y * PS + x] = c;
        }
}

static void blit_background(int ox, int oy)
{
    if (ox < 0) ox = 0;
    if (oy < 0) oy = 0;
    if (ox > BGW - W) ox = BGW - W;
    if (oy > BGH - H) oy = BGH - H;
    for (int y = 0; y < H; y++) memcpy(&px[y * stride], &bg[(y + oy) * BGW + ox], W * 2);
}

static void blit_planet(int cx, int cy)
{
    for (int y = 0; y < PS; y++) {
        int sy = cy - PS / 2 + y;
        if ((unsigned)sy >= H) continue;
        for (int x = 0; x < PS; x++) {
            int sx = cx - PS / 2 + x;
            uint16_t c = planet[y * PS + x];
            if (!c || (unsigned)sx >= W) continue;
            float dx = (x - PS / 2 + 0.5f) / PR, dy = (y - PS / 2 + 0.5f) / PR;
            if (dx * dx + dy * dy < 1.0f) px[sy * stride + sx] = c;
            else addpx(sx, sy, ((c >> 11) & 31) << 3, ((c >> 5) & 63) << 2, (c & 31) << 3);
        }
    }
}

/* â•â• the ship â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â• */
typedef struct { float x, y, z; } v3;

static const v3 MODEL[] = {
    {0, 0, 2.1f},            /* 0 nose */
    {0, 0.38f, 0.2f},        /* 1 back of the cockpit (top) */
    {-0.38f, 0.02f, -0.7f},  /* 2 body, rear left */
    {0.38f, 0.02f, -0.7f},   /* 3 body, rear right */
    {0, -0.28f, -0.5f},      /* 4 belly */
    {-1.7f, -0.08f, -1.0f},  /* 5 left wing tip */
    {1.7f, -0.08f, -1.0f},   /* 6 right wing tip */
    {0, 0.78f, -1.05f},      /* 7 fin top */
    {0, 0.06f, -0.95f},      /* 8 tail */
    {-0.32f, 0, 0.7f},       /* 9 left wing root */
    {0.32f, 0, 0.7f},        /* 10 right wing root */
    {0, 0.22f, -0.2f},       /* 11 fin front */
    {-0.22f, 0.0f, -0.82f},  /* 12 engine left */
    {0.22f, 0.0f, -0.82f},   /* 13 engine right */
    {0, 0.42f, 0.25f},       /* 14 canopy back */
    {-0.15f, 0.27f, 0.85f},  /* 15 canopy front left */
    {0.15f, 0.27f, 0.85f},   /* 16 canopy front right */
};
#define NV (int)(sizeof MODEL / sizeof MODEL[0])

typedef struct { uint8_t a, b, c, two_sided; uint8_t r, g, bl; float bias; } face_t;
static face_t FACES[] = {
    {0, 1, 2, 0, 190, 200, 220, 0}, {0, 3, 1, 0, 190, 200, 220, 0},           /* upper hull */
    {0, 2, 4, 0, 110, 120, 140, 0}, {0, 4, 3, 0, 110, 120, 140, 0},           /* lower hull */
    {2, 8, 4, 0, 70, 75, 95, 0}, {3, 4, 8, 0, 70, 75, 95, 0},                 /* back */
    {2, 1, 8, 0, 150, 160, 185, 0}, {3, 8, 1, 0, 150, 160, 185, 0},           /* back deck */
    {9, 5, 2, 1, 50, 120, 225, 0.6f}, {10, 3, 6, 1, 50, 120, 225, 0.6f},      /* wings */
    {11, 7, 8, 1, 230, 60, 60, -0.2f},                                         /* fin */
    {14, 15, 16, 0, 60, 230, 255, -3.0f},                                      /* canopy */
};
#define NF (int)(sizeof FACES / sizeof FACES[0])

static v3 sub(v3 a, v3 b) { return (v3){a.x - b.x, a.y - b.y, a.z - b.z}; }
static v3 cross(v3 a, v3 b) { return (v3){a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
static float dot(v3 a, v3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

static void orient_faces(void)       /* every closed-hull face's normal points outwards */
{
    v3 c = {0, 0.03f, -0.1f};
    for (int i = 0; i < NF; i++) {
        face_t *f = &FACES[i];
        v3 a = MODEL[f->a], b = MODEL[f->b], d = MODEL[f->c];
        v3 n = cross(sub(b, a), sub(d, a)), m = {(a.x + b.x + d.x) / 3, (a.y + b.y + d.y) / 3, (a.z + b.z + d.z) / 3};
        if (dot(n, sub(m, c)) < 0) { uint8_t t = f->b; f->b = f->c; f->c = t; }
    }
}

#define FOCAL 430.0f
#define CX (W / 2)
#define CY (H / 2 - 60)

static bool project(v3 p, float *sx, float *sy)
{
    if (p.z < 0.2f) return false;
    *sx = CX + p.x / p.z * FOCAL;
    *sy = CY - p.y / p.z * FOCAL;
    return true;
}

static v3 rot(v3 v, float yaw, float pitch, float roll)
{
    float cy = cosf(yaw), sy = sinf(yaw), cp = cosf(pitch), sp = sinf(pitch), cr = cosf(roll), sr = sinf(roll);
    v3 a = {v.x * cy + v.z * sy, v.y, -v.x * sy + v.z * cy};               /* yaw (y)   */
    v3 b = {a.x, a.y * cp - a.z * sp, a.y * sp + a.z * cp};               /* pitch (x) */
    return (v3){b.x * cr - b.y * sr, b.x * sr + b.y * cr, b.z};           /* roll (z)  */
}

static v3 world[NV];

static void draw_ship(v3 pos, v3 cam, float yaw, float pitch, float roll, float t, float boost)
{
    for (int i = 0; i < NV; i++) {
        v3 r = rot(MODEL[i], yaw, pitch, roll);
        world[i] = (v3){r.x + pos.x - cam.x, r.y + pos.y - cam.y, r.z + pos.z - cam.z};
    }
    int order[NF], n = 0;
    float depth[NF];
    v3 L = {-0.45f, 0.75f, -0.48f};
    for (int i = 0; i < NF; i++) {
        face_t *f = &FACES[i];
        v3 a = world[f->a], b = world[f->b], c = world[f->c];
        v3 nrm = cross(sub(b, a), sub(c, a));
        v3 mid = {(a.x + b.x + c.x) / 3, (a.y + b.y + c.y) / 3, (a.z + b.z + c.z) / 3};
        if (!f->two_sided && dot(nrm, mid) >= 0) continue;          /* faces away from the camera */
        depth[i] = mid.z + f->bias;
        int k = n++;
        while (k > 0 && depth[order[k - 1]] < depth[i]) { order[k] = order[k - 1]; k--; }
        order[k] = i;
    }
    for (int k = 0; k < n; k++) {
        face_t *f = &FACES[order[k]];
        v3 a = world[f->a], b = world[f->b], c = world[f->c];
        v3 nrm = cross(sub(b, a), sub(c, a));
        float len = sqrtf(dot(nrm, nrm));
        float l = len > 0 ? dot(nrm, L) / len : 0;
        if (l < 0) l = -l;
        float k2 = 0.28f + 0.8f * l;
        if (k2 > 1.15f) k2 = 1.15f;
        int R = (int)(f->r * k2), G = (int)(f->g * k2), B = (int)(f->bl * k2);
        R = R > 255 ? 255 : R; G = G > 255 ? 255 : G; B = B > 255 ? 255 : B;
        float x0, y0, x1, y1, x2, y2;
        if (project(a, &x0, &y0) && project(b, &x1, &y1) && project(c, &x2, &y2))
            tri(x0, y0, x1, y1, x2, y2, PAPP_RGB565(R, G, B));
    }
    /* engines */
    float flick = 0.85f + 0.15f * sinf(t * 47.0f) + 0.1f * sinf(t * 31.0f);
    for (int e = 12; e <= 13; e++) {
        float sx, sy;
        if (!project(world[e], &sx, &sy)) continue;
        float s = FOCAL / world[e].z;
        glow(sx, sy, s * (0.30f + 0.30f * boost) * flick, 255, 140, 40);
        glow(sx, sy, s * 0.13f * flick, 180, 220, 255);
    }
    /* wing tip lights: red left, green right, blinking */
    if (fmodf(t, 1.2f) < 0.6f) {
        float sx, sy;
        if (project(world[5], &sx, &sy)) glow(sx, sy, 9, 255, 40, 40);
        if (project(world[6], &sx, &sy)) glow(sx, sy, 9, 40, 255, 80);
    }
}

/* â•â• stars and exhaust â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â• */
#define NSTARS 360
static v3 stars[NSTARS];
#define ZFAR 40.0f

static void star_reset(v3 *s, bool anywhere)
{
    s->x = frand(-14, 14);
    s->y = frand(-9, 9);
    s->z = anywhere ? frand(1, ZFAR) : frand(ZFAR - 4, ZFAR);
}

#define NPART 80
static struct { v3 p; float life; } part[NPART];
static int next_part;

/* â•â• MPU-6050 â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â• */
static const papp_if_io_t *io;
static int mpu = 0;                     /* its address, 0 = not found */

static bool mpu_init(void)
{
    if (!io) return false;
    static const uint8_t addrs[] = {0x68, 0x69};
    for (int i = 0; i < 2; i++) {
        uint8_t a = addrs[i];
        if (io->i2c_probe(a) != 0) continue;
        uint8_t w[2] = {0x6B, 0x00};                               /* wake up */
        if (io->i2c_write(a, w, 2) != 2) continue;
        w[0] = 0x1C; w[1] = 0x00; io->i2c_write(a, w, 2);          /* +-2 g */
        w[0] = 0x1B; w[1] = 0x00; io->i2c_write(a, w, 2);          /* +-250 deg/s */
        w[0] = 0x1A; w[1] = 0x03; io->i2c_write(a, w, 2);          /* 44 Hz filter */
        mpu = a;
        papp_log("MPU-6050 at 0x%02X\n", a);
        return true;
    }
    return false;
}

static bool mpu_read(float *ax, float *ay, float *az, float *gx, float *gy, float *gz, float *temp)
{
    uint8_t reg = 0x3B, b[14];
    if (!mpu || io->i2c_write_read(mpu, &reg, 1, b, 14) != 14) return false;
    int16_t v[7];
    for (int i = 0; i < 7; i++) v[i] = (int16_t)(b[2 * i] << 8 | b[2 * i + 1]);
    *ax = v[0] / 16384.0f; *ay = v[1] / 16384.0f; *az = v[2] / 16384.0f;
    *temp = v[3] / 340.0f + 36.53f;
    *gx = v[4] / 131.0f; *gy = v[5] / 131.0f; *gz = v[6] / 131.0f;
    return true;
}

/* â•â• HUD â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â• */
static void attitude(int cx, int cy, int R, float roll_deg, float pitch_deg)
{
    float cr = cosf(roll_deg * DEG), sr = sinf(roll_deg * DEG), off = pitch_deg * 1.6f;
    for (int y = -R; y <= R; y++) {
        int sy = cy + y;
        if ((unsigned)sy >= H) continue;
        for (int x = -R; x <= R; x++) {
            int d2 = x * x + y * y;
            if (d2 > R * R) continue;
            int sx = cx + x;
            uint16_t c;
            if (d2 > (R - 4) * (R - 4)) c = PAPP_RGB565(200, 210, 225);
            else {
                float v = -x * sr + y * cr + off;
                if (v > -1.2f && v < 1.2f) c = C_WHITE;
                else if (v < 0) c = PAPP_RGB565(40, 120, 215);
                else c = PAPP_RGB565(150, 92, 45);
            }
            px[sy * stride + sx] = c;
        }
    }
    rect(cx - 34, cy - 1, 22, 3, C_YEL);
    rect(cx + 12, cy - 1, 22, 3, C_YEL);
    rect(cx - 3, cy - 3, 6, 6, C_YEL);
}

typedef struct { int x, y, w, h; const char *label; } button_t;
static const button_t BTN_ZERO = {300, 420, 112, 46, "ZERO"};
static const button_t BTN_FX   = {422, 420, 112, 46, "FLIP X"};
static const button_t BTN_FY   = {544, 420, 112, 46, "FLIP Y"};
static const button_t BTN_EXIT = {W - 62, 10, 52, 42, "X"};

static void button(const button_t *b, uint16_t edge, bool on)
{
    darken(b->x, b->y, b->w, b->h);
    if (on) rect(b->x, b->y, b->w, b->h, PAPP_RGB565(30, 90, 120));
    frame_rect(b->x, b->y, b->w, b->h, 2, edge);
    text_in(b->x, b->y, b->w, b->h, b->label, C_WHITE, 2);
}
static bool hit(const button_t *b, int x, int y)
{
    return x >= b->x - 6 && x < b->x + b->w + 6 && y >= b->y - 6 && y < b->y + b->h + 6;
}

/* â•â• main â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â•â• */
int main(int argc, char **argv)
{
    (void)argc; (void)argv;
    papp_surface_cfg_t cfg = {.width = W, .height = H, .format = PAPP_PIXFMT_RGB565,
                              .scale = PAPP_SCALE_FIT_ASPECT, .buffers = 2};
    papp_surface_t *s = papp_disp_surface_create(&cfg);
    if (!s) { papp_log("no display\n"); return 2; }

    bg = malloc(BGW * BGH * 2);
    planet = malloc(PS * PS * 2);
    if (!bg || !planet) { papp_log("out of memory\n"); return 3; }
    rng = (uint32_t)papp_time_us() | 1;
    make_background();
    make_planet();
    orient_faces();
    for (int i = 0; i < NSTARS; i++) star_reset(&stars[i], true);

    io = papp_io();
    bool have_io = io != NULL;
    mpu_init();

    float roll = 0, pitch = 0, roll0 = 0, pitch0 = 0, gzb = 0, yaw_vis = 0;
    float ax = 0, ay = 0, az = 1, gx = 0, gy = 0, gz = 0, temp = 0, gmag = 1;
    int flipx = 1, flipy = 1, fails = 0;
    float shipx = 0, shipy = 0, boost = 0, boost_t = 0;
    bool first = true, was_down = false;
    int64_t t0 = papp_time_us(), last = t0, last_probe = t0, zero_msg = 0;
    uint32_t prev_btn = 0;
    int frames = 0, fps = 0;
    int64_t fps_t = t0;

    while (!papp_exit_requested()) {
        int64_t now = papp_time_us();
        float dt = (now - last) / 1e6f, t = (now - t0) / 1e6f;
        if (dt > 0.1f) dt = 0.1f;
        last = now;

        /* ---- sensor */
        bool do_zero = false, quiet = false;
        if (mpu && mpu_read(&ax, &ay, &az, &gx, &gy, &gz, &temp)) {
            fails = 0;
            float ar = atan2f(ay, az) / DEG, ap = atan2f(-ax, sqrtf(ay * ay + az * az)) / DEG;
            if (first) { roll = ar; pitch = ap; first = false; do_zero = quiet = true; }
            roll = 0.95f * (roll + gx * dt) + 0.05f * ar;
            pitch = 0.95f * (pitch + gy * dt) + 0.05f * ap;
            gmag = sqrtf(ax * ax + ay * ay + az * az);
            if (fabsf(gmag - 1.0f) > 0.45f) boost_t = 1.2f;            /* shake = boost */
        } else if (mpu && ++fails > 10) {
            papp_log("MPU-6050 lost\n");
            mpu = 0; first = true;
        }
        if (!mpu && have_io && now - last_probe > 2000000) { last_probe = now; if (mpu_init()) first = true; }

        /* ---- input */
        papp_touch_point_t tp[2];
        int nt = papp_disp_touch(s, tp, 2);
        if (nt > 0 && !was_down) {
            int x = tp[0].x, y = tp[0].y;
            if (hit(&BTN_EXIT, x, y)) break;
            if (hit(&BTN_ZERO, x, y)) do_zero = true;
            if (hit(&BTN_FX, x, y)) flipx = -flipx;
            if (hit(&BTN_FY, x, y)) flipy = -flipy;
        }
        was_down = nt > 0;
        papp_gamepad_t gp;
        if (papp_input_gamepad(0, &gp)) {
            uint32_t p = gp.buttons & ~prev_btn;
            prev_btn = gp.buttons;
            if (p & PAPP_BTN_B) break;
            if (p & PAPP_BTN_A) do_zero = true;
        }
        if (do_zero && mpu) {
            roll0 = roll; pitch0 = pitch;
            float sum = 0; int n = 0;
            for (int i = 0; i < 20; i++) {
                float a1, a2, a3, g1, g2, g3, tt;
                if (mpu_read(&a1, &a2, &a3, &g1, &g2, &g3, &tt)) { sum += g3; n++; }
                papp_delay_ms(3);
            }
            if (n) gzb = sum / n;
            if (!quiet) zero_msg = now;
        }

        /* ---- flight */
        float r_in, p_in, turn;
        if (mpu) {
            r_in = (roll - roll0) * flipx;
            p_in = (pitch - pitch0) * flipy;
            turn = gz - gzb;
        } else {
            r_in = 30 * sinf(t * 0.7f);
            p_in = 14 * sinf(t * 0.45f + 1);
            turn = 25 * cosf(t * 0.7f);
            gmag = 1;
        }
        float rc = r_in > 60 ? 60 : r_in < -60 ? -60 : r_in, pc = p_in > 40 ? 40 : p_in < -40 ? -40 : p_in;
        float tx = rc / 40.0f * 2.6f, ty = -pc / 30.0f * 1.3f;
        tx = tx > 2.8f ? 2.8f : tx < -2.8f ? -2.8f : tx;
        ty = ty > 1.4f ? 1.4f : ty < -1.4f ? -1.4f : ty;
        float k = dt * 3.5f > 1 ? 1 : dt * 3.5f;
        float vx = (tx - shipx);
        shipx += vx * k;
        shipy += (ty - shipy) * k;
        yaw_vis += turn * DEG * dt * 0.6f;
        yaw_vis -= yaw_vis * (dt * 1.2f > 1 ? 1 : dt * 1.2f);
        yaw_vis = yaw_vis > 0.6f ? 0.6f : yaw_vis < -0.6f ? -0.6f : yaw_vis;
        if (boost_t > 0) boost_t -= dt;
        float bt = boost_t > 0 ? 1.0f : 0.0f;
        boost += (bt - boost) * (dt * 4 > 1 ? 1 : dt * 4);
        float speed = 14.0f + 34.0f * boost;

        v3 ship = {shipx, -2.0f + shipy, 6.2f};
        v3 cam = {shipx * 0.55f, shipy * 0.5f, 0};
        float bank = -rc * DEG, nose = -0.35f + pc * DEG * 0.8f, yaw = vx * 0.18f + yaw_vis;

        /* ---- draw */
        px = papp_disp_lock(s, &stride);
        blit_background((BGW - W) / 2 - (int)(shipx * 18), (BGH - H) / 2 + (int)(shipy * 18));
        blit_planet(615 - (int)(shipx * 28), 120 + (int)(shipy * 22));

        /* stars: stream towards us, the field leans with the ship */
        float cb = cosf(bank * 0.3f), sb = sinf(bank * 0.3f);
        for (int i = 0; i < NSTARS; i++) {
            v3 *st = &stars[i];
            float oz = st->z;
            st->z -= speed * dt;
            if (st->z < 0.6f) { star_reset(st, false); continue; }
            float x1 = CX + (st->x - cam.x) / st->z * FOCAL - CX, y1 = CY - (st->y - cam.y) / st->z * FOCAL - CY;
            float x0 = CX + (st->x - cam.x) / (oz + speed * 0.02f) * FOCAL - CX, y0 = CY - (st->y - cam.y) / (oz + speed * 0.02f) * FOCAL - CY;
            int X1 = CX + (int)(x1 * cb - y1 * sb), Y1 = CY + (int)(x1 * sb + y1 * cb);
            int X0 = CX + (int)(x0 * cb - y0 * sb), Y0 = CY + (int)(x0 * sb + y0 * cb);
            if ((unsigned)X1 >= W || (unsigned)Y1 >= H) { if (st->z < ZFAR - 6) star_reset(st, false); continue; }
            float b = 1.0f - st->z / ZFAR;
            int v = (int)(255 * b * b) + 20;
            v = v > 255 ? 255 : v;
            line_add(X0, Y0, X1, Y1, v * 3 / 4, v * 7 / 8, v);
            if (st->z < 8) glow(X1, Y1, 2.5f, v, v, v);
        }

        /* exhaust particles: born at the engines, blown back towards us */
        for (int e = 0; e < 2; e++) {
            v3 r = rot(MODEL[12 + e], yaw, nose, bank);
            part[next_part].p = (v3){r.x + ship.x + frand(-0.05f, 0.05f), r.y + ship.y + frand(-0.05f, 0.05f), r.z + ship.z};
            part[next_part].life = 1.0f;
            next_part = (next_part + 1) % NPART;
        }
        for (int i = 0; i < NPART; i++) {
            if (part[i].life <= 0) continue;
            part[i].life -= dt * 2.2f;
            part[i].p.z -= (6 + speed * 0.3f) * dt;
            v3 q = sub(part[i].p, cam);
            float sx, sy;
            if (part[i].life > 0 && project(q, &sx, &sy)) {
                float L = part[i].life;
                glow(sx, sy, FOCAL / q.z * 0.18f * (0.5f + L), (int)(255 * L), (int)(120 * L), (int)(40 * L + 60 * boost * L));
            }
        }

        draw_ship(ship, cam, yaw, nose, bank, t, boost);

        /* HUD */
        text(18, 16, "TILT SPACE", C_CYAN, 3);
        char b[64];
        if (!have_io) text(18, 48, "NEEDS LAUNCHER 0.33 OR NEWER", C_RED, 2);
        else if (mpu) { snprintf(b, sizeof b, "MPU-6050 OK  0X%02X", mpu); text(18, 48, b, C_GREEN, 2); }
        else text(18, 48, "NO SENSOR - DEMO FLIGHT", C_YEL, 2);
        if (++frames, now - fps_t > 5000000) {
            fps = frames / 5;
            papp_log("%d fps, sensor %s\n", fps, mpu ? "ok" : "none");
            frames = 0; fps_t = now;
        }
        button(&BTN_EXIT, C_RED, false);

        darken(12, 300, 270, 168);
        frame_rect(12, 300, 270, 168, 2, PAPP_RGB565(60, 90, 130));
        int ri = (int)roundf(r_in), pi_ = (int)roundf(p_in), ti = (int)roundf(turn);
        snprintf(b, sizeof b, "ROLL  %4d", ri);  text(26, 314, b, C_WHITE, 2);
        snprintf(b, sizeof b, "PITCH %4d", pi_); text(26, 340, b, C_WHITE, 2);
        snprintf(b, sizeof b, "TURN  %4d", ti);  text(26, 366, b, C_WHITE, 2);
        int gi = (int)roundf(gmag * 100);
        snprintf(b, sizeof b, "G     %d.%02d", gi / 100, gi % 100); text(26, 392, b, boost > 0.5f ? C_YEL : C_WHITE, 2);
        if (mpu) {
            int te = (int)roundf(temp * 10);
            snprintf(b, sizeof b, "TEMP  %d.%d C", te / 10, abs(te % 10)); text(26, 418, b, C_WHITE, 2);
        }
        text(26, 444, boost > 0.5f ? "BOOST!" : "SHAKE = BOOST", boost > 0.5f ? C_YEL : C_DIM, 2);

        attitude(W - 92, 330, 64, r_in, p_in);
        button(&BTN_ZERO, C_CYAN, false);
        button(&BTN_FX, C_CYAN, flipx < 0);
        button(&BTN_FY, C_CYAN, flipy < 0);

        if (mpu && t < 6) text_in(0, 88, W, 30, "TILT THE SENSOR TO FLY - ZERO = LEVEL", C_WHITE, 2);
        if (!mpu && have_io) {
            darken(220, 96, 360, 60);
            text_in(220, 100, 360, 24, "CONNECT THE MPU-6050:", C_YEL, 2);
            text_in(220, 126, 360, 24, "VCC 3.3V  GND  SCL  SDA", C_WHITE, 2);
        }
        if (zero_msg && now - zero_msg < 1200000) text_in(0, 88, W, 30, "LEVEL SET", C_GREEN, 3);

        papp_disp_present(s);
    }
    papp_disp_surface_destroy(s);
    free(bg);
    free(planet);
    return 0;
}
