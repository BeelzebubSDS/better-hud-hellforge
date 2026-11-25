/* Beelzebub's Better Hud: the widget layer.
 * See ui.h for the handle; every part builds its widgets through these. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#include "ui.h"

static uint64_t pack2(float x, float y)
{
    uint32_t a, b;
    memcpy(&a, &x, 4);
    memcpy(&b, &y, 4);
    return (uint64_t)a | ((uint64_t)b << 32);
}

/* ---- GUI context ------------------------------------------------------------------------------------ */

int ui_in_context(uintptr_t obj, uintptr_t ctx, ui_build_fn fn, void* arg)
{
    uintptr_t contexts = rd_ptr((const void*)game_rva((uintptr_t)FI(gui_contexts)));
    if (contexts == 0) return 0;
    if (obj != 0 && ctx == 0) ctx = rd_ptr((const void*)(obj + (uintptr_t)FI(widget_gui_context)));
    if (ctx < contexts) return 0;
    uint64_t delta = ctx - contexts, stride = (uint64_t)F(gui_context_stride);
    uint64_t slot = delta / stride;
    uint8_t live;
    if (delta % stride != 0 || slot >= (uint64_t)FI(gui_context_slots)) return 0;
    if (!rd_u8((const void*)ctx, &live) || live != 1) return 0;

    const void* top_at = (const void*)(contexts + (uintptr_t)FI(gui_context_top));
    int32_t top, now = 0; /* now: 0 when its read fails */
    if (!rd_i32(top_at, &top) || top < -1 ||
        (int64_t)top >= ~FI(gui_context_stack) + FI(gui_context_top)) /* room for one more */
        return 0;
    GFN(ui_context_push)(contexts, (uint8_t)slot);
    if (rd_i32(top_at, &now) && now == top + 1) {
        uint8_t pushed;
        if (rd_u8((const void*)(contexts + (uintptr_t)FI(gui_context_stack) + (intptr_t)top + 1), &pushed) &&
            pushed == (uint8_t)slot) {
            fn(arg);
            if (rd_ptr((const void*)game_rva((uintptr_t)FI(gui_contexts))) == contexts &&
                rd_i32(top_at, &now) && now == top + 1) {
                GFN(ui_context_pop)();
                return 1;
            }
            bh_log("ui: the GUI context changed while widgets were made");
            return 0;
        }
    }
    bh_log("ui: the GUI context push did not take (top %d -> %d)", top, now);
    if (now == top + 1) GFN(ui_context_pop)();
    return 0;
}

/* ---- make --------------------------------------------------------------------------------------------- */

/* the handle's block: re-used (zeroed) when big enough, else a new 16-aligned heap block (the old one is
 * left) */
static int ui_block(ui_widget* w, uint32_t size)
{
    if (w->obj == 0 || w->cap < size) {
        void* p = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, (SIZE_T)size + 0x10);
        if (p == NULL) return 0;
        w->obj = ((uintptr_t)p + 0xf) & ~(uintptr_t)0xf;
        w->cap = size;
    } else {
        memset((void*)w->obj, 0, w->cap);
    }
    return w->obj != 0;
}

/* forget every cached value: live, shown unknown */
static void ui_reset(ui_widget* w, float text_size)
{
    w->live = 1;
    w->shown = 2;
    w->opacity = -1.0f;
    w->color[0] = w->color[1] = w->color[2] = -1.0f;
    w->rotation_set = 0;
    w->layer_set = 0;
    w->text[0] = 0;
    w->param_count = 0;
    w->size = w->scale = w->anchor = w->pivot = 0;
    memset((uint8_t*)w + 0x39, 0, 16); /* +0x39..+0x48: pivot tail, position, set bits */
    w->picture = 0;
    w->material = 0;
    w->text_size = text_size;
}

static void ui_start_hidden(ui_widget* w)
{
    GFN(widget_shown_set)(w->obj, 0);
    w->shown = 0;
}

int ui_make_container(ui_widget* w)
{
    if (!ui_block(w, (uint32_t)((int)FI(widget_last) + 8))) return 0;
    GFN(widget_init)(w->obj, (int32_t)FI(container_kind));
    ui_reset(w, 0.0f);
    return 1;
}

