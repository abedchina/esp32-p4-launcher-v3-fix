/*
 * p4.camera + p4.zone for Developer Mode: photos on the card and a guarded zone.
 *
 * Two programs (the usual way):
 *   p4.zone.setup()       # code 1: mark the dangerous place with a finger, ONE photo (3-2-1), saved
 *   p4.zone.guard()       # code 2: a PERSON whose feet are in the place = alarm (entered() etc.);
 *                         # nothing while the camera does not see what the photo shows (ready())
 *   p4.zone.people()      # people the model sees now
 *   p4.zone.sound(False)  # no siren (default True: a siren on the speaker while someone is inside)
 *   p4.zone.siren(2)      # the siren for 2 s now (try the speaker / volume)
 * guard() uses Espressif's pedestrian model: /sd/models/person.espdl + person.txt (task=pico).
 *
 * Any change in the zone instead of people (no model):
 *   import p4
 *   p4.camera.on()                            # live picture on the board's screen
 *   p4.camera.save("photo1")                  # /sd/zones/photo1.jpg (to look at) + photo1.ref (to compare)
 *   p4.camera.photos()                        # ['photo1', ...]
 *   p4.zone.setup()                           # mark the place with a finger, photo (3, 2, 1), guard;
 *                                             # ONE photo only: /sd/zones is emptied first
 *   p4.zone.watch()                           # guard again with that photo and place
 *   p4.zone.watch("photo1")                   # the zone saved for photo1, or draw it now with a finger
 *   p4.zone.watch("photo1", 200, 150, 240, 180)   # x, y, w, h on the 640 x 480 picture (saved too)
 *   p4.zone.entered()                         # True ONCE each time something comes into the zone
 *   p4.zone.inside()   p4.zone.left()   p4.zone.amount()    # amount = % of the zone that changed
 *   p4.zone.sensitivity(50)                   # 0..100: higher = smaller changes count
 *   p4.zone.stop()
 *
 * Inside the zone the live picture is compared with the photo (grey, 160 x 120 cells of 4 x 4
 * pixels; the camera's own brightness change is fitted out first: cur = a * photo + b), and only
 * lumps of changed cells count, so ANY thing that comes in counts:
 * a hand, a ball, a cat. The camera must not move after the photo. Slow light changes are
 * followed while the zone is quiet. Everything that touches the camera runs in the screen
 * thread: port/modp4.c calls dm_zone_frame() for every new frame and dm_zone_draw() on top.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "py/runtime.h"
#include "py/mperrno.h"
#include "papp/papp.h"
#include "devmode.h"

#define CW 640
#define CH 480
#define GW 160                                  /* compare grid: 4 x 4 pixels per cell */
#define GH 120
#define ZDIR "/sd/zones"
#define IN_FRAMES  3                            /* frames with a change before "inside" */
#define OUT_FRAMES 8                            /* quiet frames before "left" */

static uint16_t *s_ref;                         /* the photo, grey * 16 (slowly follows the light) */
static uint8_t s_mask[GW * GH];                 /* changed cells of the last frame (for the screen) */
static volatile bool s_watch, s_drawing, s_busy;
static volatile int s_zx, s_zy, s_zw, s_zh;
static char s_name[32];
static volatile int s_sens = 50;
static volatile bool s_in;
static int s_hit, s_quiet;
static volatile uint32_t s_ev_in, s_ev_out;
static uint32_t s_took_in, s_took_out;
static volatile int s_amount10;                 /* changed part of the zone, 0.1 % */
static int64_t s_big_since;                     /* most of the zone changed since: camera moved? */

static volatile int s_save_req;                 /* 1 asked, 2 done, -1 failed */
static char s_save_name[32];

/* p4.camera.jpeg(): the camera's own JPEG of the newest frame, handed to Python in memory
 * (live video over Wi-Fi, nothing on the card). Taken in the screen thread like everything
 * else that touches the camera. */
#define JPG_MAX (512 * 1024)
static uint8_t *s_jpg;                          /* JPG_MAX, allocated by the first jpeg() */
static volatile int s_jpg_req;                  /* 1 asked, 2 ready, -1 failed */
static volatile int s_jpg_len;
static uint32_t s_jpg_seq;

static volatile int d_x0, d_y0, d_x1, d_y1;     /* the zone being drawn with a finger */
static volatile bool d_down;
static volatile int s_count;                    /* setup(): 3, 2, 1 before the photo (0 = none) */

/* guard(): people (Espressif's pedestrian model, /sd/models/person.espdl) whose FEET are in the
 * zone; nothing at all while the camera does not see what the photo shows (moved / turned) */
static volatile bool s_guard;
static volatile int s_place = -1;               /* 1 in place, 0 moved, -1 not checked yet */
static int s_place_votes;
static int64_t s_place_t;
static volatile float s_place_ncc;
static uint32_t s_seen_seq;
static float s_people[8][5];
static volatile int s_np;
#define AW 80                                   /* place check: 80 x 60 grey, shifts up to +-10 (80 px) */
#define AH 60
#define ASH 10
static volatile int s_offx, s_offy;             /* how far the picture moved against the photo (px):
                                                 * the zone moves with it, so it stays on the same spot */

static inline int grey565(uint16_t p)
{
    return (((p >> 11) & 31) * 8 * 77 + ((p >> 5) & 63) * 4 * 150 + (p & 31) * 8 * 29) >> 8;
}

