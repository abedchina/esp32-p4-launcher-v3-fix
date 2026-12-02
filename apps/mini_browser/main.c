/*
 * Mini Browser - by Abed Mihilia. A light web browser for the P4 launcher (no JavaScript):
 * text, headings, lists, links, JPEG pictures, Hebrew right-to-left, search.
 *
 * Top bar:  <  back   ⌂ home   [address - tap to type]   X exit
 * Typing:   an address (ynet.co.il, https://...) or words: Go = DuckDuckGo Lite search,
 *           W = Wikipedia (Hebrew words -> he.wikipedia, else en.wikipedia).
 * Pages are read once (up to 2 MB) and laid out; drag to scroll, tap a blue link to open it.
 * Sites built on JavaScript (Google, YouTube, Gmail) do not work - by design of a light browser.
 */
#include "papp/papp.h"
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "tjpgd.h"

PAPP_MANIFEST(.id = "abed.browser", .name = "Mini Browser", .version = PAPP_APP_VERSION, .main_stack = 32768);

#define W 800
#define H 480
#define BAR 52
#define MARGIN 16
#define CWID (W - 2 * MARGIN - 8)          /* text width (scrollbar on the right) */
#define KB_Y 246                           /* keyboard top */

static uint16_t *px;
static int stride;

/* ══ colours / drawing ══════════════════════════════════════════════════ */
static inline uint16_t rgb(int r, int g, int b) { return PAPP_RGB565(r, g, b); }
#define C_PAGE  PAPP_RGB565(255, 255, 255)
#define C_TEXT  PAPP_RGB565(24, 26, 30)
#define C_HEAD  PAPP_RGB565(10, 40, 90)
#define C_LINK  PAPP_RGB565(20, 70, 200)
#define C_GRAY  PAPP_RGB565(110, 115, 125)
#define C_BAR   PAPP_RGB565(18, 32, 58)
#define C_BAR2  PAPP_RGB565(34, 52, 86)
#define C_INK   PAPP_RGB565(232, 238, 246)
#define C_KEY   PAPP_RGB565(56, 64, 80)
#define C_KEYD  PAPP_RGB565(36, 42, 54)

static inline uint16_t blend(uint16_t d, uint16_t s, int a)
{
    uint32_t dd = (d | ((uint32_t)d << 16)) & 0x07E0F81F, ss = (s | ((uint32_t)s << 16)) & 0x07E0F81F;
    uint32_t r = ((((ss - dd) * a) >> 5) + dd) & 0x07E0F81F;
    return (uint16_t)(r | (r >> 16));
}
static int clip_y0 = 0, clip_y1 = H;
static void rect(int x, int y, int w, int h, uint16_t c)
{
    int x0 = x < 0 ? 0 : x, y0 = y < clip_y0 ? clip_y0 : y, x1 = x + w > W ? W : x + w, y1 = y + h > clip_y1 ? clip_y1 : y + h;
    for (int j = y0; j < y1; j++) { uint16_t *r = &px[j * stride]; for (int i = x0; i < x1; i++) r[i] = c; }
}

/* ══ fonts ══════════════════════════════════════════════════════════════ */
#include "font_he.h"
enum { F_BODY, F_BOLD, F_H2, F_H1, NF };
static const font_t *FONT[NF] = { &font_body, &font_bold, &font_h2, &font_h1 };
static const glyph_t *gcache[NF][0x600];

static void fonts_init(void)
{
    for (int f = 0; f < NF; f++)
        for (int i = 0; i < FONT[f]->n; i++)
            if (FONT[f]->g[i].cp < 0x600) gcache[f][FONT[f]->g[i].cp] = &FONT[f]->g[i];
}
static const glyph_t *glyph(int f, uint32_t cp)
{
    if (cp < 0x600) return gcache[f][cp];
    for (int i = 0; i < FONT[f]->n; i++) if (FONT[f]->g[i].cp == cp) return &FONT[f]->g[i];
    return NULL;
}
static uint32_t utf8_next(const char **ps, const char *end)
{
    const uint8_t *s = (const uint8_t *)*ps;
    uint32_t c = *s++;
    int need = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
    if (end && (const char *)s + need > end) { *ps = end; return '?'; }
    if (need == 3) { c = (c & 7) << 18 | (s[0] & 63) << 12 | (s[1] & 63) << 6 | (s[2] & 63); s += 3; }
    else if (need == 2) { c = (c & 15) << 12 | (s[0] & 63) << 6 | (s[1] & 63); s += 2; }
    else if (need == 1) { c = (c & 31) << 6 | (s[0] & 63); s += 1; }
    *ps = (const char *)s;
    return c;
}
static void draw_glyph(int f, const glyph_t *g, int x, int y, uint16_t c)
{
    const uint8_t *b = FONT[f]->bits + g->off;
    for (int j = 0; j < g->h; j++) {
        int yy = y + g->y + j;
        if (yy < clip_y0 || yy >= clip_y1) continue;
        for (int i = 0; i < g->w; i++) {
            int a = b[j * g->w + i], xx = x + g->x + i;
            if (!a || (unsigned)xx >= W) continue;
            uint16_t *p = &px[yy * stride + xx];
            *p = a >= 250 ? c : blend(*p, c, (a * 33) >> 8);
        }
    }
}
static int is_heb(uint32_t c) { return c >= 0x590 && c <= 0x5FF; }
static int is_ltr(uint32_t c) { return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= 0xC0 && c < 0x590); }

#define MAXCP 160
/* one word in visual order: Hebrew reversed, digit / Latin runs inside it kept left to right */
static int visual(const char *s, int len, uint32_t *v)
{
    uint32_t cp[MAXCP];
    int n = 0, heb = 0;
    const char *e = s + len;
    while (s < e && n < MAXCP) {
        uint32_t c = utf8_next(&s, e);
        if (c >= 0x591 && c <= 0x5C7 && c != 0x5BE) continue;          /* niqqud: not in the font */
        cp[n] = c; heb |= is_heb(c); n++;
    }
    if (!heb) { memcpy(v, cp, n * sizeof(uint32_t)); return n; }
    for (int i = 0; i < n; i++) {
        uint32_t c = cp[n - 1 - i];
        v[i] = c == '(' ? ')' : c == ')' ? '(' : c == '[' ? ']' : c == ']' ? '[' : c == '<' ? '>' : c == '>' ? '<' : c;
    }
    for (int i = 0; i < n;) {                                         /* LTR runs back in order */
        if (!is_ltr(v[i])) { i++; continue; }
        int j = i;
        while (j < n && (is_ltr(v[j]) || ((v[j] == '.' || v[j] == ',' || v[j] == ':') && j + 1 < n && is_ltr(v[j + 1])))) j++;
        for (int a = i, b = j - 1; a < b; a++, b--) { uint32_t t = v[a]; v[a] = v[b]; v[b] = t; }
        i = j;
    }
    return n;
}
static int text_w(int f, const char *s, int len)
{
    int w = 0;
    const char *e = s + len;
    while (s < e) { const glyph_t *g = glyph(f, utf8_next(&s, e)); if (g) w += g->adv; }
    return w;
}
static void draw_word(int f, const char *s, int len, int x, int y, uint16_t c)
{
    uint32_t v[MAXCP];
    int n = visual(s, len, v);
    for (int i = 0; i < n; i++) { const glyph_t *g = glyph(f, v[i]); if (g) { draw_glyph(f, g, x, y, c); x += g->adv; } }
}
/* a whole short string (bar, buttons): right-aligned at xr when it has Hebrew, else left at xl */
static int str_has_heb(const char *s) { while (*s) if (is_heb(utf8_next(&s, NULL))) return 1; return 0; }
static void draw_str(int f, const char *s, int xl, int xr, int y, uint16_t c);