int ui_make_root(ui_widget* w, int slot)
{
    if (!ui_block(w, (uint32_t)((FI(root_last) + 8) / 8 * 8))) return 0;
    GFN(root_build)(w->obj, (uint8_t)slot, (uint8_t)FI(root_flag), (uint8_t)FI(root_flag));
    ui_reset(w, 0.0f);
    return 1;
}

int ui_make_text(ui_widget* w, int font, int flat, int style, float size, int curved)
{
    if (!ui_block(w, (uint32_t)((FI(string_text_last) + 0x10) / 16 * 16))) return 0;
    GFN(string_text_make)(w->obj);
    GFN(text_font_set)(w->obj, font, flat, style, 1.0f, curved != 0);
    ui_reset(w, size);
    ui_start_hidden(w);
    return 1;
}

int ui_make_picture(ui_widget* w)
{
    if (!ui_block(w, (uint32_t)((FI(picture_last) + 0x17) / 16 * 16))) return 0;
    GFN(picture_init)(w->obj);
    ui_reset(w, 0.0f);
    ui_start_hidden(w);
    return 1;
}

int ui_make_posed_frame(ui_widget* w)
{
    if (!ui_block(w, (uint32_t)FI(posed_frame_size))) return 0;
    GFN(posed_frame_init)(w->obj);
    ui_reset(w, 0.0f);
    return 1;
}

int ui_make_raw(ui_widget* w, uint32_t size)
{
    if (!ui_block(w, size)) return 0;
    ui_reset(w, 0.0f);
    return 1;
}

int ui_make_label(ui_widget* w, int font, int flat, int style, uint32_t template_id)
{
    if (!ui_block(w, (uint32_t)((FI(label_text_last) + 0x10) / 16 * 16))) return 0;
    GFN(label_text_make)(w->obj);
    GFN(label_template_set)(w->obj, template_id);
    GFN(text_font_set)(w->obj, font, flat, style, 1.0f, 0);
    ui_reset(w, 0.0f);
    ui_start_hidden(w);
    return 1;
}

/* ---- lifetime ----------------------------------------------------------------------------------------- */

int ui_alive(ui_widget* w)
{
    uint32_t head;
    if (w->obj == 0 || !w->live) return 0;
    if (!rd_u32((const void*)w->obj, &head)) return 0;
    if (head == 0) { /* the game tore it down */
        w->live = 0;
        return 0;
    }
    return 1;
}

void ui_destroy(ui_widget* w)
{
    uint32_t head;
    if (w->obj != 0 && w->live && rd_u32((const void*)w->obj, &head) && head != 0)
        GFN(widget_destroy)(w->obj);
    w->live = 0;
}

void ui_attach(ui_widget* parent, ui_widget* child)
{
    if (!parent->live || !child->live) return;
    GFN(widget_attach)(parent->obj, child->obj);
}

void ui_detach(ui_widget* w)
{
    if (!w->live) return;
    GFN(widget_detach)(w->obj);
}

/* ---- setters ------------------------------------------------------------------------------------------ */

void ui_show(ui_widget* w, int shown)
{
    if (!w->live) return;
    uint8_t s = shown != 0;
    if (w->shown != s) {
        GFN(widget_shown_set)(w->obj, s);
        w->shown = s;
    }
}

#define UI_PAIR_SETTER(fname, field, bit, gfn)                                                              \
    void fname(ui_widget* w, float x, float y)                                                              \
    {                                                                                                       \
        if (!w->live) return;                                                                               \
        uint64_t v = pack2(x, y);                                                                           \
        if ((w->set & (bit)) && w->field == v) return;                                                      \
        w->field = v;                                                                                       \
        w->set |= (bit);                                                                                    \
        GFN(gfn)(w->obj, v);                                                                                \
    }
UI_PAIR_SETTER(ui_size, size, UI_SET_SIZE, widget_size_set)
UI_PAIR_SETTER(ui_scale, scale, UI_SET_SCALE, widget_scale_set)
UI_PAIR_SETTER(ui_anchor, anchor, UI_SET_ANCHOR, widget_anchor_set)
UI_PAIR_SETTER(ui_pivot, pivot, UI_SET_PIVOT, widget_pivot_set)
UI_PAIR_SETTER(ui_pos, position, UI_SET_POSITION, widget_position_set)
#undef UI_PAIR_SETTER

