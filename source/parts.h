/* Beelzebub's Better Hud: the floating 3D HUD plane, the stratagem list beside you (with the mouse-wheel pick),
 * the stratagem timer cards and the squadmates' ping colours.
 * panel3d.c: the plane and its frames; stratagems.c: stratagem list, wheel pick, timer cards, cards;
 * pings.c: the comms ring (recent pings and calls) and ping tints. */
#ifndef BHUD_PARTS_H
#define BHUD_PARTS_H

#include "bhud.h"
#include "game.h"
#include "settings.h"
#include "ui.h"

/* ---- the 3D HUD plane (panel3d.c) ---------------------------------------------------------------------- */

/* where a frame sits on the plane (also the plane's own placement: mode, distance, tilt) */
typedef struct hud3d_place {
    int32_t mode;          /* 0: follows the unit's node (the plane: tilts with the diver); else fixed on screen */
    float x, y;            /* offset in frame heights */
    float distance;        /* the plane: how many screen heights one plane height covers */
    float tilt;            /* the plane: tilt per radian the diver faces away */
    float tilt_max_deg;    /* the plane: most tilt */
    float smooth;          /* seconds the follow smoothing and the slide take (0: none) */
    float lag_max;         /* most a smoothed follow may lag behind */
    float drop;            /* clamp_low: lowest spot, in frame heights below centre */
    int32_t clamp_low;
} hud3d_place;             /* 0x28 */

typedef struct plane_frame {
    ui_widget w;           /* +0x000 posed frame */
    float width, height;   /* +0x100 */
    float m[16];           /* +0x108 its pose on the plane */
    int32_t shown;         /* +0x148 */
    int32_t smooth_on;     /* +0x14c */
    int32_t placed;        /* +0x150 */
    int32_t sliding;       /* +0x154 */
    int32_t last_mode;     /* +0x158 */
    float smooth_pos[3];   /* +0x15c follow position, smoothed (diver frame) */
    float last_pos[2];     /* +0x168 last spot on the plane */
    float slide[2];        /* +0x170 offset left to slide */
    float last_x, last_y;  /* +0x178 placement last used */
} plane_frame;             /* 0x180 */

typedef struct hud3d_panel {
    ui_widget root;        /* +0x000 root widget in the world-UI context */
    float width, height;   /* +0x100 */
    plane_frame* frames[16]; /* +0x108 */
    int32_t frame_count;   /* +0x188 */
    int32_t pad_18c;
    uintptr_t ctx;         /* +0x190 the world-UI GUI context */
    uintptr_t gui;         /* +0x198 its gui */
    uintptr_t scene;       /* +0x1a0 HUD scene manager */
    int32_t live;          /* +0x1a8 placed this frame */
    float fov;             /* +0x1ac last fov pushed to the UI camera */
    uintptr_t camera;      /* +0x1b0 UI camera the fov went to */
    uintptr_t posed_camera; /* +0x1b8 UI camera whose pose `view` holds */
    float view[12];        /* +0x1c0 UI camera pose: 3 unit axes + position */
    float cam[12];         /* +0x1f0 game camera pose */
    float unit[12];        /* +0x220 the diver's pose */
    float k;               /* +0x250 plane units per plane pixel */
    float px;              /* +0x254 plane units per screen pixel */
    float tan_half;        /* +0x258 tan(fov/2) */
    float tan_half_x;      /* +0x25c the same across */
    float tilt;            /* +0x260 */
    float tilt_max;        /* +0x264 radians */
} hud3d_panel;             /* 0x268 */

void hud3d_panel_init(hud3d_panel* p, float width, float height);
void hud3d_panel_add_frame(hud3d_panel* p, plane_frame* f, float width, float height);
void hud3d_panel_hide(hud3d_panel* p);
int hud3d_panel_connect(hud3d_panel* p, int on);
int hud3d_panel_update(hud3d_panel* p, const hud3d_place* cfg, uint32_t unit);
int hud3d_frame_place(hud3d_panel* p, plane_frame* f, const hud3d_place* c, uint32_t unit, int node, float dt);
void hud3d_panel_tick(hud3d_panel* p, float dt);
void hud3d_panel_release(hud3d_panel* p);

/* ---- stratagem cards, list, wheel pick, timer cards (stratagems.c) ------------------------------------- */

/* one of the game's stratagem cards, made by us */
typedef struct strat_card {
    ui_widget w;           /* +0x000 */
    int32_t made_frame;    /* +0x100 frame it was made in (not ticked that frame) */
    int32_t live;          /* +0x104 ticked and shown */
    int32_t row;           /* +0x108 stratagem row it shows */
    float width, height;   /* +0x10c its own size */
    int32_t size_ok;       /* +0x114 */
    float scale;           /* +0x118 last scale set (-1: none) */
    float pos[2];          /* +0x11c timer cards: slide position */
    int32_t slid;          /* +0x124 timer cards: pos valid */
    int32_t visible;       /* +0x128 timer cards: fading in or shown */
    int32_t pad_12c;
} strat_card;              /* 0x130 */

strat_card* strat_card_make(strat_card* c, ui_widget* parent, int layer, int style);
void strat_card_tick(strat_card* c, float dt, int on, int row, uintptr_t record, int state);
void strat_card_destroy(strat_card* c);
uintptr_t stratagem_rows_record(void);  /* the local player's stratagem rows (cached per frame), or 0 */
uintptr_t stratagem_row_record(uint32_t row); /* the rows record when it has that row (unused) */
int stratlist_is_open(void);
int stratlist_frame(int fixed, float dt);
void stratlist_begin_frame(const BhSelfPanel* self);
void stratlist_release(void);
void stratlist_release_on_unload(void);
void timer_cards_hide(void);
int timer_cards_frame(plane_frame* frame, int have_gauge, const float* gauge_pos, const float* gauge_size,
                      float slide_k, float slide_min);

/* ---- comms ring and ping tints (pings.c) --------------------------------------------------------------- */

int comms_ring(uintptr_t* comms, uint32_t* first, uint32_t* last);
void comms_scan(int on);
uint64_t comms_latest_from(int owner);
int comms_calls_from(int owner, uint64_t* out, int max);
void ping_tint(uintptr_t comms, uintptr_t entry, int shown, const float* rgb);
void pings_reset(void);
void pings_frame(int on);

#endif