/* ══ document ═══════════════════════════════════════════════════════════ */
typedef struct { uint32_t off; uint16_t len, w; int16_t x; uint8_t font, glue; int16_t link; uint16_t color; } word_t;
typedef struct { int32_t y; uint16_t h; uint32_t w0; uint16_t nw; int16_t img; } line_t;
typedef struct { uint32_t url; uint16_t *px; int w, h; } img_t;

#define POOL_SZ (3 * 1024 * 1024)
#define MAXW 120000
#define MAXLINES 30000
#define MAXLINKS 6000
#define MAXIMG 16
static char *pool;   static uint32_t pool_n;
static word_t *words; static int nwords;
static line_t *lines; static int nlines;
static uint32_t *links; static int nlinks;
static img_t imgs[MAXIMG]; static int nimgs;
static int32_t doc_h;
static char page_url[1024], page_title[160], base_url[1024];

static uint32_t pool_add(const char *s, int len)
{
    if (pool_n + len + 1 > POOL_SZ) return 0;
    uint32_t o = pool_n;
    memcpy(pool + pool_n, s, len);
    pool[pool_n + len] = 0;
    pool_n += len + 1;
    return o;
}

static void doc_clear(void)
{
    pool_n = 1; nwords = 0; nlines = 0; nlinks = 0; doc_h = 8;
    for (int i = 0; i < nimgs; i++) papp_free(imgs[i].px);
    nimgs = 0;
    page_title[0] = 0;
}

/* ── paragraph builder → lines ── */
typedef struct { uint32_t off; uint16_t len; uint8_t font, glue; int16_t link; uint16_t color; } pw_t;
static pw_t pw[4000];
static int npw, p_indent, p_space_before, p_bullet;

static int word_dir(const pw_t *w)          /* 1 rtl, 2 ltr, 0 neutral */
{
    const char *s = pool + w->off, *e = s + w->len;
    while (s < e) { uint32_t c = utf8_next(&s, e); if (is_heb(c)) return 1; if (is_ltr(c)) return 2; }
    return 0;
}

static void emit_line(int first, int count, int rtl, int indent, int lh)
{
    if (nlines >= MAXLINES || nwords + count > MAXW) return;
    line_t *L = &lines[nlines++];
    L->y = doc_h; L->h = (uint16_t)lh; L->w0 = (uint32_t)nwords; L->nw = (uint16_t)count; L->img = -1;
    int sp = FONT[F_BODY]->g[0].adv;                                 /* ' ' is the first glyph */
    /* visual placement: runs of the other direction keep their own order */
    int xr = MARGIN + CWID - (rtl ? indent : 0), xl = MARGIN + (rtl ? 0 : indent);
    int i = first;
    while (i < first + count) {
        int d = word_dir(&pw[i]);
        int other = rtl ? d == 2 : d == 1;
        int j = i + 1;
        if (other) while (j < first + count && (rtl ? word_dir(&pw[j]) != 1 : word_dir(&pw[j]) != 2)) j++;
        /* run i..j-1 */
        int tw = 0;
        for (int k = i; k < j; k++) tw += text_w(pw[k].font, pool + pw[k].off, pw[k].len) + (k > i && !pw[k].glue ? sp : 0);
        int x0 = rtl ? xr - tw : xl;
        int x = other ? (rtl ? x0 : xl + tw) : (rtl ? xr : xl);
        for (int k = i; k < j; k++) {
            word_t *w = &words[nwords++];
            w->off = pw[k].off; w->len = pw[k].len; w->font = pw[k].font; w->glue = pw[k].glue;
            w->link = pw[k].link; w->color = pw[k].color;
            w->w = (uint16_t)text_w(w->font, pool + w->off, w->len);
            int gap = (k > i && !pw[k].glue) ? sp : 0;
            if (rtl && !other) { x -= gap; x -= w->w; w->x = (int16_t)x; }           /* right to left */
            else if (!rtl && other) { x -= gap; x -= w->w; w->x = (int16_t)x; }      /* Hebrew run in an LTR line */
            else { x += gap; w->x = (int16_t)x; x += w->w; }                         /* left to right */
        }
        if (rtl) xr = x0 - sp; else xl += tw + sp;
        L->nw = (uint16_t)(nwords - L->w0);
        i = j;
    }
    doc_h += lh;
}

static void flush_para(void)
{
    if (!npw) { p_bullet = 0; return; }
    int rtl = 0;
    for (int i = 0; i < npw; i++) { int d = word_dir(&pw[i]); if (d) { rtl = d == 1; break; } }
    if (p_bullet) {                                                    /* "•" before the first word */
        memmove(&pw[1], &pw[0], sizeof(pw_t) * (npw < 3999 ? npw : 3999));
        if (npw < 3999) npw++;
        pw[0] = (pw_t){ pool_add("\xE2\x80\xA2", 3), 3, F_BODY, 0, -1, C_TEXT };
    }
    doc_h += p_space_before;
    int maxw = CWID - p_indent, sp = FONT[F_BODY]->g[0].adv;
    int start = 0, lw = 0, lh = 0;
    for (int i = 0; i < npw; i++) {
        int w = text_w(pw[i].font, pool + pw[i].off, pw[i].len);
        int add = (i > start && !pw[i].glue ? sp : 0) + w;
        if (i > start && lw + add > maxw && !pw[i].glue) {
            emit_line(start, i - start, rtl, p_indent, lh);
            start = i; lw = w; lh = 0;
        } else lw += add;
        int fh = FONT[pw[i].font]->height + 6;
        if (fh > lh) lh = fh;
    }
    if (start < npw) emit_line(start, npw - start, rtl, p_indent, lh);
    npw = 0; p_bullet = 0;
    doc_h += 4;
}

static void add_image_line(int img)
{
    if (nlines >= MAXLINES) return;
    flush_para();
    line_t *L = &lines[nlines++];
    L->y = doc_h; L->h = (uint16_t)(imgs[img].h + 10); L->w0 = 0; L->nw = 0; L->img = (int16_t)img;
    doc_h += L->h;
}

/* ══ URLs ═══════════════════════════════════════════════════════════════ */
static void url_resolve(const char *base, const char *href, char *out, size_t n)
{
    while (*href == ' ') href++;
    if (!strncmp(href, "http://", 7) || !strncmp(href, "https://", 8)) { snprintf(out, n, "%s", href); return; }
    const char *se = strstr(base, "://");
    if (!se) { snprintf(out, n, "%s", href); return; }
    if (href[0] == '/' && href[1] == '/') { snprintf(out, n, "%.*s:%s", (int)(se - base), base, href); return; }
    const char *hs = se + 3, *he = strchr(hs, '/');
    int origin = he ? (int)(he - base) : (int)strlen(base);
    if (href[0] == '/') { snprintf(out, n, "%.*s%s", origin, base, href); return; }
    if (href[0] == '?') {
        const char *q = strchr(base, '?');
        snprintf(out, n, "%.*s%s", q ? (int)(q - base) : (int)strlen(base), base, href);
        return;
    }
    /* relative: the base's folder + href, with ../ */
    char dir[1024];
    const char *q = strchr(base, '?');
    int blen = q ? (int)(q - base) : (int)strlen(base);
    int last = blen;
    while (last > origin && base[last - 1] != '/') last--;
    if (last <= origin) { snprintf(dir, sizeof dir, "%.*s/", origin, base); }
    else snprintf(dir, sizeof dir, "%.*s", last, base);
    while (!strncmp(href, "../", 3)) {
        href += 3;
        int l = (int)strlen(dir) - 1;
        while (l > origin && dir[l - 1] != '/') l--;
        if (l > origin) dir[l] = 0;
    }
    if (!strncmp(href, "./", 2)) href += 2;
    snprintf(out, n, "%s%s", dir, href);
}

