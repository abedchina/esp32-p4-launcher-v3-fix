/* ══ Air Writing: digits written in the air with the index finger (task=airwrite) ════════════
 * Included by main.c after pose.c. Two models:
 *   <name>.espdl  slot 0: Espressif's hand detector for the P4 (esp-dl hand_detect, ESPDet-Pico
 *                 224x224, ~45 ms): outputs box0..2 [1,G,G,4] + score0..2 [1,G,G,1], G = 28/14/7
 *   <name>.dig    slot 2: 28x28x1 digit classifier (MNIST style, tools/ai/train_air_digits.py)
 * The fingertip is the top of the skin inside the hand's box (index finger pointing up), found
 * on every detector run (~12 a second), so there is no slow hand-landmark model to wait for.
 *
 *   fingertip inside the big box in the middle = writing (the line is drawn live)
 *   leaving the box, or holding still for AW_STILL_MS = the digit is done -> recognised
 * The strokes are drawn into 28x28 exactly like train_air_digits.py render(): fitted into a
 * 20x20 box, lines ~2.4 px wide, centre of mass in the middle. DEL / CLEAR on the left.
 * Everything runs on the AI thread (airwrite_thread) except airwrite_draw / airwrite_touch.
 */
#define TASK_AIRWRITE 4
#define AW_MAXP     600                /* points of one digit */
#define AW_STILL_MS 1500               /* finger resting in one place this long = digit done */
#define AW_LOST_MS  1000               /* no hand this long = hand gone */
#define AW_OUT_MS   500                /* out of the box this long = digit done */
#define AW_MARGIN   40                 /* while writing, the box is this much bigger */
#define AW_S        28
#define AW_NUM      14                 /* digits kept on the top line */
#define AW_BX0      170                /* the writing box (camera pixels) */
#define AW_BY0      100
#define AW_BX1      470
#define AW_BY1      400

static float aw_pt[AW_MAXP][2];
static volatile int aw_np;
static float aw_rec[AW_MAXP][2];       /* the digit just recognised (shown grey for a moment) */
static volatile int aw_rn;
static char aw_num[AW_NUM + 1];
static volatile int aw_digit = -1, aw_conf;     /* last result: -1 none, -2 unsure, -3 too small */
static volatile int64_t aw_res_t;
static uint16_t aw_img[AW_S * AW_S];
static volatile int aw_has_img;
static volatile int aw_req_clear, aw_req_del;
static int aw_out = -1;

/* the hand and the fingertip, written by the AI thread */
static volatile int aw_hand;           /* 0 no hand, 1 hand */
static volatile float aw_hx0, aw_hy0, aw_hx1, aw_hy1, aw_tx, aw_ty;
static volatile int aw_pen;
static int64_t aw_moved_t;
static int aw_wait_move;
static float aw_wx, aw_wy;

/* detector outputs */
#define AW_MAXO 8
static papp_ai_shape_t aw_sh[AW_MAXO];
static float *aw_ob[AW_MAXO];
static int aw_osz[AW_MAXO], aw_no, aw_det_S;

static void airwrite_free(void)
{
    for (int o = 0; o < AW_MAXO; o++) { free(aw_ob[o]); aw_ob[o] = NULL; }
}

/* detector in slot 0, digits in slot 2. 0 ok, -2 launcher too old, -1 error */
static int airwrite_load(void)
{
    if (ai->hdr.version < 2) return -2;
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
    if (aw_out < 0) { papp_log("air writing: no digit model %s", dig); return -1; }
    if (ai->load(cur->file) < 0 || ai->input(&is) < 0) return -1;
    aw_det_S = is.dims[1];
    aw_no = ai->outputs();
    if (aw_no > AW_MAXO) aw_no = AW_MAXO;
    airwrite_free();
    for (int o = 0; o < aw_no; o++) {
        ai->output(o, &aw_sh[o]);
        aw_osz[o] = 1;
        for (int i = 0; i < aw_sh[o].ndim; i++) aw_osz[o] *= aw_sh[o].dims[i];
        aw_ob[o] = malloc(sizeof(float) * aw_osz[o]);
        if (!aw_ob[o]) return -1;
    }
    aw_np = aw_rn = 0;
    aw_num[0] = 0;
    aw_digit = -1; aw_has_img = 0; aw_hand = 0; aw_pen = 0; aw_wait_move = 0;
    papp_log("air writing: hand detector %dx%d, %d outputs, digit model ok", aw_det_S, aw_det_S, aw_no);
    return 0;
}

