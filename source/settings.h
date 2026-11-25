/* Beelzebub's Better Hud: the settings (settings.c).
 *
 * 37 options, each a double: a slider's value, or a choice's 0-based index (0 is "Off" for the on/off ones). They are
 * read from beelzebubs-better-hud.ini (re-read when the file changes) and offered in the Vanilla Plus Megapack's Mod
 * Options Menu; a change in the menu is written back to the .ini. Every part reads g_set. */
#ifndef BHUD_SETTINGS_H
#define BHUD_SETTINGS_H

#include <stdint.h>

#define BH_OPTION_COUNT 37
#define BH_GROUP_COUNT 3

/* One option of the table (0x48 bytes each). */
typedef struct BhOption
{
    const char* key;              /* the .ini key; the menu id is "better_hud.<key>" */
    const char* label;
    const char* description;
    uint32_t group;               /* 0 3D HUD, 1 Classic HUD, 2 Markers */
    int32_t count;                /* a choice's number of choices; 0 for a slider */
    const char* const* choices;
    double def;                   /* the default (a choice's 0-based index) */
    double min, max, step;        /* a slider's range and step */
} BhOption;

extern const BhOption g_options[BH_OPTION_COUNT];
extern const char* const g_option_groups[BH_GROUP_COUNT];

/* the settings, in the table's order */
typedef union BhSettings
{
    double v[BH_OPTION_COUNT];
    struct
    {
        /* 3D HUD */
        double hud3d_scale;
        double hud3d_place;            /* 0 follows the diver, 1 around the crosshair, 2 beside it */
        double hud3d_idle;             /* 0 hide, 1 fade, 2 stay */
        double hud3d_idle_delay;
        double hud3d_opacity;
        double hud3d_layout;           /* gauge sides 0..3 */
        double hud3d_weapon_gauge;
        double hud3d_health_gauge;
        double hud3d_stamina_gauge;
        double hud3d_pack_gauge;
        double hud3d_rounds;
        double hud3d_mags;
        double hud3d_grenades;
        double hud3d_stims;
        double hud3d_functions;
        double hud3d_firemode;
        double hud3d_zeroing;
        double hud3d_call_list;
        double hud3d_wheel;
        double hud3d_wheel_skip_sos;
        double hud3d_wheel_skip_rearm;
        double hud3d_wheel_memory;
        double hud3d_cooldowns;
        /* classic HUD */
        double classic_rounds;
        double classic_functions;
        double classic_firemode;
        double classic_zeroing;
        double classic_reticle;
        double classic_squad;
        double classic_kill_pop;
        /* markers */
        double marker_arc;             /* 0 off, 1 arc and blast, 2 arc only, 3 blast only */
        double marker_impact;          /* 0 off, 1 circle, 2 corners */
        double marker_throw_range;
        double marker_call_zones;      /* 0 off, 1 mine only, 2 everyone's */
        double marker_grave;
        double marker_reinforcements;
        double marker_caller_colours;
    };
} BhSettings;
_Static_assert(sizeof(BhSettings) == BH_OPTION_COUNT * sizeof(double), "BhSettings");

extern BhSettings g_set;
extern char g_settings_path[1024];   /* the .ini (UTF-8) */
extern uint64_t g_settings_mtime;    /* its last write time (FILETIME), ~0 unknown */

/* at start: the defaults, then the .ini at path (written with the defaults when there is none) */
void settings_load(const char* path);
/* every frame: re-reads the .ini when it changed, registers and syncs the Megapack menu */
void settings_frame(void);
/* sets option i (validated); writes the .ini when the value changed. 1 when it changed. */
int settings_set(unsigned i, double value);
/* any marker is on (the markers part needs to run) */
int settings_markers_on(void);
/* a group's name ("?" past the last) */
const char* settings_group_name(unsigned group);

#endif
