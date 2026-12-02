/* ══ Digit Reader: a number written on paper, read through the camera (task=digits) ═══════════
 * Included by main.c after pose.c. One model: <name>.espdl = 28x28x1 digit classifier (MNIST
 * style, white digit on black, tools/ai/train_air_digits.py).
 *
 * Every frame, inside the box in the middle (half-size grey picture):
 *   dark ink on light paper (local mean threshold) -> connected parts -> one part (or parts on
 *   top of each other, like a broken 5) = one digit, left to right -> each drawn into 28x28 like
 *   MNIST (20x20 box, centre of mass in the middle) -> the model.
 * Mirror: each digit is also read flipped; whichever way reads more surely over the last frames
 * wins (a camera that sends a mirror picture works too, and the order of the digits flips with it).
 * Only digits on paper count (bright, even ring around them), of about the same height, each at
 * least DG_SURE % sure; the number is shown when three frames in a row agree. Everything runs on the AI thread
 * (digits_thread) except digits_draw.
 */
#define TASK_DIGITS 4
#define DG_MAX  8                      /* digits in one number */
#define DG_S    28
#define DG_SURE 70                     /* % a digit needs to count */
#define DG_X0   60                     /* the reading box (camera pixels) */
#define DG_Y0   110
#define DG_X1   580
#define DG_Y1   370
#define RW      ((DG_X1 - DG_X0) / 2)  /* half-size picture of the box */
#define RH      ((DG_Y1 - DG_Y0) / 2)

static uint8_t dg_g[RW * RH];          /* grey */
static uint32_t dg_int[(RW + 1) * (RH + 1)];
static int16_t dg_lab[RW * RH];        /* part number of each ink pixel, 0 = paper */
static int16_t dg_stack[RW * RH][2];
static int dg_out = -1;

typedef struct { int x0, y0, x1, y1, area; } dg_part_t;
#define DG_PARTS 64
static dg_part_t dg_parts[DG_PARTS];
static int dg_merge[DG_PARTS];         /* part -> digit it belongs to */

/* results for the screen */
static volatile int dg_n;
static int dg_bx[DG_MAX][4];           /* camera pixels */
static int dg_val[DG_MAX], dg_pct[DG_MAX];
static uint16_t dg_img[DG_MAX][DG_S * DG_S];
static char dg_num[DG_MAX + 1], dg_last[DG_MAX + 1];
static volatile int64_t dg_num_t;
static float dg_sn = 0.5f, dg_sm = 0.4f;   /* how surely each way reads (normal / mirrored) */
static volatile int dg_mirror;

static int digits_load(void)
{
    papp_ai_shape_t is, s;
    if (ai->load(cur->file) < 0 || ai->input(&is) < 0 || is.ndim != 4 || is.dims[1] != DG_S || is.dims[2] != DG_S)
        return -1;
    dg_out = -1;
    for (int o = 0; o < ai->outputs() && dg_out < 0; o++) {
        ai->output(o, &s);
        int n = 1;
        for (int i = 0; i < s.ndim; i++) n *= s.dims[i];
        if (n == 10) dg_out = o;
    }
    dg_n = 0; dg_num[0] = dg_last[0] = 0; dg_num_t = 0; dg_mirror = 0; dg_sn = 0.5f; dg_sm = 0.4f;
    papp_log("digit reader: model %s", dg_out >= 0 ? "ok" : "has no 10-class output");
    return dg_out >= 0 ? 0 : -1;
}

