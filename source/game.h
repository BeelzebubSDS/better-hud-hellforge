/* Beelzebub's Better Hud: the game-state readers (game.c).
 *
 * Every frame the frame code (frame.c) calls the readers in a fixed order; each one fills its part of g_game from the
 * game's memory through the guarded reads of bhud.h. -1 / NaN mean "unknown" (the field could not be read). The other
 * readers (the 3D HUD builder's) read one thing on demand and return it. */
#ifndef BHUD_GAME_H
#define BHUD_GAME_H

#include "bhud.h"

/* The game's own HUD and where it is. */
typedef struct BhHud
{
    uint32_t local_invalid;   /* the game's "no local avatar" id (hud_local_invalid) */
    uint32_t avatar_invalid;  /* the game's "no avatar" id (stratagem_invalid_avatar) */
    uint32_t invalid_id;      /* the game's invalid entity id (invalid_id) */
    uint32_t lookup_invalid;  /* the game's "not found" entity lookup id (entity_lookup_invalid) */
    int32_t in_mission;       /* the HUD scene is the mission's: 1 / 0, -1 unknown */
    uint32_t _pad14;
    uintptr_t hud;            /* the game's HUD manager (roots_hud_manager_rva) */
    uintptr_t mission_hud;    /* hud + hud_widgets_mission_hud */
    uintptr_t self_panel;     /* the local player's panel (weapon, grenades, stims, health) */
    int32_t self_shown;       /* the self panel is shown */
    int32_t ready;            /* the mission HUD is ready (hud_gate_ready) and the self panel shown */
    float opacity;            /* the self panel's inherited opacity */
    float dt;                 /* the game's HUD frame time */
    float clock;              /* the mission HUD's clock */
    uint32_t _pad44;
} BhHud;

/* The held weapon and the gear. Reset every frame by game_weapon_reset(). */
typedef struct BhWeapon
{
    int32_t item;             /* the weapon's entity id (the shown slot's item), -1 */
    uint32_t _pad04;
    uintptr_t record;         /* its entity record, 0 */
    int32_t heat_index;       /* its row in the heat manager, -1: no heat */
    int32_t axis_known[3];    /* weapon settings (functions): 1 when axis i was read */
    int32_t axis_id[3];       /* the axis's id */
    int32_t axis_value[3];    /* its current option */
    uint64_t axis_pick[3];    /* the current option's icon data, 0 when the axis has one option only */
    int32_t fire_mode;        /* the weapon's raw fire mode */
    int32_t fire_count;       /* the weapon's fire count (0: not a firing weapon) */
    int32_t charging;         /* a charge weapon is charging */
    float charge;             /* its charge 0..1 (or a heat charge), NaN */
    float overcharge;         /* the charge once past full, NaN */
    int32_t grenade;          /* the grenade (throwable) item, -1 */
    uintptr_t inventory;      /* the inventory manager */
    float fuse_seconds;       /* the held throwable's fuse */
    float fuse_left;          /* an armed throwable's remaining fuse */
    float _unused_e0;         /* (only reset, NaN) */
    int32_t fuse_pick_seconds;/* the picked fuse setting (whole seconds), -1 */
    int32_t fuse_mode;
    int32_t fuse_pick;
    int32_t fuse_weapon;      /* the weapon the fuse pick was read for */
    float pack_charge;        /* the backpack's charge / refill 0..1, NaN */
    float pack_wait;          /* the backpack's (shield, drone) wait 0..1, NaN */
    int32_t pack_busy;        /* the backpack is recharging / its drone busy */
    int32_t pack_rounds;      /* a supply pack's remaining deposits, -1 */
    int32_t pack_feeds;       /* the backpack feeds the held weapon: 1 / 0, -1 unknown */
    int32_t pack_item;        /* the backpack's item when it may feed a weapon, -1 */
    int32_t reloading;        /* the weapon is reloading */
    float reload;             /* reload progress 0..1, NaN */
    float arc_wait;           /* an arc weapon's recharge 0..1, NaN */
} BhWeapon;