static inline int cell_grey(const uint16_t *px, int stride, int gx, int gy)
{
    const uint16_t *r1 = &px[(gy * 4 + 1) * stride + gx * 4], *r3 = &px[(gy * 4 + 3) * stride + gx * 4];
    return (grey565(r1[1]) + grey565(r1[3]) + grey565(r3[1]) + grey565(r3[3])) >> 2;
}

static void path_of(const char *name, const char *ext, char *out, size_t n)
{
    snprintf(out, n, ZDIR "/%s.%s", name, ext);
}

static bool write_file(const char *path, const void *data, size_t len)
{
    const papp_if_fs_t *fs = papp_fs();
    papp_file_t *f = fs ? fs->open(path, "wb") : NULL;
    if (!f) return false;
    bool ok = fs->write(f, data, len) == len;
    fs->close(f);
    return ok;
}

static long read_file(const char *path, void *data, size_t max)
{
    const papp_if_fs_t *fs = papp_fs();
    papp_file_t *f = fs ? fs->open(path, "rb") : NULL;
    if (!f) return -1;
    long n = (long)fs->read(f, data, max);
    fs->close(f);
    return n;
}

/* ── screen thread ──────────────────────────────────────────────────────── */

static void do_save(const uint16_t *px, int stride)
{
    char path[64];
    bool ok = false;
    const papp_if_cam_t *cam = papp_cam();
    uint32_t max = 400 * 1024, seq = 0;
    uint8_t *jpg = papp_alloc(max, PAPP_MEM_LARGE, 64);
    uint8_t *g = papp_alloc(GW * GH, PAPP_MEM_ANY, 0);
    if (cam && jpg && g) {
        int n = cam->jpeg(jpg, max, &seq, 500);
        path_of(s_save_name, "jpg", path, sizeof path);
        ok = n > 0 && write_file(path, jpg, (size_t)n);
        for (int y = 0; y < GH; y++)
            for (int x = 0; x < GW; x++) g[y * GW + x] = (uint8_t)cell_grey(px, stride, x, y);
        path_of(s_save_name, "ref", path, sizeof path);
        ok = ok && write_file(path, g, GW * GH);
    }
    papp_free(jpg);
    papp_free(g);
    s_save_req = ok ? 2 : -1;
}

/* does the camera see what the photo shows? The best shift of the picture against the photo
 * (normalised correlation, so light does not matter). Where the model sees people is left out:
 * the kids walking through the room are not the room. -> 1 in place, 0 not, 2 not sure (keep). */
#define PLACE_GOOD 0.45f
#define PLACE_BAD  0.30f
static int place_check(const uint16_t *px, int stride)
{
    /* whole numbers only: the P4 has no hardware for double, and this runs in the screen thread */
    static uint8_t cur[AW * AH], ref[AW * AH], skip[AW * AH];
    for (int y = 0; y < AH; y++)
        for (int x = 0; x < AW; x++) {
            int c = 0, r = 0;
            for (int k = 0; k < 4; k++) {
                int gx = x * 2 + (k & 1), gy = y * 2 + (k >> 1);
                c += cell_grey(px, stride, gx, gy);
                r += s_ref[gy * GW + gx] >> 4;
            }
            cur[y * AW + x] = (uint8_t)(c >> 2);
            ref[y * AW + x] = (uint8_t)(r >> 2);
        }
    memset(skip, 0, sizeof skip);
    const int cw = CW / AW, ch = CH / AH;
    for (int i = 0; i < s_np; i++) {                      /* people (a bit bigger) are left out */
        int x0 = (int)(s_people[i][0] - s_people[i][2] * 0.1f) / cw, y0 = (int)(s_people[i][1] - s_people[i][3] * 0.1f) / ch;
        int x1 = (int)(s_people[i][0] + s_people[i][2] * 1.1f) / cw, y1 = (int)(s_people[i][1] + s_people[i][3] * 1.1f) / ch;
        for (int y = y0 < 0 ? 0 : y0; y <= y1 && y < AH; y++)
            for (int x = x0 < 0 ? 0 : x0; x <= x1 && x < AW; x++) skip[y * AW + x] = 1;
    }
    float best = -2;
    int bx = 99, by = 99;
    for (int dy = -ASH; dy <= ASH; dy++)
        for (int dx = -ASH; dx <= ASH; dx++) {
            int32_t sa = 0, saa = 0, sb = 0, sbb = 0, sab = 0, n = 0;
            for (int y = ASH; y < AH - ASH; y++) {
                const uint8_t *ra = &ref[y * AW + ASH], *rb = &cur[(y + dy) * AW + ASH + dx];
                const uint8_t *sk = &skip[(y + dy) * AW + ASH + dx];
                for (int x = 0; x < AW - 2 * ASH; x++) {
                    if (sk[x]) continue;
                    int a = ra[x], b = rb[x];
                    sa += a; saa += a * a; sb += b; sbb += b * b; sab += a * b; n++;
                }
            }
            if (n < 300) continue;                        /* most of the picture hidden: no answer */
            float va = (float)n * saa - (float)sa * sa, vb = (float)n * sbb - (float)sb * sb;
            float ncc = va > 1 && vb > 1 ? ((float)n * sab - (float)sa * sb) / sqrtf(va * vb) : 0;
            if (ncc > best) { best = ncc; bx = dx; by = dy; }
        }
    s_place_ncc = best;
    if (best < -1) return 2;
    bool inner = abs(bx) < ASH && abs(by) < ASH;
    /* a good match not at the edge of the search = the same view, maybe moved a little:
     * the zone follows the picture (cur at y + dy shows what the photo has at y) */
    if (best >= PLACE_GOOD && inner) { s_offx = bx * cw; s_offy = by * ch; return 1; }
    if (best < PLACE_BAD || !inner) return 0;
    return 2;
}

