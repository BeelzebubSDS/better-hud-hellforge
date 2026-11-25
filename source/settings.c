/* Beelzebub's Better Hud: the settings.
 *
 * The options table below is the whole list: its key (the .ini key, and "better_hud.<key>" in the menu), label,
 * description, menu group, choices or slider range, and default. The .ini (beelzebubs-better-hud.ini in
 * %LOCALAPPDATA%\Beelzebub\BetterHud, see main.c) lists every option with its choices; the Vanilla Plus Megapack's Mod
 * Options Menu (MODS > Better Hud: 3D HUD / Classic HUD / Markers) changes them in game and the change is written
 * back to the .ini. A choice is 0-based here and 1-based in the menu, as the Lua ModOptionsMenu's. */
#include "settings.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "bhud.h"

/* ---- the Vanilla Plus Megapack's Mod Options Menu for C mods ---------------------------------------------------------
 * vanilla_plus_megapack.dll's export vpm_mom_api(1) returns this table (NULL when its menu is off); the layout is the
 * megapack 0.2.0's (vpm_mom.h), checked by its version and sizes (1, >= 56, 112). */
typedef struct VpmMomSpec      /* 112 bytes */
{
    const char* type;          /* "choice" or "slider" */
    const char* label;
    const char* mod;           /* the MODS entry: the group's name */
    const char* mod_id;
    const char* description;
    const char* const* choices;
    int32_t count;
    int32_t has_default;
    double default_value;      /* a choice: 1-based */
    int32_t has_min, has_max;  /* (reserved_40; 1 for a slider) */
    int32_t has_step, pad_4c;  /* (reserved_48; 1 for a slider) */
    double min, max, step;
    int32_t reserved_68, pad_6c;
} VpmMomSpec;
_Static_assert(sizeof(VpmMomSpec) == 112, "VpmMomSpec");

typedef void (*VpmMomChanged)(const char* id, double value, void* user);

typedef struct VpmMomApi
{
    uint32_t version;          /* 1 */
    uint32_t size;             /* 56 */
    uint32_t spec_size;        /* 112 */
    uint32_t reserved;
    int (*register_option)(const char* id, const VpmMomSpec* spec, const char** error);
    int (*get)(const char* id, double* value);
    int (*set)(const char* id, double value, const char** error);
    int (*on_change)(const char* id, VpmMomChanged fn, void* user);
    int (*status)(void);
} VpmMomApi;
_Static_assert(sizeof(VpmMomApi) == 56, "VpmMomApi");

typedef const VpmMomApi* (*VpmMomApiFn)(uint32_t version);

/* ---- the options ---------------------------------------------------------------------------------------------------- */
static const char* const k_hud3d_place[] = {"Follows your diver", "Around the crosshair", "Beside the crosshair"};
static const char* const k_hud3d_idle[] = {"Hide", "Fade", "Stay"};
static const char* const k_hud3d_layout[] = {"Health left, weapon right", "Weapon left, health right", "Weapon above, health below", "Health above, weapon below"};
static const char* const k_hud3d_weapon_gauge[] = {"Off", "On"};
static const char* const k_hud3d_health_gauge[] = {"Off", "On"};
static const char* const k_hud3d_stamina_gauge[] = {"Off", "On"};
static const char* const k_hud3d_pack_gauge[] = {"Off", "On"};
static const char* const k_hud3d_rounds[] = {"Off", "On"};
static const char* const k_hud3d_mags[] = {"Off", "On"};
static const char* const k_hud3d_grenades[] = {"Off", "On"};
static const char* const k_hud3d_stims[] = {"Off", "On"};
static const char* const k_hud3d_functions[] = {"Off", "On"};
static const char* const k_hud3d_firemode[] = {"Off", "On"};
static const char* const k_hud3d_zeroing[] = {"Off", "On"};
static const char* const k_hud3d_call_list[] = {"Off", "On"};
static const char* const k_hud3d_wheel[] = {"Off", "On"};
static const char* const k_hud3d_wheel_skip_sos[] = {"Off", "On"};
static const char* const k_hud3d_wheel_skip_rearm[] = {"Off", "On"};
static const char* const k_hud3d_wheel_memory[] = {"Off", "On"};
static const char* const k_hud3d_cooldowns[] = {"Off", "On"};
static const char* const k_classic_rounds[] = {"Off", "On"};
static const char* const k_classic_functions[] = {"Off", "On"};
static const char* const k_classic_firemode[] = {"Off", "On"};
static const char* const k_classic_zeroing[] = {"Off", "On"};
static const char* const k_classic_reticle[] = {"Off", "On"};
static const char* const k_classic_squad[] = {"Off", "On"};
static const char* const k_classic_kill_pop[] = {"Off", "On"};
static const char* const k_marker_arc[] = {"Off", "Arc and blast", "Arc only", "Blast only"};
static const char* const k_marker_impact[] = {"Off", "Circle", "Corners"};
static const char* const k_marker_throw_range[] = {"Off", "On"};
static const char* const k_marker_call_zones[] = {"Off", "Mine only", "Everyone's"};
static const char* const k_marker_grave[] = {"Off", "On"};
static const char* const k_marker_reinforcements[] = {"Off", "On"};
static const char* const k_marker_caller_colours[] = {"Off", "On"};