/* The local diver. */
typedef struct BhDiver
{
    int32_t avatar;           /* the local diver's entity, -1 */
    int32_t player;           /* the local player's id, -1 */
    uintptr_t players;        /* the player manager the avatar was read from */
    uintptr_t avatars;        /* the avatar manager */
    int32_t index;            /* the avatar's row in the avatar manager, -1 */
    uint32_t _pad1c;
    uintptr_t actions;        /* the avatar controller's action words */
    int32_t controlled;       /* the controller row is this avatar's */
    int32_t first_person;     /* 1 / 0, -1 unknown */
    int32_t third_person;     /* !first_person, -1 unknown */
    int32_t aiming;           /* -1 unknown */
    int32_t switching;        /* switching weapons, -1 unknown */
    int32_t throw_holding;    /* holding a throwable, -1 unknown */
    int32_t throwing;
    int32_t melee;
    int32_t firing;
    int32_t busy;             /* any of: melee, firing, throwing, first person, aiming */
    int32_t dead;             /* -1 unknown */
    int32_t landed;           /* not dropping in (!dropping_of), -1 unknown */
    int32_t active;           /* controlled, alive, landed and the HUD shown: the 3D HUD may show */
    int32_t seated;           /* in a vehicle seat (kept across game_read_diver) */
    int32_t driver;           /* in the driver's seat (kept) */
    uint32_t _pad64;
    uintptr_t seat;           /* the seat row (kept) */
    int32_t weapon;           /* the wielded weapon (plain), -1 */
    int32_t fire_weapon;      /* the wielded weapon that fires, -1 */
    uintptr_t weapon_record;  /* the wielded weapon's entity record */
    int32_t hud_visible;      /* the 3D HUD may show this frame (game_read_anchor) */
    int32_t near_camera;      /* first person or seated */
    int32_t fires;            /* the weapon has a fire count */
    uint32_t avatar_unit;     /* the avatar's engine unit */
    uint32_t anchor_unit;     /* the unit the 3D HUD hangs on (weapon or avatar), 0 */
    int32_t anchor_node;      /* its node, -1 */
} BhDiver;

typedef struct BhGame
{
    BhHud hud;
    BhWeapon weapon;
    BhDiver diver;
} BhGame;

extern BhGame g_game;

/* The self panel as the frame reads it (game_read_self_panel), passed on to the 3D HUD and the classic HUD. */
typedef struct BhSelfPanel
{
    int32_t throwable_held;   /* the shown slot is the throwable slot */
    int32_t no_ammo;          /* the weapon shows no ammunition (arc weapons, ...) */
    int32_t rounds;           /* rounds shown, -1 */
    float gauge;              /* the ammo gauge 0..1, NaN */
    int32_t held_throwables;  /* throwables left while one is held, -1 */
    int32_t grenades;         /* grenades left otherwise, -1 */
    int32_t reserve;          /* magazines shown, -1 */
    int32_t stims;            /* stims, -1 */
    int32_t magazine_low;
    int32_t reserve_low;
    int32_t pack_low;
    int32_t reserve_shown;    /* the spare widget is shown */
    float health;             /* the health bar 0..1, NaN */
    float stamina;            /* the stamina share, NaN */
    float pack_gauge;         /* the self panel's backpack gauge, NaN */
    int32_t health_danger;
    int32_t pack_shown;       /* the backpack cell is shown */
} BhSelfPanel;

/* ---- per frame, in this order (frame.c) ---------------------------------------------------------------------------- */
int game_read_hud(int full);                       /* 1: the self panel is shown (and was read) */
void game_read_local_player(void);
void game_read_seat(void);
void game_read_diver(int full, int alive_check);
void game_read_diver_actions(void);
void game_read_wielded(void);
void game_weapon_reset(void);
void game_read_weapon(void);
void game_read_weapon_axes(int pick);
void game_read_charge(void);
void game_read_grenade(int on);
void game_read_reload(void);
void game_read_self_panel(BhSelfPanel* p);
void game_read_arc(int no_ammo, int fire_count);

/* ---- on demand (the 3D HUD, the classic HUD, markers) --------------------------------------------------------------- */
int game_map_open(void);
bool game_health_colour(float rgb[3]);
bool game_panel_colours(float magazine[3], float throwable[3], float reserve[3], float stims[3], float* opacity,
                        int throwable_held);
bool game_magazine_outline_size(float size[2]);
uint64_t game_throwable_picture(float size[2]);
uint64_t game_weapon_picture(void);
int game_heat_percent(const BhSelfPanel* p);
uint64_t game_local_stratagem_key(void);
void game_read_anchor(int reloading);
bool game_ammo_icons(uint64_t* empty, uint64_t* full);
float game_grenade_fuse_ratio(int count);
void game_read_backpack(const BhSelfPanel* p, int pack_feeds_on);
int game_pack_feeds_weapon(void);
bool game_camera_eye(float out[3]);
bool rd_vec3(const float* p, float out[3]);

/* (unused) */
uintptr_t game_row_of(uintptr_t manager_rva, uintptr_t map_at, int key, uintptr_t rows_at, uintptr_t stride, int* index);
int game_item_of_slot(uintptr_t inventory, int avatar, int slot);
int game_wielded(int entity, int fire);

/* ---- main.c --------------------------------------------------------------------------------------------------------- */
/* the HellForge entry point is exported from main.c (hellforge_mod_init); these are its pieces other parts may use */
uint32_t bh_catalogue_offset(uint32_t offset); /* a vanilla progression-block offset where HellForge moved it (unused) */

#endif