/* ── ink ── */
static void dg_grey(void)
{
    for (int y = 0; y < RH; y++)
        for (int x = 0; x < RW; x++) {
            int s = 0;
            for (int k = 0; k < 4; k++) {
                uint16_t p = ai_frame[(DG_Y0 + y * 2 + (k >> 1)) * W + DG_X0 + x * 2 + (k & 1)];
                s += (((p >> 11) & 31) * 8 * 77 + ((p >> 5) & 63) * 4 * 150 + (p & 31) * 8 * 29) >> 8;
            }
            dg_g[y * RW + x] = (uint8_t)(s >> 2);
        }
    for (int y = 0; y <= RH; y++)                         /* integral picture for local means */
        for (int x = 0; x <= RW; x++)
            dg_int[y * (RW + 1) + x] = !x || !y ? 0 : dg_g[(y - 1) * RW + x - 1] + dg_int[(y - 1) * (RW + 1) + x]
                                       + dg_int[y * (RW + 1) + x - 1] - dg_int[(y - 1) * (RW + 1) + x - 1];
}

static bool dg_ink(int x, int y)
{
    const int R = 16;
    int x0 = x - R < 0 ? 0 : x - R, x1 = x + R + 1 > RW ? RW : x + R + 1;
    int y0 = y - R < 0 ? 0 : y - R, y1 = y + R + 1 > RH ? RH : y + R + 1;
    uint32_t sum = dg_int[y1 * (RW + 1) + x1] - dg_int[y0 * (RW + 1) + x1] - dg_int[y1 * (RW + 1) + x0] + dg_int[y0 * (RW + 1) + x0];
    int cnt = (x1 - x0) * (y1 - y0), g = dg_g[y * RW + x], mean = (int)(sum / cnt);
    return g * 100 < mean * 78 && mean - g > 28;         /* clearly darker than the paper around it */
}

/* connected ink parts (8-neighbours); returns how many */
static int dg_label(void)
{
    for (int i = 0; i < RW * RH; i++) dg_lab[i] = dg_ink(i % RW, i / RW) ? -1 : 0;
    int n = 0;
    for (int i = 0; i < RW * RH; i++) {
        if (dg_lab[i] != -1) continue;
        if (n >= DG_PARTS) { dg_lab[i] = 0; continue; }
        int id = ++n, sp = 0;
        dg_part_t *p = &dg_parts[id - 1];
        *p = (dg_part_t){ RW, RH, -1, -1, 0 };
        dg_lab[i] = (int16_t)id;
        dg_stack[sp][0] = (int16_t)(i % RW); dg_stack[sp][1] = (int16_t)(i / RW); sp++;
        while (sp) {
            sp--;
            int x = dg_stack[sp][0], y = dg_stack[sp][1];
            p->area++;
            if (x < p->x0) p->x0 = x;
            if (x > p->x1) p->x1 = x;
            if (y < p->y0) p->y0 = y;
            if (y > p->y1) p->y1 = y;
            for (int dy = -1; dy <= 1; dy++)
                for (int dx = -1; dx <= 1; dx++) {
                    int xx = x + dx, yy = y + dy;
                    if (xx < 0 || yy < 0 || xx >= RW || yy >= RH || dg_lab[yy * RW + xx] != -1) continue;
                    dg_lab[yy * RW + xx] = (int16_t)id;
                    dg_stack[sp][0] = (int16_t)xx; dg_stack[sp][1] = (int16_t)yy; sp++;
                }
        }
    }
    return n;
}

