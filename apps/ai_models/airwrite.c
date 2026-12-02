/* ══ Air Writing: digits written in the air with the index finger (task=airwrite) ════════════
 * Included by main.c after pose.c. Same hand models as the Finger Counter (slot 0 detector,
 * slot 1 landmarks), plus <name>.dig in slot 2: a 28x28x1 digit classifier (MNIST style,
 * tools/ai/train_air_digits.py).
 *
 * The hand models take ~0.7 s per run on the P4, far too slow to draw with. So they only find
 * the finger: a fast tracker follows the fingertip on every camera frame (SAD template match
 * on a half-size grey picture, ~16 times a second), and every hand-model result corrects it
 * (compared with where the tracker was on the frame the model saw).
 *
 *   fingertip inside the big box in the middle = writing (the line is drawn live)
 *   leaving the box, or holding still for AW_STILL_MS = the digit is done -> recognised
 * The strokes are drawn into 28x28 exactly like train_air_digits.py render(): fitted into a
 * 20x20 box, lines ~2.4 px wide, centre of mass in the middle. DEL / CLEAR on the left.
 * airwrite_frame / _draw / _touch run on the screen loop, airwrite_step / _roi on the AI thread.
 */
#define AW_MAXP     600                /* points of one digit */
#define AW_STILL_MS 1200
#define AW_S        28
#define AW_NUM      14                 /* digits kept on the top line */
#define AW_BX0      170                /* the writing box (camera pixels) */
#define AW_BY0      100
#define AW_BX1      470
#define AW_BY1      400

/* ── digit being written (screen loop) and the one being recognised (AI thread) ── */
static float aw_pt[AW_MAXP][2];
static int aw_sid[AW_MAXP];
static volatile int aw_np;
static int aw_stroke;
static int64_t aw_moved_t;
static float aw_rec[AW_MAXP][2];       /* handed to the AI thread; also the grey "ghost" afterwards */
static int aw_rsid[AW_MAXP];
static volatile int aw_rn, aw_rec_req, aw_ghost;

static char aw_num[AW_NUM + 1];
static volatile int aw_digit = -1, aw_conf;     /* last result: -1 none, -2 unsure, -3 too small */
static volatile int64_t aw_res_t;
static uint16_t aw_img[AW_S * AW_S];
static volatile int aw_has_img;
static volatile int aw_req_clear, aw_req_del;
static int aw_out = -1;

/* ── fingertip tracker ── */
#define TP 16                          /* template, half-size pixels (= 32 camera pixels) */
#define TR 20                          /* search radius, half-size pixels (= 40 camera pixels per frame) */
#define TW (TP + 2 * TR)
static uint8_t aw_tpl[TP * TP], aw_win[TW * TW];
static volatile int aw_trk;            /* 1 = following the finger */
static float aw_tx, aw_ty;             /* template centre (on the last finger joint) */
static float aw_ox, aw_oy;             /* template centre -> fingertip */
static int aw_lost;
#define HN 64
static struct { int64_t t; float x, y; } aw_hist[HN];
static volatile int aw_hn;

/* the hand model's latest finger, for the screen loop */
static volatile uint32_t aw_nn_seq;
static volatile int aw_nn_hand;
static float aw_nn_cx, aw_nn_cy, aw_nn_ox, aw_nn_oy;
static int64_t aw_nn_t;
static uint32_t aw_nn_used;
static int aw_nn_miss;
static int64_t aw_roi_t;

static int airwrite_load(void)
{
    char dig[110];
    snprintf(dig, sizeof dig, "%.*s.dig", (int)strlen(cur->file) - 6, cur->file);
    papp_ai_shape_t is, s;
    ai->select(2);
    aw_out = -1;
    if (ai->load(dig) >= 0 && ai->input(&is) >= 0 && is.ndim == 4 && is.dims[1] == AW_S && is.dims[2] == AW_S) {
        for (int o = 0; o < ai->outputs() && aw_out < 0; o++) {
            ai->output(o, &s);
            int n = 1;
            for (int i = 0; i < s.ndim; i++) n *= s.dims[i];
            if (n == 10) aw_out = o;
        }
    }
    ai->select(0);
    aw_np = aw_rn = aw_rec_req = aw_ghost = 0;
    aw_trk = 0; aw_hn = 0; aw_nn_seq = aw_nn_used = 0; aw_nn_miss = 0;
    aw_num[0] = 0;
    aw_digit = -1; aw_has_img = 0;
    papp_log("air writing: digit model %s %s", dig, aw_out >= 0 ? "ok" : "MISSING");
    return aw_out >= 0 ? 0 : -1;
}