static int hexv(int c) { return c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10 : -1; }
static void url_decode(const char *s, int len, char *out, size_t n)
{
    size_t o = 0;
    for (int i = 0; i < len && o + 1 < n; i++) {
        if (s[i] == '%' && i + 2 < len && hexv(s[i + 1]) >= 0 && hexv(s[i + 2]) >= 0) {
            out[o++] = (char)(hexv(s[i + 1]) * 16 + hexv(s[i + 2])); i += 2;
        } else out[o++] = s[i] == '+' ? ' ' : s[i];
    }
    out[o] = 0;
}
static void url_encode(const char *s, char *out, size_t n)
{
    size_t o = 0;
    for (; *s && o + 4 < n; s++) {
        unsigned char c = (unsigned char)*s;
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out[o++] = (char)c;
        else if (c == ' ') out[o++] = '+';
        else o += (size_t)snprintf(out + o, n - o, "%%%02X", c);
    }
    out[o] = 0;
}

/* ══ network ════════════════════════════════════════════════════════════ */
static const papp_if_net_t *net;
static papp_surface_t *surf;
static void draw_frame(void);
static char status_msg[160];

static const char HDRS[] = "User-Agent: Lynx/2.9.0 libwww-FM/2.14 (P4 Mini Browser)\r\n"
                           "Accept: text/html,text/plain,image/jpeg;q=0.9,*/*;q=0.5\r\n"
                           "Accept-Language: he,en;q=0.8\r\n";

/* GET url -> malloc'd buffer (0-terminated). Returns length, < 0 = error / status */
static long http_fetch(const char *url, char **out, long max, char *ctype, size_t ctn, const char *what)
{
    *out = NULL;
    if (!net) return -1;
    if (net->up(10000) < 0) { if (papp_ui_wifi() != 1) return -2; }
    papp_http_req_t rq = { .url = url, .headers = HDRS, .timeout_ms = 15000, .max_redirects = 8 };
    int st = 0;
    papp_http_t *h = net->http_open(&rq, &st);
    if (!h) return st ? st : -3;
    if (st != 200) { net->http_close(h); return st > 0 ? -st : -4; }
    if (ctype) { ctype[0] = 0; net->http_header(h, "Content-Type", ctype, ctn); }
    long total = net->http_length(h);
    long cap = total > 0 && total < max ? total + 1 : 256 * 1024;
    char *buf = papp_alloc((size_t)cap + 1, PAPP_MEM_LARGE, 4);
    if (!buf) { net->http_close(h); return -5; }
    long got = 0;
    int64_t t_draw = 0;
    for (;;) {
        if (got + 16384 > cap) {
            if (cap >= max) break;
            long ncap = cap * 2 > max ? max : cap * 2;
            char *nb = papp_alloc((size_t)ncap + 1, PAPP_MEM_LARGE, 4);
            if (!nb) break;
            memcpy(nb, buf, (size_t)got); papp_free(buf); buf = nb; cap = ncap;
        }
        int n = net->http_read(h, buf + got, (size_t)(cap - got > 16384 ? 16384 : cap - got));
        if (n <= 0) break;
        got += n;
        if (papp_time_us() - t_draw > 150000) {
            snprintf(status_msg, sizeof status_msg, "%s  %ld KB", what, got / 1024);
            draw_frame();
            t_draw = papp_time_us();
        }
        if (papp_exit_requested()) break;
    }
    net->http_close(h);
    buf[got] = 0;
    *out = buf;
    return got;
}

/* ══ JPEG pictures ══════════════════════════════════════════════════════ */
static uint8_t jwork[48 * 1024];
typedef struct { const uint8_t *p; size_t len, pos; uint16_t *dst; int dw, dh; } jsrc_t;
static size_t jin(JDEC *jd, uint8_t *buf, size_t n)
{
    jsrc_t *d = (jsrc_t *)jd->device;
    size_t left = d->len - d->pos;
    if (n > left) n = left;
    if (buf) memcpy(buf, d->p + d->pos, n);
    d->pos += n;
    return n;
}
static int jout(JDEC *jd, void *bmp, JRECT *r)
{
    jsrc_t *d = (jsrc_t *)jd->device;
    const uint16_t *s = (const uint16_t *)bmp;
    for (int y = r->top; y <= r->bottom; y++)
        for (int x = r->left; x <= r->right; x++, s++)
            if (x < d->dw && y < d->dh) {
                uint16_t v = *s;                                       /* B and R swapped in this TJpgDec */
                d->dst[y * d->dw + x] = (uint16_t)((v & 0x1F) << 11 | (v & 0x7E0) | (v >> 11));
            }
    return 1;
}
static int load_jpeg(img_t *im, const uint8_t *data, long len, int maxw, int maxh)
{
    JDEC jd;
    jsrc_t src = { data, (size_t)len, 0, NULL, 0, 0 };
    if (jd_prepare(&jd, jin, jwork, sizeof jwork, &src) != JDR_OK) return 0;
    int sc = 0;
    while (sc < 3 && ((jd.width >> sc) > maxw || (jd.height >> sc) > maxh)) sc++;
    int dw = (jd.width + (1 << sc) - 1) >> sc, dh = (jd.height + (1 << sc) - 1) >> sc;
    if (dw > maxw) dw = maxw;
    if (dh > maxh) dh = maxh;
    src.dst = papp_alloc((size_t)dw * dh * 2, PAPP_MEM_LARGE, 4);
    if (!src.dst) return 0;
    src.dw = dw; src.dh = dh;
    if (jd_decomp(&jd, jout, (uint8_t)sc) != JDR_OK) { papp_free(src.dst); return 0; }
    im->px = src.dst; im->w = dw; im->h = dh;
    return 1;
}

/* ══ HTML → document ════════════════════════════════════════════════════ */
static int cur_font = F_BODY, cur_link = -1, bold_depth, glue_next, pre_depth;
static uint16_t cur_color = C_TEXT;
static char tbuf[8192];
static int tlen, t_space_before;