/* one digit (parts with dg_merge == d) -> 28x28 white on black like MNIST; flip = mirrored */
static void dg_mnist(int d, const int *bb, bool flip, uint16_t *out)
{
    int w = bb[2] - bb[0] + 1, h = bb[3] - bb[1] + 1;
    float k = 20.0f / (w > h ? w : h), ox = (DG_S - w * k) / 2, oy = (DG_S - h * k) / 2;
    static float img[DG_S * DG_S];
    float m = 0, cx = 0, cy = 0;
    for (int v = 0; v < DG_S; v++)
        for (int u = 0; u < DG_S; u++) {
            float s = 0;
            for (int j = 0; j < 3; j++)                   /* 3x3 samples per pixel: soft edges like MNIST */
                for (int i = 0; i < 3; i++) {
                    int sx = bb[0] + (int)floorf((u + (i + 0.5f) / 3 - ox) / k);
                    int sy = bb[1] + (int)floorf((v + (j + 0.5f) / 3 - oy) / k);
                    if (sx < bb[0] || sx > bb[2] || sy < bb[1] || sy > bb[3]) continue;
                    int l = dg_lab[sy * RW + sx];
                    if (l > 0 && dg_merge[l - 1] == d) s += 1.0f / 9;
                }
            img[v * DG_S + u] = s; m += s; cx += s * (u + 0.5f); cy += s * (v + 0.5f);
        }
    int sx = m > 0 ? (int)lroundf(DG_S / 2.0f - cx / m) : 0, sy = m > 0 ? (int)lroundf(DG_S / 2.0f - cy / m) : 0;
    for (int v = 0; v < DG_S; v++)
        for (int u = 0; u < DG_S; u++) {
            int su = u - sx, sv = v - sy;
            float s = su >= 0 && su < DG_S && sv >= 0 && sv < DG_S ? img[sv * DG_S + (flip ? DG_S - 1 - su : su)] : 0;
            int g = (int)(s * 255 + 0.5f);
            out[v * DG_S + u] = (uint16_t)(((g >> 3) << 11) | ((g >> 2) << 5) | (g >> 3));
        }
}

static int dg_classify(const uint16_t *img, int *pct)
{
    float lg[10] = { 0 };
    if (ai->run(img, DG_S, DG_S, DG_S, cur->scale, cur->offset, 0) < 0 || ai->read(dg_out, lg, 10) != 10) { *pct = 0; return 0; }
    int best = 0;
    for (int i = 1; i < 10; i++) if (lg[i] > lg[best]) best = i;
    float sum = 0;
    for (int i = 0; i < 10; i++) sum += expf(lg[i] - lg[best]);
    *pct = (int)(100.0f / sum + 0.5f);
    return best;
}

/* is this digit written on paper? The ring around it (no ink) must be bright and even, and the
 * ink clearly darker. A cable on the ceiling or an edge in the room fails this. */
static bool dg_paper(const int *b)
{
    int h = b[3] - b[1] + 1, m = h / 3 + 3;
    int x0 = b[0] - m < 0 ? 0 : b[0] - m, x1 = b[2] + m >= RW ? RW - 1 : b[2] + m;
    int y0 = b[1] - m < 0 ? 0 : b[1] - m, y1 = b[3] + m >= RH ? RH - 1 : b[3] + m;
    long s = 0, s2 = 0, n = 0, si = 0, ni = 0;
    for (int y = y0; y <= y1; y++)
        for (int x = x0; x <= x1; x++) {
            int g = dg_g[y * RW + x];
            if (dg_lab[y * RW + x] > 0) {
                if (x >= b[0] && x <= b[2] && y >= b[1] && y <= b[3]) { si += g; ni++; }
                continue;
            }
            s += g; s2 += g * g; n++;
        }
    if (n < 20 || !ni) return false;
    float mean = (float)s / n, sd = sqrtf(fmaxf(0, (float)s2 / n - mean * mean)), ink = (float)si / ni;
    return mean >= 100 && sd <= 24 && mean - ink >= 45;
}