/* ── hand detector: the best box (frame pixels); false = no hand ── */
static bool aw_detect(float *bx0, float *by0, float *bx1, float *by1)
{
    if (ai->run(ai_frame, W, H, W, cur->scale, cur->offset, 1) < 0) return false;
    const int S = aw_det_S;
    float lmin = logf(cur->conf / (1.0f - cur->conf)), best = -1e9f;
    float b[4] = { 0 };
    for (int o = 0; o < aw_no; o++) {
        papp_ai_shape_t *ss = &aw_sh[o];
        if (ss->ndim != 4 || ss->dims[3] != 1) continue;           /* score map [1,G,G,1] */
        int G = ss->dims[1], q = -1;
        for (int k = 0; k < aw_no; k++)
            if (aw_sh[k].ndim == 4 && aw_sh[k].dims[1] == G && aw_sh[k].dims[3] == 4) q = k;
        if (q < 0) continue;
        ai->read(o, aw_ob[o], aw_osz[o]);
        int cell = -1;
        for (int i = 0; i < G * G; i++)
            if (aw_ob[o][i] >= lmin && aw_ob[o][i] > best) { best = aw_ob[o][i]; cell = i; }
        if (cell < 0) continue;
        ai->read(q, aw_ob[q], aw_osz[q]);
        float st = (float)S / G, cx = (cell % G) * st + st / 2, cy = (cell / G) * st + st / 2;
        const float *d = &aw_ob[q][cell * 4];
        b[0] = cx - d[0] * st; b[1] = cy - d[1] * st; b[2] = cx + d[2] * st; b[3] = cy + d[3] * st;
    }
    if (best <= -1e8f) return false;
    float r = fminf((float)S / W, (float)S / H);                   /* undo the letterbox like lx_ai_run */
    int ox = (S - (int)lroundf(W * r)) / 2, oy = (S - (int)lroundf(H * r)) / 2;
    *bx0 = (b[0] - ox) / r; *by0 = (b[1] - oy) / r; *bx1 = (b[2] - ox) / r; *by1 = (b[3] - oy) / r;
    return *bx1 - *bx0 > 20 && *by1 - *by0 > 20;
}

static inline bool aw_skin(uint16_t p)
{
    int r = ((p >> 11) & 31) << 3, g = ((p >> 5) & 63) << 2, b = (p & 31) << 3;
    int mx = r > g ? (r > b ? r : b) : (g > b ? g : b), mn = r < g ? (r < b ? r : b) : (g < b ? g : b);
    return r > 95 && g > 40 && b > 20 && mx - mn > 15 && r - g > 15 && r > b;
}

/* the top of the skin inside the hand's box = the tip of the raised finger */
static void aw_fingertip(float x0, float y0, float x1, float y1, float *tx, float *ty)
{
    int X0 = x0 < 0 ? 0 : (int)x0, X1 = x1 > W - 1 ? W - 1 : (int)x1;
    int Y0 = y0 < 0 ? 0 : (int)y0, Y1 = y1 > H - 1 ? H - 1 : (int)y1;
    int need = (X1 - X0) / 60 + 2;                       /* a few skin pixels in a row, not noise */
    for (int y = Y0; y <= Y0 + (Y1 - Y0) / 2; y += 2) {
        int n = 0, sx = 0;
        for (int x = X0; x <= X1; x += 2)
            if (aw_skin(ai_frame[y * W + x])) { n++; sx += x; }
        if (n >= need) {                                 /* the finger's first rows: average a little lower */
            int n2 = n, sx2 = sx, ylim = y + (Y1 - Y0) / 16 + 2;
            for (int yy = y + 2; yy <= ylim && yy <= Y1; yy += 2)
                for (int x = X0; x <= X1; x += 2)
                    if (aw_skin(ai_frame[yy * W + x])) { n2++; sx2 += x; }
            *tx = (float)sx2 / n2; *ty = (float)y;
            return;
        }
    }
    *tx = (x0 + x1) / 2; *ty = y0 + (y1 - y0) * 0.05f;   /* no skin found: top middle of the box */
}

/* ── 28x28 drawing (= render() in train_air_digits.py) ── */
static float aw_q[AW_MAXP][2];