/* ══ AI thread ══════════════════════════════════════════════════════════════ */

/* where the tracker was at time t (camera pixels); false when it has no history */
static bool aw_hist_at(int64_t t, float *x, float *y)
{
    int n = aw_hn;
    if (n == 0) return false;
    int best = (n - 1) % HN;
    int64_t bd = INT64_MAX;
    for (int k = 0; k < HN && k < n; k++) {
        int i = (n - 1 - k) % HN;
        int64_t d = aw_hist[i].t > t ? aw_hist[i].t - t : t - aw_hist[i].t;
        if (d < bd) { bd = d; best = i; }
    }
    *x = aw_hist[best].x; *y = aw_hist[best].y;
    return bd < 200000;
}

/* move the hand's crop with the tracker before the landmark model runs (the hand moved meanwhile) */
static void airwrite_roi(roi_t *r)
{
    float x0, y0, x1, y1;
    if (aw_trk && aw_roi_t && aw_hist_at(aw_roi_t, &x0, &y0) && aw_hist_at(pose_frame_t, &x1, &y1)) {
        r->cx += x1 - x0;
        r->cy += y1 - y0;
    }
}

/* strokes -> aw_img (= render() in train_air_digits.py); false when the digit is too small */
static float aw_q[AW_MAXP][2];

static void aw_draw_img(int np, float dx, float dy, float *img)
{
    const float R = 1.2f;
    for (int y = 0; y < AW_S; y++)
        for (int x = 0; x < AW_S; x++) {
            float px_ = x + 0.5f - dx, py_ = y + 0.5f - dy, d = 1e9f;
            for (int i = 0; i < np; i++) {
                float ax = aw_q[i][0], ay = aw_q[i][1], ex, ey;
                if (i + 1 < np && aw_rsid[i + 1] == aw_rsid[i]) {
                    float bx = aw_q[i + 1][0] - ax, by = aw_q[i + 1][1] - ay, L = bx * bx + by * by;
                    float t = L > 1e-6f ? ((px_ - ax) * bx + (py_ - ay) * by) / L : 0;
                    t = t < 0 ? 0 : t > 1 ? 1 : t;
                    ex = px_ - (ax + t * bx); ey = py_ - (ay + t * by);
                } else if (i == 0 || aw_rsid[i - 1] != aw_rsid[i]) {
                    ex = px_ - ax; ey = py_ - ay;
                } else continue;
                float dd = ex * ex + ey * ey;
                if (dd < d) d = dd;
            }
            float v = R + 0.5f - sqrtf(d);
            img[y * AW_S + x] = v < 0 ? 0 : v > 1 ? 1 : v;
        }
}