/* the siren on the board's speaker while a person is in the zone (p4.zone.sound(False) = silent):
 * its own thread, so the screen never waits for the audio */
static papp_thread_t *s_snd_th;
static volatile bool s_snd_run, s_snd_on = true;
static volatile int64_t s_siren_until;          /* p4.zone.siren(seconds): a test of the speaker */

static int siren_thread(void *arg)
{
    (void)arg;
    uint32_t rate = papp_audio_output_rate();
    if (!rate) return 0;
    papp_audio_cfg_t cfg = { .rate = rate, .channels = 1, .format = PAPP_AUDIO_S16, .latency_ms = 60 };
    papp_audio_stream_t *st = papp_audio_open(&cfg);
    if (!st) return 0;
    static int16_t buf[480];
    float ph = 0;
    uint32_t t = 0;
    bool was = false;
    while (s_snd_run) {
        if (!((s_guard && s_in && s_snd_on) || papp_time_us() < s_siren_until)) {
            if (was) { papp_audio_clear(st); was = false; }
            papp_delay_ms(20);
            continue;
        }
        was = true;
        for (int i = 0; i < 480; i++, t++) {             /* 700 -> 1300 -> 700 Hz every second */
            float u = (float)(t % rate) / rate, f = 700 + 600 * (u < 0.5f ? u * 2 : 2 - u * 2);
            ph += 6.2831853f * f / rate;
            if (ph > 6.2831853f) ph -= 6.2831853f;
            buf[i] = (int16_t)(sinf(ph) * 14000);
        }
        papp_audio_write(st, buf, 480, 50);
    }
    papp_audio_close(st);
    return 0;
}

static void siren_start(void)
{
    if (s_snd_th) return;
    s_snd_run = true;
    papp_thread_cfg_t tc = { .name = "siren", .stack_size = 4096, .prio = PAPP_PRIO_NORMAL, .core = -1 };
    s_snd_th = papp_thread_create(siren_thread, NULL, &tc);
}

static void siren_stop(void)
{
    s_snd_run = false;
    if (s_snd_th) papp_thread_join(s_snd_th, 1000, NULL);
    s_snd_th = NULL;
}

#define GUARD_OUT_US 2500000                    /* a person counts as gone after 2.5 s not seen in the zone:
                                                 * the model misses a bending / turning child now and then */
static int64_t s_last_hit_t;

static void guard_frame(const uint16_t *px, int stride)
{
    int64_t now = papp_time_us();
    if (s_in && s_place == 1 && now - s_last_hit_t > GUARD_OUT_US) { s_in = false; s_ev_out++; }
    if (now - s_place_t > 700000) {                       /* the camera's place, ~1.5 times a second */
        s_place_t = now;
        int r = place_check(px, stride);                  /* 1 in place, 0 not, 2 not sure */
        if (r == 2) s_place_votes = 0;                    /* not sure: keep what we had */
        else if (s_place < 0) s_place = r;
        else if (r == s_place) s_place_votes = 0;
        else if (r == 1) { s_place = 1; s_place_votes = 0; }          /* back in place: at once */
        else if (++s_place_votes >= 3) { s_place = 0; s_place_votes = 0; }   /* lost: 3 bad checks (~2 s) */
    }
    float b[8][5];
    uint32_t seq;
    int n = dm_ai_people(b, 8, &seq);
    if (n < 0 || seq == s_seen_seq) return;               /* no new result of the person model */
    s_seen_seq = seq;
    memcpy(s_people, b, sizeof(float) * 5 * (size_t)n);
    s_np = n;
    if (s_place != 1) {                                   /* camera not in place: do nothing */
        if (s_in) { s_in = false; s_ev_out++; }
        s_hit = s_quiet = 0;
        return;
    }
    bool hit = false;
    int zx = s_zx + s_offx, zy = s_zy + s_offy;           /* the zone where the place is now */
    for (int i = 0; i < n; i++) {
        float fx = b[i][0] + b[i][2] / 2, fy = b[i][1] + b[i][3];   /* the feet: bottom middle */
        if (fx >= zx && fx < zx + s_zw && fy >= zy && fy < zy + s_zh + 12) hit = true;
    }
    if (hit) {                                            /* in: 2 results in a row; one message per entry */
        s_last_hit_t = now;
        if (++s_hit >= 2 && !s_in) { s_in = true; s_ev_in++; }
    } else s_hit = 0;                                     /* out: only after GUARD_OUT_US without it */
}