void ui_rotation(ui_widget* w, float radians)
{
    if (!w->live) return;
    if (w->rotation_set && w->rotation == radians) return;
    GFN(widget_rotation_set)(w->obj, radians);
    w->rotation = radians;
    w->rotation_set = 1;
}

void ui_layer(ui_widget* w, int16_t layer)
{
    if (!w->live || (w->layer_set && w->layer == layer)) return;
    GFN(widget_layer_set)(w->obj, layer);
    w->layer = layer;
    w->layer_set = 1;
}

void ui_opacity(ui_widget* w, float opacity)
{
    if (!w->live || w->opacity == opacity) return;
    GFN(widget_opacity_set)(w->obj, opacity);
    w->opacity = opacity;
}

void ui_fade(ui_widget* w, int in, float alpha, float seconds)
{
    if (!w->live) return;
    float target = in ? alpha : 0.0f;
    if (w->opacity == target) return;
    GFN(widget_fade)(w->obj, in == 0, seconds, alpha, 0.0f);
    w->opacity = target;
}

void ui_color(ui_widget* w, float r, float g, float b)
{
    if (!w->live) return;
    if (w->color[0] == r && w->color[1] == g && w->color[2] == b) return;
    float rgba[4] = {r, g, b, 1.0f};
    GFN(widget_color_set)(w->obj, rgba);
    w->color[0] = r;
    w->color[1] = g;
    w->color[2] = b;
}

void ui_text(ui_widget* w, const char* s)
{
    if (!w->live) return;
    if (s == NULL) {
        if (w->shown) {
            GFN(widget_shown_set)(w->obj, 0);
            w->shown = 0;
        }
        w->text[0] = 0;
        return;
    }
    if (strncmp(w->text, s, 0x3f) != 0 || w->text[0] == 0) {
        GFN(text_string_set)(w->obj, s);
        if (0.0f < w->text_size) GFN(text_size_set)(w->obj, w->text_size);
        GFN(measure_widget)(w->obj);
        snprintf(w->text, sizeof w->text, "%s", s);
        if (!w->live) return;
    }
    if (w->shown != 1) {
        GFN(widget_shown_set)(w->obj, 1);
        w->shown = 1;
    }
}

void ui_picture(ui_widget* w, uint64_t picture, uint64_t material)
{
    if (!w->live) return;
    if (picture == 0) {
        if (w->shown) {
            GFN(widget_shown_set)(w->obj, 0);
            w->shown = 0;
        }
        w->picture = 0;
        return;
    }
    if (w->picture != picture || w->material != material) {
        GFN(picture_set)(w->obj, material, picture, 0);
        w->picture = picture;
        w->material = material;
        w->param_count = 0; /* a new material forgets its parameters */
        if (!w->live) return;
    }
    if (w->shown != 1) {
        GFN(widget_shown_set)(w->obj, 1);
        w->shown = 1;
    }
}

/* remembers a material parameter (up to 4); 1 when it changed (or could not be remembered) */
static int ui_param_changed(ui_widget* w, int key, const uint8_t value[16])
{
    unsigned n = w->param_count, i;
    for (i = 0; i < n; i++) {
        if (w->param_key[i] == key) {
            if (memcmp(w->param_value[i], value, 16) == 0) return 0;
            memcpy(w->param_value[i], value, 16);
            return 1;
        }
    }
    if (n <= 3) {
        w->param_key[n] = key;
        memcpy(w->param_value[n], value, 16);
        w->param_count++;
    }
    return 1;
}

void ui_param_scalar(ui_widget* w, int key, float v)
{
    uint8_t value[16] = {0};
    memcpy(value, &v, 4);
    if (!ui_param_changed(w, key, value)) return;
    if (w->live && GFN(widget_material_get)(w->obj) != 0) GFN(material_scalar_set)(w->obj, (uint32_t)key, v);
}

void ui_param_pair(ui_widget* w, int key, float x, float y)
{
    float v[4] = {x, y, 0.0f, 0.0f};
    if (!ui_param_changed(w, key, (const uint8_t*)v)) return;
    if (w->live && GFN(widget_material_get)(w->obj) != 0) GFN(material_pair_set)(w->obj, (uint32_t)key, v);
}

