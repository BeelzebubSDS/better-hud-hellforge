/* Beelzebub's Better Hud: the floating (3D) HUD beside the diver: weapon arc, health arc with stamina
 * ring, backpack ring, rounds / mags / grenades / stims, the function, fire-mode and zeroing cells, and
 * the stratagem list and cooldown timers. */
#ifndef BH_HUD3D_H
#define BH_HUD3D_H

#include "bhud.h"
#include "frame.h"
#include "game.h"
#include "parts.h"
#include "reticle.h"
#include "settings.h"
#include "ui.h"

/* a game "option cell" (the icon cell of the options menu) reused for the function / fire mode /
   zeroing icons; 0x128 bytes */
typedef struct OptionCell {
    ui_widget w;
    int32_t frame;        /* g_hud3d_frame when created: not filled that frame */
    int32_t shown;
    int32_t fuse;         /* filled as a fuse cell */
    int32_t kind;
    int32_t value;
    int32_t fuse_value;
    uint64_t picture;
    float opacity;        /* inherited opacity when last shaded, -1 none */
    int32_t pad;
} OptionCell;
_Static_assert(sizeof(OptionCell) == 0x128, "OptionCell is 0x128 bytes");

/* ---- hud3d.c -------------------------------------------------------------------------------------- */
bool hud3d_any_enabled(void);   /* one of the floating HUD's parts is switched on */
void hud3d_hide(void);          /* destroys the floating HUD */
void hud3d_frame(const BhSelfPanel* snap, int wheel_open, int wheel_only);

/* the 3D HUD plane and its frame for the stratagem list (stratagems.c places the list in it) */
extern int32_t g_hud3d_frame;              /* frames the 3D HUD ran (option and stratagem cards skip their first) */
extern hud3d_panel g_hud3d_plane;
extern plane_frame g_hud3d_list_frame;

/* option cells (also used by the classic HUD) */
OptionCell* option_cell_create(OptionCell* cell, ui_widget* parent);
void option_cell_show(OptionCell* cell, int show, int kind, int value, uint64_t picture);
void option_cell_destroy(OptionCell* cell);

void widget_colour_or_normal(ui_widget* w, const float* rgb); /* (unused) */

#endif