void dm_zone_frame(const uint16_t *px, int stride)
{
    __atomic_store_n(&s_busy, true, __ATOMIC_SEQ_CST);
    if (s_save_req == 1) do_save(px, stride);
    if (s_jpg_req == 1 && s_jpg) {                        /* a new frame just came: its JPEG is there */
        const papp_if_cam_t *cam = papp_cam();
        int n = cam ? cam->jpeg(s_jpg, JPG_MAX, &s_jpg_seq, 30) : -1;
        if (n > 0) { s_jpg_len = n; s_jpg_req = 2; }
        else if (n < 0) s_jpg_req = -1;                   /* 0 = not yet: the next frame tries again */
    }
    if (s_guard && s_ref) guard_frame(px, stride);
    if (s_watch && !s_drawing && s_ref) {
        int x0 = s_zx / 4, y0 = s_zy / 4, x1 = (s_zx + s_zw) / 4, y1 = (s_zy + s_zh) / 4;
        if (x1 > GW) x1 = GW;
        if (y1 > GH) y1 = GH;
        static uint8_t cur[GW * GH], raw[GW * GH];
        float sc = 0, sr = 0, srr = 0, src = 0;
        long n = 0;
        for (int y = y0; y < y1; y++)
            for (int x = x0; x < x1; x++) {
                int c = cell_grey(px, stride, x, y);
                float r = s_ref[y * GW + x] / 16.0f;
                cur[y * GW + x] = (uint8_t)c;
                sc += c; sr += r; srr += r * r; src += r * c; n++;
            }
        if (n > 0) {
            /* the camera sets its brightness by the WHOLE picture (someone moving anywhere in it):
             * the zone then looks like  cur = a * photo + b.  Fit a and b and compare after that,
             * so only what is really different counts. */
            float mr = sr / n, mc = sc / n, vr = srr / n - mr * mr, a, b;
            if (vr > 30) { a = (src / n - mr * mc) / vr; b = mc - a * mr; }
            else { a = mr > 1 ? mc / mr : 1; b = 0; }    /* a plain zone: brightness only */
            if (a < 0.4f) a = 0.4f;
            if (a > 2.5f) a = 2.5f;
            if (vr <= 30 || a == 0.4f || a == 2.5f) b = mc - a * mr;
            int thr = 12 + (100 - s_sens) * 45 / 100, changed = 0;
            for (int y = y0; y < y1; y++)
                for (int x = x0; x < x1; x++) {
                    float d = cur[y * GW + x] - (a * s_ref[y * GW + x] / 16.0f + b);
                    raw[y * GW + x] = d > thr || d < -thr;
                }
            /* a thing that comes in is a lump of changed cells: a cell counts with 3+ changed
             * neighbours; scattered cells (noise, flicker) do not */
            for (int y = y0; y < y1; y++)
                for (int x = x0; x < x1; x++) {
                    int k = 0;
                    if (raw[y * GW + x])
                        for (int dy = -1; dy <= 1; dy++)
                            for (int dx = -1; dx <= 1; dx++) {
                                int xx = x + dx, yy = y + dy;
                                if ((dx || dy) && xx >= x0 && xx < x1 && yy >= y0 && yy < y1) k += raw[yy * GW + xx];
                            }
                    bool ch = raw[y * GW + x] && k >= 3;
                    s_mask[y * GW + x] = ch;
                    changed += ch;
                }
            int need = (int)(n / 200) + 3;              /* 0.5 % of the zone: a small thing counts */
            s_amount10 = (int)(changed * 1000 / n);
            bool hit = changed >= need;
            if (hit) { s_quiet = 0; if (++s_hit >= IN_FRAMES && !s_in) { s_in = true; s_ev_in++; } }
            else { s_hit = 0; if (s_in && ++s_quiet >= OUT_FRAMES) { s_in = false; s_ev_out++; } }
            if (!hit && !s_in)                          /* quiet: follow slow light changes */
                for (int y = y0; y < y1; y++)
                    for (int x = x0; x < x1; x++) {
                        int r = s_ref[y * GW + x];
                        s_ref[y * GW + x] = (uint16_t)(r + (((cur[y * GW + x] << 4) - r) >> 6));
                    }
            int64_t now = papp_time_us();
            if (s_amount10 < 600) s_big_since = 0;
            else if (!s_big_since) s_big_since = now;
        }
    }
    __atomic_store_n(&s_busy, false, __ATOMIC_SEQ_CST);
}

static void frame4(void (*rect)(int, int, int, int, uint16_t), int x, int y, int w, int h, int t, uint16_t c)
{
    if (w <= 0 || h <= 0) return;
    rect(x, y, w, t, c); rect(x, y + h - t, w, t, c); rect(x, y, t, h, c); rect(x + w - t, y, t, h, c);
}