const BhOption g_options[BH_OPTION_COUNT] = {
    {"hud3d_scale", "Scale",
     "How big the floating HUD is.",
     0, 0, NULL, 1.0, 0.5, 1.5, 0.1},
    {"hud3d_place", "Placement",
     "Where the floating HUD sits: following your diver, around the crosshair, or beside the crosshair. In first person and in vehicles it always sits by the crosshair.",
     0, 3, k_hud3d_place, 0.0, 0.0, 0.0, 0.0},
    {"hud3d_idle", "When Nothing Happens",
     "What the floating HUD does once the game stops showing weapon details.",
     0, 3, k_hud3d_idle, 1.0, 0.0, 0.0, 0.0},
    {"hud3d_idle_delay", "Idle After (s)",
     "Seconds after your last action before the floating HUD goes idle.",
     0, 0, NULL, 5.0, 0.0, 5.0, 1.0},
    {"hud3d_opacity", "Opacity",
     "How solid the gauges and weapon details look. The stratagem list is always solid.",
     0, 0, NULL, 0.7, 0.6, 1.0, 0.1},
    {"hud3d_layout", "Gauge Sides",
     "Which side the weapon gauge and the health gauge use.",
     0, 4, k_hud3d_layout, 0.0, 0.0, 0.0, 0.0},
    {"hud3d_weapon_gauge", "Weapon Gauge",
     "Magazine, heat, charge and reload progress as an arc.",
     0, 2, k_hud3d_weapon_gauge, 1.0, 0.0, 0.0, 0.0},
    {"hud3d_health_gauge", "Health Gauge",
     "Your health as an arc that shows when it changes.",
     0, 2, k_hud3d_health_gauge, 1.0, 0.0, 0.0, 0.0},
    {"hud3d_stamina_gauge", "Stamina Gauge",
     "A thin stamina arc inside the health arc while it refills.",
     0, 2, k_hud3d_stamina_gauge, 1.0, 0.0, 0.0, 0.0},
    {"hud3d_pack_gauge", "Backpack Gauge",
     "The backpack's charge as a thin arc inside the weapon arc.",
     0, 2, k_hud3d_pack_gauge, 1.0, 0.0, 0.0, 0.0},
    {"hud3d_rounds", "Rounds",
     "Rounds left in the magazine.",
     0, 2, k_hud3d_rounds, 1.0, 0.0, 0.0, 0.0},
    {"hud3d_mags", "Magazines",
     "Spare magazines left.",
     0, 2, k_hud3d_mags, 1.0, 0.0, 0.0, 0.0},
    {"hud3d_grenades", "Grenades",
     "Your grenade icon and count.",
     0, 2, k_hud3d_grenades, 1.0, 0.0, 0.0, 0.0},
    {"hud3d_stims", "Stims",
     "Your stim icon and count.",
     0, 2, k_hud3d_stims, 1.0, 0.0, 0.0, 0.0},
    {"hud3d_functions", "Weapon Settings",
     "Icons for the weapon's current settings (light, sight, fuse...).",
     0, 2, k_hud3d_functions, 1.0, 0.0, 0.0, 0.0},
    {"hud3d_firemode", "Fire Mode",
     "An icon for the current fire mode.",
     0, 2, k_hud3d_firemode, 1.0, 0.0, 0.0, 0.0},
    {"hud3d_zeroing", "Zeroing",
     "An icon for the scope's zeroing distance.",
     0, 2, k_hud3d_zeroing, 1.0, 0.0, 0.0, 0.0},
    {"hud3d_call_list", "Stratagem List",
     "While you enter a code or hold a beacon, the game's stratagem list floats beside you instead of sitting at the screen edge.",
     0, 2, k_hud3d_call_list, 1.0, 0.0, 0.0, 0.0},
    {"hud3d_wheel", "Mouse Wheel Pick",
     "With the stratagem list open, scroll to choose a stratagem and confirm to have your diver enter its code.",
     0, 2, k_hud3d_wheel, 1.0, 0.0, 0.0, 0.0},
    {"hud3d_wheel_skip_sos", "Wheel Skips SOS",
     "The wheel passes over the SOS Beacon. Typing its code still works.",
     0, 2, k_hud3d_wheel_skip_sos, 1.0, 0.0, 0.0, 0.0},
    {"hud3d_wheel_skip_rearm", "Wheel Skips Rearm",
     "The wheel passes over Eagle Rearm. Typing its code still works.",
     0, 2, k_hud3d_wheel_skip_rearm, 1.0, 0.0, 0.0, 0.0},
    {"hud3d_wheel_memory", "Wheel Remembers",
     "The wheel starts from the stratagem you picked last.",
     0, 2, k_hud3d_wheel_memory, 1.0, 0.0, 0.0, 0.0},
    {"hud3d_cooldowns", "Stratagem Timers",
     "Cards for stratagems that are not ready yet, beside the gauges; a card flashes once when its stratagem is ready.",
     0, 2, k_hud3d_cooldowns, 1.0, 0.0, 0.0, 0.0},
    {"classic_rounds", "Rounds",
     "Adds the rounds left to the game's own weapon panel.",
     1, 2, k_classic_rounds, 1.0, 0.0, 0.0, 0.0},
    {"classic_functions", "Weapon Settings",
     "Adds icons for the weapon's current settings to the game's weapon panel.",
     1, 2, k_classic_functions, 1.0, 0.0, 0.0, 0.0},
    {"classic_firemode", "Fire Mode",
     "Adds a fire mode icon to the game's weapon panel.",
     1, 2, k_classic_firemode, 1.0, 0.0, 0.0, 0.0},
    {"classic_zeroing", "Zeroing",
     "Adds a zeroing icon to the game's weapon panel.",
     1, 2, k_classic_zeroing, 1.0, 0.0, 0.0, 0.0},
    {"classic_reticle", "Reticle for AMR and Pack Weapons",
     "Turns on the game's own crosshair for the Anti-Materiel Rifle in third person and for backpack-fed weapons with no sight. Weapons equipped after a change use it.",
     1, 2, k_classic_reticle, 1.0, 0.0, 0.0, 0.0},
    {"classic_squad", "Squad Panel",
     "Deaths, recent pings, boosters, called stratagems and each squadmate's stims, ammo and backpack.",
     1, 2, k_classic_squad, 1.0, 0.0, 0.0, 0.0},
    {"classic_kill_pop", "Kill Pop",
     "The hit marker grows for a moment when your hit kills.",
     1, 2, k_classic_kill_pop, 1.0, 0.0, 0.0, 0.0},
    {"marker_arc", "Throw Arc",
     "The flight path of the grenade or beacon in your hand, and its blast area where it will land.",
     2, 4, k_marker_arc, 1.0, 0.0, 0.0, 0.0},
    {"marker_impact", "Landing Marker",
     "Marks where the shot or throw lands.",
     2, 3, k_marker_impact, 1.0, 0.0, 0.0, 0.0},
    {"marker_throw_range", "Throw Range",
     "Distance to where your grenade or beacon will land, shown at that spot.",
     2, 2, k_marker_throw_range, 1.0, 0.0, 0.0, 0.0},
    {"marker_call_zones", "Strike Zones",
     "The danger area of barrages and strikes: where the beacon in your hand will land, and at beacons already called. Eagle runs are not shown.",
     2, 3, k_marker_call_zones, 2.0, 0.0, 0.0, 0.0},
    {"marker_grave", "Death Marker",
     "Marks where you died until you get back there or 15 seconds after you land.",
     2, 2, k_marker_grave, 1.0, 0.0, 0.0, 0.0},
    {"marker_reinforcements", "Enemy Reinforcements",
     "Marks where enemy reinforcements will arrive, with a timer, and enemies about to call for help once the mod has seen that kind of call.",
     2, 2, k_marker_reinforcements, 1.0, 0.0, 0.0, 0.0},
    {"marker_caller_colours", "Caller Colours",
     "Outlines squadmates' stratagem markers in their squad colour.",
     2, 2, k_marker_caller_colours, 1.0, 0.0, 0.0, 0.0},
};

