/* Beelzebub's Better Hud: world markers, part 2.
 *
 * Helpers of the markers frame (markers.c): the grenade / beacon throw arc (launch solve, flight
 * simulation, ground ray), projectile drop test, stratagem call zones (barrage / strike sizing and
 * drawing), the ping ring (the game's comms markers we place), the death marker, the enemy-caller
 * learning file and the enemy reinforcement markers; plus the parts dispatchers the frame calls.
 *
 * Files: markers_world.c (arc, rays, parts dispatchers), callzones.c, world_pings.c, game_reads.c.
 */
#ifndef MARKERS_WORLD_H
#define MARKERS_WORLD_H

#include "bhud.h"
#include "game.h"
#include "settings.h"
#include "ui.h"

/* ---- types ---------------------------------------------------------------------------------------- */

/* Predicted throw arc (0x1834 bytes, copied whole between the live arc and its cache). */
#define MARKERS_ARC_POINTS 512
typedef struct markers_arc {
    int32_t valid;                      /* 1: the points below are a finished arc */
    float pts[MARKERS_ARC_POINTS][3];   /* the flight path */
    int32_t count;
    float hit[3];                       /* where it lands */
    float normal[3];                    /* ground normal there ((0,0,1) when it ran out of time) */
    int32_t hit_found;                  /* 1: the ground ray hit something */
    float length;                       /* straight distance from the start to hit */
    uint32_t blast_kind;                /* explosion kind drawn at the landing point (0: none) */
    uint32_t blast_owner;               /* entity whose explosion modifiers scale the blast */
    uint32_t show_range;                /* 1: a thrown arc (grenade, beacon, EXO): the range text may show */
} markers_arc_t;

/* Where the player is aiming / standing, as markers.c last saw it (colours zones "you are inside"). */
typedef struct markers_aim {
    float pos[3];
    int32_t valid;
} markers_aim_t;

/* The two line objects the arc is drawn with. */
typedef struct markers_arc_lines {
    uintptr_t world;
    uintptr_t line[2];
    uint64_t extra;                     /* cleared with the rest */
} markers_arc_lines_t;

/* Last arc simulated, reused while the throw does not change (markers.c fills it). */
typedef struct markers_arc_cache {
    int32_t valid;
    int32_t pad;
    uintptr_t key;
    float pos[3];
    float vel[3];
    float max_time;
    float time;                         /* game time it was made */
    markers_arc_t arc;
} markers_arc_cache_t;

/* One motion stage of a thrown object. */
typedef struct markers_motion {
    float accel[3];                     /* gravity times the motion's gravity scale */
    float max_speed;                    /* <= 0: no cap */
    float damping;                      /* per second */
} markers_motion_t;

/* A throwable's flight physics (0x34 bytes). */
typedef struct markers_throw_phys {
    markers_motion_t m[2];
    int32_t has_second;                 /* 1: switch to m[1] at switch_time */
    float switch_time;
    uint32_t steps;                     /* physics sub-steps per 1/60 s frame, 1..64 */
} markers_throw_phys_t;

/* A projectile's flight parameters for the game's flight step. */
typedef struct markers_flight {
    float p[3];                         /* passed through to projectile_flight_step */
    uint32_t steps;                     /* sub-steps per 1/60 s frame, 1..64 */
} markers_flight_t;

/* A called stratagem's danger zone (0x28 bytes). */
#define MARKERS_CALLZONES 16
typedef struct markers_callzone {
    int32_t active;
    uint32_t barrage;                   /* 1: barrage (spread), 0: single strike */
    uint32_t stratagem;
    float pos[3];
    float radius;                       /* spread + blast outer radius */
    float inner;                        /* blast inner radius (single strike only) */
    float seen_time;                    /* game time it was last re-seen */
    float called_time;
} markers_callzone_t;

/* An eagle strike's shape, as read from its defaults (6 words). */
typedef struct markers_eagle {
    int32_t mode;                       /* eagle_strafing_mode or eagle_pattern_bomb_mode */
    uint32_t pattern;
    float outer;                        /* blast outer radius */
    float inner;                        /* blast inner radius */
    float length;                       /* strafing run length (guide_length) */
    float heading;
} markers_eagle_t;

/* A zone to draw: a circle or a rotated rectangle (0x28 bytes). */
typedef struct markers_zone {
    int32_t valid;
    int32_t is_rect;
    float pos[3];
    float length;                       /* along heading (circle: diameter) */
    float width;
    float heading;                      /* radians */
    float outer;
    float inner;
} markers_zone_t;

/* ---- globals shared with markers.c ---------------------------------------------------------------- */
extern markers_arc_t g_arc;
extern markers_aim_t g_aim;
extern markers_arc_lines_t g_arc_lines;
extern ui_widget g_ping_distance_box;
extern ui_widget g_ping_distance_text;
extern uint64_t g_ping_distance_parent;             /* widget the box hangs under */
extern int32_t g_throw_fail_line;                   /* why the last arc failed (a line mark) */
extern markers_arc_cache_t g_arc_cache;
extern markers_callzone_t g_callzones[MARKERS_CALLZONES];

/* ---- markers_world.c ------------------------------------------------------------------------------ */
void arc_lines_release(void);
void zone_draw_circle(int id, const float pos[3], float radius, float inner);
void markers_world_reset(void);
void ping_distance_build(void* unused);                                         /* (ui callback) */
bool entity_position(int entity, float out[3]);
int throw_physics_lookup(uint64_t item, markers_throw_phys_t* out, uintptr_t* throwable);
int throw_launch_solve(float pos[3], float vel[3], uint32_t* filter, float* release_delay,
                       uintptr_t throwable);
bool arc_cache_reuse(uintptr_t key, const float pos[3], const float vel[3], float max_time);
int arc_simulate(const markers_throw_phys_t* phys, float pos[3], float vel[3], float max_time,
                 uint32_t filter, uint32_t ray_flags);
bool world_ray_nearest(uint32_t filter, const float from[3], const float dir[3], float len,
                       uint32_t ray_flags, float hit[3], float normal[3]);
float game_f32_or_nan(uintptr_t rva);
uint32_t projectile_drops(uintptr_t key, const markers_flight_t* flight, float speed, float max_time);
bool projectile_step(const markers_flight_t* flight, float pos[3], float vel[3]);
bool world_ray_between(uint32_t filter, const float from[3], const float to[3], uint32_t ray_flags,
                       float hit[3], float normal[3]);
bool parts_frame_wanted(void);
void parts_squad_frame(const BhSelfPanel* panel);
void parts_world_frame(const BhSelfPanel* panel);
int parts_list_state(void);
bool parts_list_shown(void);
void parts_reset_all(void);
void parts_release_all(void);

/* ---- callzones.c ---------------------------------------------------------------------------------- */
int callzone_size_of(uint32_t stratagem, float* radius, float* inner, uint32_t* barrage);
uint32_t beacon_kind_of(int beacon, int kind);
void callzone_add(uint32_t stratagem, const float pos[3]);
uint64_t stratagem_delivery_key(uint32_t stratagem);
int explosion_radii(uint32_t explosion, float* outer, float* inner, uint32_t* cluster);
int eagle_strike_info(uint64_t key, markers_eagle_t* out);
int eagle_strike_zone(const markers_eagle_t* e, const float pos[3], float fwd_x, float fwd_y,
                      float run_x, float run_y, markers_zone_t* out);
void zone_draw(int id, const markers_zone_t* z);

/* ---- world_pings.c -------------------------------------------------------------------------------- */
void calls_file_set_path(const char* settings_path);
void world_pings_frame(void);
void world_pings_reset(void);

#endif
