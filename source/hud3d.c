/* Beelzebub's Better Hud: the floating (3D) HUD.
 *
 * A world canvas follows the diver (or sits by the crosshair). On it: the health arc with the stamina
 * ring and the backpack ring (three arc gauges), and a panel with the weapon arc (five rings), the rounds
 * text and function cell in its top row, magazines / grenades / stims with their icons in its second
 * row, and a row with the fire-mode and zeroing cells. The stratagem wheel and the cooldown timers draw
 * on the canvas's two child canvases (other parts). Each part fades out after the idle delay unless
 * something it shows changed (idle trackers).
 */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "hud3d.h"

#define ON(name) (g_set.name != 0.0) /* an option is on (NaN counts as on) */

/* panel layout key bits (s_panel.key; the layout setting sits in bits 8+) */
enum {
    KEY_FUNCTIONS = 0x01,
    KEY_ROUNDS = 0x02,
    KEY_MAGS = 0x04,
    KEY_GRENADES = 0x08,
    KEY_STIMS = 0x10,
    KEY_FIREMODE = 0x20,
    KEY_ZEROING = 0x40,
    KEY_WEAPON = 0x80,
};

/* the panel: a gauge (whose frame holds the weapon arc) plus the readout widgets, laid out by
   readout_build */
typedef struct ReadoutPanel {
    Gauge gauge;
    ui_widget root;              /* column: top row, second row */
    ui_widget top_row;           /* function cell, rounds */
    ui_widget rounds_text;
    ui_widget second_row;        /* mags, grenades, stims */
    ui_widget mags_icons;
    ui_widget mag_icon;
    ui_widget mag_icon2;
    ui_widget mags_text;
    ui_widget grenades_group;
    ui_widget grenade_icon;
    ui_widget grenades_text;
    ui_widget stims_group;
    ui_widget stim_icon_box;
    ui_widget stim_icon;
    ui_widget stims_text;
    ui_widget cells_row;         /* fire mode and zeroing cells, beside the arc */
    ui_widget weapon_ring[4];    /* rings of the weapon arc over the gauge's own arc */
    OptionCell function_cell;
    OptionCell firemode_cell;
    OptionCell zeroing_cell;
    void* lay_root;           /* layouts */
    void* lay_top_row;
    void* lay_function_cell;
    void* lay_rounds_text;
    void* lay_second_row;
    void* lay_mags_icons;
    void* lay_mags_text;
    void* lay_grenades_group;
    void* lay_grenade_icon;
    void* lay_grenades_text;
    void* lay_stims_group;
    void* lay_stim_icon;
    void* lay_stims_text;
    void* lay_cells_row;
    void* lay_firemode_cell;
    void* lay_zeroing_cell;
    plane_frame* parent;      /* the frame it was built on */
    uint32_t key;             /* what it was built for */
    int32_t filled;           /* the readouts were written since it was built */
    float root_size[2];
} ReadoutPanel;

/* what the panel shows this frame */
typedef struct Hud3dReadout {
    int32_t rounds;           /* -1: not shown */
    int32_t mags;
    int32_t grenades;
    int32_t stims;
    int32_t rounds_alt;       /* shown as "%d%%" when there are no rounds */
    int32_t call_ready;       /* the selected call is the current weapon setting */
    float rounds_rgb[3];
    float grenades_rgb[3];
    float mags_rgb[3];
    float stims_rgb[3];
    float alpha;
    int32_t colours_valid;
    uint64_t mag_picture;
    uint64_t mag_picture2;
    float mag_size[2];
    int32_t mag_size_valid;
    int32_t pad1;
    uint64_t grenade_picture;
    float grenade_size[2];
    float arc_ammo;           /* weapon arc fills (NaN: hidden) */
    float arc_heat;
    float arc_charge;
    float arc_extra;
    float arc_cyan;
    int32_t pad2;
} Hud3dReadout;

/* placement styles: the hud3d_place fields the HUD frame takes from them */
typedef struct Hud3dStyle {
    float offset[2];
    float smooth, lag_max, drop;
    int32_t clamp_low;
} Hud3dStyle;
static const Hud3dStyle style_crosshair_side = {{0.72f, 0.62f}, 0.05f, 0.002f, 0.5f, 1};
static const Hud3dStyle style_first_person = {{1.25f, -0.45f}, 0.1f, 0.0f, 0.5f, 1};
static const Hud3dStyle style_follow = {{1.05f, -0.45f}, 0.1f, 0.0f, 0.2f, 1};
static const float offset_beside[2] = {0.85f, 0.0f};
static const float offset_centre[2] = {0.0f, 0.0f};
static const float size_none[2] = {0.0f, 0.0f};
static const float rgb_white[3] = {1.0f, 1.0f, 1.0f};
/* icon row direction per hud3d_layout: {dx, dy} */
static const int32_t layout_dirs[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};

int32_t g_hud3d_frame;              /* hud3d frames */
static uint8_t s_inited;
static Gauge s_health_gauge;       /* health arc */
static Gauge s_stamina_gauge;      /* stamina ring */
static Gauge s_pack_gauge;         /* backpack ring */
static ReadoutPanel s_panel;
static Hold s_values_idle;    /* the panel's 11 values */
static int32_t s_values_state;
static Hold s_health_idle;
static Hold s_stamina_idle;
static Hold s_pack_idle;
hud3d_panel g_hud3d_plane;          /* the plane the HUD frames sit on */
static int32_t s_health_state;
static int32_t s_stamina_state;
static int32_t s_pack_state;
static Hud3dReadout s_readout;
static float s_aspect;
plane_frame g_hud3d_list_frame;     /* the stratagem list */
static plane_frame s_hud_frame;     /* the panel, gauges and cooldowns */

/* ---- widget helpers ------------------------------------------------------------------------------- */

/* a world text of the given size under parent */
static void panel_text_create(ui_widget* w, ui_widget* parent, float size)
{
    if (!ui_make_text(w, (int)FI(world_text_font), (int)FI(world_text_flat), (int)FI(world_text_style), size, 1))
        return;
    ui_param_scalar(w, (int)FI(outer_outline_distance_key), 2.0f);
    ui_layer(w, (int)FI(hud_text_layer));
    ui_color(w, 1.0f, 1.0f, 1.0f);
    ui_attach(parent, w);
}