const char* const g_option_groups[BH_GROUP_COUNT] = {"Better Hud: 3D HUD", "Better Hud: Classic HUD", "Better Hud: Markers"};
/* each group's MODS entry id in the menu */
static const char* const k_groupIds[BH_GROUP_COUNT] = {"beelzebub.better-hud.3d", "beelzebub.better-hud.classic",
                                                       "beelzebub.better-hud.markers"};

#define IS_SLIDER(i) (g_options[i].count == 0)

BhSettings g_set;
char g_settings_path[1024];
uint64_t g_settings_mtime;

/* the menu's on_change callback writes here; settings_frame takes the values over */
static double s_menuPending[BH_OPTION_COUNT];        /* the menu's last value per option */
static volatile long s_menuChanged[BH_OPTION_COUNT];  /* set by the menu's callback */

static unsigned s_frames;                    /* settings_frame calls */
static char s_menuGaveUp;                    /* no menu after 30 s */
static char s_menuRegistered;
static const VpmMomApi* s_menu;
static char s_menuIds[BH_OPTION_COUNT][64];  /* "better_hud.<key>", "" when the menu refused it */
static double s_menuSent[BH_OPTION_COUNT];   /* the value the menu was last given (0-based) */
/* read before looking for the megapack; nothing sets it */
static const VpmMomApi* (*s_menuApiGetter)(void);
static int s_menuLogged;
static int s_writeErrors;