static void text_flush(void)
{
    if (!tlen) return;
    int i = 0;
    int first = 1;
    while (i < tlen) {
        while (i < tlen && tbuf[i] == ' ') { i++; first = 0; }
        if (i >= tlen) { glue_next = 0; break; }
        int j = i;
        while (j < tlen && tbuf[j] != ' ') j++;
        if (npw < 4000) {
            int f = cur_font == F_BODY && bold_depth ? F_BOLD : cur_font;
            pw_t *w = &pw[npw++];
            w->off = pool_add(tbuf + i, j - i); w->len = (uint16_t)(j - i);
            w->font = (uint8_t)f; w->link = (int16_t)cur_link;
            w->color = cur_link >= 0 ? C_LINK : cur_color;
            w->glue = (uint8_t)(first && glue_next && !t_space_before);
            if (npw == 4000) flush_para();
        }
        first = 0;
        glue_next = 1;
        i = j;
        if (i < tlen && tbuf[i] == ' ') glue_next = 0;
    }
    if (tlen && tbuf[tlen - 1] == ' ') glue_next = 0;
    tlen = 0; t_space_before = 0;
}
static void text_put(uint32_t c)
{
    if (c == '\n' || c == '\r' || c == '\t' || c == 0xA0) c = ' ';
    if (c == ' ') {
        if (tlen == 0) { t_space_before = 1; glue_next = 0; return; }
        if (tbuf[tlen - 1] == ' ') return;
    }
    if (c == 0xAD || c == 0x200E || c == 0x200F || c == 0x200B || c == 0xFEFF) return;    /* soft hyphen, marks */
    if (tlen > (int)sizeof tbuf - 8) text_flush();
    if (c < 0x80) tbuf[tlen++] = (char)c;
    else if (c < 0x800) { tbuf[tlen++] = (char)(0xC0 | c >> 6); tbuf[tlen++] = (char)(0x80 | (c & 63)); }
    else if (c < 0x10000) { tbuf[tlen++] = (char)(0xE0 | c >> 12); tbuf[tlen++] = (char)(0x80 | (c >> 6 & 63)); tbuf[tlen++] = (char)(0x80 | (c & 63)); }
}

static const struct { const char *n; uint16_t c; } ENT[] = {
    {"amp", '&'}, {"lt", '<'}, {"gt", '>'}, {"quot", '"'}, {"apos", '\''}, {"nbsp", ' '}, {"shy", 0xAD},
    {"ndash", 0x2013}, {"mdash", 0x2014}, {"hellip", 0x2026}, {"laquo", 0xAB}, {"raquo", 0xBB},
    {"lsquo", 0x2018}, {"rsquo", 0x2019}, {"ldquo", 0x201C}, {"rdquo", 0x201D}, {"bull", 0x2022},
    {"middot", 0xB7}, {"copy", 0xA9}, {"reg", 0xAE}, {"times", 0xD7}, {"deg", 0xB0}, {"euro", 0x20AC},
    {"pound", 0xA3}, {"sect", 0xA7}, {"lrm", 0x200E}, {"rlm", 0x200F}, {"zwj", 0x200B}, {"zwnj", 0x200B},
};
/* &...; at s -> code point, advances *ps; 0 = not an entity */
static uint32_t entity(const char **ps, const char *e)
{
    const char *s = *ps + 1;
    char name[12];
    int n = 0;
    while (s < e && *s != ';' && n < 11 && (isalnum((unsigned char)*s) || *s == '#')) name[n++] = *s++;
    if (s >= e || *s != ';' || !n) return 0;
    name[n] = 0;
    uint32_t c = 0;
    if (name[0] == '#') c = (uint32_t)(name[1] == 'x' || name[1] == 'X' ? strtoul(name + 2, NULL, 16) : strtoul(name + 1, NULL, 10));
    else for (unsigned i = 0; i < sizeof ENT / sizeof ENT[0]; i++) if (!strcmp(name, ENT[i].n)) { c = ENT[i].c; break; }
    if (!c) return 0;
    *ps = s + 1;
    return c;
}

/* "sub" inside the first alen bytes of a (the tag's attributes; not 0-terminated) */
static int has_sub(const char *a, int alen, const char *sub)
{
    int n = (int)strlen(sub);
    for (int i = 0; i + n <= alen; i++) if (!strncasecmp(a + i, sub, (size_t)n)) return 1;
    return 0;
}

static int attr(const char *a, int alen, const char *name, char *out, size_t n)
{
    size_t nl = strlen(name);
    for (int i = 0; i + (int)nl < alen; i++) {
        if (strncasecmp(a + i, name, nl) || (i && !isspace((unsigned char)a[i - 1]))) continue;
        int j = i + (int)nl;
        while (j < alen && a[j] == ' ') j++;
        if (j >= alen || a[j] != '=') continue;
        j++;
        while (j < alen && a[j] == ' ') j++;
        char q = (a[j] == '"' || a[j] == '\'') ? a[j++] : 0;
        int k = j;
        while (k < alen && (q ? a[k] != q : !isspace((unsigned char)a[k]) && a[k] != '>')) k++;
        size_t o = 0;
        for (const char *s = a + j, *e = a + k; s < e && o + 4 < n;) {         /* decode &amp; in URLs */
            if (*s == '&') { const char *t = s; uint32_t c = entity(&t, e); if (c && c < 0x80) { out[o++] = (char)c; s = t; continue; } }
            out[o++] = *s++;
        }
        out[o] = 0;
        return 1;
    }
    return 0;
}

static int link_add(const char *href)
{
    if (nlinks >= MAXLINKS || !href[0] || href[0] == '#' || !strncasecmp(href, "javascript:", 11) || !strncasecmp(href, "mailto:", 7)) return -1;
    char abs[1024];
    url_resolve(base_url, href, abs, sizeof abs);
    const char *u = strstr(abs, "uddg=");                              /* DuckDuckGo result: the real address */
    if (u && strstr(abs, "duckduckgo.com/l/")) {
        u += 5;
        const char *e = strchr(u, '&');
        char dec[1024];
        url_decode(u, e ? (int)(e - u) : (int)strlen(u), dec, sizeof dec);
        snprintf(abs, sizeof abs, "%s", dec);
    }
    links[nlinks] = pool_add(abs, (int)strlen(abs));
    return nlinks++;
}

static void block(int space)
{
    text_flush();
    flush_para();
    p_space_before = space;
    glue_next = 0;
}

static char img_urls[MAXIMG][512];
static int img_req;