/* a picture under parent, centred on its anchor when asked */
static void panel_picture_create(ui_widget* w, ui_widget* parent, int centred)
{
    if (!ui_make_picture(w))
        return;
    ui_layer(w, (int)FI(hud_text_layer));
    ui_color(w, 1.0f, 1.0f, 1.0f);
    if (centred) {
        ui_anchor(w, 0.5f, 0.5f);
        ui_pivot(w, 0.5f, 0.5f);
    }
    ui_attach(parent, w);
}

/* shows a picture (0: none) with the HUD's drop shadow; no size means no picture */
static void panel_picture_set(ui_widget* w, uint64_t picture, uint64_t material, const float* size)
{
    if (!w->live)
        return;
    if (size == NULL)
        picture = 0;
    ui_picture(w, picture, material);
    if (picture == 0)
        return;
    ui_size(w, size[0], size[1]);
    ui_param_vec4(w, (int)FI(shadow_color_key), 0.6f, 0.0f, 0.0f, 0.0f);
    ui_param_pair(w, (int)FI(shadow_offset_key), FF(shadow_offset_0), FF(shadow_offset_1));
}

/* unreferenced: a colour, or the game's normal HUD colour */
void widget_colour_or_normal(ui_widget* w, const float* rgb)
{
    if (rgb == NULL) {
        ui_color(w, FF(self_panel_normal_colour_1), FF(self_panel_normal_colour_2), FF(self_panel_normal_colour_3));
        return;
    }
    ui_color(w, rgb[0], rgb[1], rgb[2]);
}

/* ---- option cells --------------------------------------------------------------------------------- */

OptionCell* option_cell_create(OptionCell* cell, ui_widget* parent)
{
    uintptr_t h;
    float shadow[4] = {0.6f, 0.0f, 0.0f, 0.0f};

    if (!ui_make_raw(&cell->w, (uint32_t)FI(option_cell_size)))
        return NULL;
    h = cell->w.obj;
    GFN(option_cell_create)(h, (int32_t)FI(hud_text_layer), 0);
    ui_size(&cell->w, 32.0f, 32.0f);
    GFN(widget_opacity_set)(h + (uintptr_t)FI(option_cell_marker), 0.0f);
    GFN(widget_shown_set)(h + (uintptr_t)FI(option_cell_text), 0);
    GFN(widget_layer_set)(h + (uintptr_t)FI(option_cell_picture), (int16_t)FI(hud_text_layer));
    GFN(widget_position_set)(h + (uintptr_t)FI(option_cell_picture), 0);
    if (GFN(widget_material_get)(h + (uintptr_t)FI(option_cell_picture)) != 0)
        GFN(material_var_set)(h + (uintptr_t)FI(option_cell_picture), (uint32_t)FI(shadow_color_key), shadow);
    ui_attach(parent, &cell->w);
    ui_show(&cell->w, 0);
    cell->frame = g_hud3d_frame;
    cell->shown = 0;
    cell->opacity = -1.0f;
    return cell;
}

/* re-shades the cell when it was refilled or its inherited opacity changed */
static void option_cell_shade(OptionCell* cell, bool same)
{
    float opacity;
    if (!rd_f32(AT(cell->w.obj, widget_inherited_opacity), &opacity))
        opacity = -1.0f;
    if (!same || !(opacity == cell->opacity))
        GFN(option_cell_shade)(cell->w.obj);
    cell->opacity = opacity;
}

void option_cell_show(OptionCell* cell, int show, int kind, int value, uint64_t picture)
{
    bool same = true;

    if (!ui_alive(&cell->w))
        return;
    if (show == 0 || picture == 0) {
        ui_show(&cell->w, 0);
        cell->shown = 0;
        return;
    }
    if (cell->frame == g_hud3d_frame)
        return;
    if (cell->shown == 0 || cell->fuse != 0 || cell->kind != kind || cell->value != value || cell->picture != picture) {
        ui_show(&cell->w, 1);
        GFN(option_cell_fill)(cell->w.obj, (uint32_t)kind, (uint32_t)value, 1, picture);
        GFN(widget_position_set)(cell->w.obj + (uintptr_t)FI(option_cell_picture), 0);
        same = false;
    }
    option_cell_shade(cell, same);
    cell->shown = 1;
    cell->fuse = 0;
    cell->kind = kind;
    cell->value = value;
    cell->picture = picture;
}

/* the function cell of a weapon with a fuse setting */
static void option_cell_show_fuse(OptionCell* cell, int kind, int value, int fuse_value, uint32_t picture)
{
    bool same = true;

    if (!ui_alive(&cell->w))
        return;
    if (cell->frame == g_hud3d_frame)
        return;
    if (cell->shown == 0 || cell->fuse == 0 || cell->kind != kind || cell->value != value ||
        cell->fuse_value != fuse_value || cell->picture != (uint64_t)picture) {
        ui_show(&cell->w, 1);
        GFN(option_cell_fill_fuse)(cell->w.obj, (uint32_t)kind, (uint32_t)value, 1, (uint32_t)fuse_value, picture);
        GFN(widget_position_set)(cell->w.obj + (uintptr_t)FI(option_cell_picture), 0);
        same = false;
    }
    option_cell_shade(cell, same);
    cell->shown = 1;
    cell->fuse = 1;
    cell->kind = kind;
    cell->value = value;
    cell->fuse_value = fuse_value;
    cell->picture = picture;
}

void option_cell_destroy(OptionCell* cell)
{
    ui_destroy(&cell->w);
    cell->shown = 0;
}

/* ---- the floating HUD ------------------------------------------------------------------------------ */

bool hud3d_any_enabled(void)
{
    return ON(hud3d_health_gauge) || ON(hud3d_stamina_gauge) || ON(hud3d_pack_gauge) || ON(hud3d_weapon_gauge) ||
           ON(hud3d_rounds) || ON(hud3d_mags) || ON(hud3d_grenades) || ON(hud3d_stims) || ON(hud3d_functions) ||
           ON(hud3d_firemode) || ON(hud3d_zeroing) || ON(hud3d_cooldowns) || ON(hud3d_call_list);
}

