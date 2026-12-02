/* ══ Air Writing: digits written in the air with the index finger (task=airwrite) ════════════
 * Included by main.c after pose.c. Same hand models as the Finger Counter (slot 0 detector,
 * slot 1 landmarks), plus <name>.dig in slot 2: a 28x28x1 digit classifier (MNIST style,
 * tools/ai/train_air_digits.py).
 *
 *   only the index finger up  = pen down (the fingertip draws)
 *   any other hand / no hand  = pen up
 *   pen up for AW_DONE_MS, or the whole hand open = the digit is done -> recognised
 * The strokes are drawn into 28x28 exactly like train_air_digits.py render(): fitted into a
 * 20x20 box, lines ~2.4 px wide, centre of mass in the middle. DEL / CLEAR on the left.
 * Everything below runs on the AI thread except airwrite_draw / airwrite_touch (screen loop).
 */
#define AW_MAXP    400                 /* points of the digit being written */
#define AW_DONE_MS 1000
#define AW_S       28
#define AW_NUM     14                  /* digits kept on the top line */

static float aw_pt[AW_MAXP][2];
static int aw_sid[AW_MAXP];            /* stroke number of each point */
static volatile int aw_np, aw_ns;
static float aw_ghost[AW_MAXP][2];     /* the last recognised digit, shown for a moment */
static int aw_gsid[AW_MAXP];
static volatile int aw_gn;
static int aw_pen, aw_cnt_down, aw_cnt_up, aw_have_s;
static float aw_sx, aw_sy;
static volatile float aw_cx, aw_cy;
static volatile int aw_cursor;         /* 0 no hand, 1 hand (pen up), 2 pen down */
static int64_t aw_last_ink;
static char aw_num[AW_NUM + 1];
static volatile int aw_digit = -1, aw_conf;     /* last result: -1 none, -2 unsure, -3 too small */
static volatile int64_t aw_res_t;
static uint16_t aw_img[AW_S * AW_S];   /* the model's last input (shown small) */
static volatile int aw_has_img;
static volatile int aw_req_clear, aw_req_del;
static int aw_out = -1;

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
    aw_np = aw_ns = aw_gn = 0;
    aw_pen = aw_cnt_down = aw_cnt_up = 0;
    aw_num[0] = 0;
    aw_digit = -1; aw_has_img = 0; aw_cursor = 0;
    papp_log("air writing: digit model %s %s", dig, aw_out >= 0 ? "ok" : "MISSING");
    return aw_out >= 0 ? 0 : -1;
}

/* ── 28x28 drawing (= render() in train_air_digits.py) ── */
static float aw_q[AW_MAXP][2];

static void aw_draw_img(int np, float dx, float dy, float *img)
{
    const float R = 1.2f;
    for (int y = 0; y < AW_S; y++)
        for (int x = 0; x < AW_S; x++) {
            float px_ = x + 0.5f - dx, py_ = y + 0.5f - dy, d = 1e9f;
            for (int i = 0; i < np; i++) {
                float ax = aw_q[i][0], ay = aw_q[i][1], ex, ey;
                if (i + 1 < np && aw_sid[i + 1] == aw_sid[i]) {          /* segment i -> i+1 */
                    float bx = aw_q[i + 1][0] - ax, by = aw_q[i + 1][1] - ay, L = bx * bx + by * by;
                    float t = L > 1e-6f ? ((px_ - ax) * bx + (py_ - ay) * by) / L : 0;
                    t = t < 0 ? 0 : t > 1 ? 1 : t;
                    ex = px_ - (ax + t * bx); ey = py_ - (ay + t * by);
                } else if (i == 0 || aw_sid[i - 1] != aw_sid[i]) {        /* a stroke of one point */
                    ex = px_ - ax; ey = py_ - ay;
                } else continue;
                float dd = ex * ex + ey * ey;
                if (dd < d) d = dd;
            }
            float v = R + 0.5f - sqrtf(d);
            img[y * AW_S + x] = v < 0 ? 0 : v > 1 ? 1 : v;
        }
}

/* strokes -> aw_img; false when the digit is too small to read */
static bool aw_render(void)
{
    int np = aw_np;
    float mnx = 1e9f, mny = 1e9f, mxx = -1e9f, mxy = -1e9f;
    for (int i = 0; i < np; i++) {
        mnx = fminf(mnx, aw_pt[i][0]); mxx = fmaxf(mxx, aw_pt[i][0]);
        mny = fminf(mny, aw_pt[i][1]); mxy = fmaxf(mxy, aw_pt[i][1]);
    }
    float size = fmaxf(mxx - mnx, mxy - mny);
    if (np < 2 || size < 30) return false;               /* camera pixels */
    float k = 20.0f / size, ox = (AW_S - (mxx - mnx) * k) / 2, oy = (AW_S - (mxy - mny) * k) / 2;
    for (int i = 0; i < np; i++) { aw_q[i][0] = (aw_pt[i][0] - mnx) * k + ox; aw_q[i][1] = (aw_pt[i][1] - mny) * k + oy; }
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
    if (!aw_render()) {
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
        papp_log("air writing: %d (%d%%) from %d points, %d strokes", best, aw_conf, aw_np, aw_ns);
    }
    for (int i = 0; i < aw_np; i++) { aw_ghost[i][0] = aw_pt[i][0]; aw_ghost[i][1] = aw_pt[i][1]; aw_gsid[i] = aw_sid[i]; }
    aw_gn = aw_np;
    aw_res_t = papp_time_us();
    aw_np = aw_ns = 0;
}