static void parse_html(const char *h, long len)
{
    const char *s = h, *e = h + len;
    int heading = 0, list_depth = 0, quote = 0, skip_depth = 0, in_title = 0, tlen0 = 0;
    char skip_tag[16] = "";
    cur_font = F_BODY; cur_link = -1; bold_depth = 0; glue_next = 0; cur_color = C_TEXT;
    npw = 0; p_indent = 0; p_space_before = 0; p_bullet = 0; tlen = 0;
    while (s < e) {
        if (*s != '<') {
            if (skip_depth) { s++; continue; }
            uint32_t c;
            if (*s == '&') { c = entity(&s, e); if (!c) { c = '&'; s++; } }
            else c = utf8_next(&s, e);
            if (in_title) {
                if (c == '\n' || c == '\t' || c == '\r') c = ' ';
                if (tlen0 < (int)sizeof page_title - 4 && !(c == ' ' && (!tlen0 || page_title[tlen0 - 1] == ' '))) {
                    if (c < 0x80) page_title[tlen0++] = (char)c;
                    else if (c < 0x800) { page_title[tlen0++] = (char)(0xC0 | c >> 6); page_title[tlen0++] = (char)(0x80 | (c & 63)); }
                    else { page_title[tlen0++] = (char)(0xE0 | c >> 12); page_title[tlen0++] = (char)(0x80 | (c >> 6 & 63)); page_title[tlen0++] = (char)(0x80 | (c & 63)); }
                }
                continue;
            }
            text_put(c);
            continue;
        }
        if (s + 4 <= e && !strncmp(s, "<!--", 4)) {
            const char *t = strstr(s + 4, "-->");
            s = t ? t + 3 : e;
            continue;
        }
        const char *t = s + 1;
        int close = 0;
        if (t < e && *t == '/') { close = 1; t++; }
        char name[16];
        int n = 0;
        while (t < e && n < 15 && (isalnum((unsigned char)*t) || *t == '-' || *t == ':')) name[n++] = (char)tolower((unsigned char)*t++);
        name[n] = 0;
        const char *a = t;
        char q = 0;
        while (t < e && (q || *t != '>')) { if (q) { if (*t == q) q = 0; } else if (*t == '"' || *t == '\'') q = *t; t++; }
        int alen = (int)(t - a);
        s = t < e ? t + 1 : e;
        if (!n) continue;
        /* skipped elements: script/style/... and hidden ones, until the matching close */
        if (skip_depth) {
            if (!strcmp(name, skip_tag)) skip_depth += close ? -1 : (alen && a[alen - 1] == '/') ? 0 : 1;
            continue;
        }
        if (!close && (!strcmp(name, "script") || !strcmp(name, "style") || !strcmp(name, "svg") || !strcmp(name, "template") ||
                       !strcmp(name, "select") || !strcmp(name, "iframe") || !strcmp(name, "object") || !strcmp(name, "canvas") ||
                       !strcmp(name, "math") || !strcmp(name, "button") ||
                       has_sub(a, alen, " hidden") || has_sub(a, alen, "display:none") || has_sub(a, alen, "display: none") ||
                       has_sub(a, alen, "aria-hidden=\"true\""))) {
            if (alen && a[alen - 1] == '/') continue;
            snprintf(skip_tag, sizeof skip_tag, "%s", name);
            skip_depth = 1;
            continue;
        }
        if (!strcmp(name, "title")) { if (!close) { in_title = 1; tlen0 = 0; } else { in_title = 0; page_title[tlen0] = 0; } continue; }
        if (!strcmp(name, "base") && !close) { char hb[512]; if (attr(a, alen, "href", hb, sizeof hb)) url_resolve(page_url, hb, base_url, sizeof base_url); continue; }
        if (!strcmp(name, "a")) {
            text_flush();
            if (!close) { char href[1024]; cur_link = attr(a, alen, "href", href, sizeof href) ? link_add(href) : -1; }
            else cur_link = -1;
            continue;
        }
        if (!strcmp(name, "b") || !strcmp(name, "strong")) { text_flush(); bold_depth += close ? (bold_depth > 0 ? -1 : 0) : 1; continue; }
        if (!strcmp(name, "img") && !close) {
            char src[512] = "", w[16] = "", hh[16] = "";
            if (!attr(a, alen, "src", src, sizeof src) || !strncmp(src, "data:", 5)) attr(a, alen, "data-src", src, sizeof src);
            attr(a, alen, "width", w, sizeof w); attr(a, alen, "height", hh, sizeof hh);
            int iw = atoi(w), ih = atoi(hh);
            char *dot = strrchr(src, '.');
            int jpg = dot && (!strncasecmp(dot, ".jpg", 4) || !strncasecmp(dot, ".jpeg", 5));
            if (src[0] && strncmp(src, "data:", 5) && jpg && (iw == 0 || iw >= 60) && (ih == 0 || ih >= 40) && img_req < MAXIMG) {
                text_flush(); flush_para();
                url_resolve(base_url, src, img_urls[img_req], sizeof img_urls[0]);
                /* placeholder line: the picture comes after the page text is read */
                if (nlines < MAXLINES) {
                    line_t *L = &lines[nlines++];
                    L->y = doc_h; L->h = 0; L->w0 = 0; L->nw = 0; L->img = (int16_t)(1000 + img_req);
                }
                img_req++;
            }
            continue;
        }
        if (name[0] == 'h' && name[1] >= '1' && name[1] <= '6' && !name[2]) {
            block(close ? 6 : 12);
            heading = close ? 0 : name[1] - '0';
            cur_font = !heading ? F_BODY : heading == 1 ? F_H1 : heading <= 3 ? F_H2 : F_BOLD;
            cur_color = heading ? C_HEAD : C_TEXT;
            continue;
        }
        if (!strcmp(name, "br")) { text_flush(); flush_para(); continue; }
        if (!strcmp(name, "li")) { block(2); if (!close) { p_bullet = 1; p_indent = 18 + 18 * (list_depth > 0 ? list_depth - 1 : 0); } continue; }
        if (!strcmp(name, "ul") || !strcmp(name, "ol")) {
            block(4);
            list_depth += close ? (list_depth > 0 ? -1 : 0) : 1;
            p_indent = list_depth ? 18 * list_depth : (quote ? 24 : 0);
            continue;
        }
        if (!strcmp(name, "blockquote")) { block(6); quote += close ? (quote > 0 ? -1 : 0) : 1; p_indent = quote ? 24 : 0; cur_color = quote ? C_GRAY : C_TEXT; continue; }
        if (!strcmp(name, "hr")) { block(4); if (nlines < MAXLINES) { line_t *L = &lines[nlines++]; L->y = doc_h; L->h = 14; L->w0 = 0; L->nw = 0; L->img = -2; doc_h += 14; } continue; }
        if (!strcmp(name, "td") || !strcmp(name, "th")) { text_flush(); text_put(' '); if (!close) { text_put(' '); } glue_next = 0; continue; }
        if (!strcmp(name, "p") || !strcmp(name, "div") || !strcmp(name, "section") || !strcmp(name, "article") ||
            !strcmp(name, "header") || !strcmp(name, "footer") || !strcmp(name, "nav") || !strcmp(name, "main") ||
            !strcmp(name, "aside") || !strcmp(name, "tr") || !strcmp(name, "table") || !strcmp(name, "dl") ||
            !strcmp(name, "dt") || !strcmp(name, "dd") || !strcmp(name, "figure") || !strcmp(name, "figcaption") ||
            !strcmp(name, "center") || !strcmp(name, "pre") || !strcmp(name, "form") || !strcmp(name, "fieldset") ||
            !strcmp(name, "caption") || !strcmp(name, "summary") || !strcmp(name, "details") || !strcmp(name, "address")) {
            block(!strcmp(name, "p") ? 8 : 2);
            if (!list_depth) p_indent = quote ? 24 : 0;
            continue;
        }
        if (!strcmp(name, "input") && !close) {             /* show a text box as [ ... ] */
            char ty[16] = "";
            attr(a, alen, "type", ty, sizeof ty);
            if (!strcasecmp(ty, "submit") || !strcasecmp(ty, "hidden") || !strcasecmp(ty, "checkbox") || !strcasecmp(ty, "radio")) continue;
            text_flush(); text_put(' '); text_put('['); text_put(' '); text_put(' '); text_put(' '); text_put(']'); text_put(' '); text_flush();
            continue;
        }
        /* any other inline tag (span, i, em, small, ...): no word break */
    }
    text_flush();
    flush_para();
    doc_h += 30;
}

/* windows-1255 / iso-8859-8 (old Hebrew sites) -> UTF-8 */
static char *to_utf8_heb(const char *s, long len, long *out_len)
{
    char *o = papp_alloc((size_t)len * 2 + 1, PAPP_MEM_LARGE, 4);
    if (!o) return NULL;
    long n = 0;
    for (long i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80) o[n++] = (char)c;
        else {
            uint32_t u = (c >= 0xE0 && c <= 0xFA) ? 0x5D0 + (c - 0xE0) : (c == 0xA0 ? ' ' : '?');
            if (u < 0x80) o[n++] = (char)u;
            else { o[n++] = (char)(0xC0 | u >> 6); o[n++] = (char)(0x80 | (u & 63)); }
        }
    }
    o[n] = 0;
    *out_len = n;
    return o;
}