static bool aw_render(int np)
{
    float mnx = 1e9f, mny = 1e9f, mxx = -1e9f, mxy = -1e9f;
    for (int i = 0; i < np; i++) {
        mnx = fminf(mnx, aw_rec[i][0]); mxx = fmaxf(mxx, aw_rec[i][0]);
        mny = fminf(mny, aw_rec[i][1]); mxy = fmaxf(mxy, aw_rec[i][1]);
    }
    float size = fmaxf(mxx - mnx, mxy - mny);
    if (np < 2 || size < 40) return false;
    float k = 20.0f / size, ox = (AW_S - (mxx - mnx) * k) / 2, oy = (AW_S - (mxy - mny) * k) / 2;
    for (int i = 0; i < np; i++) { aw_q[i][0] = (aw_rec[i][0] - mnx) * k + ox; aw_q[i][1] = (aw_rec[i][1] - mny) * k + oy; }
    static float img[AW_S * AW_S];
    aw_draw_img(np, 0, 0, img);
    float m = 0, cx = 0, cy = 0;
    for (int y = 0; y < AW_S; y++)
        for (int x = 0; x < AW_S; x++) { float v = img[y * AW_S + x]; m += v; cx += v * (x + 0.5f); cy += v * (y + 0.5f); }
    if (m > 0) aw_draw_img(np, roundf(AW_S / 2.0f - cx / m), roundf(AW_S / 2.0f - cy / m), img);
    for (int i = 0; i < AW_S * AW_S; i++) {
        int v = (int)lroundf(img[i] * 255);
        aw_img[i] = (uint16_t)(((v >> 3) << 11) | ((v >> 2) << 5) | (v >> 3));
    }
    return true;
}

static void aw_recognise(void)
{
    int np = aw_rn;
    if (!aw_render(np)) {
        aw_digit = -3;
    } else {
        aw_has_img = 1;
        float lg[10] = { 0 };
        ai->select(2);
        int ok = ai->run(aw_img, AW_S, AW_S, AW_S, cur->scale, cur->offset, 0) >= 0 && ai->read(aw_out, lg, 10) == 10;
        ai->select(0);
        int best = 0;
        for (int i = 1; i < 10; i++) if (lg[i] > lg[best]) best = i;
        float sum = 0;
        for (int i = 0; i < 10; i++) sum += expf(lg[i] - lg[best]);
        float p = 1.0f / sum;
        aw_conf = (int)(p * 100 + 0.5f);
        if (!ok) aw_digit = -2;
        else if (p >= cur->conf) {
            aw_digit = best;
            int n = (int)strlen(aw_num);
            if (n >= AW_NUM) { memmove(aw_num, aw_num + 1, n); n--; }
            aw_num[n] = (char)('0' + best); aw_num[n + 1] = 0;
        } else aw_digit = -2;
        papp_log("air writing: %d (%d%%) from %d points", best, aw_conf, np);
    }
    aw_ghost = 1;
    aw_res_t = papp_time_us();
}

static bool aw_ext(const float (*p)[2], int tip, int pip) { return pdist(p[tip], p[0]) > pdist(p[pip], p[0]) * 1.1f; }

static void airwrite_step(const pose_res_t *pr)
{
    if (aw_req_clear) { aw_req_clear = 0; aw_num[0] = 0; aw_digit = -1; aw_ghost = 0; }
    if (aw_req_del) { aw_req_del = 0; int n = (int)strlen(aw_num); if (n) aw_num[n - 1] = 0; }
    if (aw_rec_req) { aw_recognise(); aw_rec_req = 0; }
    aw_roi_t = pr->t;
    if (pr->n > 0) {                                     /* the last finger joint and the tip */
        const float (*p)[2] = (const float (*)[2])pr->pt[0];
        float cx = 0.6f * p[8][0] + 0.4f * p[7][0], cy = 0.6f * p[8][1] + 0.4f * p[7][1];
        aw_nn_cx = cx; aw_nn_cy = cy; aw_nn_ox = p[8][0] - cx; aw_nn_oy = p[8][1] - cy;
        aw_nn_t = pr->t;
        /* lock only on a pointing hand: index up, middle / ring / little finger down */
        aw_nn_hand = aw_ext(p, 8, 6) && !aw_ext(p, 12, 10) && !aw_ext(p, 16, 14) && !aw_ext(p, 20, 18) ? 2 : 1;
    } else aw_nn_hand = 0;
    aw_nn_seq++;
}

/* ══ screen loop ════════════════════════════════════════════════════════════ */

static inline int aw_grey(const uint16_t *f, int stride, int x, int y)
{
    x = x < 0 ? 0 : x >= W ? W - 1 : x;
    y = y < 0 ? 0 : y >= H ? H - 1 : y;
    uint16_t p = f[y * stride + x];
    return (((p >> 11) & 31) * 8 * 77 + ((p >> 5) & 63) * 4 * 150 + (p & 31) * 8 * 29) >> 8;
}

