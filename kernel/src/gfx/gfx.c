/* Портировано из ЫвакОС: https://github.com/philipbox-dev/YvakOS.git
 * UltraDesktop - примитивы рисования на поверхностях: смешивание в
 * премультиплицированном ARGB, скруглённые прямоугольники с coverage по
 * краю, градиенты, тени, блиты. Математика смешивания - из ui/core.hpp
 * ЫвакОС, остальное написано под наш C-интерфейс.
 */
#include <gfx/wm.h>
#include <string.h>

#ifndef UDWM_HOST_TEST
#include <mm/malloc.h>
#else
#include <stdlib.h>
#endif

/* Целочисленный квадратный корень: в ядре нет libm (-mno-sse). */
static int isqrt64(uint64_t v)
{
    uint64_t r = 0;
    uint64_t bit = 1ull << 62;
    while (bit > v)
        bit >>= 2;
    while (bit) {
        if (v >= r + bit) {
            v -= r + bit;
            r = (r >> 1) + bit;
        } else {
            r >>= 1;
        }
        bit >>= 2;
    }
    return (int)r;
}

static int iclamp255(int v)
{
    return v < 0 ? 0 : (v > 255 ? 255 : v);
}

/* ------------------------------------------------------------------ */
/* Смешивание (формулы из core.hpp ЫвакОС)                             */
/* ------------------------------------------------------------------ */

ud_color ud_premul(ud_color c)
{
    uint32_t a = c >> 24;
    uint32_t rb, ag;
    if (a == 255)
        return c;
    if (a == 0)
        return 0;
    rb = (((c & 0xFF00FFu) * a + 0x800080u) >> 8) & 0xFF00FFu;
    ag = (((c >> 8) & 0xFF00FFu) * a + 0x800080u) >> 8 & 0xFF00FFu;
    return (a << 24) | rb | (ag << 8);
}

uint32_t ud_over(uint32_t dst, uint32_t src)
{
    uint32_t sa = src >> 24;
    uint32_t inv, rb, ag;
    if (sa == 255)
        return src | 0xFF000000u;
    if (sa == 0)
        return dst;
    inv = 256 - sa - (sa >> 7);
    rb = ((dst & 0xFF00FFu) * inv >> 8) & 0xFF00FFu;
    ag = (((dst >> 8) & 0xFF00FFu) * inv >> 8) & 0xFF00FFu;
    return src + rb + (ag << 8);
}

uint32_t ud_over_alpha(uint32_t dst, uint32_t src, int alpha255)
{
    uint32_t sa, rb, ag, inv;
    if (alpha255 >= 255)
        return ud_over(dst, src);
    if (alpha255 <= 0)
        return dst;
    /* src уже премультиплицирован своей альфой: масштабируем вместе с ней. */
    sa = (src >> 24) * (uint32_t)alpha255 / 255u;
    if (sa == 0)
        return dst;
    rb = (((src & 0xFF00FFu) * (uint32_t)alpha255) / 255u);
    ag = (((src >> 8) & 0xFF00FFu) * (uint32_t)alpha255 / 255u);
    inv = 256 - sa - (sa >> 7);
    rb = (rb + (((dst & 0xFF00FFu) * inv) >> 8)) & 0xFF00FFu;
    ag = (ag + (((dst >> 8) & 0xFF00FFu) * inv >> 8)) & 0xFF00FFu;
    return (sa << 24) | rb | (ag << 8);
}

/* Coverage пикселя (x,y) внутри прямоугольника w*h со скруглением radius:
   255 внутри, 0 снаружи, линейный переход по краю дуги. */
int ud_rounded_cov(int x, int y, int w, int h, int radius)
{
    int cx, cy;
    uint64_t d2;
    int r2, dist;
    if (radius <= 0)
        return 255;
    if (radius > w / 2)
        radius = w / 2;
    if (radius > h / 2)
        radius = h / 2;
    if (x >= radius && x < w - radius)
        return 255;
    if (y >= radius && y < h - radius)
        return 255;
    cx = (x < radius) ? radius * 2 : (w - 1 - radius) * 2;
    cy = (y < radius) ? radius * 2 : (h - 1 - radius) * 2;
    {
        int dx = (x * 2 + 1) - cx;
        int dy = (y * 2 + 1) - cy;
        d2 = (uint64_t)(dx * dx + dy * dy);
    }
    r2 = radius * 2;
    dist = isqrt64(d2);
    if (dist >= r2 + 2)
        return 0;
    if (dist <= r2 - 2)
        return 255;
    return iclamp255((r2 + 2 - dist) * 255 / 5);
}