/* ══ pages ══════════════════════════════════════════════════════════════ */
static const char HOME_HTML[] =
    "<title>Mini Browser</title>"
    "<h1>Mini Browser</h1>"
    "<p>דפדפן קל לכרטיס P4 – עבד מחיליה</p>"
    "<p>לחץ על שורת הכתובת למעלה כדי להקליד כתובת אתר או מילות חיפוש. "
    "<b>Go</b> מחפש ב-DuckDuckGo, ו-<b>W</b> מחפש בוויקיפדיה.</p>"
    "<h2>אתרים שעובדים טוב</h2><ul>"
    "<li><a href=\"https://he.m.wikipedia.org/\">ויקיפדיה בעברית</a></li>"
    "<li><a href=\"https://en.m.wikipedia.org/\">Wikipedia (English)</a></li>"
    "<li><a href=\"https://lite.duckduckgo.com/lite/\">DuckDuckGo Lite – חיפוש</a></li>"
    "<li><a href=\"https://lite.cnn.com/\">CNN Lite – news</a></li>"
    "<li><a href=\"https://text.npr.org/\">NPR Text – news</a></li>"
    "<li><a href=\"https://abedchina.github.io/my-first-page/\">הדף של עבד</a></li>"
    "<li><a href=\"http://info.cern.ch/hypertext/WWW/TheProject.html\">The first website (1991)</a></li>"
    "</ul>"
    "<h2>מה לא יעבוד</h2>"
    "<p>אתרים שבנויים על JavaScript – Google, YouTube, Gmail, רשתות חברתיות. "
    "דפדפן קל קורא טקסט, קישורים ותמונות JPEG בלבד.</p>";

#define HIST 24
static char hist[HIST][1024];
static int nhist;
static int32_t scroll_y;
static float vel;

static void layout_page(const char *html, long len)
{
    doc_clear();
    img_req = 0;
    parse_html(html, len);
}

static void load_images(void)
{
    /* placeholders (img = 1000 + k) -> real pictures, then the lines below move down */
    for (int k = 0; k < img_req && k < MAXIMG; k++) {
        char *buf = NULL, ct[64];
        snprintf(status_msg, sizeof status_msg, "תמונה %d/%d", k + 1, img_req);
        long n = http_fetch(img_urls[k], &buf, 600 * 1024, ct, sizeof ct, status_msg);
        int ok = 0;
        if (n > 0 && nimgs < MAXIMG) ok = load_jpeg(&imgs[nimgs], (const uint8_t *)buf, n, CWID, 360);
        papp_free(buf);
        int shift = 0, idx = -1;
        if (ok) { idx = nimgs++; shift = imgs[idx].h + 10; }
        /* the placeholder gets the picture; every line after it moves down */
        int found = 0;
        for (int i = 0; i < nlines; i++) {
            if (found) { lines[i].y += shift; continue; }
            if (lines[i].img == 1000 + k) { lines[i].img = (int16_t)(idx < 0 ? -1 : idx); lines[i].h = (uint16_t)shift; found = 1; }
        }
        doc_h += shift;
        draw_frame();
        if (papp_exit_requested()) break;
    }
}

static void open_url(const char *url, int push)
{
    char u[1024];
    snprintf(u, sizeof u, "%s", url);
    if (push && page_url[0] && nhist < HIST) snprintf(hist[nhist++], sizeof hist[0], "%s", page_url);
    snprintf(page_url, sizeof page_url, "%s", u);
    snprintf(base_url, sizeof base_url, "%s", u);
    scroll_y = 0; vel = 0;
    if (!strcmp(u, "about:home")) { layout_page(HOME_HTML, sizeof HOME_HTML - 1); status_msg[0] = 0; return; }
    char *buf = NULL, ct[96] = "";
    long n = http_fetch(u, &buf, 2 * 1024 * 1024, ct, sizeof ct, "טוען");
    status_msg[0] = 0;
    if (n < 0 || !buf) {
        char err[600];
        snprintf(err, sizeof err, "<title>שגיאה</title><h1>הדף לא נטען</h1><p>%s</p><p>קוד: %ld</p>"
                 "<p>בדוק את החיבור ל-Wi-Fi ואת הכתובת. אתרים שדורשים JavaScript לא עובדים בדפדפן קל.</p>",
                 n == -2 ? "אין חיבור ל-Wi-Fi" : n == -404 ? "הדף לא נמצא (404)" : n == -403 ? "האתר חסם את הגישה (403)" : "שגיאת תקשורת", n);
        papp_free(buf);
        layout_page(err, (long)strlen(err));
        return;
    }
    for (char *c = ct; *c; c++) *c = (char)tolower((unsigned char)*c);
    if (strstr(ct, "image/jpeg")) {                                     /* a picture by itself */
        doc_clear();
        if (load_jpeg(&imgs[0], (const uint8_t *)buf, n, CWID, H - BAR - 20)) { nimgs = 1; add_image_line(0); }
        papp_free(buf);
        return;
    }
    char *html = buf;
    long hl = n;
    char *conv = NULL;
    int heb8 = strstr(ct, "1255") || strstr(ct, "8859-8");
    if (!heb8 && !strstr(ct, "utf-8")) {                                /* <meta charset=...> */
        char head[2048];
        long k = n < 2047 ? n : 2047;
        for (long i = 0; i < k; i++) head[i] = (char)tolower((unsigned char)buf[i]);
        head[k] = 0;
        heb8 = strstr(head, "windows-1255") || strstr(head, "iso-8859-8");
    }
    if (heb8 && (conv = to_utf8_heb(buf, n, &hl))) html = conv;
    if (strstr(ct, "text/plain")) {
        /* plain text: one paragraph per line */
        doc_clear();
        cur_font = F_BODY; cur_link = -1; bold_depth = 0; cur_color = C_TEXT; npw = 0; p_indent = 0; p_bullet = 0;
        const char *s = html;
        while (*s) {
            const char *e = strchr(s, '\n');
            int l = e ? (int)(e - s) : (int)strlen(s);
            tlen = 0;
            for (const char *p = s; p < s + l;) text_put(utf8_next(&p, s + l));
            text_flush(); flush_para();
            s += l + (e ? 1 : 0);
        }
    } else {
        layout_page(html, hl);
        if (!page_title[0]) snprintf(page_title, sizeof page_title, "%s", u);
    }
    papp_free(buf);
    papp_free(conv);
    if (img_req) load_images();
}

/* ══ keyboard ═══════════════════════════════════════════════════════════ */
static int editing, kb_lang, kb_num;           /* lang 0 EN, 1 HE */
static char edit[512];
static const char *const ROWS_EN[3] = { "qwertyuiop", "asdfghjkl", "zxcvbnm" };
static const char *const ROWS_HE[3] = { "/'קראטוןםפ", "שדגכעיחלךף", "זסבהנמצתץ" };
static const char *const ROWS_NUM[3] = { "1234567890", "-/:;()&@\"", ".,?!'#%=+" };
typedef struct { int x, y, w, h; uint32_t cp; int act; } key_t_;  /* act: 0 char, 1 bksp, 2 lang, 3 num, 4 space, 5 go, 6 wiki, 7 close */
static key_t_ keys[48];
static int nkeys;