/* destroys the panel's widgets */
static void readout_clear(void)
{
    ui_widget* const widgets[] = {
        &s_panel.root, &s_panel.top_row, &s_panel.rounds_text, &s_panel.second_row, &s_panel.mags_icons,
        &s_panel.mag_icon, &s_panel.mag_icon2, &s_panel.mags_text, &s_panel.grenades_group, &s_panel.grenade_icon,
        &s_panel.grenades_text, &s_panel.stims_group, &s_panel.stim_icon_box, &s_panel.stim_icon, &s_panel.stims_text,
        &s_panel.cells_row, &s_panel.weapon_ring[0], &s_panel.weapon_ring[1], &s_panel.weapon_ring[2],
        &s_panel.weapon_ring[3],
    };
    size_t i;

    gauge_unbind(&s_panel.gauge);
    for (i = 0; i < sizeof widgets / sizeof widgets[0]; i++)
        ui_destroy(widgets[i]);
    ui_destroy(&s_panel.function_cell.w);
    s_panel.function_cell.shown = 0;
    ui_destroy(&s_panel.firemode_cell.w);
    s_panel.firemode_cell.shown = 0;
    ui_destroy(&s_panel.zeroing_cell.w);
    s_panel.zeroing_cell.shown = 0;
    s_panel.parent = NULL;
    s_panel.filled = 0;
    s_panel.root_size[0] = 0.0f;
    s_panel.root_size[1] = 0.0f;
}

void hud3d_hide(void)
{
    if (s_inited != 1)
        return;
    gauge_unbind(&s_health_gauge);
    gauge_unbind(&s_stamina_gauge);
    gauge_unbind(&s_pack_gauge);
    readout_clear();
    hold_clear(&s_health_idle);
    hold_clear(&s_stamina_idle);
    hold_clear(&s_pack_idle);
    hold_clear(&s_values_idle);
    hud3d_panel_release(&g_hud3d_plane);
}

/* hides the gauges and the panel's cells (keeps them built) */
static void hud3d_hide_parts(void)
{
    gauge_reset(&s_health_gauge);
    gauge_reset(&s_stamina_gauge);
    gauge_reset(&s_pack_gauge);
    gauge_reset(&s_panel.gauge);
    s_panel.filled = 0;
    if (ui_alive(&s_panel.function_cell.w)) {
        ui_show(&s_panel.function_cell.w, 0);
        s_panel.function_cell.shown = 0;
    }
    if (ui_alive(&s_panel.firemode_cell.w)) {
        ui_show(&s_panel.firemode_cell.w, 0);
        s_panel.firemode_cell.shown = 0;
    }
    if (ui_alive(&s_panel.zeroing_cell.w)) {
        ui_show(&s_panel.zeroing_cell.w, 0);
        s_panel.zeroing_cell.shown = 0;
    }
}

/* adds a container under parent at 0,0 */
static void panel_box_create(ui_widget* w, ui_widget* parent)
{
    if (ui_make_container(w)) {
        ui_size(w, 0.0f, 0.0f);
        ui_attach(parent, w);
    }
}

/* one ring of the weapon arc: a 96x96 centred picture */
static void panel_ring_create(ui_widget* w, ui_widget* parent, int layer)
{
    if (ui_make_picture(w)) {
        ui_size(w, 96.0f, 96.0f);
        ui_anchor(w, 0.5f, 0.5f);
        ui_pivot(w, 0.5f, 0.5f);
        ui_material(w, 0xed4507281f6de07full);
        ui_layer(w, layer);
        ui_attach(parent, w);
    }
}