static void aw_grab(const uint16_t *f, int stride, float cx, float cy)
{
    for (int j = 0; j < TP; j++)
        for (int i = 0; i < TP; i++)
            aw_tpl[j * TP + i] = (uint8_t)aw_grey(f, stride, (int)cx + (i - TP / 2) * 2, (int)cy + (j - TP / 2) * 2);
}

/* one frame of template matching; false = lost */
static bool aw_track(const uint16_t *f, int stride)
{
    int cx = (int)aw_tx, cy = (int)aw_ty;
    for (int j = 0; j < TW; j++)
        for (int i = 0; i < TW; i++)
            aw_win[j * TW + i] = (uint8_t)aw_grey(f, stride, cx + (i - TW / 2) * 2, cy + (j - TW / 2) * 2);
    /* cost = picture difference + a penalty for moving away from where the finger is heading:
     * the neighbouring fingers look alike, the locked one is the one that moves smoothly */
    static int vx, vy;                                    /* last move, half-size pixels */
    int best = INT32_MAX, best_sad = 0, bx = 0, by = 0;
    for (int dy = -TR; dy <= TR; dy++)
        for (int dx = -TR; dx <= TR; dx++) {
            int ex = dx - vx, ey = dy - vy, cost = 6 * (ex * ex + ey * ey);
            for (int j = 0; j < TP && cost < best; j++) {
                const uint8_t *w = &aw_win[(j + TR + dy) * TW + TR + dx], *t = &aw_tpl[j * TP];
                for (int i = 0; i < TP; i++) cost += abs(w[i] - t[i]);
            }
            if (cost < best) { best = cost; bx = dx; by = dy; best_sad = cost - 6 * ((dx - vx) * (dx - vx) + (dy - vy) * (dy - vy)); }
        }
    if (best_sad > TP * TP * 28) { vx = vy = 0; return false; }   /* nothing like the finger near here */
    vx = bx / 2; vy = by / 2;                             /* damped: half of the last move */
    aw_tx += bx * 2; aw_ty += by * 2;
    for (int j = 0; j < TP; j++)                          /* follow slow changes of the finger's look, slowly */
        for (int i = 0; i < TP; i++) {
            int v = aw_win[(j + TR + by) * TW + TR + bx + i];
            aw_tpl[j * TP + i] = (uint8_t)((aw_tpl[j * TP + i] * 7 + v) >> 3);
        }
    return true;
}

static bool aw_in_box(float x, float y) { return x >= AW_BX0 && x < AW_BX1 && y >= AW_BY0 && y < AW_BY1; }

static void aw_finish(void)                               /* hand the digit to the AI thread */
{
    int n = aw_np;
    if (n == 0 || aw_rec_req) return;
    for (int i = 0; i < n; i++) { aw_rec[i][0] = aw_pt[i][0]; aw_rec[i][1] = aw_pt[i][1]; aw_rsid[i] = aw_sid[i]; }
    aw_rn = n;
    aw_np = 0;
    aw_ghost = 0;
    aw_rec_req = 1;
}