static void aw_draw_img(int np, float dx, float dy, float *img)
{
    const float R = 1.2f;
    for (int y = 0; y < AW_S; y++)
        for (int x = 0; x < AW_S; x++) {
            float px_ = x + 0.5f - dx, py_ = y + 0.5f - dy, d = 1e9f;
            for (int i = 0; i + 1 < np || (np == 1 && i == 0); i++) {
                float ax = aw_q[i][0], ay = aw_q[i][1], ex = px_ - ax, ey = py_ - ay;
                if (i + 1 < np) {
                    float bx = aw_q[i + 1][0] - ax, by = aw_q[i + 1][1] - ay, L = bx * bx + by * by;
                    float t = L > 1e-6f ? (ex * bx + ey * by) / L : 0;
                    t = t < 0 ? 0 : t > 1 ? 1 : t;
                    ex -= t * bx; ey -= t * by;
                }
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

/* the digit is done: recognise it (AI thread) */
static void aw_finish(void)
{
    int np = aw_np;
    if (!np) return;
    for (int i = 0; i < np; i++) { aw_rec[i][0] = aw_pt[i][0]; aw_rec[i][1] = aw_pt[i][1]; }
    aw_rn = np;
    aw_np = 0;
    if (!aw_render(np)) {
        aw_digit = -3;
    } else {
        aw_has_img = 1;
        float lg[10] = { 0 };
        ai->select(2);
        int ok = ai->run(aw_img, AW_S, AW_S, AW_S, 1.0f / 255.0f, 0, 0) >= 0 && ai->read(aw_out, lg, 10) == 10;
        ai->select(0);
        int best = 0;
        for (int i = 1; i < 10; i++) if (lg[i] > lg[best]) best = i;
        float sum = 0;
        for (int i = 0; i < 10; i++) sum += expf(lg[i] - lg[best]);
        float p = 1.0f / sum;
        aw_conf = (int)(p * 100 + 0.5f);
        if (!ok) aw_digit = -2;
        else if (p >= 0.5f) {
            aw_digit = best;
            int n = (int)strlen(aw_num);
            if (n >= AW_NUM) { memmove(aw_num, aw_num + 1, n); n--; }
            aw_num[n] = (char)('0' + best); aw_num[n + 1] = 0;
        } else aw_digit = -2;
        papp_log("air writing: %d (%d%%) from %d points", best, aw_conf, np);
    }
    aw_res_t = papp_time_us();
}

static bool aw_in_box(float x, float y) { return x >= AW_BX0 && x < AW_BX1 && y >= AW_BY0 && y < AW_BY1; }

/* one camera frame: hand -> fingertip -> ink */
static void aw_step(void)
{
    int64_t now = papp_time_us();
    if (aw_req_clear) { aw_req_clear = 0; aw_num[0] = 0; aw_np = 0; aw_digit = -1; aw_rn = 0; }
    if (aw_req_del) { aw_req_del = 0; int n = (int)strlen(aw_num); if (n) aw_num[n - 1] = 0; }

    float x0, y0, x1, y1;
    static int64_t seen_t, out_t;
    static float ax, ay;                                  /* where the finger rests (stillness check) */
    bool seen = aw_detect(&x0, &y0, &x1, &y1);
    if (seen) {
        float tx, ty;
        aw_fingertip(x0, y0, x1, y1, &tx, &ty);
        if (aw_hand && hypotf(tx - aw_tx, ty - aw_ty) < 150) {     /* smooth, but follow fast moves */
            aw_tx += 0.6f * (tx - aw_tx); aw_ty += 0.6f * (ty - aw_ty);
        } else { aw_tx = tx; aw_ty = ty; }
        aw_hx0 = x0; aw_hy0 = y0; aw_hx1 = x1; aw_hy1 = y1;
        aw_hand = 1; seen_t = now;
    } else if (now - seen_t > AW_LOST_MS * 1000LL) aw_hand = 0;   /* missed frames keep the pen */

    float x = aw_tx, y = aw_ty;
    int n = aw_np;
    /* inside: the box to start a digit, the box + a margin while writing (a small slip is not the end) */
    bool inside = n ? x >= AW_BX0 - AW_MARGIN && x < AW_BX1 + AW_MARGIN && y >= AW_BY0 - AW_MARGIN && y < AW_BY1 + AW_MARGIN
                    : aw_in_box(x, y);
    if (aw_wait_move && (!inside || hypotf(x - aw_wx, y - aw_wy) > 40)) aw_wait_move = 0;
    bool pen = aw_hand && inside && !aw_wait_move;
    aw_pen = pen;
    if (pen) {
        out_t = 0;
        if (!n || hypotf(x - ax, y - ay) > 25) { ax = x; ay = y; aw_moved_t = now; }   /* moved away from the rest point */
        if (seen) {
            float d = n ? hypotf(x - aw_pt[n - 1][0], y - aw_pt[n - 1][1]) : 1e9f;
            if ((!n || d > 2) && n < AW_MAXP) { aw_pt[n][0] = x; aw_pt[n][1] = y; aw_np = n + 1; }
        }
        if (aw_np > 6 && now - aw_moved_t > AW_STILL_MS * 1000LL) {      /* held still: done */
            aw_finish();
            aw_wait_move = 1; aw_wx = x; aw_wy = y;
        }
    } else if (n > 0) {                                   /* out of the box / hand gone for a while: done */
        if (!out_t) out_t = now;
        if (!aw_hand || now - out_t > AW_OUT_MS * 1000LL) { aw_finish(); out_t = 0; }
    }
}

static int airwrite_thread(void *arg)
{
    (void)arg;
    while (ai_run_flag) {
        if (ai_state != 1) { papp_delay_ms(3); continue; }
        ai_state = 2;
        int64_t t0 = papp_time_us();
        aw_step();
        ai_us = papp_time_us() - t0;
        ai_state = 0;
    }
    return 0;
}

/* ── screen (main thread) ── */
#define AW_BTN_X 10
#define AW_DEL_Y 130
#define AW_CLR_Y 200
#define AW_BTN_W 110
#define AW_BTN_H 56

static void airwrite_touch(int x, int y)
{
    if (x >= AW_BTN_X && x < AW_BTN_X + AW_BTN_W) {
        if (y >= AW_DEL_Y && y < AW_DEL_Y + AW_BTN_H) aw_req_del = 1;
        else if (y >= AW_CLR_Y && y < AW_CLR_Y + AW_BTN_H) aw_req_clear = 1;
    }
}

static void aw_trail(float (*pt)[2], int n, int r, uint16_t c)
{
    for (int i = 0; i < n; i++) {
        float dx = i + 1 < n ? pt[i + 1][0] - pt[i][0] : 0, dy = i + 1 < n ? pt[i + 1][1] - pt[i][1] : 0;
        int k = (int)(fmaxf(fabsf(dx), fabsf(dy)) / 2) + 1;
        for (int j = 0; j <= k; j++) rect((int)(pt[i][0] + dx * j / k) - r, (int)(pt[i][1] + dy * j / k) - r, 2 * r + 1, 2 * r + 1, c, 32);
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
    bool pen = aw_pen;

    rect(AW_BX0, AW_BY0, AW_BX1 - AW_BX0, AW_BY1 - AW_BY0, 0xFFFF, 3);
    frame_rect(AW_BX0 - 3, AW_BY0 - 3, AW_BX1 - AW_BX0 + 6, AW_BY1 - AW_BY0 + 6, 4,
               pen ? PAPP_RGB565(90, 255, 120) : PAPP_RGB565(255, 255, 255));
    if (aw_hand) {                                        /* the hand and the fingertip */
        frame_rect((int)aw_hx0, (int)aw_hy0, (int)(aw_hx1 - aw_hx0), (int)(aw_hy1 - aw_hy0), 2, PAPP_RGB565(120, 200, 255));
        int x = (int)aw_tx, y = (int)aw_ty;
        frame_rect(x - 10, y - 10, 21, 21, 3, pen ? PAPP_RGB565(90, 255, 120) : PAPP_RGB565(255, 220, 60));
    }
    if (fresh && aw_rn) aw_trail(aw_rec, aw_rn, 3, PAPP_RGB565(110, 130, 170));
    aw_trail(aw_pt, aw_np, 5, PAPP_RGB565(255, 220, 60));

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

    if (fresh && aw_digit >= 0) snprintf(lab, labn, "DIGIT %d  (%d%%)", aw_digit, aw_conf);
    else if (fresh && aw_digit == -2) snprintf(lab, labn, "NOT SURE - WRITE AGAIN");
    else if (fresh && aw_digit == -3) snprintf(lab, labn, "TOO SMALL - WRITE BIGGER");
    else if (pen) snprintf(lab, labn, "WRITING...");
    else if (aw_hand) snprintf(lab, labn, "FINGER UP, INTO THE BOX");
    else snprintf(lab, labn, "SHOW YOUR HAND");
    *lab_col = fresh && aw_digit >= 0 ? PAPP_RGB565(90, 255, 160) : fresh && aw_digit < -1 ? PAPP_RGB565(255, 200, 80)
             : pen ? PAPP_RGB565(255, 220, 60) : PAPP_RGB565(200, 200, 200);
}
