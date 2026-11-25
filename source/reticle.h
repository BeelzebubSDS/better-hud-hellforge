/* Beelzebub's Better Hud: the crosshair, weapon panel, squad panel and ground marker parts.
 *
 *   gauge.c   crosshair ring gauges (track + fill arcs by the crosshair) and the "hold" change timer
 *   reticle.c the early per-frame pass: weapon panel additions (rounds left, settings / fire mode /
 *             zeroing icons), the game's own crosshair for the AMR and pack weapons, the kill pop
 *   squad.c   the squad panel additions (death / ping / booster picture, called stratagems, stims,
 *             ammo and backpack cells)
 *   ground.c  ground markers drawn with the game's own decal unit
 */
#ifndef BHUD_RETICLE_H
#define BHUD_RETICLE_H

#include "bhud.h"
#include "game.h"
#include "settings.h"
#include "ui.h"

/* resource ids of g_fact_u64 this module uses */
#define RES_MASK_PING (g_fact_u64[0x0f])
#define RES_TYPE_TEXTURE (g_fact_u64[0x10])
#define RES_CELL_MAT (g_fact_u64[0x13])
#define RES_PIC_MAT (g_fact_u64[0x14])
#define RES_PIC_MAT1 (g_fact_u64[0x15])
#define RES_DEAD (g_fact_u64[0x16])
#define RES_BLUR_MAT (g_fact_u64[0x17])
#define RES_BLUR_TEX (g_fact_u64[0x18])
#define RES_TYPE_UNIT (g_fact_u64[0x21])

/* ==== gauge.c ============================================================================================= */

/* A ring gauge by the crosshair: track and fill arcs inside a container that slides with the aim. */
typedef struct Gauge
{
    ui_widget root;   /* 0x000 container */
    ui_widget inner;  /* 0x100 container holding the arcs */
    ui_widget track;  /* 0x200 */
    ui_widget fill;   /* 0x300 */
    int style;        /* 0x400: 0 the thin look */
    int dir;          /* 0x404: +1 / -1 */
    ui_widget* parent; /* 0x408 */
    float sweep;      /* 0x410: degrees */
    float start;      /* 0x414: degrees */
    float frac;       /* 0x418: sweep / 360 */
    int reversed;     /* 0x41c */
    int dx, dy;       /* 0x420: side */
    float pos[2];     /* 0x428: smoothed root offset */
    float pos2[2];    /* 0x430: smoothed inner offset */
    int has_pos;      /* 0x438 */
    int has_pos2;     /* 0x43c */
    int filled;       /* 0x440 */
    int shown;        /* 0x444 */
} Gauge;
_Static_assert(sizeof(Gauge) == 0x448, "Gauge is 0x448 bytes");

/* Holds "changed" for a while after any watched value changes. */
typedef struct Hold
{
    float since;      /* last update time */
    float until;
    int valid;
    int count;        /* values watched (<= 12) */
    double vals[12];
    uint16_t known;   /* bit i: vals[i] holds a value */
    uint8_t pad[6];
} Hold;
_Static_assert(sizeof(Hold) == 0x78, "Hold is 0x78 bytes");

void gauge_init(Gauge* g, int style, int dir);
void gauge_build(Gauge* g);
int gauge_bind(Gauge* g, ui_widget* parent);
void gauge_unbind(Gauge* g);
void gauge_set_arc(Gauge* g, unsigned side, float sweep);
void gauge_fill_part(Gauge* g, ui_widget* p, float v, const float* rgb);
void gauge_fill(Gauge* g, float v, const float* rgb);
void part_follow(ui_widget* p, float pos[2], int* has, float x, float y, float k, float snap);
void gauge_place(Gauge* g, int on, const float* aim, const float* width, float extra, float k, float snap);
unsigned gauge_fade(Gauge* g, int mode, int n, float time, float delay);
void gauge_reset(Gauge* g);
void hold_init(Hold* h, int count);
void hold_clear(Hold* h);
int hold_update(Hold* h, float now, const double* vals, const uint8_t* present, int force, float hold);

/* ==== reticle.c =========================================================================================== */

/* Once per frame (before the markers); weapon: the own weapon readout (+8 rounds left, +0xc heat 0..1). */
void early_frame(const BhSelfPanel* panel);
bool early_wanted(void);  /* any of this pass's options on */
void early_reset(void);   /* drop every widget this pass made */
void early_stop(void);    /* early_reset + put the game's crosshairs back */
void reticle_restore(void);
bool resource_loaded(uint64_t type, uint64_t name); /* the game has (type, name) loaded (unused) */

/* ==== squad.c ============================================================================================= */

void squad_frame(float dt);
void squad_clear(void);

/* ==== ground.c ============================================================================================ */

void ground_begin(uintptr_t world);
void ground_place(int id, const float pos[3], float width, float length, float yaw, uint64_t texture);
void ground_fade(float now);
void ground_clear(void);

#endif