/* every camera frame (already mirrored), before it goes to the AI thread */
static void airwrite_frame(const uint16_t *f, int stride, int64_t t)
{
    /* a new hand-model result. Not locked: lock on the index finger of a pointing hand.
     * Locked: the hand model is ignored, the tracker keeps that finger until it is really gone. */
    if (aw_nn_seq != aw_nn_used) {
        aw_nn_used = aw_nn_seq;
        if (!aw_trk && aw_nn_hand == 2) {
            aw_tx = aw_nn_cx; aw_ty = aw_nn_cy;
            aw_ox = aw_nn_ox; aw_oy = aw_nn_oy;
            aw_grab(f, stride, aw_tx, aw_ty);
            aw_trk = 1; aw_lost = 0;
            papp_log("air writing: locked on the finger at %d,%d", (int)aw_tx, (int)aw_ty);
        }
    }

    bool was = aw_trk;
    if (aw_trk && !aw_track(f, stride)) { if (++aw_lost >= 3) { aw_trk = 0; papp_log("air writing: finger lost"); } }
    else aw_lost = 0;
    if (aw_trk) {
        int i = aw_hn % HN;
        aw_hist[i].t = t; aw_hist[i].x = aw_tx; aw_hist[i].y = aw_ty;
        aw_hn = aw_hn + 1;
    } else if (was) aw_hn = 0;

    /* writing */
    static int wait_move;                                 /* after "held still": no ink until the finger moves */
    static float wx, wy;
    float x = aw_tx + aw_ox, y = aw_ty + aw_oy;
    bool pen = aw_trk && aw_in_box(x, y);
    if (wait_move && (!pen || hypotf(x - wx, y - wy) > 30)) wait_move = 0;
    if (wait_move) pen = false;
    int n = aw_np;
    if (pen) {
        bool first = n == 0 || aw_sid[n - 1] != aw_stroke;
        float d = first ? 1e9f : hypotf(x - aw_pt[n - 1][0], y - aw_pt[n - 1][1]);
        if (first || d > 2) {
            if (n < AW_MAXP) { aw_pt[n][0] = x; aw_pt[n][1] = y; aw_sid[n] = aw_stroke; aw_np = n + 1; }
            if (d > 6) aw_moved_t = t;
        }
        if (first) aw_moved_t = t;
        if (aw_np > 4 && t - aw_moved_t > AW_STILL_MS * 1000LL) {   /* held still: done */
            aw_finish();
            aw_stroke++;
            wait_move = 1; wx = x; wy = y;
        }
    } else if (n > 0 && !wait_move) {
        aw_finish();                                      /* left the box: done */
        aw_stroke++;
    }
}

/* ── drawing ── */
#define AW_BTN_X 10
#define AW_DEL_Y 130
#define AW_CLR_Y 200
#define AW_BTN_W 110
#define AW_BTN_H 56

static void airwrite_touch(int x, int y)
{
    if (x >= AW_BTN_X && x < AW_BTN_X + AW_BTN_W) {
        if (y >= AW_DEL_Y && y < AW_DEL_Y + AW_BTN_H) aw_req_del = 1;
        else if (y >= AW_CLR_Y && y < AW_CLR_Y + AW_BTN_H) { aw_req_clear = 1; aw_np = 0; }
    }
}

static void aw_trail(float (*pt)[2], const int *sid, int n, int r, uint16_t c)
{
    for (int i = 0; i < n; i++) {
        if (i + 1 < n && sid[i + 1] == sid[i]) {
            float dx = pt[i + 1][0] - pt[i][0], dy = pt[i + 1][1] - pt[i][1];
            int k = (int)(fmaxf(fabsf(dx), fabsf(dy)) / 2) + 1;
            for (int j = 0; j <= k; j++) rect((int)(pt[i][0] + dx * j / k) - r, (int)(pt[i][1] + dy * j / k) - r, 2 * r + 1, 2 * r + 1, c, 32);
        } else rect((int)pt[i][0] - r, (int)pt[i][1] - r, 2 * r + 1, 2 * r + 1, c, 32);
    }
}

static void aw_button(int y, const char *t)
{
    rect(AW_BTN_X, y, AW_BTN_W, AW_BTN_H, PAPP_RGB565(20, 30, 50), 24);
    frame_rect(AW_BTN_X, y, AW_BTN_W, AW_BTN_H, 2, PAPP_RGB565(120, 140, 180));
    text(AW_BTN_X + (AW_BTN_W - tw(t, 3)) / 2, y + (AW_BTN_H - 21) / 2, t, 0xFFFF, 3);
}