/* ------------------------------------------------------------------ */
/* Поверхности                                                         */
/* ------------------------------------------------------------------ */

bool ud_surface_alloc(ud_surface *s, int w, int h)
{
    s->px = NULL;
    s->w = s->h = s->stride = 0;
    if (w <= 0 || h <= 0)
        return false;
    s->px = (uint32_t *)malloc((size_t)w * (size_t)h * 4u);
    if (!s->px)
        return false;
    s->w = w;
    s->h = h;
    s->stride = w;
    memset(s->px, 0, (size_t)w * (size_t)h * 4u);
    return true;
}

void ud_surface_free(ud_surface *s)
{
    if (!s)
        return;
    free(s->px);
    s->px = NULL;
    s->w = s->h = s->stride = 0;
}

void ud_surface_clear(ud_surface *s, uint32_t packed_premul)
{
    size_t i, n;
    if (!s || !s->px)
        return;
    n = (size_t)s->stride * (size_t)s->h;
    for (i = 0; i < n; i++)
        s->px[i] = packed_premul;
}

/* ------------------------------------------------------------------ */
/* Рисовальщик                                                         */
/* ------------------------------------------------------------------ */

static ud_rect rect_intersect(ud_rect a, ud_rect b)
{
    int x0 = a.x > b.x ? a.x : b.x;
    int y0 = a.y > b.y ? a.y : b.y;
    int x1 = a.x + a.w < b.x + b.w ? a.x + a.w : b.x + b.w;
    int y1 = a.y + a.h < b.y + b.h ? a.y + a.h : b.y + b.h;
    ud_rect r;
    r.x = x0;
    r.y = y0;
    r.w = x1 - x0;
    r.h = y1 - y0;
    if (r.w < 0)
        r.w = 0;
    if (r.h < 0)
        r.h = 0;
    return r;
}

void ud_painter_init(ud_painter_t *p, ud_surface *surf)
{
    p->surf = surf;
    p->clip = ud_rect_make(0, 0, surf ? surf->w : 0, surf ? surf->h : 0);
    p->ox = 0;
    p->oy = 0;
    p->alpha = 255;
}

void ud_painter_clip(ud_painter_t *p, ud_rect local)
{
    ud_rect surf_rect;
    local.x += p->ox;
    local.y += p->oy;
    surf_rect = ud_rect_make(0, 0, p->surf->w, p->surf->h);
    p->clip = rect_intersect(rect_intersect(p->clip, local), surf_rect);
}

void ud_painter_translate(ud_painter_t *p, int dx, int dy)
{
    p->ox += dx;
    p->oy += dy;
}

void ud_painter_set_alpha(ud_painter_t *p, uint32_t alpha)
{
    p->alpha = alpha > 255 ? 255 : alpha;
}

/* Локальный прямоугольник в пиксели поверхности после клипа. */
static bool painter_span(const ud_painter_t *p, ud_rect local, ud_rect *out)
{
    ud_rect r;
    r.x = local.x + p->ox;
    r.y = local.y + p->oy;
    r.w = local.w;
    r.h = local.h;
    *out = rect_intersect(r, p->clip);
    return !ud_rect_empty(*out);
}

void ud_blend_pixel(ud_painter_t *p, int x, int y, ud_color c)
{
    int sx = x + p->ox;
    int sy = y + p->oy;
    uint32_t *row;
    if (!ud_rect_contains(p->clip, sx, sy))
        return;
    row = p->surf->px + (size_t)sy * (size_t)p->surf->stride;
    row[sx] = ud_over_alpha(row[sx], ud_premul(c), (int)p->alpha);
}

void ud_fill_rect(ud_painter_t *p, ud_rect r, ud_color c)
{
    ud_rect v;
    uint32_t pc;
    int y;
    if (!painter_span(p, r, &v))
        return;
    pc = ud_premul(c);
    for (y = v.y; y < v.y + v.h; y++) {
        uint32_t *row = p->surf->px + (size_t)y * (size_t)p->surf->stride + v.x;
        int x;
        if (p->alpha == 255 && (pc >> 24) == 255) {
            for (x = 0; x < v.w; x++)
                row[x] = pc;
        } else {
            for (x = 0; x < v.w; x++)
                row[x] = ud_over_alpha(row[x], pc, (int)p->alpha);
        }
    }
}