static bool aw_ext(float (*p)[2], int tip, int pip) { return pdist(p[tip], p[0]) > pdist(p[pip], p[0]) * 1.1f; }

static void airwrite_step(const pose_res_t *pr)
{
    int64_t now = papp_time_us();
    if (aw_req_clear) { aw_req_clear = 0; aw_num[0] = 0; aw_np = aw_ns = 0; aw_pen = 0; aw_digit = -1; aw_gn = 0; }
    if (aw_req_del) { aw_req_del = 0; int n = (int)strlen(aw_num); if (n) aw_num[n - 1] = 0; }

    bool hand = pr->n > 0, pen = false, open = false;
    float tx = 0, ty = 0;
    if (hand) {
        float (*p)[2] = (float (*)[2])pr->pt[0];
        bool idx = aw_ext(p, 8, 6), mid = aw_ext(p, 12, 10), rng = aw_ext(p, 16, 14), pnk = aw_ext(p, 20, 18);
        pen = idx && !mid && !rng && !pnk;
        open = idx && mid && rng && pnk;
        tx = p[8][0]; ty = p[8][1];
    }
    if (pen) { aw_cnt_down++; aw_cnt_up = 0; } else { aw_cnt_up++; aw_cnt_down = 0; }
    if (!aw_pen && aw_cnt_down >= 2) { aw_pen = 1; aw_have_s = 0; if (aw_np < AW_MAXP) aw_ns++; }
    if (aw_pen && aw_cnt_up >= 2) { aw_pen = 0; aw_last_ink = now; }

    if (hand) {                                          /* smoothed fingertip */
        if (!aw_have_s) { aw_sx = tx; aw_sy = ty; aw_have_s = 1; }
        else { aw_sx += 0.5f * (tx - aw_sx); aw_sy += 0.5f * (ty - aw_sy); }
        aw_cx = aw_sx; aw_cy = aw_sy;
    } else aw_have_s = 0;
    aw_cursor = !hand ? 0 : aw_pen ? 2 : 1;

    if (aw_pen && hand && aw_np < AW_MAXP) {
        int n = aw_np, s = aw_ns;
        bool first = n == 0 || aw_sid[n - 1] != s;
        float d = first ? 1e9f : hypotf(aw_sx - aw_pt[n - 1][0], aw_sy - aw_pt[n - 1][1]);
        if (first || (d > 3 && d < 160)) {               /* skip jitter and tracking jumps */
            aw_pt[n][0] = aw_sx; aw_pt[n][1] = aw_sy; aw_sid[n] = s;
            aw_np = n + 1;
        }
        aw_last_ink = now;
    }
    if (!aw_pen && aw_np > 0 && (open || now - aw_last_ink > AW_DONE_MS * 1000LL)) aw_recognise();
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
    if (fresh && aw_gn) aw_trail(aw_ghost, aw_gsid, aw_gn, 3, PAPP_RGB565(110, 130, 170));
    aw_trail(aw_pt, aw_sid, aw_np, 4, PAPP_RGB565(255, 220, 60));
    if (aw_cursor) {
        uint16_t c = aw_cursor == 2 ? PAPP_RGB565(90, 255, 120) : 0xFFFF;
        frame_rect((int)aw_cx - 10, (int)aw_cy - 10, 21, 21, 3, c);
    }

    /* the number written so far */
    rect(130, 46, W - 260, 64, 0x0000, 18);
    if (aw_num[0]) text_c(54, aw_num, PAPP_RGB565(255, 255, 255), strlen(aw_num) > 9 ? 4 : 6);
    else text_c(66, "WRITE A DIGIT", PAPP_RGB565(170, 180, 200), 3);

    aw_button(AW_DEL_Y, "DEL");
    aw_button(AW_CLR_Y, "CLEAR");

    if (aw_has_img) {                                     /* what the digit model saw */
        int x0 = AW_BTN_X, y0 = H - 64 - 98;
        for (int y = 0; y < AW_S; y++)
            for (int x = 0; x < AW_S; x++) rect(x0 + x * 3, y0 + y * 3, 3, 3, aw_img[y * AW_S + x], 32);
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
    else if (aw_cursor == 2) snprintf(lab, labn, "WRITING...");
    else if (aw_np) snprintf(lab, labn, "OPEN HAND = DONE");
    else if (aw_cursor == 1) snprintf(lab, labn, "INDEX FINGER = PEN");
    else snprintf(lab, labn, "SHOW YOUR HAND");
    *lab_col = fresh && aw_digit >= 0 ? PAPP_RGB565(90, 255, 160) : fresh && aw_digit < -1 ? PAPP_RGB565(255, 200, 80)
             : aw_cursor == 2 ? PAPP_RGB565(255, 220, 60) : PAPP_RGB565(200, 200, 200);
}
