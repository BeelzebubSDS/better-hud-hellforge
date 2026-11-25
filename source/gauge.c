/* Crosshair ring gauges and the "hold" change timer. */
#include <math.h>
#include <string.h>

#include "reticle.h"

/* side -> {dx, dy} */
static const int kSide[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};

void gauge_init(Gauge* g, int style, int dir)
{
    memset(g, 0, sizeof *g);
    g->style = style;
    g->dir = dir;
}

/* Makes the four parts (inside the parent's GUI context) and hangs them under the parent. */
void gauge_build(Gauge* g)
{
    if (!ui_make_container(&g->root) || !ui_make_container(&g->inner) || !ui_make_picture(&g->track) || !ui_make_picture(&g->fill))
        return;
    ui_size(&g->root, 140.0f, 90.0f);
    ui_opacity(&g->root, 0.0f);
    ui_size(&g->inner, 0.0f, 0.0f);
    ui_anchor(&g->inner, 0.5f, 0.5f);
    ui_pivot(&g->inner, 0.5f, 0.5f);
    ui_attach(&g->root, &g->inner);
    ui_size(&g->track, 96.0f, 96.0f);
    ui_anchor(&g->track, 0.5f, 0.5f);
    ui_pivot(&g->track, 0.5f, 0.5f);
    ui_attach(&g->inner, &g->track);
    ui_size(&g->fill, 96.0f, 96.0f);
    ui_anchor(&g->fill, 0.5f, 0.5f);
    ui_pivot(&g->fill, 0.5f, 0.5f);
    ui_attach(&g->inner, &g->fill);
    ui_material(&g->track, g->style != 0 ? 0x8432169a7c96de4bull : 0xa30311b00b78cb81ull);
    ui_material(&g->fill, g->style != 0 ? 0x8c9f07788346f563ull : 0xed4507281f6de07full);
    ui_layer(&g->track, (int)FI(crosshair_track_layer));
    ui_layer(&g->fill, (int)FI(crosshair_fill_layer));
    ui_color(&g->track, 0.0f, 0.0f, 0.0f);
    ui_color(&g->fill, 1.0f, 1.0f, 1.0f);
    ui_opacity(&g->track, g->style != 0 ? 0.35f : 0.5f);
    ui_opacity(&g->fill, g->style != 0 ? 0.85f : 1.0f);
    ui_show(&g->track, 1);
    ui_attach(g->parent, &g->root);
}

static void gauge_build_cb(void* g) { gauge_build((Gauge*)g); }

/* 1 when the gauge lives under parent (made now if needed) */
int gauge_bind(Gauge* g, ui_widget* parent)
{
    if (g->parent == parent && ui_alive(&g->root)) return 1;
    ui_destroy(&g->root);
    ui_destroy(&g->inner);
    ui_destroy(&g->track);
    ui_destroy(&g->fill);
    g->filled = 0;
    g->shown = 0;
    g->parent = parent;
    if (!ui_in_context(parent->obj, 0, gauge_build_cb, g)) return 0;
    g->sweep = -1.0f;
    g->start = -1.0f;
    g->frac = -1.0f;
    g->has_pos = 0;
    g->has_pos2 = 0;
    g->filled = 0;
    g->shown = 0;
    return ui_alive(&g->root);
}

void gauge_unbind(Gauge* g)
{
    ui_destroy(&g->root);
    ui_destroy(&g->inner);
    ui_destroy(&g->track);
    ui_destroy(&g->fill);
    g->parent = NULL;
    g->filled = 0;
    g->shown = 0;
}

/* Which side of the crosshair the gauge sits on, and how many degrees its arc covers. */
void gauge_set_arc(Gauge* g, unsigned side, float sweep)
{
    unsigned s = side < 4 ? side : 0;
    int dx = kSide[s][0], dy = kSide[s][1];
    int a = dx * g->dir, b = g->dir * dy;
    float base;
    if (a > 0) base = 90.0f;
    else if (a < 0) base = 270.0f;
    else base = (float)(b > 0 ? 0 : 180);
    float start = fmodf(sweep * -0.5f + base + 360.0f, 360.0f);
    float frac = sweep / 360.0f;
    g->dx = dx;
    g->dy = dy;
    g->reversed = a < b;
    if (g->frac == frac && g->start == start) return;
    g->frac = frac;
    g->start = start;
    g->sweep = sweep;
    ui_param_scalar(&g->track, (int)FI(gauge_percent_key), frac + 0.016666668f);
    ui_param_scalar(&g->track, (int)FI(gauge_angle_key), start + -3.0f);
}

/* Fills p (an arc of g) to v (0..1) in colour rgb (b, g, r order as stored); hidden when rgb is NULL or v is not finite. */
void gauge_fill_part(Gauge* g, ui_widget* p, float v, const float* rgb)
{
    int on = 0;
    if (rgb && isfinite(v))
    {
        float c = 0.0f <= v ? v : 0.0f;
        c = c <= 1.0f ? c : 1.0f;
        float angle = g->start;
        if (!g->reversed) angle = angle + g->sweep - g->sweep * c;
        ui_param_scalar(p, (int)FI(gauge_percent_key), c * g->frac);
        ui_param_scalar(p, (int)FI(gauge_angle_key), angle);
        ui_color(p, rgb[2], rgb[1], rgb[0]);
        on = 1;
    }
    ui_show(p, on);
}