/* Builds the panel's widgets for its key (callback of ui_in_context, user = &s_panel). */
static void readout_build(void* user)
{
    ReadoutPanel* p = (ReadoutPanel*)user;
    uint32_t key = p->key;
    OptionCell* cell;
    int dx, dy, dir;
    float fdx;

    gauge_build(&p->gauge);
    if (!ui_alive(&p->gauge.root))
        return;

    panel_box_create(&p->root, &p->gauge.root);
    ui_anchor(&p->root, 0.5f, 0.5f);
    ui_pivot(&p->root, 0.5f, 0.5f);
    ui_layout_make(&p->lay_root, &p->root, (int)FI(layout_down), -1.0f, 0, 3.0f);

    panel_box_create(&p->top_row, &p->root);
    ui_show(&p->top_row, (key & (KEY_FUNCTIONS | KEY_ROUNDS)) != 0);
    ui_layout_make(&p->lay_top_row, &p->top_row, (int)FI(layout_right), 6.0f, (int)FI(layout_down), -1.0f);
    ui_layout_add(&p->lay_root, &p->lay_top_row);
    if (key & KEY_FUNCTIONS) {
        cell = option_cell_create(&p->function_cell, &p->top_row);
        if (cell != NULL) {
            ui_scale(&cell->w, 0.45f, 0.45f);
            ui_layout_make(&p->lay_function_cell, &cell->w, 0, 3.0f, (int)FI(layout_right), -1.0f);
            ui_layout_add(&p->lay_top_row, &p->lay_function_cell);
        }
    }
    if (key & KEY_ROUNDS) {
        panel_text_create(&p->rounds_text, &p->top_row, 20.0f);
        ui_layout_make(&p->lay_rounds_text, &p->rounds_text, 0, 3.0f, (int)FI(layout_right), -1.0f);
        ui_layout_add(&p->lay_top_row, &p->lay_rounds_text);
    }

    panel_box_create(&p->second_row, &p->root);
    ui_layout_make(&p->lay_second_row, &p->second_row, (int)FI(layout_right), 6.0f, (int)FI(layout_down), -1.0f);
    ui_layout_add(&p->lay_root, &p->lay_second_row);
    if (key & KEY_MAGS) {
        panel_box_create(&p->mags_icons, &p->second_row);
        ui_scale(&p->mags_icons, 0.38f, 0.38f);
        ui_layout_make(&p->lay_mags_icons, &p->mags_icons, 0, 3.0f, (int)FI(layout_right), -1.0f);
        ui_layout_add(&p->lay_second_row, &p->lay_mags_icons);
        panel_picture_create(&p->mag_icon, &p->mags_icons, 1);
        panel_picture_create(&p->mag_icon2, &p->mags_icons, 1);
        panel_text_create(&p->mags_text, &p->second_row, 14.0f);
        ui_layout_make(&p->lay_mags_text, &p->mags_text, 0, 3.0f, (int)FI(layout_right), -1.0f);
        ui_layout_add(&p->lay_second_row, &p->lay_mags_text);
    }
    if (key & KEY_GRENADES) {
        panel_box_create(&p->grenades_group, &p->second_row);
        ui_layout_make(&p->lay_grenades_group, &p->grenades_group, (int)FI(layout_right), 3.0f, (int)FI(layout_right), -1.0f);
        ui_layout_add(&p->lay_second_row, &p->lay_grenades_group);
        if (ui_make_picture(&p->grenade_icon)) {
            ui_layer(&p->grenade_icon, (int)FI(hud_text_layer));
            ui_color(&p->grenade_icon, 1.0f, 1.0f, 1.0f);
            ui_attach(&p->grenades_group, &p->grenade_icon);
        }
        ui_scale(&p->grenade_icon, 0.38f, 0.38f);
        ui_layout_make(&p->lay_grenade_icon, &p->grenade_icon, 0, 2.0f, (int)FI(layout_right), -1.0f);
        ui_layout_add(&p->lay_grenades_group, &p->lay_grenade_icon);
        panel_text_create(&p->grenades_text, &p->grenades_group, 14.0f);
        ui_layout_make(&p->lay_grenades_text, &p->grenades_text, 0, 2.0f, (int)FI(layout_right), -1.0f);
        ui_layout_add(&p->lay_grenades_group, &p->lay_grenades_text);
    }
    if (key & KEY_STIMS) {
        panel_box_create(&p->stims_group, &p->second_row);
        ui_layout_make(&p->lay_stims_group, &p->stims_group, (int)FI(layout_right), 3.0f, (int)FI(layout_right), -1.0f);
        ui_layout_add(&p->lay_second_row, &p->lay_stims_group);
        panel_box_create(&p->stim_icon_box, &p->stims_group);
        ui_size(&p->stim_icon_box, (float)FI(self_stim_icon_height), (float)FI(self_stim_icon_width));
        ui_scale(&p->stim_icon_box, 0.25f, 0.25f);
        ui_layout_make(&p->lay_stim_icon, &p->stim_icon_box, 0, 2.0f, (int)FI(layout_right), -1.0f);
        ui_layout_add(&p->lay_stims_group, &p->lay_stim_icon);
        panel_picture_create(&p->stim_icon, &p->stim_icon_box, 1);
        ui_size(&p->stim_icon, (float)FI(self_stim_icon_width), (float)FI(self_stim_icon_height));
        ui_rotation(&p->stim_icon, 90.0f);
        panel_text_create(&p->stims_text, &p->stims_group, 14.0f);
        ui_layout_make(&p->lay_stims_text, &p->stims_text, 0, 2.0f, (int)FI(layout_right), -1.0f);
        ui_layout_add(&p->lay_stims_group, &p->lay_stims_text);
    }

    /* the fire mode / zeroing row sits on the side the layout setting picks */
    dx = layout_dirs[(int)key >> 8][0];
    dy = layout_dirs[(int)key >> 8][1];
    dir = (int)(dx != 0 ? FI(layout_down) : FI(layout_right));
    panel_box_create(&p->cells_row, &p->gauge.inner);
    ui_anchor(&p->cells_row, 0.5f, 0.5f);
    fdx = (float)dx;
    ui_pivot(&p->cells_row, 0.5f - fdx * 0.5f, 0.5f - (float)dy * 0.5f);
    ui_pos(&p->cells_row, fdx * 50.0f, (float)dy * 50.0f);
    ui_layout_make(&p->lay_cells_row, &p->cells_row, dir, -1.0f, 0, -1.0f);
    if (key & KEY_FIREMODE) {
        cell = option_cell_create(&p->firemode_cell, &p->cells_row);
        if (cell != NULL) {
            ui_scale(&cell->w, 0.4f, 0.4f);
            ui_layout_make(&p->lay_firemode_cell, &cell->w, 0, 8.0f, dir, -1.0f);
            ui_layout_add(&p->lay_cells_row, &p->lay_firemode_cell);
        }
    }
    if (key & KEY_ZEROING) {
        cell = option_cell_create(&p->zeroing_cell, &p->cells_row);
        if (cell != NULL) {
            ui_scale(&cell->w, 0.4f, 0.4f);
            ui_layout_make(&p->lay_zeroing_cell, &cell->w, 0, 8.0f, dir, -1.0f);
            ui_layout_add(&p->lay_cells_row, &p->lay_zeroing_cell);
        }
    }
    if (key & KEY_WEAPON) {
        panel_ring_create(&p->weapon_ring[0], &p->gauge.inner, (int)FI(crosshair_fill_layer));
        panel_ring_create(&p->weapon_ring[1], &p->gauge.inner, (int)FI(crosshair_fill_layer));
        panel_ring_create(&p->weapon_ring[2], &p->gauge.inner, (int)FI(crosshair_fill_layer));
        panel_ring_create(&p->weapon_ring[3], &p->gauge.inner, (int)FI(hud_text_layer));
    }
}

/* Builds the panel on the HUD canvas when its parts changed; 1 when it exists. */
static int readout_ensure(void)
{
    uint32_t key = (uint32_t)(int)g_set.hud3d_layout << 8 |
                   ((ON(hud3d_weapon_gauge) ? KEY_WEAPON : 0) | (ON(hud3d_zeroing) ? KEY_ZEROING : 0) |
                    (ON(hud3d_firemode) ? KEY_FIREMODE : 0) | (ON(hud3d_stims) ? KEY_STIMS : 0) |
                    (ON(hud3d_grenades) ? KEY_GRENADES : 0) | (ON(hud3d_mags) ? KEY_MAGS : 0) |
                    (ON(hud3d_rounds) ? KEY_ROUNDS : 0)) +
                   (ON(hud3d_functions) ? KEY_FUNCTIONS : 0);

    if (s_panel.parent == &s_hud_frame && s_panel.key == key && ui_alive(&s_panel.gauge.root))
        return 1;
    readout_clear();
    s_panel.parent = &s_hud_frame;
    s_panel.gauge.parent = &s_hud_frame.w;
    s_panel.key = key;
    if (!ui_in_context(s_hud_frame.w.obj, 0, readout_build, &s_panel))
        return 0;
    s_panel.gauge.sweep = -1.0f;
    s_panel.gauge.start = -1.0f;
    s_panel.gauge.frac = -1.0f;
    gauge_set_arc(&s_panel.gauge, (uint32_t)(int)g_set.hud3d_layout, 104.0f);
    return ui_alive(&s_panel.gauge.root);
}

static void format_count(char* buf, int value) { snprintf(buf, 16, "%d", value); }