void dm_zone_draw(uint16_t *px, int stride, void (*rect)(int, int, int, int, uint16_t),
                  void (*text)(int, int, const char *, uint16_t, int))
{
    int64_t now = papp_time_us();
    if (s_drawing) {                                      /* draw the zone with a finger */
        rect(0, 0, CW, 66, 0x0000);
        text(10, 6, "MARK THE DANGEROUS PLACE:", PAPP_RGB565(255, 220, 60), 3);
        text(10, 38, "DRAG YOUR FINGER OVER IT ON THIS SCREEN", 0xFFFF, 2);
        if (d_down) {
            int x = d_x0 < d_x1 ? d_x0 : d_x1, y = d_y0 < d_y1 ? d_y0 : d_y1;
            frame4(rect, x, y, abs(d_x1 - d_x0), abs(d_y1 - d_y0), 4, PAPP_RGB565(255, 220, 60));
        }
        return;
    }
    if (s_count > 0) {                                    /* setup(): photo in 3, 2, 1 */
        frame4(rect, s_zx, s_zy, s_zw, s_zh, 4, PAPP_RGB565(255, 220, 60));
        char b[40];
        snprintf(b, sizeof b, "PHOTO IN %d - HANDS OUT", s_count);
        rect(0, 0, CW, 44, 0x0000);
        text(10, 8, b, PAPP_RGB565(255, 220, 60), 4);
        return;
    }
    if (s_guard) {
        if (s_place == 0 && s_ref) {                      /* moved: the photo over the picture, to line it up */
            for (int y = 0; y < CH; y += 2)
                for (int x = (y >> 1) & 1; x < CW; x += 2) {
                    int g = s_ref[(y / 4) * GW + x / 4] >> 4;
                    px[y * stride + x] = (uint16_t)(((g >> 3) << 11) | ((g >> 2) << 5) | (g >> 3));
                }
        }
        int n = s_np;
        for (int i = 0; i < n && s_place == 1; i++) {     /* the feet of every person */
            int fx = (int)(s_people[i][0] + s_people[i][2] / 2), fy = (int)(s_people[i][1] + s_people[i][3]);
            if (fy > CH - 8) fy = CH - 8;
            if (fx >= 8 && fx < CW - 8 && fy >= 8) frame4(rect, fx - 8, fy - 8, 16, 16, 4, PAPP_RGB565(255, 220, 60));
        }
        bool in = s_in, blink = (now / 250000) & 1;
        uint16_t c = s_place != 1 ? PAPP_RGB565(150, 150, 150)
                   : in ? (blink ? PAPP_RGB565(255, 30, 30) : 0xFFFF) : PAPP_RGB565(60, 230, 90);
        frame4(rect, s_zx + s_offx, s_zy + s_offy, s_zw, s_zh, 4, c);   /* moved with the picture */
        const char *t = s_place < 0 ? "CHECKING THE CAMERA..." : s_place == 0 ? "CAMERA NOT IN PLACE - TURN IT BACK"
                      : in ? "ALARM! A PERSON IN THE ZONE" : "GUARDING";
        uint16_t bg = s_place == 0 ? PAPP_RGB565(160, 100, 0) : in ? PAPP_RGB565(200, 0, 0) : 0x0000;
        rect(0, 0, CW, 40, bg);
        text(10, 10, t, 0xFFFF, 2);
        return;
    }
    if (!s_watch) return;
    if (s_big_since && now - s_big_since > 2000000 && s_ref) {   /* camera moved? show the photo to line up */
        for (int y = 0; y < CH; y += 2)
            for (int x = (y >> 1) & 1; x < CW; x += 2) {
                int g = s_ref[(y / 4) * GW + x / 4] >> 4;
                px[y * stride + x] = (uint16_t)(((g >> 3) << 11) | ((g >> 2) << 5) | (g >> 3));
            }
        rect(0, 0, CW, 40, 0x0000);
        text(10, 8, "CAMERA MOVED? LINE IT UP WITH THE PHOTO", PAPP_RGB565(255, 200, 60), 2);
    }
    int x0 = s_zx / 4, y0 = s_zy / 4, x1 = (s_zx + s_zw) / 4, y1 = (s_zy + s_zh) / 4;
    for (int y = y0; y < y1 && y < GH; y++)               /* what changed: red dots */
        for (int x = x0; x < x1 && x < GW; x++)
            if (s_mask[y * GW + x]) rect(x * 4 + 1, y * 4 + 1, 2, 2, PAPP_RGB565(255, 40, 40));
    bool in = s_in, blink = (now / 250000) & 1;
    uint16_t c = in ? (blink ? PAPP_RGB565(255, 30, 30) : PAPP_RGB565(255, 255, 255)) : PAPP_RGB565(60, 230, 90);
    frame4(rect, s_zx, s_zy, s_zw, s_zh, 4, c);
    char b[48];
    snprintf(b, sizeof b, in ? "ALARM! %s" : "ZONE %s", s_name);
    rect(s_zx, s_zy - 26 < 0 ? s_zy : s_zy - 26, (int)strlen(b) * 12 + 10, 24, in ? PAPP_RGB565(200, 0, 0) : 0x0000);
    text(s_zx + 5, (s_zy - 26 < 0 ? s_zy : s_zy - 26) + 5, b, 0xFFFF, 2);
}

/* touches on the picture (the UI thread) */
void dm_zone_touch(bool down, int x, int y)
{
    if (!s_drawing) { d_down = false; return; }
    if (down && x < CW && y < CH) {
        if (!d_down) { d_x0 = x; d_y0 = y; d_down = true; }
        d_x1 = x; d_y1 = y;
    } else if (!down && d_down) {
        d_down = false;
        int zx = d_x0 < d_x1 ? d_x0 : d_x1, zy = d_y0 < d_y1 ? d_y0 : d_y1;
        int zw = abs(d_x1 - d_x0), zh = abs(d_y1 - d_y0);
        if (zw >= 24 && zh >= 24) { s_zx = zx; s_zy = zy; s_zw = zw; s_zh = zh; s_drawing = false; }
    }
}

bool dm_zone_active(void) { return s_watch || s_drawing || s_guard; }

void dm_zone_stop(void)
{
    s_watch = false;
    s_drawing = false;
    s_guard = false;
    siren_stop();
    s_place = -1; s_place_votes = 0; s_np = 0; s_offx = s_offy = 0;
    s_count = 0;
    for (int i = 0; i < 100 && __atomic_load_n(&s_busy, __ATOMIC_SEQ_CST); i++) papp_delay_ms(2);
    papp_free(s_ref);
    s_ref = NULL;
    s_jpg_req = 0;
    papp_free(s_jpg);
    s_jpg = NULL;
    s_in = false; s_hit = s_quiet = 0; s_amount10 = 0; s_big_since = 0;
    s_ev_in = s_ev_out = 0; s_took_in = s_took_out = 0;
    memset(s_mask, 0, sizeof s_mask);
}

/* ── Python ─────────────────────────────────────────────────────────────── */

static const char *check_name(mp_obj_t o)
{
    const char *n = mp_obj_str_get_str(o);
    size_t l = strlen(n);
    bool ok = l > 0 && l < sizeof s_name;
    for (size_t i = 0; i < l && ok; i++) {
        char c = n[i];
        ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
    }
    if (!ok) mp_raise_ValueError(MP_ERROR_TEXT("a photo name is letters, digits, _ and - (up to 31), e.g. \"photo1\""));
    return n;
}