void gauge_fill(Gauge* g, float v, const float* rgb)
{
    gauge_fill_part(g, &g->fill, v, rgb);
    if (rgb && isfinite(v)) g->filled = 1;
}

/* Moves p toward (x, y): eased by k once placed, snapping when within snap of the target. */
void part_follow(ui_widget* p, float pos[2], int* has, float x, float y, float k, float snap)
{
    if (*has)
    {
        float nx = k * (pos[0] - x) + x;
        float ny = k * (pos[1] - y) + y;
        if (!(snap > fabsf(nx - x)) || !(snap > fabsf(ny - y))) x = nx, y = ny;
    }
    ui_pos(p, x, y);
    pos[0] = x;
    pos[1] = y;
    *has = 1;
}

/* Places the gauge by the crosshair: aim[0] the aim offset (on), width[dx == 0] the crosshair's size. */
void gauge_place(Gauge* g, int on, const float* aim, const float* width, float extra, float k, float snap)
{
    float x = 0.0f, y = 0.0f;
    if (on)
    {
        float m = fabsf(aim[0]);
        x = ((float)(g->dx * g->dir) * m - aim[0]) * 140.0f * 0.65f;
        y = (float)(g->dir * g->dy) * m * 140.0f * 0.65f;
    }
    float w = width[g->dx == 0];
    if (g->has_pos)
    {
        float nx = k * (g->pos[0] - x) + x;
        float ny = k * (g->pos[1] - y) + y;
        if (!(snap > fabsf(nx - x)) || !(snap > fabsf(ny - y))) x = nx, y = ny;
    }
    ui_pos(&g->root, x, y);
    g->pos[0] = x;
    g->pos[1] = y;
    g->has_pos = 1;

    float out = 0.0f < w ? extra + w * 0.5f + -30.0f : 0.0f;
    out = 0.0f > out ? 0.0f : out;
    x = out * (float)(g->dir * g->dx);
    y = out * (float)(g->dy * g->dir);
    if (g->has_pos2)
    {
        float nx = k * (g->pos2[0] - x) + x;
        float ny = k * (g->pos2[1] - y) + y;
        if (!(snap > fabsf(nx - x)) || !(snap > fabsf(ny - y))) x = nx, y = ny;
    }
    ui_pos(&g->inner, x, y);
    g->pos2[0] = x;
    g->pos2[1] = y;
    g->has_pos2 = 1;
}

/* Fades the gauge in (mode 1, or mode 0 with n >= 1) or out; 1 while any of it shows. */
unsigned gauge_fade(Gauge* g, int mode, int n, float time, float delay)
{
    unsigned on = 0;
    if (mode == 1 || (mode == 0 && n >= 1))
    {
        on = 1;
        if (!g->shown) ui_opacity(&g->root, 0.0f);
    }
    if (mode == 0 && n == 1) time = time * 0.3f;
    ui_fade(&g->root, on, time, delay);
    g->shown = (int)on;
    if (!on)
    {
        float o = 0.0f;
        bool ok = rd_f32(AT(g->root.obj, widget_local_opacity), &o);
        on = ok && 0.0f < o;
        g->shown = (int)on;
    }
    return on;
}

void gauge_reset(Gauge* g)
{
    if (g->root.live) ui_opacity(&g->root, 0.0f);
    g->has_pos = 0;
    g->has_pos2 = 0;
    g->filled = 0;
    g->shown = 0;
}

void hold_init(Hold* h, int count)
{
    memset(h, 0, sizeof *h);
    h->count = count < 12 ? count : 12;
}

void hold_clear(Hold* h)
{
    int n = h->count;
    memset(h, 0, sizeof *h);
    h->count = n;
}

/* Tracks vals[i] (where present[i]); any change keeps the hold on for max(hold, 1) s, force for hold s.
 * 1 while held (or forced), 0 not, -1 when now is not finite (cleared). */
int hold_update(Hold* h, float now, const double* vals, const uint8_t* present, int force, float hold)
{
    if (!isfinite(now))
    {
        hold_clear(h);
        return -1;
    }
    float until = now;
    if (h->valid)
    {
        if (h->since <= now) until = h->until;
        else hold_clear(h); /* time went back */
    }
    int changed = 0;
    unsigned known = h->known;
    for (int i = 0; i < h->count; i++)
    {
        unsigned bit = 1u << i;
        if (present[i])
        {
            if ((known & bit) && vals[i] != h->vals[i]) changed = 1;
            h->vals[i] = vals[i];
            known |= bit;
        }
        else
            known &= ~bit;
        h->known = (uint16_t)known;
    }
    if (changed)
    {
        float t = (hold > 1.0f ? hold : 1.0f) + now;
        if (t > until) until = t;
    }
    if (force && hold + now > until) until = hold + now;
    h->since = now;
    h->until = until;
    h->valid = 1;
    return until > now || force;
}