/* Writes the readouts into the panel. */
static void readout_fill(void)
{
    char text[16];
    const char* t;
    int colours = s_readout.colours_valid;
    const float* rgb = colours != 0 ? s_readout.rounds_rgb : NULL;
    const float* size;
    float cyan[3], fill, fill2;
    ui_widget* last_ring;
    const float* last_rgb;
    float last_fill;
    uint32_t weapon;

    ui_show(&s_panel.cells_row, s_readout.call_ready);

    if (ui_alive(&s_panel.rounds_text)) {
        if (s_readout.rounds >= 0)
            snprintf(text, sizeof text, "%d", s_readout.rounds);
        else if (s_readout.rounds_alt >= 0)
            snprintf(text, sizeof text, "%d%%", s_readout.rounds_alt);
        t = (s_readout.rounds & s_readout.rounds_alt) < 0 ? NULL : text;
        ui_text(&s_panel.rounds_text, t);
        if (s_readout.colours_valid != 0) {
            if (colours == 0)
                ui_color(&s_panel.rounds_text, FF(self_panel_normal_colour_1), FF(self_panel_normal_colour_2),
                              FF(self_panel_normal_colour_3));
            else
                ui_color(&s_panel.rounds_text, s_readout.rounds_rgb[0], s_readout.rounds_rgb[1],
                              s_readout.rounds_rgb[2]);
            ui_opacity(&s_panel.rounds_text, s_readout.alpha);
        }
    }

    if (ui_alive(&s_panel.mags_text)) {
        t = NULL;
        if (s_readout.mags >= 0) {
            format_count(text, s_readout.mags);
            t = text;
        }
        ui_text(&s_panel.mags_text, t);
        if (s_readout.colours_valid != 0)
            ui_color(&s_panel.mags_text, s_readout.mags_rgb[0], s_readout.mags_rgb[1], s_readout.mags_rgb[2]);
        ui_show(&s_panel.mags_icons,
                      (s_readout.mag_size_valid != 0 && s_readout.mag_picture != 0) && s_readout.mags >= 0);
        size = NULL;
        if (s_readout.mag_size_valid != 0) {
            ui_size(&s_panel.mags_icons, s_readout.mag_size[0], s_readout.mag_size[1]);
            size = s_readout.mag_size;
        }
        panel_picture_set(&s_panel.mag_icon, s_readout.mags >= 0 ? s_readout.mag_picture : 0, g_fact_u64[8], size);
        panel_picture_set(&s_panel.mag_icon2, s_readout.mags > 0 ? s_readout.mag_picture2 : 0, g_fact_u64[8],
                          s_readout.mag_size_valid != 0 ? s_readout.mag_size : NULL);
    }

    if (ui_alive(&s_panel.grenades_group)) {
        ui_show(&s_panel.grenades_group, s_readout.grenades >= 0);
        t = NULL;
        if (s_readout.grenades >= 0) {
            format_count(text, s_readout.grenades);
            t = text;
        }
        ui_text(&s_panel.grenades_text, t);
        if (s_readout.colours_valid != 0)
            ui_color(&s_panel.grenades_text, s_readout.grenades_rgb[0], s_readout.grenades_rgb[1],
                          s_readout.grenades_rgb[2]);
        panel_picture_set(&s_panel.grenade_icon, s_readout.grenade_picture, g_fact_u64[8],
                          s_readout.grenade_picture != 0 ? s_readout.grenade_size : NULL);
    }

    if (ui_alive(&s_panel.stims_group)) {
        int64_t w = FI(self_stim_icon_width), h = FI(self_stim_icon_height);
        uint64_t stim_picture;
        ui_show(&s_panel.stims_group, s_readout.stims >= 0);
        t = NULL;
        if (s_readout.stims >= 0) {
            format_count(text, s_readout.stims);
            t = text;
        }
        ui_text(&s_panel.stims_text, t);
        if (s_readout.colours_valid != 0)
            ui_color(&s_panel.stims_text, s_readout.stims_rgb[0], s_readout.stims_rgb[1], s_readout.stims_rgb[2]);
        stim_picture = g_fact_u64[25];
        if (s_panel.stim_icon.live) {
            ui_picture(&s_panel.stim_icon, stim_picture, g_fact_u64[8]);
            if (stim_picture != 0) {
                ui_size(&s_panel.stim_icon, (float)w, (float)h);
                ui_param_vec4(&s_panel.stim_icon, (int)FI(shadow_color_key), 0.6f, 0.0f, 0.0f, 0.0f);
                ui_param_pair(&s_panel.stim_icon, (int)FI(shadow_offset_key), FF(shadow_offset_0), FF(shadow_offset_1));
            }
        }
    }

    /* the weapon arc: the gauge's own arc, or five rings when the weapon gauge is on */
    weapon = s_panel.key & KEY_WEAPON;
    ui_show(&s_panel.gauge.track, weapon >> 7);
    cyan[0] = FF(hud_cyan_argb_1);
    cyan[1] = FF(hud_cyan_argb_2);
    cyan[2] = FF(hud_cyan_argb_3);
    if (weapon == 0) {
        last_rgb = s_readout.colours_valid != 0 ? rgb : rgb_white;
        last_ring = &s_panel.gauge.fill;
        last_fill = NAN;
    } else {
        fill = isfinite(s_readout.arc_ammo) ? 1.0f - s_readout.arc_ammo : NAN;
        gauge_fill_part(&s_panel.gauge, &s_panel.gauge.fill, fill, s_readout.colours_valid != 0 ? rgb : rgb_white);
        gauge_fill_part(&s_panel.gauge, &s_panel.weapon_ring[0], s_readout.arc_heat, rgb_white);
        fill2 = isfinite(s_readout.arc_charge) ? 1.0f - s_readout.arc_charge : NAN;
        gauge_fill_part(&s_panel.gauge, &s_panel.weapon_ring[1], fill2, rgb_white);
        gauge_fill_part(&s_panel.gauge, &s_panel.weapon_ring[2], s_readout.arc_extra,
                      s_readout.colours_valid != 0 ? rgb : rgb_white);
        last_ring = &s_panel.weapon_ring[3];
        last_rgb = cyan;
        last_fill = s_readout.arc_cyan;
    }
    gauge_fill_part(&s_panel.gauge, last_ring, last_fill, last_rgb);
    s_panel.filled = 1;
}