const char* settings_group_name(unsigned group)
{
    if (group < BH_GROUP_COUNT) return g_option_groups[group];
    return "?";
}

/* the .ini's last write time, ~0 when it cannot be read */
static uint64_t FileTime(void)
{
    wchar_t path[1024];
    WIN32_FILE_ATTRIBUTE_DATA a;
    MultiByteToWideChar(CP_UTF8, 0, g_settings_path, -1, path, 1024);
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &a)) return ~(uint64_t)0;
    return (uint64_t)a.ftLastWriteTime.dwHighDateTime << 32 | a.ftLastWriteTime.dwLowDateTime;
}

/* v as option i's value: a choice rounded to its index (in range), a slider within its range on its step. 0 refused. */
static int ValidValue(int i, double v, double* out)
{
    if (!isfinite(v)) return 0;
    const BhOption* o = &g_options[i];
    double r;
    if (!IS_SLIDER(i))
    {
        r = floor(v + 0.5);
        if (r < 0.0) return 0;
        if (fabs(v - r) > 1e-06) return 0;
        if ((double)o->count <= r) return 0;
    }
    else
    {
        if (v < o->min + -1e-09) return 0;
        if (o->max + 1e-09 < v) return 0;
        double steps = floor((v - o->min) / o->step + 0.5);
        char b[112];
        snprintf(b, 0x40, "%.6g", o->step * steps + o->min); /* (6 digits: 0.1 steps read back as 0.1) */
        r = strtod(b, NULL);
    }
    *out = r;
    return 1;
}

/* the .ini, with every option and its choices */
static void WriteIni(void)
{
    wchar_t path[1024], mode[10];
    MultiByteToWideChar(CP_UTF8, 0, g_settings_path, -1, path, 1024);
    MultiByteToWideChar(CP_UTF8, 0, "wb", -1, mode, 8);
    FILE* f = _wfopen(path, mode);
    if (!f)
    {
        if (s_writeErrors++ < 3) bh_log("settings: %s could not be written (%s)", g_settings_path, strerror(errno));
        return;
    }
    static const char kHead[] = "# Beelzebub's Better Hud. Change these in the Vanilla Plus Megapack's menu (ESC > OPTIONS > "
                                "MODS > Better Hud ...)\n# or here: choices are numbers from 0, as listed.\n";
    _Static_assert(sizeof kHead - 1 == 0xa5, "ini head");
    fwrite(kHead, sizeof kHead - 1, 1, f);
    for (unsigned g = 0; g < BH_GROUP_COUNT; g++)
    {
        fprintf(f, "\n[%s]\n", g_option_groups[g]);
        for (int i = 0; i < BH_OPTION_COUNT; i++)
        {
            const BhOption* o = &g_options[i];
            if (o->group != g) continue;
            fprintf(f, "# %s: %s", o->label, o->description);
            if (!IS_SLIDER(i))
            {
                fwrite(" (", 2, 1, f);
                int n = o->count < 2 ? 1 : o->count;
                fprintf(f, "%s%d %s", "", 0, o->choices[0]);
                for (int k = 1; k < n; k++) fprintf(f, "%s%d %s", ", ", k, o->choices[k]);
                fputc(')', f);
            }
            else
                fprintf(f, " (%g to %g)", o->min, o->max);
            fprintf(f, "\n%s = %g\n", o->key, g_set.v[i]);
        }
    }
    fclose(f);
    g_settings_mtime = FileTime();
}