static int64_t s_cam_since;                     /* when this camera.on() started the camera */
#define WARM_US 3000000                         /* the camera sets its brightness in the first seconds */

static mp_obj_t cam_on(void)
{
    if (!papp_cam()) mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("update the launcher (0.33 or newer)"));
    if (!dm_ai_active()) s_cam_since = papp_time_us();
    dm_cam_on();
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(cam_on_obj, cam_on);

static mp_obj_t cam_save(mp_obj_t name_o)
{
    const char *name = check_name(name_o);
    cam_on();
    while (papp_time_us() - s_cam_since < WARM_US) { papp_delay_ms(20); mp_handle_pending(true); }   /* not a half-set picture */
    const papp_if_fs_t *fs = papp_fs();
    if (fs) fs->mkdir(ZDIR);
    snprintf(s_save_name, sizeof s_save_name, "%s", name);
    s_save_req = 1;
    int64_t end = papp_time_us() + 6000000;               /* the first picture after on() takes a moment */
    while (s_save_req == 1 && papp_time_us() < end) { papp_delay_ms(20); mp_handle_pending(true); }
    int r = s_save_req;
    s_save_req = 0;
    if (r != 2) mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("could not take the photo - is the USB camera connected?"));
    char path[64];
    path_of(name, "jpg", path, sizeof path);
    return mp_obj_new_str(path, strlen(path));
}
static MP_DEFINE_CONST_FUN_OBJ_1(cam_save_obj, cam_save);

/* p4.camera.jpeg() -> bytes: the newest picture (640 x 480 JPEG), not saved anywhere.
 * Each call waits for a NEW frame, so a loop of jpeg() + send is live video. */
static mp_obj_t cam_jpeg(void)
{
    cam_on();
    if (!s_jpg) {
        s_jpg = papp_alloc(JPG_MAX, PAPP_MEM_LARGE, 64);
        if (!s_jpg) mp_raise_OSError(MP_ENOMEM);
    }
    s_jpg_req = 1;
    int64_t end = papp_time_us() + 6000000;               /* the first picture after on() takes a moment */
    while (s_jpg_req == 1 && papp_time_us() < end) { papp_delay_ms(2); mp_handle_pending(true); }
    int r = s_jpg_req;
    s_jpg_req = 0;
    if (r != 2) mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("no picture - is the USB camera connected?"));
    return mp_obj_new_bytes(s_jpg, (size_t)s_jpg_len);
}
static MP_DEFINE_CONST_FUN_OBJ_0(cam_jpeg_obj, cam_jpeg);

static mp_obj_t cam_photos(void)
{
    mp_obj_t list = mp_obj_new_list(0, NULL);
    const papp_if_fs_t *fs = papp_fs();
    papp_dir_t *d = fs && fs->hdr.version >= 2 ? fs->dir_open(ZDIR) : NULL;
    if (!d) return list;
    papp_dirent_t e;
    while (fs->dir_read(d, &e) == 1) {
        size_t l = strlen(e.name);
        if (!e.is_dir && l > 4 && !strcmp(e.name + l - 4, ".ref"))
            mp_obj_list_append(list, mp_obj_new_str(e.name, l - 4));
    }
    fs->dir_close(d);
    return list;
}
static MP_DEFINE_CONST_FUN_OBJ_0(cam_photos_obj, cam_photos);

static const mp_rom_map_elem_t cam_globals_table[] = {
    { MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_camera) },
    { MP_ROM_QSTR(MP_QSTR_on), MP_ROM_PTR(&cam_on_obj) },
    { MP_ROM_QSTR(MP_QSTR_save), MP_ROM_PTR(&cam_save_obj) },
    { MP_ROM_QSTR(MP_QSTR_jpeg), MP_ROM_PTR(&cam_jpeg_obj) },
    { MP_ROM_QSTR(MP_QSTR_photos), MP_ROM_PTR(&cam_photos_obj) },
};
static MP_DEFINE_CONST_DICT(cam_globals, cam_globals_table);
const mp_obj_module_t dm_p4_camera_module = { .base = { &mp_type_module }, .globals = (mp_obj_dict_t *)&cam_globals };