/* Fills the option cells and lays the panel out; keeps the root's size for the gauge. */
static void readout_update(void)
{
    float w, h;

    if (g_game.weapon.fuse_pick_seconds < 0 || !ON(hud3d_functions))
        option_cell_show(&s_panel.function_cell, g_game.weapon.axis_known[0] != 0 && s_readout.call_ready != 0,
                         g_game.weapon.axis_id[0], (int)g_game.weapon.axis_value[0], g_game.weapon.axis_pick[0]);
    else
        option_cell_show_fuse(&s_panel.function_cell, g_game.weapon.fuse_mode, g_game.weapon.fuse_pick,
                              g_game.weapon.fuse_weapon, (uint32_t)g_game.weapon.fuse_pick_seconds);
    option_cell_show(&s_panel.firemode_cell, g_game.weapon.axis_known[1], g_game.weapon.axis_id[1],
                     (int)g_game.weapon.axis_value[1], g_game.weapon.axis_pick[1]);
    option_cell_show(&s_panel.zeroing_cell, g_game.weapon.axis_known[2], g_game.weapon.axis_id[2],
                     (int)g_game.weapon.axis_value[2], g_game.weapon.axis_pick[2]);
    ui_shadow_follow_opacity(&s_panel.mag_icon);
    ui_shadow_follow_opacity(&s_panel.mag_icon2);
    ui_shadow_follow_opacity(&s_panel.grenade_icon);
    ui_shadow_follow_opacity(&s_panel.stim_icon);
    ui_layout_place(&s_panel.lay_root);
    ui_layout_place(&s_panel.lay_cells_row);
    w = 0.0f;
    h = 0.0f;
    if (ui_alive(&s_panel.root)) {
        float rw, rh;
        if (rd_f32(AT(s_panel.root.obj, widget_local_size), &rw) &&
            rd_f32((const void*)(s_panel.root.obj + (uintptr_t)FI(widget_local_size) + 4), &rh)) {
            w = rw;
            h = rh;
        }
    }
    s_panel.root_size[0] = w;
    s_panel.root_size[1] = h;
}

/* (Re)builds a gauge on the HUD canvas; 1 when it exists. */
static bool hud3d_gauge_ensure(Gauge* g)
{
    bool ok = gauge_bind(g, &s_hud_frame.w) != 0;
    if (ok)
        gauge_set_arc(g, (uint32_t)(int)g_set.hud3d_layout, 104.0f);
    return ok;
}