void ui_param_vec4(ui_widget* w, int key, float a, float b, float c, float d)
{
    float v[4] = {a, b, c, d};
    if (!ui_param_changed(w, key, (const uint8_t*)v)) return;
    if (w->live && GFN(widget_material_get)(w->obj) != 0) GFN(material_var_set)(w->obj, (uint32_t)key, v);
}

void ui_uv(ui_widget* w, float u0, float v0, float u1, float v1)
{
    if (!w->live) return;
    GFN(widget_uv_set)(w->obj, pack2(u0, v0), pack2(u1, v1));
}

void ui_material(ui_widget* w, uint64_t material)
{
    if (!w->live || w->material == material) return;
    GFN(widget_material_set)(w->obj, material, 0);
    w->material = material;
    w->param_count = 0;
}

void ui_number(ui_widget* w, uint32_t arg, uint32_t n)
{
    char s[16];
    if (!w->live) return;
    snprintf(s, sizeof s, "#%d", n);
    if (strcmp(w->text, s) == 0) return;
    GFN(number_arg_set)(w->obj, arg, (int32_t)n, 0);
    GFN(measure_widget)(w->obj);
    snprintf(w->text, sizeof w->text, "%s", s);
}

void ui_shadow_follow_opacity(ui_widget* w)
{
    float a;
    if (!w->live || w->shown != 1) return;
    if (rd_f32((const void*)(w->obj + (uintptr_t)FI(widget_inherited_opacity)), &a))
        ui_param_scalar(w, (int)FI(shadow_alpha_mul_key), a);
}

void ui_root_tick(ui_widget* root, float dt)
{
    uint32_t head;
    uint8_t flags;
    if (root->obj == 0 || !root->live || !rd_u32((const void*)root->obj, &head)) return;
    if (head == 0) {
        root->live = 0;
        return;
    }
    GFN(root_tick)(root->obj, dt);
    if (rd_u8((const void*)root->obj, &flags) && ((uint32_t)FI(root_dirty_mask) & flags) != 0)
        GFN(root_push)(root->obj);
}

/* ---- layouts ------------------------------------------------------------------------------------------ */

int ui_layout_make(void** layout, ui_widget* w, int kind, float gap, int dir, float padding)
{
    if (!w->live) return 0;
    int64_t last = FI(layout_last);
    uint8_t* l = (uint8_t*)*layout;
    if (l == NULL) {
        l = (uint8_t*)calloc(1, (size_t)((int)last + 0x18));
        *layout = l;
        if (l == NULL) return 0;
    }
    memset(l, 0, (uint32_t)(last + 8));
    int64_t centre = FI(layout_centre), flags_on = FI(layout_flags_on);
    *(uintptr_t*)(l + FI(layout_widget)) = w->obj;
    *(int32_t*)(l + FI(layout_kind)) = kind;
    *(int32_t*)(l + FI(layout_align)) = (int32_t)centre;
    l[FI(layout_dirty)] = (uint8_t)FI(layout_dirty_on);
    *(int16_t*)(l + FI(layout_flags)) = (int16_t)flags_on;
    if (0.0f <= gap) {
        int64_t at;
        if ((int64_t)dir == FI(layout_right)) at = FI(layout_gap_right);
        else if ((int64_t)dir == FI(layout_down)) at = FI(layout_gap_down);
        else at = FI(layout_gap);
        *(float*)(l + at) = gap;
    }
    if (0.0f <= padding) {
        float* p = (float*)(l + FI(layout_padding));
        p[0] = p[1] = p[2] = p[3] = padding;
    }
    rd_mem((const void*)(w->obj + (uintptr_t)FI(widget_local_size)), l + FI(layout_size), 8);
    return 1;
}

void ui_layout_add(void** layout, void** item)
{
    if (*layout == NULL || *item == NULL) return;
    GFN(layout_add)((uintptr_t)*layout, (uintptr_t)*item);
}

void ui_layout_place(void** layout)
{
    if (*layout == NULL) return;
    GFN(layout_place)((uintptr_t)*layout);
}