static mp_obj_t zone_watch(size_t n_args, const mp_obj_t *args)
{
    const char *name = n_args ? check_name(args[0]) : "zone";   /* watch() = the one setup() made */
    if (n_args > 1 && n_args != 5) mp_raise_TypeError(MP_ERROR_TEXT("watch() or watch(\"photo1\", x, y, w, h)"));
    dm_zone_stop();
    uint8_t *g = papp_alloc(GW * GH, PAPP_MEM_ANY, 0);
    uint16_t *ref = papp_alloc(GW * GH * 2, PAPP_MEM_ANY, 0);
    char path[64];
    path_of(name, "ref", path, sizeof path);
    long n = g && ref ? read_file(path, g, GW * GH) : -1;
    if (n != GW * GH) {
        papp_free(g); papp_free(ref);
        mp_raise_msg_varg(&mp_type_OSError, MP_ERROR_TEXT("no photo yet - mark the place first: p4.zone.setup()"));
    }
    for (int i = 0; i < GW * GH; i++) ref[i] = (uint16_t)(g[i] << 4);
    papp_free(g);
    snprintf(s_name, sizeof s_name, "%s", name);
    path_of(name, "txt", path, sizeof path);
    int x = 0, y = 0, w = 0, h = 0;
    if (n_args == 5) {
        x = mp_obj_get_int(args[1]); y = mp_obj_get_int(args[2]); w = mp_obj_get_int(args[3]); h = mp_obj_get_int(args[4]);
    } else {
        char t[64] = "";
        long k = read_file(path, t, sizeof t - 1);
        if (k > 0) { t[k] = 0; sscanf(t, "%d %d %d %d", &x, &y, &w, &h); }
    }
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > CW) w = CW - x;
    if (y + h > CH) h = CH - y;
    dm_cam_on();
    if (w < 8 || h < 8) {                                 /* no zone yet: draw it on the screen */
        if (n_args == 5) { papp_free(ref); mp_raise_ValueError(MP_ERROR_TEXT("the zone must be inside the 640 x 480 picture")); }
        mp_printf(&mp_plat_print, "draw the zone on the board's screen with your finger...\n");
        s_drawing = true;
        while (s_drawing) { papp_delay_ms(20); mp_handle_pending(true); }
        x = s_zx; y = s_zy; w = s_zw; h = s_zh;
        mp_printf(&mp_plat_print, "zone %d %d %d %d saved for %s\n", x, y, w, h, name);
    }
    char t[48];
    int tl = snprintf(t, sizeof t, "%d %d %d %d\n", x, y, w, h);
    write_file(path, t, (size_t)tl);                      /* next time watch("name") finds it */
    s_zx = x; s_zy = y; s_zw = w; s_zh = h;
    s_ref = ref;
    s_watch = true;
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(zone_watch_obj, 0, 5, zone_watch);

/* setup(name): 1. mark the dangerous place with a finger on the board's screen, 2. the board
 * counts 3 (hands out of the picture) and takes the photo, 3. it guards. Saved for watch(name). */
/* only ONE photo on the card: a new setup() removes everything in /sd/zones first */
static void clear_zones(void)
{
    const papp_if_fs_t *fs = papp_fs();
    if (!fs || fs->hdr.version < 2) return;
    for (int pass = 0; pass < 4; pass++) {                /* removing while listing: list again */
        papp_dir_t *d = fs->dir_open(ZDIR);
        if (!d) return;
        char names[16][64];
        int n = 0;
        papp_dirent_t e;
        while (n < 16 && fs->dir_read(d, &e) == 1)
            if (!e.is_dir) snprintf(names[n++], sizeof names[0], ZDIR "/%.50s", e.name);
        fs->dir_close(d);
        if (!n) return;
        for (int i = 0; i < n; i++) fs->remove(names[i]);
    }
}