void hud3d_frame(const BhSelfPanel* snap, int wheel_open, int wheel_only)
{
    float dt, fade, idle_delay, opacity, alpha, smoothing;
    double idle_delay_d, opacity_d;
    bool weapon_on, health_on, stamina_on, pack_on, hud_ok, refresh_mags, follow;
    uint8_t layout_bits;
    int busy, active, place;
    double values[11];
    uint8_t valid[12];
    const Hud3dStyle* style;
    float style_offset[2];
    const float* offset;
    const float* size;
    hud3d_place anchor;
    hud3d_place placement;
    uint32_t drawn;

    if (s_inited == 0) {
        s_inited = 1;
        hud3d_panel_init(&g_hud3d_plane, 140.0f, 90.0f);
        hud3d_panel_add_frame(&g_hud3d_plane, &g_hud3d_list_frame, 140.0f, 90.0f);
        hud3d_panel_add_frame(&g_hud3d_plane, &s_hud_frame, 140.0f, 90.0f);
        gauge_init(&s_panel.gauge, 0, 1);
        gauge_init(&s_health_gauge, 0, -1);
        gauge_init(&s_stamina_gauge, 1, -1);
        gauge_init(&s_pack_gauge, 1, 1);
        hold_init(&s_values_idle, 11);
        hold_init(&s_health_idle, 1);
        hold_init(&s_stamina_idle, 0);
        hold_init(&s_pack_idle, 1);
    }
    g_hud3d_frame++;
    dt = isfinite(g_game.hud.dt) ? g_game.hud.dt : 0.016666668f;
    if (g_game.hud.self_shown == 0) {
        hud3d_hide();
        return;
    }
    fade = g_game.hud.clock;
    idle_delay_d = g_set.hud3d_idle_delay;
    opacity_d = g_set.hud3d_opacity;
    if (!ui_alive(&g_hud3d_plane.root) && g_hud3d_plane.root.live != 0)
        hud3d_hide();

    weapon_on = ON(hud3d_weapon_gauge);
    health_on = ON(hud3d_health_gauge);
    stamina_on = ON(hud3d_stamina_gauge);
    pack_on = ON(hud3d_pack_gauge);
    layout_bits = (uint8_t)((ON(hud3d_rounds) ? KEY_ROUNDS : 0) + (ON(hud3d_functions) ? KEY_FUNCTIONS : 0) +
                            (ON(hud3d_mags) ? KEY_MAGS : 0) + (ON(hud3d_grenades) ? KEY_GRENADES : 0)) |
                  (ON(hud3d_zeroing) ? KEY_ZEROING : 0) | (ON(hud3d_firemode) ? KEY_FIREMODE : 0) |
                  (ON(hud3d_stims) ? KEY_STIMS : 0) | (weapon_on ? KEY_WEAPON : 0);
    hud_ok = g_game.diver.active != 0 && g_game.hud.ready != 0;
    if (!health_on)
        gauge_unbind(&s_health_gauge);
    if (!stamina_on)
        gauge_unbind(&s_stamina_gauge);
    if (!pack_on)
        gauge_unbind(&s_pack_gauge);
    if (layout_bits == 0)
        readout_clear();
    if (hud_ok) {
        busy = (health_on || pack_on || layout_bits != 0) ? game_map_open() != 0 : 0;
    } else {
        fade = NAN;
        busy = 0;
    }
    idle_delay = (float)idle_delay_d;

    /* health arc */
    values[0] = (double)snap->health;
    if (health_on) {
        valid[0] = isfinite(snap->health);
        active = 0;
        alpha = fade;
        if (isfinite(snap->health))
            active = ((snap->health_danger != 0) | busy) & 1;
    } else {
        valid[0] = false;
        active = 0;
        alpha = NAN;
    }
    s_health_state = (int32_t)hold_update(&s_health_idle, alpha, values, valid, active, idle_delay);

    /* stamina ring: busy while below the game's full mark */
    alpha = stamina_on ? fade : NAN;
    active = 0;
    if (stamina_on && isfinite(snap->stamina)) {
        float stamina = snap->stamina, full = 1.0f;
        rd_f32((const void*)game_rva((uintptr_t)FI(fire_speed_unit)), &full);
        active = full > stamina;
    }
    /* the stamina tracker is handed the health value and validity */
    s_stamina_state = (int32_t)hold_update(&s_stamina_idle, alpha, values, valid, active, idle_delay);

    refresh_mags = pack_on;
    if (!pack_on && layout_bits != 0)
        refresh_mags = ON(hud3d_mags);
    if (refresh_mags && hud_ok)
        game_read_backpack(snap, ON(hud3d_mags));

    /* backpack ring */
    values[0] = (double)snap->pack_gauge;
    if (pack_on) {
        valid[0] = isfinite(snap->pack_gauge);
        active = (g_game.weapon.pack_busy != 0 || busy) ? 1 : snap->pack_low != 0;
        alpha = fade;
    } else {
        valid[0] = false;
        active = 0;
        alpha = NAN;
    }
    s_pack_state = (int32_t)hold_update(&s_pack_idle, alpha, values, valid, active, idle_delay);

    /* the panel's readouts */
    memset(&s_readout.rounds_alt, 0, sizeof s_readout - offsetof(Hud3dReadout, rounds_alt));
    s_readout.rounds = -1;
    s_readout.mags = -1;
    s_readout.grenades = -1;
    s_readout.stims = -1;
    s_readout.rounds_alt = -1;
    s_readout.arc_cyan = NAN;
    s_readout.arc_ammo = NAN;
    s_readout.arc_heat = NAN;
    s_readout.arc_charge = NAN;
    s_readout.arc_extra = NAN;
    if (layout_bits == 0 || !hud_ok) {
        hold_clear(&s_values_idle);
        s_values_state = -1;
    } else {
        int throwable = snap->throwable_held, rounds, mags, alt;
        if (throwable != 0) {
            rounds = snap->held_throwables;
            mags = -1;
            alt = -1;
        } else {
            mags = snap->reserve;
            if (mags < 0)
                mags = g_game.weapon.pack_rounds;
            rounds = g_game.weapon.heat_index < 0 ? snap->rounds : -1;
            alt = game_heat_percent(snap);
        }
        memset(valid, 0, sizeof valid);
        if (layout_bits & 0x86) {
            values[0] = (double)game_weapon_picture();
            valid[0] = true;
        }
        if (ON(hud3d_mags) && mags >= 0) {
            values[1] = (double)mags;
            valid[1] = true;
        }
        if (ON(hud3d_rounds) && (rounds & alt) >= 0) {
            values[2] = (double)(rounds >= 0 ? rounds : alt + 1000);
            valid[2] = true;
        }
        if (ON(hud3d_functions) && g_game.weapon.axis_known[0] != 0) {
            values[3] = (double)g_game.weapon.axis_value[0];
            valid[3] = true;
        }
        if (ON(hud3d_functions) && isfinite(g_game.weapon.fuse_seconds)) {
            values[8] = (double)g_game.weapon.fuse_seconds;
            valid[8] = true;
        }
        if (ON(hud3d_firemode) && g_game.weapon.axis_known[1] != 0) {
            values[4] = (double)g_game.weapon.axis_value[1];
            valid[4] = true;
        }
        if (ON(hud3d_zeroing) && g_game.weapon.axis_known[2] != 0) {
            values[5] = (double)g_game.weapon.axis_value[2];
            valid[5] = true;
        }
        if (g_game.diver.weapon != -1) {
            values[6] = (double)(uint32_t)g_game.diver.weapon;
            valid[6] = true;
        }
        if (ON(hud3d_stims) && snap->stims >= 0) {
            values[7] = (double)snap->stims;
            valid[7] = true;
        }
        if (weapon_on && snap->rounds >= 0) {
            values[9] = (double)snap->rounds;
            valid[9] = true;
        }
        if (ON(hud3d_grenades) && snap->grenades >= 0) {
            values[10] = (double)snap->grenades;
            valid[10] = true;
        }
        if ((g_game.weapon.charging | g_game.diver.busy | g_game.weapon.reloading) != 0 || busy)
            active = 1;
        else if (snap->magazine_low != 0 && (layout_bits & 0x82) != 0)
            active = 1;
        else
            active = ON(hud3d_mags) && snap->reserve_low != 0;
        s_values_state = (int32_t)hold_update(&s_values_idle, fade, values, valid, active, idle_delay);

        s_readout.rounds = ON(hud3d_rounds) ? rounds : -1;
        s_readout.rounds_alt = ON(hud3d_rounds) ? alt : -1;
        s_readout.mags = ON(hud3d_mags) ? mags : -1;
        s_readout.grenades = ON(hud3d_grenades) ? snap->grenades : -1;
        s_readout.stims = ON(hud3d_stims) ? snap->stims : -1;
        s_readout.call_ready = g_game.diver.weapon != -1 && g_game.diver.weapon == g_game.weapon.item;
        s_readout.colours_valid = game_panel_colours(s_readout.rounds_rgb, s_readout.grenades_rgb, s_readout.mags_rgb,
                                                s_readout.stims_rgb, &s_readout.alpha, throwable);
        if (snap->reserve < 0) {
            s_readout.mags_rgb[0] = 1.0f;
            s_readout.mags_rgb[1] = 1.0f;
            s_readout.mags_rgb[2] = 1.0f;
        }
        if (s_readout.mags >= 0) {
            game_ammo_icons(&s_readout.mag_picture, &s_readout.mag_picture2);
            s_readout.mag_size_valid = game_magazine_outline_size(s_readout.mag_size);
        }
        if (s_readout.grenades >= 0)
            s_readout.grenade_picture = game_throwable_picture(s_readout.grenade_size);
        if (weapon_on) {
            s_readout.arc_heat = g_game.weapon.reload;
            if (throwable != 0 && !isfinite(g_game.weapon.reload))
                s_readout.arc_heat = game_grenade_fuse_ratio(snap->held_throwables);
            s_readout.arc_charge = g_game.weapon.arc_wait;
            s_readout.arc_extra = g_game.weapon.charge;
            s_readout.arc_cyan = g_game.weapon.overcharge;
            if (!isfinite(g_game.weapon.reload) && !isfinite(g_game.weapon.charge) && (throwable | g_game.weapon.charging) == 0 &&
                g_game.weapon.item != -1)
                s_readout.arc_ammo = snap->gauge;
        }
    }

    if (!ON(hud3d_health_gauge) && !ON(hud3d_stamina_gauge) && !ON(hud3d_pack_gauge) && !ON(hud3d_weapon_gauge) &&
        !ON(hud3d_rounds) && !ON(hud3d_mags) && !ON(hud3d_grenades) && !ON(hud3d_stims) && !ON(hud3d_functions) &&
        !ON(hud3d_firemode) && !ON(hud3d_zeroing) && !ON(hud3d_cooldowns) && !ON(hud3d_call_list)) {
        hud3d_panel_release(&g_hud3d_plane);
        return;
    }

    game_read_anchor(g_game.weapon.reloading);
    if (!hud3d_panel_connect(&g_hud3d_plane, g_game.hud.self_shown)) {
        hud3d_hide_parts();
        return;
    }
    if (!hud_ok || g_game.diver.hud_visible == 0) {
        hud3d_hide_parts();
        timer_cards_hide();
        hud3d_panel_hide(&g_hud3d_plane);
        hud3d_panel_tick(&g_hud3d_plane, dt);
        return;
    }

    place = (int)g_set.hud3d_place;
    follow = g_game.diver.near_camera != 0 || place != 0;
    memset(&anchor, 0, sizeof anchor);
    anchor.mode = follow;
    anchor.distance = (float)g_set.hud3d_scale * 0.14f;
    anchor.tilt = 0.5f;
    anchor.tilt_max_deg = 15.0f;
    if (!hud3d_panel_update(&g_hud3d_plane, &anchor, g_game.diver.avatar_unit)) {
        hud3d_hide_parts();
        hud3d_panel_tick(&g_hud3d_plane, dt);
        return;
    }
    s_aspect = g_hud3d_plane.px / g_hud3d_plane.k;

    if (wheel_open == 0) {
        ui_opacity(&g_hud3d_list_frame.w, 0.0f);
    } else {
        stratlist_frame(follow, dt);
        if (wheel_only != 0) {
            hud3d_hide_parts();
            timer_cards_hide();
            ui_opacity(&s_hud_frame.w, 0.0f);
            hud3d_panel_tick(&g_hud3d_plane, dt);
            return;
        }
    }

    style = g_game.diver.aiming == 1 ? &style_first_person : &style_follow;
    if (g_game.diver.fires != 0)
        style = &style_crosshair_side;
    style_offset[0] = style->offset[0];
    style_offset[1] = style->offset[1];
    if (follow) {
        offset = offset_centre;
        if (g_game.diver.busy != 0 || place == 2 || g_game.diver.near_camera != 0)
            offset = offset_beside;
    } else {
        offset = style_offset;
    }
    memset(&placement, 0, sizeof placement);
    placement.mode = follow;
    placement.x = offset[0];
    placement.y = offset[1];
    placement.smooth = style->smooth;
    placement.lag_max = style->lag_max;
    placement.drop = style->drop;
    placement.clamp_low = style->clamp_low;
    if (!hud3d_frame_place(&g_hud3d_plane, &s_hud_frame, &placement, g_game.diver.anchor_unit, g_game.diver.anchor_node, dt)) {
        hud3d_hide_parts();
        hud3d_panel_tick(&g_hud3d_plane, dt);
        return;
    }
    smoothing = 0.0f;
    if (style->smooth > 0.0f)
        smoothing = expf(-dt / style->smooth);
    opacity = (float)opacity_d;

    /* the panel */
    size = size_none;
    drawn = 0;
    if (layout_bits != 0 && readout_ensure()) {
        gauge_set_arc(&s_panel.gauge, (uint32_t)(int)g_set.hud3d_layout, 104.0f);
        if (s_values_state == 1 || s_panel.filled == 0)
            readout_fill();
        readout_update();
        size = s_panel.root_size;
        gauge_place(&s_panel.gauge, follow, offset, size, 8.0f, smoothing, s_aspect);
        drawn = gauge_fade(&s_panel.gauge, s_values_state, (int)g_set.hud3d_idle, opacity,
                              FF(widget_fade_seconds_0));
    }

    /* health arc */
    if (health_on && hud3d_gauge_ensure(&s_health_gauge)) {
        if (s_health_state == 1 || s_health_gauge.filled == 0) {
            float health = snap->health, rgb[3];
            bool coloured = game_health_colour(rgb);
            gauge_fill(&s_health_gauge, health, coloured ? rgb : NULL);
        }
        gauge_place(&s_health_gauge, follow, offset, size, 8.0f, smoothing, s_aspect);
        drawn |= gauge_fade(&s_health_gauge, s_health_state, (int)g_set.hud3d_idle, opacity,
                               FF(widget_fade_seconds_0));
    }

    /* stamina ring */
    if (stamina_on && hud3d_gauge_ensure(&s_stamina_gauge)) {
        if (s_stamina_state == 1 || s_stamina_gauge.filled == 0)
            gauge_fill(&s_stamina_gauge, snap->stamina, rgb_white);
        gauge_place(&s_stamina_gauge, follow, offset, size, 8.0f, smoothing, s_aspect);
        drawn |= gauge_fade(&s_stamina_gauge, s_stamina_state, (int)g_set.hud3d_idle, opacity,
                               FF(widget_fade_seconds_0));
    }

    /* backpack ring: its fill, or one minus its emptiness */
    if (pack_on) {
        if (snap->pack_shown == 0 || game_pack_feeds_weapon() != 0) {
            gauge_reset(&s_pack_gauge);
        } else if (hud3d_gauge_ensure(&s_pack_gauge)) {
            float fill = g_game.weapon.pack_charge;
            if (!isfinite(fill) && isfinite(g_game.weapon.pack_wait))
                fill = 1.0f - g_game.weapon.pack_wait;
            if (s_pack_state == 1 || s_pack_gauge.filled == 0)
                gauge_fill(&s_pack_gauge, fill, rgb_white);
            if (!isfinite(fill)) {
                gauge_reset(&s_pack_gauge);
            } else {
                gauge_place(&s_pack_gauge, follow, offset, size, 8.0f, smoothing, s_aspect);
                drawn |= gauge_fade(&s_pack_gauge, s_pack_state, (int)g_set.hud3d_idle, opacity,
                                       FF(widget_fade_seconds_0));
            }
        }
    }

    /* cooldown timers */
    if (ON(hud3d_cooldowns))
        drawn |= timer_cards_frame(&s_hud_frame, follow, offset, size, smoothing, s_aspect);
    if (drawn == 0)
        ui_opacity(&s_hud_frame.w, 0.0f);
    hud3d_panel_tick(&g_hud3d_plane, dt);
}