void ud_fill_gradient_v(ud_painter_t *p, ud_rect r, ud_color top, ud_color bottom)
{
    int i;
    for (i = 0; i < r.h; i++) {
        ud_color c;
        if (r.h <= 1) {
            c = top;
        } else {
            int tr = (int)(((top >> 16) & 0xFF) * (r.h - 1 - i) + ((bottom >> 16) & 0xFF) * i) / (r.h - 1);
            int tg = (int)(((top >> 8) & 0xFF) * (r.h - 1 - i) + ((bottom >> 8) & 0xFF) * i) / (r.h - 1);
            int tb = (int)(((top) & 0xFF) * (r.h - 1 - i) + ((bottom) & 0xFF) * i) / (r.h - 1);
            c = UD_RGB(tr, tg, tb);
        }
        ud_fill_rect(p, ud_rect_make(r.x, r.y + i, r.w, 1), c);
    }
}

void ud_fill_rounded(ud_painter_t *p, ud_rect r, int radius, ud_color c)
{
    int rr = radius;
    int x, y;
    if (rr > r.w / 2)
        rr = r.w / 2;
    if (rr > r.h / 2)
        rr = r.h / 2;
    if (rr <= 0) {
        ud_fill_rect(p, r, c);
        return;
    }
    /* Середина: одна заливка без угловых блоков. */
    ud_fill_rect(p, ud_rect_make(r.x, r.y + rr, r.w, r.h - 2 * rr), c);
    for (y = 0; y < r.h; y++) {
        if (y >= rr && y < r.h - rr)
            continue;
        /* Середина угловой строки - обычным сплошным куском. */
        ud_fill_rect(p, ud_rect_make(r.x + rr, r.y + y, r.w - 2 * rr, 1), c);
        for (x = 0; x < r.w; x++) {
            int cov;
            uint32_t save;
            if (x >= rr && x < r.w - rr)
                continue;
            cov = ud_rounded_cov(x, y, r.w, r.h, rr);
            if (cov == 0)
                continue;
            save = p->alpha;
            p->alpha = save * (uint32_t)cov / 255u;
            ud_blend_pixel(p, r.x + x, r.y + y, c);
            p->alpha = save;
        }
    }
}

void ud_fill_circle(ud_painter_t *p, int cx, int cy, int radius, ud_color c)
{
    int y;
    for (y = -radius; y <= radius; y++) {
        int dx = isqrt64((uint64_t)(radius * radius - y * y));
        ud_fill_rect(p, ud_rect_make(cx - dx, cy + y, 2 * dx + 1, 1), c);
    }
}

/* Мягкая тень одним проходом по расстоянию до окна (SDF): альфа убывает
 * smoothstep'ом от окна к границе блюра. Раньше тень собиралась из шести
 * прямоугольных слоёв с шагом 3px - отсюда ступеньки, резкие края
 * и почти чёрные углы от наложения слоёв. Углы окна при radius=0 всё
 * равно получаются круглыми за счёт евклидова расстояния в угловых зонах. */