static void airwrite_draw(char *lab, int labn, uint16_t *lab_col)
{
    int64_t now = papp_time_us();
    bool fresh = aw_res_t && now - aw_res_t < 1500000;
    float x = aw_tx + aw_ox, y = aw_ty + aw_oy;
    bool pen = aw_trk && aw_in_box(x, y);

    /* the writing box: darker outside, green frame while writing */
    rect(AW_BX0, AW_BY0, AW_BX1 - AW_BX0, AW_BY1 - AW_BY0, 0xFFFF, 3);
    frame_rect(AW_BX0 - 3, AW_BY0 - 3, AW_BX1 - AW_BX0 + 6, AW_BY1 - AW_BY0 + 6, 4,
               pen ? PAPP_RGB565(90, 255, 120) : PAPP_RGB565(255, 255, 255));

    if ((fresh || aw_rec_req) && aw_ghost == 0 && aw_rn) aw_trail(aw_rec, aw_rsid, aw_rn, 4, PAPP_RGB565(255, 220, 60));
    if (fresh && aw_ghost && aw_rn) aw_trail(aw_rec, aw_rsid, aw_rn, 3, PAPP_RGB565(110, 130, 170));
    aw_trail(aw_pt, aw_sid, aw_np, 5, PAPP_RGB565(255, 220, 60));
    if (aw_trk) {
        uint16_t c = pen ? PAPP_RGB565(90, 255, 120) : 0xFFFF;
        frame_rect((int)x - 10, (int)y - 10, 21, 21, 3, c);
    } else {                                              /* not locked yet: show what the hand model sees */
        const pose_res_t *pr = &pres[pres_i];
        if (pr->n)
            for (int i = 0; i < 21; i++)
                dot(pr->pt[0][i][0], pr->pt[0][i][1], i == 8 ? 6 : 3, i == 8 ? PAPP_RGB565(255, 220, 60) : PAPP_RGB565(120, 200, 255));
    }

    /* the number written so far */
    rect(130, 46, W - 260, 50, 0x0000, 18);
    if (aw_num[0]) text_c(50, aw_num, 0xFFFF, strlen(aw_num) > 9 ? 4 : 6);
    else text_c(60, "WRITE IN THE BOX", PAPP_RGB565(170, 180, 200), 3);

    aw_button(AW_DEL_Y, "DEL");
    aw_button(AW_CLR_Y, "CLEAR");

    if (aw_has_img) {                                     /* what the digit model saw */
        int x0 = AW_BTN_X, y0 = H - 64 - 98;
        for (int j = 0; j < AW_S; j++)
            for (int i = 0; i < AW_S; i++) rect(x0 + i * 3, y0 + j * 3, 3, 3, aw_img[j * AW_S + i], 32);
        frame_rect(x0 - 2, y0 - 2, AW_S * 3 + 4, AW_S * 3 + 4, 2, PAPP_RGB565(120, 140, 180));
    }

    if (fresh && aw_digit >= 0) {                         /* big result on the right */
        char d[2] = { (char)('0' + aw_digit), 0 };
        rect(W - 150, 130, 136, 170, 0x0000, 18);
        text(W - 140 + 8, 140, d, PAPP_RGB565(90, 255, 160), 20);
    }

    if (aw_rec_req) snprintf(lab, labn, "READING...");
    else if (fresh && aw_digit >= 0) snprintf(lab, labn, "DIGIT %d  (%d%%)", aw_digit, aw_conf);
    else if (fresh && aw_digit == -2) snprintf(lab, labn, "NOT SURE - WRITE AGAIN");
    else if (fresh && aw_digit == -3) snprintf(lab, labn, "TOO SMALL - WRITE BIGGER");
    else if (pen) snprintf(lab, labn, "WRITING...");
    else if (aw_trk) snprintf(lab, labn, "LOCKED - FINGER INTO THE BOX");
    else if (aw_nn_hand == 1) snprintf(lab, labn, "ONLY THE INDEX FINGER UP");
    else snprintf(lab, labn, "NO HAND - WHOLE HAND IN VIEW");
    *lab_col = fresh && aw_digit >= 0 ? PAPP_RGB565(90, 255, 160) : fresh && aw_digit < -1 ? PAPP_RGB565(255, 200, 80)
             : pen ? PAPP_RGB565(255, 220, 60) : PAPP_RGB565(200, 200, 200);
}
