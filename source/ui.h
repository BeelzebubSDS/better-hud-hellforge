/* Beelzebub's Better Hud: the widget layer every part draws with (ui.c).
 *
 * A ui_widget is our handle on one of the game's GUI widgets: the game object lives in a 16-aligned block on
 * our own heap (re-used, zeroed, on the next make) and the handle caches what was last pushed to it, so the
 * setters below only call into the game when a value really changes. Every setter is a no-op on a handle that
 * is not live. Widgets must be made inside the GUI context they belong to: see ui_in_context().
 */
#ifndef BHUD_UI_H
#define BHUD_UI_H

#include "bhud.h"

typedef struct ui_widget {
    uintptr_t obj;            /* +0x00 the game widget (16-aligned inside our heap block) */
    uint32_t cap;             /* +0x08 bytes the block holds */
    uint8_t live;             /* +0x0c made and not destroyed by the game */
    uint8_t shown;            /* +0x0d last shown state pushed (2: not yet known) */
    uint8_t pad_0e[2];
    float opacity;            /* +0x10 last opacity (-1: not yet set) */
    float color[3];           /* +0x14 last colour (-1: not yet set) */
    uint64_t size;            /* +0x20 two floats each, valid when the bit in `set` is on */
    uint64_t scale;           /* +0x28 */
    uint64_t anchor;          /* +0x30 */
    uint64_t pivot;           /* +0x38 */
    uint64_t position;        /* +0x40 */
    uint8_t set;              /* +0x48 UI_SET_* */
    uint8_t pad_49[3];
    float rotation;           /* +0x4c */
    int16_t layer;            /* +0x50 */
    uint8_t rotation_set;     /* +0x52 */
    uint8_t layer_set;        /* +0x53 */
    char text[64];            /* +0x54 last text (or number) shown */
    uint8_t pad_94[4];
    uint64_t picture;         /* +0x98 last picture resource */
    uint64_t material;        /* +0xa0 last material (picture: its second resource) */
    float text_size;          /* +0xa8 text: size re-applied with each new string (0: keep the font's) */
    int32_t param_key[4];     /* +0xac material parameters last pushed */
    uint8_t param_value[4][16]; /* +0xbc */
    uint8_t param_count;      /* +0xfc */
    uint8_t pad_fd[3];
} ui_widget;                  /* 0x100 */

enum { UI_SET_SIZE = 1, UI_SET_SCALE = 2, UI_SET_ANCHOR = 4, UI_SET_PIVOT = 8, UI_SET_POSITION = 16 };

typedef void (*ui_build_fn)(void* arg);

/* Runs fn(arg) with the GUI context pushed: ctx, or (ctx 0) the one the game widget obj belongs to.
 * 1: done and popped. Logs and returns 0 when the push did not take or the context moved meanwhile. */
int ui_in_context(uintptr_t obj, uintptr_t ctx, ui_build_fn fn, void* arg);

/* ---- make: 1 when the handle is live (it starts shown-state unknown, or hidden for text/pictures) ---- */
int ui_make_container(ui_widget* w);
int ui_make_root(ui_widget* w, int slot);
int ui_make_text(ui_widget* w, int font, int flat, int style, float size, int curved);
int ui_make_picture(ui_widget* w);
int ui_make_posed_frame(ui_widget* w);
int ui_make_raw(ui_widget* w, uint32_t size);   /* a block of `size` bytes: the caller builds the widget */
int ui_make_label(ui_widget* w, int font, int flat, int style, uint32_t template_id);

int ui_alive(ui_widget* w);                    /* 0 (and marks the handle dead) once the game freed it */
void ui_destroy(ui_widget* w);
void ui_attach(ui_widget* parent, ui_widget* child);
void ui_detach(ui_widget* w);

/* ---- cached setters ---- */
void ui_show(ui_widget* w, int shown);
void ui_size(ui_widget* w, float x, float y);
void ui_scale(ui_widget* w, float x, float y);
void ui_anchor(ui_widget* w, float x, float y);
void ui_pivot(ui_widget* w, float x, float y);
void ui_pos(ui_widget* w, float x, float y);
void ui_rotation(ui_widget* w, float radians);
void ui_layer(ui_widget* w, int16_t layer);
void ui_opacity(ui_widget* w, float opacity);
void ui_fade(ui_widget* w, int in, float alpha, float seconds); /* fades to alpha (in) or out */
void ui_color(ui_widget* w, float r, float g, float b);
void ui_text(ui_widget* w, const char* s);     /* NULL hides */
void ui_picture(ui_widget* w, uint64_t picture, uint64_t material); /* picture 0 hides */
void ui_param_scalar(ui_widget* w, int key, float v);
void ui_param_pair(ui_widget* w, int key, float x, float y);
void ui_param_vec4(ui_widget* w, int key, float a, float b, float c, float d);
void ui_uv(ui_widget* w, float u0, float v0, float u1, float v1);
void ui_material(ui_widget* w, uint64_t material);
void ui_number(ui_widget* w, uint32_t arg, uint32_t n);  /* a label's number argument */
void ui_shadow_follow_opacity(ui_widget* w);    /* shadow alpha = the widget's inherited opacity */
void ui_root_tick(ui_widget* root, float dt);

/* ---- layouts: a layout handle is a pointer variable that ui_layout_make fills (calloc, kept) ---- */
int ui_layout_make(void** layout, ui_widget* w, int kind, float gap, int dir, float padding);
void ui_layout_add(void** layout, void** item);
void ui_layout_place(void** layout);

#endif