static mp_obj_t zone_setup(size_t n_args, const mp_obj_t *args)
{
    mp_obj_t name_o = n_args ? args[0] : MP_OBJ_NEW_QSTR(MP_QSTR_zone);
    check_name(name_o);
    dm_zone_stop();
    cam_on();
    mp_printf(&mp_plat_print, "1. mark the dangerous place on the board's screen: drag your finger over it\n");
    s_drawing = true;
    while (s_drawing) { papp_delay_ms(20); mp_handle_pending(true); }
    int x = s_zx, y = s_zy, w = s_zw, h = s_zh;
    mp_printf(&mp_plat_print, "2. taking the photo - take your hand out of the picture\n");
    for (int c = 3; c > 0; c--) {
        s_count = c;
        mp_printf(&mp_plat_print, "   %d...\n", c);
        int64_t end = papp_time_us() + 1000000;
        while (papp_time_us() < end) { papp_delay_ms(20); mp_handle_pending(true); }
    }
    s_count = 0;
    clear_zones();
    cam_save(name_o);
    const char *name = mp_obj_str_get_str(name_o);
    char path[64], t[48];
    path_of(name, "txt", path, sizeof path);
    int tl = snprintf(t, sizeof t, "%d %d %d %d\n", x, y, w, h);
    write_file(path, t, (size_t)tl);
    mp_printf(&mp_plat_print, "3. saved: the photo + the place (%d %d %d %d) in " ZDIR "\n", x, y, w, h);
    mp_printf(&mp_plat_print, "   now run the guard code: p4.zone.guard()\n");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(zone_setup_obj, 0, 1, zone_setup);

/* guard(): the place and photo setup() saved; the person model; nothing while the camera is
 * not where it was for the photo */
static mp_obj_t zone_guard(void)
{
    dm_zone_stop();
    uint8_t *g = papp_alloc(GW * GH, PAPP_MEM_ANY, 0);
    uint16_t *ref = papp_alloc(GW * GH * 2, PAPP_MEM_ANY, 0);
    char path[64], t[64] = "";
    int x = 0, y = 0, w = 0, h = 0;
    path_of("zone", "ref", path, sizeof path);
    long n = g && ref ? read_file(path, g, GW * GH) : -1;
    path_of("zone", "txt", path, sizeof path);
    long k = read_file(path, t, sizeof t - 1);
    if (k > 0) { t[k] = 0; sscanf(t, "%d %d %d %d", &x, &y, &w, &h); }
    if (n != GW * GH || w < 8 || h < 8) {
        papp_free(g); papp_free(ref);
        mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("no place saved yet - run the setup code first: p4.zone.setup()"));
    }
    for (int i = 0; i < GW * GH; i++) ref[i] = (uint16_t)(g[i] << 4);
    papp_free(g);
    nlr_buf_t nlr;                                        /* the person model (raises if it is missing) */
    if (nlr_push(&nlr) == 0) {
        dm_ai_load_name("person");
        nlr_pop();
    } else {
        papp_free(ref);
        nlr_jump(nlr.ret_val);
    }
    snprintf(s_name, sizeof s_name, "zone");
    s_zx = x; s_zy = y; s_zw = w; s_zh = h;
    s_place = -1; s_place_votes = 0; s_place_t = 0; s_np = 0;
    s_ref = ref;
    s_guard = true;
    siren_start();
    mp_printf(&mp_plat_print, "guarding: a person whose feet are in the place = alarm (nothing while the camera is not in place)\n");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(zone_guard_obj, zone_guard);

static mp_obj_t zone_ready(void) { return mp_obj_new_bool(s_guard && s_place == 1); }
static MP_DEFINE_CONST_FUN_OBJ_0(zone_ready_obj, zone_ready);

static mp_obj_t zone_people(void) { return MP_OBJ_NEW_SMALL_INT(s_guard ? s_np : 0); }
static MP_DEFINE_CONST_FUN_OBJ_0(zone_people_obj, zone_people);

/* sound(False) = no siren, sound(True) = siren on the speaker during an alarm (the default) */
static mp_obj_t zone_sound(size_t n_args, const mp_obj_t *args)
{
    if (n_args) s_snd_on = mp_obj_is_true(args[0]);
    return mp_obj_new_bool(s_snd_on);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(zone_sound_obj, 0, 1, zone_sound);

/* siren(seconds): the siren now (to try the speaker and its volume) */
static mp_obj_t zone_siren(size_t n_args, const mp_obj_t *args)
{
    float sec = n_args ? mp_obj_get_float(args[0]) : 2;
    if (sec > 30) sec = 30;
    if (!papp_audio_output_rate()) mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("this board has no speaker"));
    siren_start();
    s_siren_until = papp_time_us() + (int64_t)(sec * 1000000);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(zone_siren_obj, 0, 1, zone_siren);

static void need_watch(void)
{
    if (!s_watch && !s_guard) mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("start first: p4.zone.guard()"));
}

static mp_obj_t zone_inside(void) { need_watch(); return mp_obj_new_bool(s_in); }
static MP_DEFINE_CONST_FUN_OBJ_0(zone_inside_obj, zone_inside);

static mp_obj_t zone_entered(void)
{
    need_watch();
    uint32_t e = s_ev_in;
    if (e == s_took_in) return mp_const_false;
    s_took_in = e;
    return mp_const_true;
}
static MP_DEFINE_CONST_FUN_OBJ_0(zone_entered_obj, zone_entered);

static mp_obj_t zone_left(void)
{
    need_watch();
    uint32_t e = s_ev_out;
    if (e == s_took_out) return mp_const_false;
    s_took_out = e;
    return mp_const_true;
}
static MP_DEFINE_CONST_FUN_OBJ_0(zone_left_obj, zone_left);

static mp_obj_t zone_amount(void) { need_watch(); return mp_obj_new_float(s_amount10 / 10.0f); }
static MP_DEFINE_CONST_FUN_OBJ_0(zone_amount_obj, zone_amount);

static mp_obj_t zone_sensitivity(size_t n_args, const mp_obj_t *args)
{
    if (n_args) {
        int v = mp_obj_get_int(args[0]);
        s_sens = v < 0 ? 0 : v > 100 ? 100 : v;
    }
    return MP_OBJ_NEW_SMALL_INT(s_sens);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(zone_sensitivity_obj, 0, 1, zone_sensitivity);

static mp_obj_t zone_stop_py(void)
{
    bool model = s_guard;
    dm_zone_stop();
    if (model) dm_ai_stop();                              /* guard() loaded the person model */
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(zone_stop_obj, zone_stop_py);

static const mp_rom_map_elem_t zone_globals_table[] = {
    { MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_zone) },
    { MP_ROM_QSTR(MP_QSTR_setup), MP_ROM_PTR(&zone_setup_obj) },
    { MP_ROM_QSTR(MP_QSTR_guard), MP_ROM_PTR(&zone_guard_obj) },
    { MP_ROM_QSTR(MP_QSTR_ready), MP_ROM_PTR(&zone_ready_obj) },
    { MP_ROM_QSTR(MP_QSTR_people), MP_ROM_PTR(&zone_people_obj) },
    { MP_ROM_QSTR(MP_QSTR_sound), MP_ROM_PTR(&zone_sound_obj) },
    { MP_ROM_QSTR(MP_QSTR_siren), MP_ROM_PTR(&zone_siren_obj) },
    { MP_ROM_QSTR(MP_QSTR_watch), MP_ROM_PTR(&zone_watch_obj) },
    { MP_ROM_QSTR(MP_QSTR_inside), MP_ROM_PTR(&zone_inside_obj) },
    { MP_ROM_QSTR(MP_QSTR_entered), MP_ROM_PTR(&zone_entered_obj) },
    { MP_ROM_QSTR(MP_QSTR_left), MP_ROM_PTR(&zone_left_obj) },
    { MP_ROM_QSTR(MP_QSTR_amount), MP_ROM_PTR(&zone_amount_obj) },
    { MP_ROM_QSTR(MP_QSTR_sensitivity), MP_ROM_PTR(&zone_sensitivity_obj) },
    { MP_ROM_QSTR(MP_QSTR_stop), MP_ROM_PTR(&zone_stop_obj) },
};
static MP_DEFINE_CONST_DICT(zone_globals, zone_globals_table);
const mp_obj_module_t dm_p4_zone_module = { .base = { &mp_type_module }, .globals = (mp_obj_dict_t *)&zone_globals };