/* Reads the .ini: -1 when it cannot be opened, else the number of lines that were not valid (they keep their value). */
static int ReadIni(void)
{
    wchar_t path[1024];
    wchar_t mode[8];
    char line[0x200];
    char key[96];
    MultiByteToWideChar(CP_UTF8, 0, g_settings_path, -1, path, 1024);
    MultiByteToWideChar(CP_UTF8, 0, "rb", -1, mode, 8);
    FILE* f = _wfopen(path, mode);
    if (!f) return -1;
    int bad = 0;
    while (fgets(line, sizeof line, f))
    {
        char* hash = strchr(line, '#');
        if (hash) *hash = 0;
        char* eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        if (sscanf(line, " %95s", key) != 1) continue;
        for (char* p = key; *p; p++) *p = (char)tolower(*p);
        char* end;
        double v = strtod(eq + 1, &end);
        int known = 0;
        for (int i = 0; i < BH_OPTION_COUNT; i++)
        {
            if (strcmp(g_options[i].key, key)) continue;
            double ok;
            if (end == eq + 1 || !ValidValue(i, v, &ok)) bad++;
            else g_set.v[i] = ok;
            known = 1;
        }
        bad += !known;
    }
    fclose(f);
    return bad;
}

void settings_load(const char* path)
{
    snprintf(g_settings_path, sizeof g_settings_path, "%s", path);
    for (int i = 0; i < BH_OPTION_COUNT; i++) g_set.v[i] = g_options[i].def;
    int bad = ReadIni();
    if (bad < 0)
    {
        WriteIni();
        bh_log("settings: wrote %s with the defaults", g_settings_path);
        return;
    }
    g_settings_mtime = FileTime();
    bh_log("settings: read %s%s", g_settings_path, bad ? " (some lines were not valid and keep their defaults)" : "");
}

int settings_set(unsigned i, double value)
{
    double v;
    if (i >= BH_OPTION_COUNT) return 0;
    if (!ValidValue((int)i, value, &v)) return 0;
    if (g_set.v[i] == v) return 0;
    g_set.v[i] = v;
    WriteIni();
    return 1;
}

int settings_markers_on(void)
{
    if ((int)g_set.marker_arc == 0 && (int)g_set.marker_call_zones == 0 && (int)g_set.marker_impact == 0 &&
        g_set.marker_throw_range == 0.0 && g_set.marker_grave == 0.0)
        return g_set.marker_reinforcements != 0.0;
    return 1;
}

/* an option's value as the menu shows it (a choice 1-based) */
static double MenuValue(int i, double v)
{
    return IS_SLIDER(i) ? v : v + 1.0;
}

/* every option into the menu; logs how many it took */
/* the menu's on_change callback: user is the option's index; may come from any thread */
static void settings_menu_changed(const char* id, double value, void* user)
{
    unsigned i = (unsigned)(uintptr_t)user;
    if (i < BH_OPTION_COUNT)
    {
        s_menuPending[i] = value;
        InterlockedExchange(&s_menuChanged[i], 1);
    }
}