static void dg_step(void)
{
    dg_grey();
    int np = dg_label();

    /* parts -> digits: drop dots, lines and the box edges; parts above each other are one digit */
    int nd = 0, bb[DG_PARTS][4];
    for (int i = 0; i < np; i++) {
        dg_part_t *p = &dg_parts[i];
        int w = p->x1 - p->x0 + 1, h = p->y1 - p->y0 + 1;
        dg_merge[i] = -1;
        if (p->area < 20 || (w < 6 && h < 6) || h > RH * 0.9f || w > RW / 2) continue;
        if (p->x0 == 0 || p->y0 == 0 || p->x1 == RW - 1 || p->y1 == RH - 1) continue;
        int d = -1;
        for (int k = 0; k < nd && d < 0; k++) {
            int ov = (p->x1 < bb[k][2] ? p->x1 : bb[k][2]) - (p->x0 > bb[k][0] ? p->x0 : bb[k][0]) + 1;
            int nw = w < bb[k][2] - bb[k][0] + 1 ? w : bb[k][2] - bb[k][0] + 1;
            if (ov > nw * 0.6f) d = k;
        }
        if (d < 0) { if (nd >= DG_PARTS) continue; d = nd++; bb[d][0] = p->x0; bb[d][1] = p->y0; bb[d][2] = p->x1; bb[d][3] = p->y1; }
        else {
            if (p->x0 < bb[d][0]) bb[d][0] = p->x0;
            if (p->y0 < bb[d][1]) bb[d][1] = p->y0;
            if (p->x1 > bb[d][2]) bb[d][2] = p->x1;
            if (p->y1 > bb[d][3]) bb[d][3] = p->y1;
        }
        dg_merge[i] = d;
    }
    /* only digits on paper; then the ones of about the same height (one number), the tallest group */
    int cand[DG_PARTS], nc = 0;
    for (int d = 0; d < nd; d++)
        if (bb[d][3] - bb[d][1] + 1 >= 10 && dg_paper(bb[d])) cand[nc++] = d;
    int order[DG_PARTS], no = 0, best_h = 0;
    for (int a = 0; a < nc; a++) {                        /* the height most digits share */
        int ha = bb[cand[a]][3] - bb[cand[a]][1] + 1, cnt = 0;
        for (int b2 = 0; b2 < nc; b2++) {
            int hb = bb[cand[b2]][3] - bb[cand[b2]][1] + 1;
            cnt += hb >= ha * 0.65f && hb <= ha * 1.5f;
        }
        if (cnt > no || (cnt == no && ha > best_h)) { no = cnt; best_h = ha; }
    }
    no = 0;
    for (int a = 0; a < nc; a++) {
        int h = bb[cand[a]][3] - bb[cand[a]][1] + 1;
        if (h >= best_h * 0.65f && h <= best_h * 1.5f) order[no++] = cand[a];
    }
    for (int a = 0; a < no; a++)                          /* left to right */
        for (int b = a + 1; b < no; b++)
            if (bb[order[b]][0] < bb[order[a]][0]) { int t = order[a]; order[a] = order[b]; order[b] = t; }
    if (no > DG_MAX) no = DG_MAX;

    /* read every digit both ways */
    static uint16_t tmp[DG_S * DG_S];
    int vn[DG_MAX], pn[DG_MAX], vm[DG_MAX], pm[DG_MAX];
    float sn = 0, sm = 0;
    for (int i = 0; i < no; i++) {
        int d = order[i];
        dg_mnist(d, bb[d], false, dg_img[i]);
        vn[i] = dg_classify(dg_img[i], &pn[i]);
        dg_mnist(d, bb[d], true, tmp);
        vm[i] = dg_classify(tmp, &pm[i]);
        sn += pn[i]; sm += pm[i];
    }
    if (no) {                                             /* which way reads more surely, over time */
        dg_sn = 0.85f * dg_sn + 0.15f * sn / no / 100;
        dg_sm = 0.85f * dg_sm + 0.15f * sm / no / 100;
        if (!dg_mirror && dg_sm > dg_sn + 0.08f) dg_mirror = 1;
        else if (dg_mirror && dg_sn > dg_sm + 0.08f) dg_mirror = 0;
    }
    char num[DG_MAX + 1];
    for (int i = 0; i < no; i++) {
        int k = dg_mirror ? no - 1 - i : i;               /* mirrored: the digits run right to left */
        int d = order[k];
        dg_bx[i][0] = DG_X0 + bb[d][0] * 2; dg_bx[i][1] = DG_Y0 + bb[d][1] * 2;
        dg_bx[i][2] = DG_X0 + bb[d][2] * 2 + 1; dg_bx[i][3] = DG_Y0 + bb[d][3] * 2 + 1;
        dg_val[i] = dg_mirror ? vm[k] : vn[k];
        dg_pct[i] = dg_mirror ? pm[k] : pn[k];
        num[i] = dg_pct[i] >= DG_SURE ? (char)('0' + dg_val[i]) : '-';
    }
    if (dg_mirror)                                        /* thumbnails were made in reading order above */
        for (int i = 0; i < no; i++) { int d = order[no - 1 - i]; dg_mnist(d, bb[d], true, dg_img[i]); }
    num[no] = 0;
    dg_n = no;
    static int same;
    same = no && !strcmp(num, dg_last) ? same + 1 : 0;
    if (same >= 2 && !strchr(num, '-')) {                 /* the same 3 frames in a row: show it */
        memcpy(dg_num, num, sizeof num);
        dg_num_t = papp_time_us();
    }
    memcpy(dg_last, num, sizeof num);
}