static void kb_layout(void)
{
    nkeys = 0;
    const int kh = 50, gap = 6, y0 = KB_Y + 10;
    for (int r = 0; r < 3; r++) {
        const char *row = kb_num ? ROWS_NUM[r] : kb_lang ? ROWS_HE[r] : ROWS_EN[r];
        uint32_t cps[12]; int n = 0;
        const char *s = row;
        while (*s && n < 12) cps[n++] = utf8_next(&s, NULL);
        int kw = 68, tot = n * kw + (n - 1) * gap + (r == 2 ? kw + 30 + gap : 0);
        int x = (W - tot) / 2;
        for (int i = 0; i < n; i++) {
            /* same places as a real keyboard (Hebrew letters on the Q-W-E... keys) */
            keys[nkeys++] = (key_t_){ x + i * (kw + gap), y0 + r * (kh + gap), kw, kh, cps[i], 0 };
        }
        if (r == 2) keys[nkeys++] = (key_t_){ x + n * (kw + gap), y0 + r * (kh + gap), kw + 30, kh, 0, 1 };
    }
    int y = y0 + 3 * (kh + gap), x = 30;
    keys[nkeys++] = (key_t_){ x, y, 90, kh, 0, 7 };  x += 96;
    keys[nkeys++] = (key_t_){ x, y, 90, kh, 0, 2 };  x += 96;
    keys[nkeys++] = (key_t_){ x, y, 80, kh, 0, 3 };  x += 86;
    keys[nkeys++] = (key_t_){ x, y, 250, kh, ' ', 4 }; x += 256;
    keys[nkeys++] = (key_t_){ x, y, 70, kh, 0, 6 };  x += 76;
    keys[nkeys++] = (key_t_){ x, y, W - 30 - x, kh, 0, 5 };
}

static void draw_keyboard(void)
{
    rect(0, KB_Y, W, H - KB_Y, C_KEYD);
    static const char *const LBL[8] = { "", "\xE2\x8C\xAB", "", "", "", "Go", "W", "סגור" };
    for (int i = 0; i < nkeys; i++) {
        key_t_ *k = &keys[i];
        rect(k->x, k->y, k->w, k->h, k->act == 5 ? rgb(20, 120, 220) : C_KEY);
        char b[16];
        const char *l = b;
        if (k->act == 0) { uint32_t c = k->cp; int n = 0; if (c < 0x80) b[n++] = (char)c; else { b[n++] = (char)(0xC0 | c >> 6); b[n++] = (char)(0x80 | (c & 63)); } b[n] = 0; }
        else if (k->act == 2) l = kb_lang ? "EN" : "עב";
        else if (k->act == 3) l = kb_num ? "abc" : "123";
        else if (k->act == 4) l = "space";
        else if (k->act == 1) l = "<-";
        else l = LBL[k->act];
        int tw = text_w(F_H2, l, (int)strlen(l));
        draw_str(F_H2, l, k->x + (k->w - tw) / 2, k->x + (k->w + tw) / 2, k->y + (k->h - FONT[F_H2]->height) / 2, C_INK);
    }
}

static void edit_backspace(void)
{
    int n = (int)strlen(edit);
    if (!n) return;
    do n--; while (n > 0 && ((unsigned char)edit[n] & 0xC0) == 0x80);
    edit[n] = 0;
}
static void edit_add(uint32_t c)
{
    int n = (int)strlen(edit);
    if (n > (int)sizeof edit - 4) return;
    if (c < 0x80) edit[n++] = (char)c;
    else { edit[n++] = (char)(0xC0 | c >> 6); edit[n++] = (char)(0x80 | (c & 63)); }
    edit[n] = 0;
}

static void go_text(int wiki)
{
    char t[512], enc[1024], u[1200];
    snprintf(t, sizeof t, "%s", edit);
    char *s = t;
    while (*s == ' ') s++;
    int l = (int)strlen(s);
    while (l && s[l - 1] == ' ') s[--l] = 0;
    if (!*s) return;
    editing = 0;
    if (!wiki && (!strncmp(s, "http://", 7) || !strncmp(s, "https://", 8))) { open_url(s, 1); return; }
    if (!wiki && !strchr(s, ' ') && strchr(s, '.') && !str_has_heb(s)) { snprintf(u, sizeof u, "https://%s", s); open_url(u, 1); return; }
    url_encode(s, enc, sizeof enc);
    if (wiki) snprintf(u, sizeof u, "https://%s.m.wikipedia.org/w/index.php?search=%s&title=Special:Search&go=Go", str_has_heb(s) ? "he" : "en", enc);
    else snprintf(u, sizeof u, "https://lite.duckduckgo.com/lite/?q=%s", enc);
    open_url(u, 1);
}

/* ══ drawing ════════════════════════════════════════════════════════════ */
static void draw_str(int f, const char *s, int xl, int xr, int y, uint16_t c)
{
    /* split into words and place like a one-line paragraph */
    int heb = str_has_heb(s);
    if (!heb) {
        int x = xl;
        const char *p = s, *e = s + strlen(s);
        while (p < e) { const glyph_t *g = glyph(f, utf8_next(&p, e)); if (g) { if (x + g->adv > xr + 2) break; draw_glyph(f, g, x, y, c); x += g->adv; } }
        return;
    }
    /* Hebrew: words right to left (Latin words inside stay left to right) */
    int x = xr, sp = FONT[f]->g[0].adv;
    const char *p = s;
    while (*p) {
        while (*p == ' ') p++;
        const char *q = p;
        while (*q && *q != ' ') q++;
        if (q > p) {
            int w = text_w(f, p, (int)(q - p));
            x -= w;
            if (x < xl) break;
            draw_word(f, p, (int)(q - p), x, y, c);
            x -= sp;
        }
        p = q;
    }
}

static void draw_bar(void)
{
    clip_y0 = 0; clip_y1 = H;
    rect(0, 0, W, BAR, C_BAR);
    /* back */
    rect(6, 6, 44, 40, C_BAR2);
    for (int k = 0; k < 11; k++) { rect(22 + k, 25 - k, 3, 3, nhist ? C_INK : C_GRAY); rect(22 + k, 25 + k, 3, 3, nhist ? C_INK : C_GRAY); }
    /* home */
    rect(56, 6, 44, 40, C_BAR2);
    for (int k = 0; k < 12; k++) rect(78 - k, 14 + k, 2 * k + 1, 1, C_INK);
    rect(68, 26, 21, 13, C_INK);
    rect(75, 31, 7, 8, C_BAR2);
    /* address */
    int ax = 108, aw = W - 108 - 62;
    rect(ax, 8, aw, 36, editing ? rgb(255, 255, 255) : rgb(232, 236, 242));
    const char *t = editing ? edit : status_msg[0] ? status_msg : page_url;
    char show[200];
    snprintf(show, sizeof show, "%s", t);
    if (!editing && !status_msg[0] && page_title[0]) snprintf(show, sizeof show, "%s", page_title);
    int ty = 8 + (36 - FONT[F_BODY]->height) / 2;
    if (editing && !edit[0]) draw_str(F_BODY, "הקלד כתובת או חיפוש  type an address or search", ax + 8, ax + aw - 8, ty, C_GRAY);
    else draw_str(F_BODY, show, ax + 8, ax + aw - 8, ty, status_msg[0] && !editing ? rgb(20, 110, 60) : C_TEXT);
    if (editing && (papp_time_us() / 500000) % 2) {
        int cw = text_w(F_BODY, edit, (int)strlen(edit));
        int cx = str_has_heb(edit) ? ax + aw - 10 - cw : ax + 10 + cw;
        rect(cx, 14, 2, 24, C_TEXT);
    }
    /* X */
    rect(W - 52, 6, 46, 40, rgb(120, 30, 40));
    for (int k = 0; k < 20; k++) { rect(W - 39 + k, 16 + k, 3, 3, C_INK); rect(W - 39 + k, 35 - k, 3, 3, C_INK); }
}