static void RegisterMenu(void)
{
    int added = 0;
    for (int i = 0; i < BH_OPTION_COUNT; i++)
    {
        const BhOption* o = &g_options[i];
        char* id = s_menuIds[i];
        snprintf(id, 0x40, "better_hud.%s", o->key);
        VpmMomSpec spec;
        memset(&spec, 0, sizeof spec);
        spec.label = o->label;
        spec.mod = g_option_groups[o->group];
        spec.mod_id = k_groupIds[o->group];
        spec.description = o->description;
        spec.has_default = 1;
        if (IS_SLIDER(i))
        {
            spec.type = "slider";
            spec.default_value = o->def;
            spec.min = o->min;
            spec.max = o->max;
            spec.step = o->step;
            spec.has_min = 1, spec.has_max = 1;
            spec.has_step = 1;
        }
        else
        {
            spec.type = "choice";
            spec.choices = o->choices;
            spec.count = o->count;
            spec.default_value = o->def + 1.0;
        }
        const char* error = NULL;
        if (!s_menu->register_option(id, &spec, &error))
        {
            bh_log("menu: %s refused (%s)", o->key, error ? error : "no reason given");
            id[0] = 0;
            continue;
        }
        s_menu->on_change(id, settings_menu_changed, (void*)(intptr_t)i);
        s_menu->set(id, MenuValue(i, g_set.v[i]), &error);
        s_menuSent[i] = g_set.v[i];
        InterlockedExchange(&s_menuChanged[i], 0);
        added++;
    }
    bh_log("menu: %d of %d options in the Vanilla Plus Megapack's menu (MODS > %s, %s, %s)", added, BH_OPTION_COUNT,
           g_option_groups[0], g_option_groups[1], g_option_groups[2]);
    s_menuRegistered = 1;
}

/* changes from the menu into the settings (and the .ini), changes from the .ini into the menu */
static void SyncMenu(void)
{
    int dirty = 0;
    for (int i = 0; i < BH_OPTION_COUNT; i++)
    {
        const char* id = s_menuIds[i];
        if (!id[0]) continue;
        if (InterlockedExchange(&s_menuChanged[i], 0) == 0)
        {
            if (s_menuSent[i] != g_set.v[i])
            {
                const char* error = NULL;
                s_menu->set(id, MenuValue(i, g_set.v[i]), &error);
                InterlockedExchange(&s_menuChanged[i], 0); /* (our own set calls back) */
                s_menuSent[i] = g_set.v[i];
            }
            continue;
        }
        double v = s_menuPending[i];
        if (!IS_SLIDER(i)) v = floor(v + 0.5) + -1.0;
        double ok;
        if (ValidValue(i, v, &ok) && ok != g_set.v[i])
        {
            g_set.v[i] = ok;
            dirty = 1;
        }
        s_menuSent[i] = g_set.v[i];
    }
    if (dirty) WriteIni();
}

void settings_frame(void)
{
    /* the .ini changed on disk (checked every 64 frames) */
    if (g_settings_path[0] && (s_frames & 0x3f) == 0)
    {
        uint64_t t = FileTime();
        if ((int64_t)t >= 0 && t != g_settings_mtime)
        {
            g_settings_mtime = t;
            ReadIni();
            bh_log("settings: %s changed on disk; read again", g_settings_path);
        }
    }
    s_frames++;
    if (s_menuGaveUp) return;
    if (s_menuRegistered == 1)
    {
        SyncMenu();
        return;
    }

    if (s_menuApiGetter)
    {
        s_menu = s_menuApiGetter();
        if (s_menu)
        {
            RegisterMenu();
            return;
        }
    }
    else
    {
        HMODULE pack = GetModuleHandleA("vanilla_plus_megapack.dll");
        if (pack)
        {
            const char* why;
            VpmMomApiFn get = (VpmMomApiFn)(void*)GetProcAddress(pack, "vpm_mom_api");
            if (!get) why = "not offered";
            else
            {
                const VpmMomApi* api = get(1);
                if (!api) why = "off";
                else
                {
                    why = "a layout this mod does not know";
                    if (api->version == 1 && api->size >= 0x38 && api->spec_size == 0x70 && api->register_option &&
                        api->set && api->on_change)
                    {
                        s_menu = api;
                        RegisterMenu();
                        return;
                    }
                }
            }
            if (s_menuLogged++ == 0) bh_log("menu: the Vanilla Plus Megapack's Mod Options Menu is %s", why);
        }
        s_menu = NULL;
    }
    if ((int)s_frames > 0x708)
    {
        s_menuGaveUp = 1;
        bh_log("menu: no Vanilla Plus Megapack menu after 30 s; the options are in %s", g_settings_path);
    }
}