void ud_draw_soft_shadow(ud_painter_t *p, ud_rect frame, int radius, int blur, uint32_t base_alpha)
{
    ud_rect band, clip;
    int y;
    if (blur <= 0)
        blur = 8;
    if (radius < 0)
        radius = 0;
    if (radius > frame.w / 2)
        radius = frame.w / 2;
    if (radius > frame.h / 2)
        radius = frame.h / 2;
    frame.y += 3; /* источник света сверху, как раньше */
    band = ud_rect_inset(frame, -(blur + 2));
    clip = band;
    if (clip.x < p->clip.x)
        clip.x = p->clip.x;
    if (clip.y < p->clip.y)
        clip.y = p->clip.y;
    if (clip.x + clip.w > p->clip.x + p->clip.w)
        clip.w = p->clip.x + p->clip.w - clip.x;
    if (clip.y + clip.h > p->clip.y + p->clip.h)
        clip.h = p->clip.y + p->clip.h - clip.y;
    if (clip.x < 0)
        clip.x = 0;
    if (clip.y < 0)
        clip.y = 0;
    if (clip.x + clip.w > p->surf->w)
        clip.w = p->surf->w - clip.x;
    if (clip.y + clip.h > p->surf->h)
        clip.h = p->surf->h - clip.y;
    if (clip.w <= 0 || clip.h <= 0)
        return;
    for (y = clip.y; y < clip.y + clip.h; y++) {
        int dy = 0;
        uint32_t *drow = p->surf->px + (size_t)y * (size_t)p->surf->stride;
        int x;
        if (y < frame.y)
            dy = frame.y - y;
        else if (y >= frame.y + frame.h)
            dy = y - (frame.y + frame.h - 1);
        for (x = clip.x; x < clip.x + clip.w; x++) {
            int dx = 0;
            int d, u, s, a;
            if (x < frame.x)
                dx = frame.x - x;
            else if (x >= frame.x + frame.w)
                dx = x - (frame.x + frame.w - 1);
            if (dx && dy) {
                int cx = (x < frame.x) ? frame.x + radius
                                       : frame.x + frame.w - 1 - radius;
                int cy = (y < frame.y) ? frame.y + radius
                                       : frame.y + frame.h - 1 - radius;
                int ex = x - cx, ey = y - cy;
                d = (int)isqrt64((uint64_t)(ex * ex + ey * ey)) - radius;
            } else {
                d = dx + dy;
            }
            if (d >= blur)
                continue;
            if (d < 0)
                d = 0;
            u = (blur - d) * 256 / blur; /* 256 у окна, 0 на границе */
            s = (u * u * (768 - 2 * u)) >> 16; /* smoothstep 0..256 */
            a = (int)(base_alpha * (uint32_t)s / 256u);
            if (a <= 0)
                continue;
            if (a > 255)
                a = 255;
            drow[x] = ud_over_alpha(drow[x], ((uint32_t)a << 24), (int)p->alpha);
        }
    }
}

void ud_blit(ud_painter_t *p, const ud_surface *src, int x, int y)
{
    ud_blit_part(p, src, ud_rect_make(0, 0, src->w, src->h), x, y);
}

void ud_blit_part(ud_painter_t *p, const ud_surface *src, ud_rect src_rect, int x, int y)
{
    int row;
    if (!src->px)
        return;
    for (row = 0; row < src_rect.h; row++) {
        int sy = src_rect.y + row;
        int dy = y + row + p->oy;
        int dx0 = x + p->ox;
        int sx0 = src_rect.x;
        int w = src_rect.w;
        const uint32_t *srow;
        uint32_t *drow;
        int i;
        if (sy < 0 || sy >= src->h)
            continue;
        if (dx0 < p->clip.x) {
            sx0 += p->clip.x - dx0;
            w -= p->clip.x - dx0;
            dx0 = p->clip.x;
        }
        if (dx0 + w > p->clip.x + p->clip.w)
            w = p->clip.x + p->clip.w - dx0;
        if (w <= 0 || dy < p->clip.y || dy >= p->clip.y + p->clip.h)
            continue;
        srow = src->px + (size_t)sy * (size_t)src->stride + sx0;
        drow = p->surf->px + (size_t)dy * (size_t)p->surf->stride + dx0;
        if (p->alpha == 255) {
            for (i = 0; i < w; i++)
                drow[i] = ud_over(drow[i], srow[i]);
        } else {
            for (i = 0; i < w; i++)
                drow[i] = ud_over_alpha(drow[i], srow[i], (int)p->alpha);
        }
    }
}

void ud_blit_scaled(ud_painter_t *p, ud_rect dst, const ud_surface *src)
{
    ud_rect v;
    int y;
    if (!src->px || src->w <= 0 || src->h <= 0 || dst.w <= 0 || dst.h <= 0)
        return;
    if (!painter_span(p, dst, &v))
        return;
    for (y = v.y; y < v.y + v.h; y++) {
        int ly = y - p->oy;
        int sy = (ly - dst.y) * src->h / dst.h;
        uint32_t *drow = p->surf->px + (size_t)y * (size_t)p->surf->stride;
        const uint32_t *srow = src->px + (size_t)sy * (size_t)src->stride;
        int x;
        for (x = v.x; x < v.x + v.w; x++) {
            int lx = x - p->ox;
            int sx = (lx - dst.x) * src->w / dst.w;
            drow[x] = ud_over_alpha(drow[x], srow[sx], (int)p->alpha);
        }
    }
}