static void draw_page(void)
{
    int y1 = editing ? KB_Y : H;
    clip_y0 = BAR; clip_y1 = y1;
    rect(0, BAR, W, y1 - BAR, C_PAGE);
    int top = BAR - scroll_y;
    /* first visible line: binary search */
    int lo = 0, hi = nlines - 1, first = 0;
    while (lo <= hi) { int m = (lo + hi) / 2; if (lines[m].y + lines[m].h + top < BAR) { first = m + 1; lo = m + 1; } else hi = m - 1; }
    for (int i = first; i < nlines; i++) {
        line_t *L = &lines[i];
        int y = top + L->y;
        if (y > y1) break;
        if (L->img >= 0 && L->img < nimgs) {
            img_t *im = &imgs[L->img];
            int x0 = MARGIN + (CWID - im->w) / 2;
            for (int r = 0; r < im->h; r++) {
                int yy = y + 4 + r;
                if (yy < clip_y0 || yy >= clip_y1) continue;
                memcpy(&px[yy * stride + x0], &im->px[r * im->w], (size_t)im->w * 2);
            }
            continue;
        }
        if (L->img == -2) { rect(MARGIN, y + 6, CWID, 1, rgb(200, 204, 210)); continue; }
        for (int k = 0; k < L->nw; k++) {
            word_t *w = &words[L->w0 + k];
            int f = w->font, base = y + (L->h - 6 - FONT[f]->height);
            draw_word(f, pool + w->off, w->len, w->x, base + 2, w->color);
            if (w->link >= 0) rect(w->x, base + 2 + FONT[f]->ascent + 2, w->w, 1, w->color);
        }
    }
    /* scrollbar */
    int view = y1 - BAR;
    if (doc_h > view) {
        int bh = view * view / doc_h; if (bh < 24) bh = 24;
        int by = BAR + (int)((int64_t)scroll_y * (view - bh) / (doc_h - view));
        rect(W - 7, by, 4, bh, rgb(170, 175, 185));
    }
    clip_y0 = 0; clip_y1 = H;
}

static void draw_frame(void)
{
    px = papp_disp_lock(surf, &stride);
    draw_page();
    if (editing) draw_keyboard();
    draw_bar();
    papp_disp_present(surf);
}

/* ══ touch ══════════════════════════════════════════════════════════════ */
static int link_at(int tx, int ty)
{
    int y = ty - BAR + scroll_y;
    for (int i = 0; i < nlines; i++) {
        line_t *L = &lines[i];
        if (y < L->y || y >= L->y + L->h) continue;
        for (int k = 0; k < L->nw; k++) {
            word_t *w = &words[L->w0 + k];
            if (w->link >= 0 && tx >= w->x - 4 && tx < w->x + w->w + 4) return w->link;
        }
        /* the nearest link word on this line (fingers are wide) */
        int best = -1, bd = 40;
        for (int k = 0; k < L->nw; k++) {
            word_t *w = &words[L->w0 + k];
            int d = tx < w->x ? w->x - tx : tx - (w->x + w->w);
            if (w->link >= 0 && d < bd) { bd = d; best = w->link; }
        }
        return best;
    }
    return -1;
}

static void max_scroll(void)
{
    int view = (editing ? KB_Y : H) - BAR;
    int mx = doc_h > view ? doc_h - view : 0;
    if (scroll_y > mx) { scroll_y = mx; vel = 0; }
    if (scroll_y < 0) { scroll_y = 0; vel = 0; }
}

int main(int argc, char **argv)
{
    papp_surface_cfg_t cfg = { .width = W, .height = H, .format = PAPP_PIXFMT_RGB565, .scale = PAPP_SCALE_FIT_ASPECT, .buffers = 2 };
    surf = papp_disp_surface_create(&cfg);
    if (!surf) return 2;
    fonts_init();
    net = papp_net();
    pool = papp_alloc(POOL_SZ, PAPP_MEM_LARGE, 4);
    words = papp_alloc(sizeof(word_t) * MAXW, PAPP_MEM_LARGE, 4);
    lines = papp_alloc(sizeof(line_t) * MAXLINES, PAPP_MEM_LARGE, 4);
    links = papp_alloc(sizeof(uint32_t) * MAXLINKS, PAPP_MEM_LARGE, 4);
    if (!pool || !words || !lines || !links) { papp_ui_message("Mini Browser", "Not enough memory."); return 3; }
    open_url("about:home", 0);
    if (argc > 1 && argv[1][0]) { draw_frame(); open_url(argv[1], 1); }        /* DevLink tests: run ... <url> */
    if (!net) snprintf(status_msg, sizeof status_msg, "עדכן את הלאנשר כדי לגלוש (Settings - Update)");

    int down = 0, dragging = 0, sx = 0, sy = 0, ly = 0;
    int64_t t_last = papp_time_us();
    while (!papp_exit_requested()) {
        papp_touch_point_t tp;
        int n = papp_disp_touch(surf, &tp, 1);
        int64_t now = papp_time_us();
        float dt = (now - t_last) / 1e6f;
        t_last = now;
        if (n > 0) {
            if (!down) { down = 1; dragging = 0; sx = tp.x; sy = tp.y; ly = tp.y; vel = 0; }
            else {
                int dy = tp.y - ly;
                if (!dragging && (abs(tp.y - sy) > 10 || abs(tp.x - sx) > 10) && sy > BAR && (!editing || sy < KB_Y)) dragging = 1;
                if (dragging) { scroll_y -= dy; if (dt > 0) vel = vel * 0.5f + (-dy / dt) * 0.5f; max_scroll(); }
                ly = tp.y;
            }
        } else if (down) {
            down = 0;
            if (!dragging) {                                         /* a tap at (sx, sy) */
                if (sy < BAR) {
                    if (sx > W - 56) break;                          /* X */
                    if (sx < 52) { if (nhist) { nhist--; char u[1024]; snprintf(u, sizeof u, "%s", hist[nhist]); editing = 0; open_url(u, 0); } }
                    else if (sx < 104) { editing = 0; open_url("about:home", 1); }
                    else { editing = !editing; if (editing) { edit[0] = 0; kb_num = 0; kb_layout(); } }
                } else if (editing && sy >= KB_Y) {
                    for (int i = 0; i < nkeys; i++) {
                        key_t_ *k = &keys[i];
                        if (sx < k->x || sx >= k->x + k->w || sy < k->y || sy >= k->y + k->h) continue;
                        switch (k->act) {
                        case 0: edit_add(k->cp); break;
                        case 1: edit_backspace(); break;
                        case 2: kb_lang = !kb_lang; kb_num = 0; kb_layout(); break;
                        case 3: kb_num = !kb_num; kb_layout(); break;
                        case 4: edit_add(' '); break;
                        case 5: go_text(0); break;
                        case 6: go_text(1); break;
                        case 7: editing = 0; break;
                        }
                        break;
                    }
                } else {
                    int l = link_at(sx, sy);
                    if (l >= 0) { editing = 0; char u[1024]; snprintf(u, sizeof u, "%s", pool + links[l]); open_url(u, 1); }
                }
            }
        } else if (fabsf(vel) > 20) {                                /* glide */
            scroll_y += (int32_t)(vel * dt);
            vel *= 0.92f;
            max_scroll();
        }
        draw_frame();
        papp_delay_ms(16);
    }
    for (int i = 0; i < nimgs; i++) papp_free(imgs[i].px);
    papp_free(pool); papp_free(words); papp_free(lines); papp_free(links);
    papp_disp_surface_destroy(surf);
    return 0;
}