static int digits_thread(void *arg)
{
    (void)arg;
    while (ai_run_flag) {
        if (ai_state != 1) { papp_delay_ms(3); continue; }
        ai_state = 2;
        int64_t t0 = papp_time_us();
        dg_step();
        ai_us = papp_time_us() - t0;
        ai_state = 0;
    }
    return 0;
}

/* ── screen (main thread) ── */
static void digits_draw(char *lab, int labn, uint16_t *lab_col)
{
    int64_t now = papp_time_us();
    frame_rect(DG_X0 - 3, DG_Y0 - 3, DG_X1 - DG_X0 + 6, DG_Y1 - DG_Y0 + 6, 3, PAPP_RGB565(255, 255, 255));
    int n = dg_n;
    for (int i = 0; i < n; i++) {
        uint16_t c = dg_pct[i] >= DG_SURE ? PAPP_RGB565(90, 255, 120) : PAPP_RGB565(255, 200, 60);
        frame_rect(dg_bx[i][0] - 4, dg_bx[i][1] - 4, dg_bx[i][2] - dg_bx[i][0] + 9, dg_bx[i][3] - dg_bx[i][1] + 9, 3, c);
        char d[2] = { dg_pct[i] >= DG_SURE ? (char)('0' + dg_val[i]) : '-', 0 };
        int ty = dg_bx[i][1] - 40 < 46 ? dg_bx[i][3] + 8 : dg_bx[i][1] - 40;
        rect(dg_bx[i][0] - 4, ty, 30, 34, 0x0000, 20);
        text(dg_bx[i][0], ty + 3, d, c, 4);
        int x0 = 10 + i * 64, y0 = H - 64 - 62;           /* what the model saw */
        if (x0 + 56 < W)
            for (int v = 0; v < DG_S; v++)
                for (int u = 0; u < DG_S; u++) rect(x0 + u * 2, y0 + v * 2, 2, 2, dg_img[i][v * DG_S + u], 32);
    }
    bool fresh = dg_num_t && now - dg_num_t < 2000000;
    rect(130, 46, W - 260, 54, 0x0000, 18);
    if (dg_num[0]) text_c(50, dg_num, fresh ? 0xFFFF : PAPP_RGB565(150, 160, 180), strlen(dg_num) > 9 ? 4 : 6);
    else text_c(62, "SHOW A NUMBER ON PAPER", PAPP_RGB565(170, 180, 200), 3);

    if (fresh) snprintf(lab, labn, "NUMBER: %s", dg_num);
    else if (n) snprintf(lab, labn, "HOLD STILL...");
    else snprintf(lab, labn, "DARK PEN, WHITE PAPER, IN THE BOX");
    *lab_col = fresh ? PAPP_RGB565(90, 255, 160) : PAPP_RGB565(200, 200, 200);
}
