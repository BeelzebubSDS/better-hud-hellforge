/* Beelzebub's Better Hud: world markers, part 1 (the markers frame).
 *
 * Every frame: finds the arc to show (EXO launcher, aimed weapon or held grenade / beacon), logs why it could
 * not when it could not, shows the throw range text, draws the dashed flight path, the blast area and the
 * landing ring or corners, then the strike zones: the beacon in hand, called beacons (ours, squadmates' when
 * set to "everyone's"), barrage shells and eagle bomb runs. Death marker, enemy reinforcement markers and the
 * squadmates' marker colours run first, in markers_world.c (world_pings_frame).
 *
 * Shared types and globals (g_arc, g_aim, g_arc_lines, g_arc_cache, g_callzones, ...) are in markers_world.h.
 */
#include <math.h>
#include <string.h>

#include "bhud.h"
#include "game.h"
#include "settings.h"
#include "markers.h"
#include "parts.h"
#include "reticle.h"

/* game constants (literals in the code, not facts) */
#define EXO_LAUNCHER_ITEM 0x16f397ca5f51f271ull /* the EXO launcher's throwable item key */
#define EXO_LAUNCH_NODE 0xb5d00f4du             /* the EXO unit node the launch pose is read from */
#define EXO_CTL_AVATAR 0x8a8                    /* avatar controller row: the avatar seated in the EXO */
#define EXO_CTL_STRATAGEM 0x8ac                 /* avatar controller row: the EXO's stratagem */
#define THROW_ITEM_SKIP_A 0x8e325c933e55bf62ull /* throwables without an arc */
#define THROW_ITEM_SKIP_B 0x2d398d1ec35e0838ull
#define THROW_KIND_SKIP_A 0x181u                /* explosive kinds without an arc */
#define THROW_KIND_SKIP_B 0x15fu
#define SHELL_TEXTURE_INSIDE 0x13a9b5b1eac3e06dull  /* barrage shell ring: you stand inside */
#define SHELL_TEXTURE_OUTSIDE 0x067bbef426ad7d5dull /* barrage shell ring: you stand outside */

#define ARC_PATH_COLOUR 0x96ffffffu /* dashed flight path */
#define MARKER_COLOUR 0xdcffffffu   /* landing ring / corners */

/* ---- state ---------------------------------------------------------------------------------------- */

/* A beacon the local diver threw, watched until it lies still (0x1c bytes). */
typedef struct BeaconWatch {
    uint32_t id;        /* the beacon's entity, 0: free */
    uint32_t stratagem;
    float pos[3];       /* where it was last frame */
    int32_t still;      /* frames it has not moved */
    int32_t has_pos;
} BeaconWatch;

/* A live projectile of the game's pool that belongs to a barrage or an eagle (0x30 bytes). */
typedef struct ShellTrack {
    uint32_t id_plus1;  /* its source entity + 1, 0: free */
    int32_t resolved;   /* 1: pos / outer / inner below are its landing */
    int32_t hit_count;  /* predictions in a row that landed at the same spot */
    int32_t has_hit;
    float pos[3];       /* where it lands */
    float hit[3];       /* the last prediction */
    float outer;        /* blast radii */
    float inner;
} ShellTrack;

/* An eagle strike in flight (0x84 bytes). */
typedef struct EagleWatch {
    uint32_t id;               /* the eagle's entity, 0: free */
    int32_t drawable;          /* eagle_strike_info worked (a bomb pattern or a strafing run) */
    int32_t settle_count;      /* zones in a row that matched the candidate */
    int32_t settled;           /* zone below is final */
    int32_t bombs_seen;        /* one of its bombs was seen in the projectile pool */
    int32_t unused14;
    float bomb_time;           /* game time a bomb was last seen */
    markers_eagle_t pattern;   /* +0x1c */
    markers_zone_t zone;       /* +0x34 the settled zone */
    markers_zone_t candidate;  /* +0x5c the last zone worked out */
} EagleWatch;

_Static_assert(sizeof(BeaconWatch) == 0x1c, "BeaconWatch");
_Static_assert(sizeof(ShellTrack) == 0x30, "ShellTrack");
_Static_assert(sizeof(EagleWatch) == 0x84, "EagleWatch");
_Static_assert(sizeof(markers_arc_t) == 0x1834, "markers_arc_t");

#define SHELL_SLOTS 0x800 /* the projectile pool's largest capacity handled */

static int32_t g_fail_line_logged = -1;    /* the fail line logged last */
static float g_fail_log_time;              /* game time it was logged */
static uint32_t g_exo_stratagem;           /* the EXO's stratagem while its arc shows, 0 */
static int32_t g_throw_arc_logs;
static int32_t g_exo_arc_logs;
static int32_t g_weapon_arc_logs;
static float g_dash_phase;                 /* the flight path's dashes scroll, 0..1.5 m */
static BeaconWatch g_beacons[4];
static uint32_t g_preview_stratagem;       /* stratagem of the held beacon's eagle preview */
static int32_t g_preview_ok;
static markers_eagle_t g_preview_eagle;
static ShellTrack g_shells[SHELL_SLOTS];   /* one per projectile pool slot */
static EagleWatch g_eagles[16];
static int32_t g_eagle_logs;

/* ---- small helpers -------------------------------------------------------------------------------- */

static float positive_or_one(float v)
{
    if (!isfinite(v))
        return 1.0f;
    return 0.0f < v ? v : 1.0f;
}

static float dist3(const float a[3], const float b[3])
{
    float dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
    return sqrtf(dx * dx + dy * dy + dz * dz);
}

static void copy3(float dst[3], const float src[3])
{
    dst[0] = src[0];
    dst[1] = src[1];
    dst[2] = src[2];
}

/* The arc just simulated is kept with its inputs so the next frames can reuse it (arc_cache_reuse). */
static void arc_cache_store(uint64_t key, const float pos[3], const float vel[3], float max_time, int valid)
{
    g_arc_cache.valid = valid;
    g_arc_cache.key = key;
    g_arc_cache.max_time = max_time;
    g_arc_cache.time = g_game.hud.clock;
    copy3(g_arc_cache.pos, pos);
    copy3(g_arc_cache.vel, vel);
}

/* ---- EXO launcher arc ----------------------------------------------------------------------------- */

/* How much harder than plain a throw goes while moving (1.4 standing). */
static float throw_effort_scale(uintptr_t throwable, const float dir[3])
{
    uintptr_t movers = rd_global(FI(throw_mover_manager_at));
    if (!movers)
        return 1.4f;
    int row = map_find(movers + FI(throw_mover_map), (uint32_t)g_game.diver.avatar, g_game.hud.invalid_id);
    if (row < 0)
        return 1.4f;
    uintptr_t rows = rd_ptr(AT(movers, throw_mover_rows));
    float v[3], floor_speed, add, sub;
    if (!rows ||
        !rd_vec3((const void*)(rows + FI(throw_mover_velocity) + FI(throw_mover_stride) * (uint32_t)row), v) ||
        !rd_f32(AT(throwable, throw_move_floor_at), &floor_speed) || !rd_f32(AT(throwable, throw_move_add_at), &add) ||
        !rd_f32(AT(throwable, throw_move_sub_at), &sub))
        return 1.4f;
    if (!(sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]) >= floor_speed))
        return 1.4f;
    float along = v[0] * dir[0] + v[1] * dir[1] + v[2] * dir[2];
    if (along > 0.0f)
        return add + 1.4f;
    return (along < 0.0f ? -sub : 0.0f) + 1.4f;
}

/* 0: not in an EXO (or its seat could not be read): try the weapon / throw arcs instead. */
static int exo_arc(void)
{
    const BhDiver* d = &g_game.diver;
    uint32_t unit = 0;
    if (!d->seated || !d->seat || d->index < 0 || !d->avatars || d->avatar == -1)
        return 0;
    uintptr_t ctl = d->avatars + FI(roots_avatar_manager_controller_base) +
                    FI(roots_avatar_manager_controller_stride) * (uint32_t)d->index;
    uint32_t avatar, stratagem, vehicle;
    if (!rd_u32((const void*)(ctl + EXO_CTL_AVATAR), &avatar) || avatar != (uint32_t)d->avatar)
        return 0;
    if (!rd_u32((const void*)(ctl + EXO_CTL_STRATAGEM), &stratagem) || stratagem == 0)
        return 0;
    if (!rd_u32((const void*)d->seat, &vehicle))
        return 0;
    uintptr_t rec = entity_record((int)vehicle);
    if (!rec || !rd_u32(AT(rec, record_engine_unit), &unit) || unit == 0)
        return 0;

    markers_throw_phys_t phys;
    uintptr_t throwable = 0;
    if (!throw_physics_lookup(EXO_LAUNCHER_ITEM, &phys, &throwable))
        return 1;

    /* the launch direction: the launcher's forward axis tilted to the camera's pitch less 5 degrees */
    int node = GFN(unit_node)(unit, EXO_LAUNCH_NODE);
    const void* pose_at = (const void*)GFN(unit_world_pose)(unit, node > 0 ? node : 0);
    float pose[16];
    if (!pose_at || !rd_mem(pose_at, pose, sizeof pose)) {
        g_throw_fail_line = __LINE__;
        return 1;
    }
    float cam[3];
    uintptr_t cameras = rd_global(FI(camera_manager));
    if (!cameras || !rd_vec3((const void*)(cameras + FI(camera_forward_at)), cam)) {
        g_throw_fail_line = __LINE__;
        return 1;
    }
    float c2 = cam[0] * cam[0] + cam[1] * cam[1] + cam[2] * cam[2];
    if (!(c2 > 0.0f)) {
        g_throw_fail_line = __LINE__;
        return 1;
    }
    float q = cam[2] / sqrtf(c2);
    q = 1.0f < q ? 1.0f : q;
    if (q < -1.0f)
        q = -1.0f;
    float pitch = asinf(q);
    float fx = pose[4], fy = pose[5], fz = pose[6];
    float h = sqrtf(fx * fx + fy * fy);
    if (!(h > 0.0001f)) {
        g_throw_fail_line = __LINE__;
        return 1;
    }
    pitch += -0.08726646f;
    float c = cosf(pitch), s = sinf(pitch), t = 1.0f - c;
    /* rotate the forward axis about the horizontal axis k across it (Rodrigues) */
    float kx = fy / h, ky = -fx / h, kz = 0.0f / h;
    float kd = kx * fx + fy * ky + kz * fz;
    float rx = t * (kd * kx) + (c * fx + s * (fz * ky - fy * kz));
    float ry = t * (kd * ky) + (c * fy + s * (kz * fx - fz * kx));
    float rz = fz * c + (kx * fy - ky * fx) * s + kz * kd * t;
    float r2 = rx * rx + ry * ry + rz * rz;
    if (!(r2 > 0.0f)) {
        g_throw_fail_line = __LINE__;
        return 1;
    }
    float rl = sqrtf(r2);
    float dir[3] = {rx / rl, ry / rl, rz / rl};
    float origin[3] = {pose[12], pose[13], pose[14]};

    /* start a little ahead of the launcher, less when something is right in front of it */
    float nudge_scale = 1.0f, ray_len = 1.0f;
    rd_f32((const void*)game_rva(FI(throw_nudge_scale_at)), &nudge_scale);
    rd_f32((const void*)game_rva(FI(fire_speed_unit)), &ray_len);
    float nudge = 0.3f;
    uintptr_t throwables = rd_global(FI(throwable_manager));
    if (throwables) {
        uintptr_t tm = rd_ptr((const void*)throwables);
        uint32_t launch_filter;
        float hit[3], normal[3];
        if (tm && rd_u32(AT(tm, throw_launch_filter_at), &launch_filter) &&
            world_ray_nearest(launch_filter, origin, dir, ray_len, unit, hit, normal)) {
            float near = dist3(hit, origin) * nudge_scale;
            nudge = near < 0.3f ? near : 0.3f;
        }
    }

    float speed = 0.0f;
    rd_f32(AT(throwable, throw_fixed_speed_at), &speed);
    if (!(speed > 0.0f)) {
        float energy_min, energy_max, energy_scale;
        if (!rd_f32(AT(throwable, throw_energy_min_at), &energy_min) ||
            !rd_f32(AT(throwable, throw_energy_max_at), &energy_max) ||
            !rd_f32((const void*)game_rva(FI(throw_energy_scale_at)), &energy_scale)) {
            g_throw_fail_line = __LINE__;
            return 1;
        }
        float energy = (energy_max - energy_min) * throw_effort_scale(throwable, dir) + energy_min;
        energy = energy > 0.0f ? energy : 0.0f;
        speed = sqrtf(energy * energy_scale);
    }
    GFN(throw_boost_apply)(0, (uint32_t)d->avatar, &speed);
    if (!(speed > 0.0f) || !isfinite(speed)) {
        g_throw_fail_line = __LINE__;
        return 1;
    }
    uint32_t filter;
    uintptr_t sys = rd_global(FI(projectile_system));
    uintptr_t filters = sys ? rd_ptr(AT(sys, projectile_filter_table)) : 0;
    if (!filters || !rd_u32(AT(filters, projectile_filter_base), &filter)) {
        g_throw_fail_line = __LINE__;
        return 1;
    }

    float start_pos[3] = {nudge * dir[0] + origin[0], nudge * dir[1] + origin[1], nudge * dir[2] + origin[2]};
    float start_vel[3] = {speed * dir[0], speed * dir[1], speed * dir[2]};
    uint64_t key = (((uint64_t)stratagem << 32) | unit) ^ EXO_LAUNCHER_ITEM;
    g_exo_stratagem = stratagem;
    if (arc_cache_reuse(key, start_pos, start_vel, 0.0f))
        return 1;
    g_arc.blast_owner = (uint32_t)d->avatar;
    g_arc.show_range = 1;
    float pos[3], vel[3];
    copy3(pos, start_pos);
    copy3(vel, start_vel);
    int made = arc_simulate(&phys, pos, vel, 0.0f, filter, unit);
    int valid = g_arc.valid;
    if (made) {
        arc_cache_store(key, start_pos, start_vel, 0.0f, valid);
        if (!valid)
            return 1;
        memcpy(&g_arc_cache.arc, &g_arc, sizeof g_arc);
    } else if (!valid) {
        return 1;
    }
    if (g_exo_arc_logs++ == 0)
        bh_log("EXO launch: first arc worked out (stratagem %u, %d points, lands %.1f m away, %.1f m/s, pitch %.1f deg)",
               stratagem, g_arc.count, (double)g_arc.length, (double)speed, (double)(pitch * 57.29578f));
    return 1;
}

/* ---- weapon arc ----------------------------------------------------------------------------------- */

static void weapon_arc(void)
{
    const BhDiver* d = &g_game.diver;
    uint32_t none = g_game.hud.lookup_invalid;
    uint32_t wid = (uint32_t)(d->fire_weapon == -1 ? d->weapon : d->fire_weapon);
    uintptr_t rec = wid == (uint32_t)d->weapon ? d->weapon_record : entity_record((int)wid);
    uintptr_t wdata = rd_global(FI(weapon_data_manager));
    uintptr_t owners = rd_global(FI(roots_entity_owner_rva));
    uintptr_t pweapons = rd_global(FI(projectile_weapon_manager));
    int wrow = wdata ? map_find(wdata + FI(weapon_data_map), wid, none) : -1;
    if (!(rec && wrow >= 0 && owners && pweapons))
        return;
    if (!rd_ptr(AT(owners, projectile_registry_table)))
        return;
    uintptr_t weapons = rd_global(FI(weapon_manager));
    if (!weapons || !GFN(can_fire)(weapons, wid))
        return;
    uintptr_t blob = GFN(projectile_weapon_open)(rec);
    if (!blob)
        return;
    uint64_t bound = 0;
    if (rd_u64(AT(blob, projectile_blob_entity), &bound) && bound != 0)
        return; /* fires something attached (a beam, a tether ...) */
    uint8_t fixed = 0;
    if (rd_u8(AT(blob, projectile_blob_fixed_direction), &fixed) && fixed != 0)
        return;
    if (g_game.weapon.charging != 0)
        return;
    uint32_t ptype = 0;
    if (!rd_u32(AT(blob, projectile_type), &ptype) || ptype == 0)
        return;
    uintptr_t info = rd_ptr((const void*)(game_rva(FI(projectile_info_table)) + FI(projectile_info_stride) * ptype));
    uint32_t impact = 0, expire = 0;
    if (!info)
        return;
    rd_u32(AT(info, projectile_explosion_impact), &impact);
    rd_u32(AT(info, projectile_explosion_expire), &expire);
    if (expire == 0 && impact == 0)
        return; /* only explosive rounds get an arc */
    uintptr_t heat = rd_global(FI(weapon_heat_manager));
    if (heat && map_find(heat + FI(weapon_heat_map), wid, none) >= 0)
        return;
    int prow = map_find(pweapons + FI(projectile_weapon_map), wid, none);
    uintptr_t row = 0;
    int no_row = 1;
    if (prow >= 0) {
        uintptr_t rows = rd_ptr(AT(pweapons, projectile_weapon_rows));
        if (rows) {
            row = FI(projectile_weapon_row_stride) * (uint32_t)prow + rows;
            if (row) {
                uint8_t slot_fixed = 0;
                no_row = 0;
                if (rd_u8(AT(row, projectile_slot_fixed_direction), &slot_fixed) && slot_fixed != 0)
                    return;
            }
        }
    }

    float speed_scale = 1.0f, mass, drag, gravity, lifetime, caliber, speed;
    uint32_t flags = 0, filter_index = 0, substeps;
    if (!rd_f32(AT(info, projectile_mass), &mass) || !rd_f32(AT(info, projectile_drag), &drag) ||
        !rd_f32(AT(info, projectile_gravity_scale), &gravity) || !rd_u32(AT(info, projectile_substeps), &substeps) ||
        !rd_f32(AT(info, projectile_lifetime), &lifetime) || !rd_f32(AT(info, projectile_caliber), &caliber) ||
        !rd_f32(AT(info, projectile_speed), &speed))
        return;
    rd_u32(AT(info, projectile_info_flags), &flags);
    rd_u32(AT(info, projectile_info_filter), &filter_index);
    if (!no_row)
        rd_f32(AT(row, projectile_weapon_speed_scale), &speed_scale);
    if (prow >= 0 && GFN(weapon_function_of)(wid, FU32(weapon_function_muzzle_speed)) == FU32(weapon_function_on)) {
        float muzzle_speed;
        if (rd_f32(AT(blob, projectile_blob_muzzle_speed), &muzzle_speed) && muzzle_speed > 0.0f)
            speed = muzzle_speed;
    }
    float unit_rate = game_f32_or_nan(FI(fire_speed_unit));
    if (!isfinite(unit_rate))
        unit_rate = 1.0f;
    speed = unit_rate * positive_or_one(speed_scale) * speed;

    markers_flight_t flight;
    float cal = game_f32_or_nan(FI(projectile_caliber_scale)) * caliber;
    flight.p[0] = gravity;
    cal = cal * cal;
    float area = game_f32_or_nan(FI(projectile_drag_area)) * cal;
    flight.p[1] = game_f32_or_nan(FI(projectile_drag_air)) * area * drag;
    flight.p[2] = game_f32_or_nan(FI(projectile_mass_scale)) * mass;
    flight.steps = substeps;
    if (!isfinite(flight.p[1]) || !isfinite(flight.p[2]) || !(speed > 0.0f))
        return;
    if (!projectile_drops(info, &flight, speed, lifetime))
        return;

    /* from the muzzle towards the point the weapon aims at */
    uint32_t unit = 0;
    rd_u32(AT(rec, record_engine_unit), &unit);
    uint32_t node = GFN(muzzle_node_of)(0, wid);
    if (unit == 0)
        return;
    float muzzle[3];
    if (!rd_vec3((const void*)GFN(unit_world_position)(unit, (int32_t)node), muzzle))
        return;
    uint8_t corrected = 0;
    uint64_t wkey = rd_u64_or0((const void*)rec);
    if (wkey) {
        uintptr_t aim = GFN(weapon_aim_record_find)(wkey);
        if (aim)
            rd_u8(AT(aim, weapon_aim_record_corrected), &corrected);
    }
    uintptr_t aim_rows = rd_ptr(AT(wdata, weapon_data_r1_at));
    if (!aim_rows)
        return;
    float target[3];
    uintptr_t target_at = FI(weapon_data_r1_stride) * (uint32_t)wrow + aim_rows +
                          (corrected ? FI(weapon_aim_corrected_point) : FI(weapon_aim_point));
    if (!rd_vec3((const void*)target_at, target))
        return;
    float dx = target[0] - muzzle[0], dy = target[1] - muzzle[1], dz = target[2] - muzzle[2];
    float l2 = dx * dx + dy * dy + dz * dz;
    if (!(l2 > 0.0f))
        return;
    float l = sqrtf(l2);
    float pos[3] = {muzzle[0], muzzle[1], muzzle[2]};
    float vel[3] = {speed * (dx / l), speed * (dy / l), speed * (dz / l)};
    if (flags & FU32(projectile_inherit_mask)) {
        float sv[3] = {0.0f, 0.0f, 0.0f};
        GFN(shooter_velocity_of)(0, sv, wid);
        for (int i = 0; i < 3; i++)
            if (isfinite(sv[i])) {
                vel[i] += sv[i];
                pos[i] += sv[i] / 60.0f;
            }
    }

    uintptr_t sys = rd_global(FI(projectile_system));
    if (!sys)
        return;
    uintptr_t filters = rd_ptr(AT(sys, projectile_filter_table));
    if (!filters)
        return;
    uint32_t bit = (uint32_t)FI(projectile_path_filter_bit) - 2;
    uintptr_t filter_at = (bit < 32 && ((flags >> bit) & 1)) ? (uintptr_t)FI(projectile_filter_default)
                                                             : FI(projectile_filter_base) + (uint32_t)(filter_index << 2);
    uint32_t filter;
    if (!rd_u32((const void*)(filters + filter_at), &filter))
        return;
    uint32_t player_unit = 0;
    uintptr_t player = entity_record(d->avatar);
    if (player)
        rd_u32(AT(player, record_engine_unit), &player_unit);
    uint64_t key = ((uint64_t)wid << 32) | ptype;
    if (arc_cache_reuse(key, pos, vel, lifetime))
        return;

    /* simulate in 1/60 s steps; the ground ray runs over the steps since the last miss, every step only
       after two misses in a row, when the round slows down, or at the end of its time or range */
    float start_pos[3], start_vel[3];
    copy3(start_pos, pos);
    copy3(start_vel, vel);
    float dist_limit = game_f32_or_nan(FI(projectile_distance_limit));
    float slow_ratio = game_f32_or_nan(FI(projectile_speed_floor));
    float from[3], prev[3];
    copy3(from, pos);
    copy3(prev, pos);
    copy3(g_arc.pts[g_arc.count++], pos);
    int committed = g_arc.count; /* points up to the last ray that missed */
    float t = 0.0f, travelled = 0.0f;
    int misses = 0;
    for (int i = 0;; i++) {
        if (i == 1200) {
            if (!g_arc.hit_found)
                return;
            break;
        }
        if (!projectile_step(&flight, pos, vel))
            return;
        t += 0.016666668f;
        travelled += dist3(pos, prev);
        int stop = 1, test = 1;
        if (lifetime > 0.0f && t >= lifetime) {
        } else if (isfinite(dist_limit) && travelled >= dist_limit) {
        } else {
            stop = isfinite(slow_ratio) ? sqrtf(vel[0] * vel[0] + vel[1] * vel[1] + vel[2] * vel[2]) / speed < slow_ratio
                                        : 0;
            if (!(misses > 1 || stop)) {
                misses++;
                test = 0;
            }
        }
        if (test) {
            float hit[3], normal[3];
            if (world_ray_between(filter, from, pos, player_unit, hit, normal)) {
                copy3(g_arc.hit, hit);
                copy3(g_arc.normal, normal);
                g_arc.hit_found = 1;
                g_arc.count = committed;
                break;
            }
            copy3(from, pos);
            misses = 0;
        }
        int n = g_arc.count;
        if ((i & 1) != 0 && n < MARKERS_ARC_POINTS) {
            copy3(g_arc.pts[n], pos);
            g_arc.count = n + 1;
        }
        if (stop) {
            copy3(g_arc.hit, pos);
            g_arc.normal[0] = 0.0f;
            g_arc.normal[1] = 0.0f;
            g_arc.normal[2] = 1.0f;
            break;
        }
        if (misses == 0)
            committed = g_arc.count;
        copy3(prev, pos);
    }
    if (g_arc.count < MARKERS_ARC_POINTS)
        copy3(g_arc.pts[g_arc.count++], g_arc.hit);
    float dist = dist3(g_arc.hit, muzzle);
    uint32_t kind_any = expire ? expire : impact;
    uint32_t kind = impact ? impact : kind_any;
    if (!g_arc.hit_found)
        kind = kind_any;
    g_arc.length = dist;
    g_arc.blast_kind = kind;
    g_arc.blast_owner = wid;
    g_arc.valid = 1;
    arc_cache_store(key, start_pos, start_vel, lifetime, 1);
    memcpy(&g_arc_cache.arc, &g_arc, sizeof g_arc);
    if (g_weapon_arc_logs++ == 0)
        bh_log("weapon arc: first arc worked out (%d points, lands %.1f m away)", g_arc.count, (double)dist);
}

/* ---- held grenade / beacon arc -------------------------------------------------------------------- */

static void throw_arc(void)
{
    int item = g_game.weapon.grenade;
    if (item == -1) {
        g_throw_fail_line = __LINE__;
        return;
    }
    uintptr_t rec = entity_record(item);
    uint64_t key = rd_u64_or0((const void*)rec);
    if (!key) {
        g_throw_fail_line = __LINE__;
        return;
    }
    uint32_t kind = 0;
    uintptr_t data = GFN(explosive_data_of)(rec);
    if (!data)
        data = GFN(explosive_data_by_key)(key);
    if (data) {
        rd_u32(AT(data, explosive_kind_at), &kind);
        if (kind == THROW_KIND_SKIP_A)
            return;
    }
    if (key == THROW_ITEM_SKIP_A || key == THROW_ITEM_SKIP_B || kind == THROW_KIND_SKIP_B)
        return;
    markers_throw_phys_t phys;
    uintptr_t throwable = 0;
    if (!throw_physics_lookup(key, &phys, &throwable))
        return;
    float pos[3], vel[3], fuse;
    uint32_t filter;
    if (!throw_launch_solve(pos, vel, &filter, &fuse, throwable))
        return;
    uint64_t ckey = (uint64_t)(uint32_t)item ^ key;
    if (arc_cache_reuse(ckey, pos, vel, fuse))
        return;
    float start_pos[3], start_vel[3];
    copy3(start_pos, pos);
    copy3(start_vel, vel);
    g_arc.blast_kind = kind;
    g_arc.blast_owner = (uint32_t)item;
    g_arc.show_range = 1;
    uint32_t unit = 0;
    uintptr_t player = entity_record(g_game.diver.avatar);
    if (player)
        rd_u32(AT(player, record_engine_unit), &unit);
    if (!arc_simulate(&phys, pos, vel, fuse, filter, unit))
        return;
    arc_cache_store(ckey, start_pos, start_vel, fuse, g_arc.valid);
    if (g_arc.valid)
        memcpy(&g_arc_cache.arc, &g_arc, sizeof g_arc);
    if (g_throw_arc_logs++ == 0)
        bh_log("throw arc: first arc worked out (%d points, lands %.1f m away)", g_arc.count, (double)g_arc.length);
}

static void find_arc(void)
{
    const BhDiver* d = &g_game.diver;
    if (exo_arc())
        return;
    if (d->aiming == 1 && d->throw_holding != 1)
        weapon_arc();
    else if (d->throw_holding == 1 && (d->aiming == 1 || d->throwing != 0))
        throw_arc();
}

/* Why there is no arc, at most every 5 s and once per reason in a row. */
static void log_no_arc(void)
{
    if (g_throw_fail_line != 0 && g_throw_fail_line != g_fail_line_logged &&
        (g_fail_log_time > g_game.hud.clock || g_game.hud.clock - g_fail_log_time > 5.0f)) {
        bh_log("throw arc: no arc (stopped at markers.c:%d)", g_throw_fail_line);
        g_fail_line_logged = g_throw_fail_line;
        g_fail_log_time = g_game.hud.clock;
    }
}

/* ---- throw range text ----------------------------------------------------------------------------- */

static void range_text_hide(double range)
{
    if (ui_alive(&g_ping_distance_box))
        ui_show(&g_ping_distance_box, 0);
    if (range == 0.0) {
        ui_destroy(&g_ping_distance_text);
        ui_destroy(&g_ping_distance_box);
        g_ping_distance_parent = 0;
    }
}

/* The distance to the landing point, shown there (kept on screen). */
static void range_text(double range)
{
    if (range == 0.0 || !g_game.hud.ready || !g_arc.valid || !g_arc.show_range) {
        range_text_hide(range);
        return;
    }
    uintptr_t cameras = rd_global(FI(camera_manager));
    uintptr_t cam = cameras ? rd_ptr((const void*)cameras) : 0;
    if (!cam) {
        range_text_hide(range);
        return;
    }
    float scr[3] = {0.0f, 0.0f, 2.0f};
    GFN(camera_world_to_screen)(scr, cam, g_arc.hit);
    if (!(scr[2] <= 1.0f)) { /* behind the camera */
        range_text_hide(range);
        return;
    }
    uint64_t size = GFN(screen_size)();
    float sw, sh;
    uint32_t bits = (uint32_t)size;
    memcpy(&sw, &bits, 4);
    bits = (uint32_t)(size >> 32);
    memcpy(&sh, &bits, 4);
    float scale = fminf(sw / FF(hud_design_width_0), sh / FF(hud_design_height_0));
    if (!(scale > 0.0f)) {
        range_text_hide(range);
        return;
    }
    float w = sw / scale, h = sh / scale;
    float mx = w / FF(ping_edge_width_div_0), my = h / FF(ping_edge_height_div_0);
    float x = fminf(fmaxf(scr[0] / scale, mx), w - mx);
    float y = fminf(fmaxf(scr[1] / scale, my), h - my);
    uintptr_t layer = FI(hud_marker_layer) + g_game.hud.hud;
    if (g_ping_distance_parent != layer || !ui_alive(&g_ping_distance_box)) {
        ui_destroy(&g_ping_distance_text);
        ui_destroy(&g_ping_distance_box);
        g_ping_distance_parent = layer;
        ui_in_context(layer, 0, ping_distance_build, NULL);
    }
    ui_pos(&g_ping_distance_box, x, y);
    ui_number(&g_ping_distance_text, FU32(ping_distance_count_arg), (uint32_t)(int)floorf(g_arc.length));
    ui_show(&g_ping_distance_box, 1);
}

/* ---- the arc, its blast and its landing marker ---------------------------------------------------- */

/* The flight path as 0.9 m dashes every 1.5 m, scrolling along at 2.5 m/s. */
static void draw_arc_path(void)
{
    float dt = isfinite(g_game.hud.dt) ? g_game.hud.dt : 0.016666668f;
    g_dash_phase = fmodf(dt * 2.5f + g_dash_phase, 1.5f);
    if (g_arc.count < 2)
        return;
    float offset = -g_dash_phase;
    for (int k = 1; k < g_arc.count; k++) {
        const float* a = g_arc.pts[k - 1];
        const float* b = g_arc.pts[k];
        float dx = b[0] - a[0], dy = b[1] - a[1], dz = b[2] - a[2];
        float l2 = dx * dx + dy * dy + dz * dz;
        if (!(l2 > 0.0f))
            continue;
        float len = sqrtf(l2), s = 0.0f, e;
        do {
            float m = fmodf(offset + s + 150.0f, 1.5f);
            float end = (m < 0.9f ? 0.9f : 1.5f) - m + s;
            e = len < end ? len : end;
            if (m < 0.9f) {
                float p0[3] = {s * dx / len + a[0], s * dy / len + a[1], dz * s / len + a[2]};
                float p1[3] = {e * dx / len + a[0], e * dy / len + a[1], dz * e / len + a[2]};
                GFN(line_object_add_line)(g_arc_lines.line[0], ARC_PATH_COLOUR, p0, p1);
            }
            s = e;
        } while (len > e);
        offset += len;
    }
}

/* The blast area at the landing point (outer and inner radius, scaled by the owner's modifiers). */
static void draw_arc_blast(void)
{
    uint32_t kind = g_arc.blast_kind;
    if (kind == 0 || kind >= FU32(explosion_kind_count))
        return;
    uintptr_t info = rd_ptr((const void*)(game_rva(FI(explosion_info_table)) + FI(explosion_info_stride) * kind));
    float inner, outer;
    if (!info || !rd_f32(AT(info, explosion_radius_inner), &inner) || !rd_f32(AT(info, explosion_radius_outer), &outer) ||
        !(outer > 0.0f))
        return;
    float scale = 1.0f, inner_scale = 1.0f;
    uintptr_t mods = rd_global(FI(explosion_modifier_table));
    if (mods) {
        float s = GFN(explosion_modifier_of)(mods, g_arc.blast_owner, FU32(explosion_scale_key));
        float is = GFN(explosion_modifier_of)(mods, g_arc.blast_owner, FU32(explosion_inner_scale_key));
        scale = positive_or_one(s);
        inner_scale = positive_or_one(is);
    }
    zone_draw_circle(1, g_arc.hit, outer * scale, inner_scale * inner * scale);
}

/* A ring (three circles) or four corner brackets on the ground where the arc lands; their size follows the
   camera distance. */
static void draw_landing_marker(int mode)
{
    uintptr_t line = g_arc_lines.line[1];
    float size = 0.12f;
    float eye[3] = {0.0f, 0.0f, 0.0f};
    uintptr_t cameras = rd_global(FI(camera_manager));
    if (cameras && rd_vec3((const void*)(cameras + FI(camera_eye_at)), eye))
        size = dist3(g_arc.hit, eye) * 0.012f;

    float n[3];
    float n2 = g_arc.normal[0] * g_arc.normal[0] + g_arc.normal[1] * g_arc.normal[1] +
               g_arc.normal[2] * g_arc.normal[2];
    if (n2 > 0.0f) {
        float nl = sqrtf(n2);
        n[0] = g_arc.normal[0] / nl;
        n[1] = g_arc.normal[1] / nl;
        n[2] = g_arc.normal[2] / nl;
    } else {
        n[0] = 0.0f / 1.0f;
        n[1] = 0.0f;
        n[2] = 1.0f;
    }

    if (mode == 1) {
        if (size > 0.0f)
            GFN(line_object_add_circle)(line, MARKER_COLOUR, g_arc.hit, size, n, 32);
        line = g_arc_lines.line[1];
        if (size * 1.08f > 0.0f)
            GFN(line_object_add_circle)(line, MARKER_COLOUR, g_arc.hit, size * 1.08f, n, 32);
        line = g_arc_lines.line[1];
        if (size * 0.18f > 0.0f)
            GFN(line_object_add_circle)(line, MARKER_COLOUR, g_arc.hit, size * 0.18f, n, 32);
        return;
    }

    /* corners: u across the slope, v = n x u up it */
    float h = sqrtf(n[0] * n[0] + n[1] * n[1]);
    int flat = 0.0001f > h;
    if (flat)
        h = 1.0f;
    float ux = (flat ? 1.0f : n[1]) / h, uy = (flat ? 0.0f : -n[0]) / h, uz = 0.0f / h;
    float vx = n[1] * uz - n[2] * uy;
    float vy = n[2] * ux - n[0] * uz;
    float vz = n[0] * uy - n[1] * ux;
    const float* c = g_arc.hit;
    for (int side = -1; side <= 1; side += 2) {
        float sx = (float)side * ux, sy = (float)side * uy, sz = (float)side * uz;
        float a[3] = {(sx - vx) * size + c[0], (sy - vy) * size + c[1], (sz - vz) * size + c[2]};
        float b[3] = {(sx + vx) * size + c[0], (sy + vy) * size + c[1], (sz + vz) * size + c[2]};
        float across[3] = {sx * -size * 0.5f, sy * -size * 0.5f, sz * -size * 0.5f};
        float a_across[3] = {a[0] + across[0], a[1] + across[1], a[2] + across[2]};
        float a_up[3] = {a[0] + vx * size * 0.5f, a[1] + vy * size * 0.5f, a[2] + vz * size * 0.5f};
        float b_across[3] = {b[0] + across[0], b[1] + across[1], b[2] + across[2]};
        float b_down[3] = {b[0] + vx * -size * 0.5f, b[1] + vy * -size * 0.5f, b[2] + -size * vz * 0.5f};
        GFN(line_object_add_line)(g_arc_lines.line[1], MARKER_COLOUR, a, a_across);
        GFN(line_object_add_line)(g_arc_lines.line[1], MARKER_COLOUR, a, a_up);
        GFN(line_object_add_line)(g_arc_lines.line[1], MARKER_COLOUR, b, b_across);
        GFN(line_object_add_line)(g_arc_lines.line[1], MARKER_COLOUR, b, b_down);
    }
}

/* ---- strike zones --------------------------------------------------------------------------------- */

/* The zone of the beacon in hand (or the EXO's), and the thrown beacons to watch until they lie still. */
static void held_beacon_zone(void)
{
    float radius, inner;
    uint32_t barrage;
    if (g_arc.valid && g_exo_stratagem != 0) {
        if (callzone_size_of(g_exo_stratagem, &radius, &inner, &barrage))
            zone_draw_circle(10, g_arc.hit, radius, inner);
        return;
    }
    int item = g_game.weapon.grenade;
    if (!(g_arc.valid && item != -1))
        return;
    uint32_t stratagem = beacon_kind_of(item, 1);
    if (!stratagem)
        return;
    if (callzone_size_of(stratagem, &radius, &inner, &barrage))
        zone_draw_circle(10, g_arc.hit, radius, inner);
    int slot = -1;
    for (int k = 0; k < 4; k++)
        if (g_beacons[k].id == (uint32_t)item)
            slot = k;
    if (slot < 0)
        for (int k = 0; k < 4; k++)
            if (g_beacons[k].id == 0) {
                slot = k;
                break;
            }
    if (slot < 0)
        return;
    BeaconWatch* w = &g_beacons[slot];
    if (w->id != (uint32_t)item) {
        memset(w->pos, 0, sizeof w->pos);
        w->still = 0;
        w->has_pos = 0;
        w->id = (uint32_t)item;
        w->stratagem = stratagem;
    }
}

/* A thrown beacon that lay still for 10 frames becomes a call zone. */
static void watch_beacons(void)
{
    for (int k = 0; k < 4; k++) {
        BeaconWatch* w = &g_beacons[k];
        if (w->id == 0 || w->id == (uint32_t)g_game.weapon.grenade)
            continue;
        float p[3];
        if (!beacon_kind_of((int)w->id, 1) || !entity_position((int)w->id, p)) {
            w->id = 0;
            continue;
        }
        if (w->has_pos && dist3(p, w->pos) < 0.05f) {
            int n = w->still++;
            copy3(w->pos, p);
            w->has_pos = 1;
            if (n >= 9)
                callzone_add(w->stratagem, p);
            continue;
        }
        w->still = 0;
        copy3(w->pos, p);
        w->has_pos = 1;
    }
}

/* Called beacons from the game's comms ring (zones "mine only": the local diver's). */
static void comms_beacons(int zones_mode)
{
    uintptr_t comms;
    uint32_t first, last;
    if (!comms_ring(&comms, &first, &last))
        return;
    uint32_t ring = FU32(comms_ring_mask) + 1;
    for (uint32_t i = 0; i < (last - first) % ring; i++) {
        uintptr_t e = comms + FI(comms_at) + FI(comms_stride) * ((first + i) % ring);
        uint32_t kind, owner, beacon;
        float elapsed, lifetime, p[3];
        if (!rd_u32(AT(e, comms_kind), &kind) || kind != FU32(comms_call_kind))
            continue;
        if (!rd_f32(AT(e, comms_elapsed), &elapsed) || !rd_f32(AT(e, comms_lifetime), &lifetime) ||
            !(lifetime > elapsed))
            continue;
        if (!rd_u32(AT(e, comms_owner), &owner))
            continue;
        if (zones_mode == 1 && owner != (uint32_t)g_game.diver.avatar)
            continue;
        if (!rd_u32(AT(e, marker_beacon), &beacon) || !rd_vec3(AT(e, comms_point), p))
            continue;
        uint32_t stratagem = beacon_kind_of((int)beacon, 0);
        if (stratagem)
            callzone_add(stratagem, p);
    }
}

/* The eagle strike of the beacon in hand, laid along the throw. */
static void held_eagle_preview(void)
{
    int item = g_game.weapon.grenade;
    if (!g_arc.valid || g_arc.count <= 0 || (~(uint32_t)item | g_exo_stratagem) == 0)
        return;
    uint32_t stratagem = g_exo_stratagem;
    if (stratagem == 0) {
        stratagem = beacon_kind_of(item, 1);
        if (!stratagem)
            return;
    }
    if (stratagem != g_preview_stratagem) {
        g_preview_stratagem = stratagem;
        g_preview_ok = eagle_strike_info(stratagem_delivery_key(stratagem), &g_preview_eagle);
    }
    if (!g_preview_ok)
        return;
    float dx = g_arc.hit[0] - g_arc.pts[0][0], dy = g_arc.hit[1] - g_arc.pts[0][1];
    float l2 = dx * dx + dy * dy;
    if (!(l2 > 0.0f))
        return;
    float l = sqrtf(l2);
    dx /= l;
    dy /= l;
    float a = FF(eagle_degrees_0) * g_preview_eagle.heading;
    float c = cosf(a), s = sinf(a);
    float fx = dx * c - dy * s, fy = dy * c + dx * s;
    markers_zone_t z;
    if (!eagle_strike_zone(&g_preview_eagle, g_arc.hit, fx, fy, -fx, -fy, &z))
        return;
    if (z.is_rect != 0 && g_preview_eagle.mode != (int32_t)FI(eagle_strafing_mode))
        z.heading += 3.1415927f;
    zone_draw(20, &z);
}

/* The entities of the running barrages (up to 32), then of the eagles in flight (up to 16). */
static void strike_entities(uint32_t ids[48], int* barrages, int* eagles)
{
    int nb = 0, ne = 0;
    uint32_t count, cap;
    uintptr_t m = rd_global(FI(bombardment_manager));
    if (m) {
        uintptr_t recs = rd_ptr(AT(m, bombardment_records));
        if (recs && rd_u32(AT(m, bombardment_count), &count) && rd_u32(AT(m, bombardment_capacity), &cap) &&
            count - 1 < cap)
            for (uint32_t k = 0;; k++) {
                uintptr_t r = rd_ptr((const void*)(recs + (uint32_t)(k * 8)));
                if (r && rd_u32(AT(r, bombardment_entity_id), &ids[nb]))
                    nb++;
                if (k + 1 >= count || nb >= 32)
                    break;
            }
    }
    m = rd_global(FI(eagle_manager));
    if (m) {
        uintptr_t recs = rd_ptr(AT(m, eagle_records));
        if (recs && rd_u32(AT(m, eagle_count), &count) && rd_u32(AT(m, eagle_capacity), &cap) && count - 1 < cap)
            for (uint32_t k = 0;; k++) {
                uintptr_t r = rd_ptr((const void*)(recs + (uint32_t)(k * 8)));
                if (r && rd_u32(AT(r, eagle_entity_id), &ids[nb + ne]))
                    ne++;
                if (k + 1 >= count || ne >= 16)
                    break;
            }
    }
    *barrages = nb;
    *eagles = ne;
}

/* A shell's landing: a ring (barrage, coloured by whether you stand in it) or the blast circle (eagle bomb);
   call zones it lands near count as still being shelled. */
static void shell_draw(uint32_t slot, const ShellTrack* tr, int eagle_bomb)
{
    float now = g_game.hud.clock;
    for (int k = 0; k < MARKERS_CALLZONES; k++) {
        markers_callzone_t* z = &g_callzones[k];
        if (!z->active)
            continue;
        float dx = tr->pos[0] - z->pos[0], dy = tr->pos[1] - z->pos[1];
        float rr = z->radius + 5.0f;
        if (rr * rr >= dx * dx + dy * dy)
            z->called_time = now; /* (last time a shell of it was seen) */
    }
    float r = tr->outer;
    int id = (int)slot * 2 + 1000;
    if (eagle_bomb) {
        zone_draw_circle(id, tr->pos, r, tr->inner);
        return;
    }
    uint64_t texture = SHELL_TEXTURE_OUTSIDE;
    if (g_aim.valid) {
        float dx = g_aim.pos[0] - tr->pos[0], dy = g_aim.pos[1] - tr->pos[1];
        if (r * r >= dx * dx + dy * dy && r >= fabsf(g_aim.pos[2] - tr->pos[2]))
            texture = SHELL_TEXTURE_INSIDE;
    }
    ground_place(id, tr->pos, r + r, r + r, 0.0f, texture);
}

typedef struct ShellScan {
    uintptr_t sys;
    const uint32_t* ids;
    int n;              /* ids */
    int barrages;       /* ids[0..barrages) are barrages, the rest eagles */
    int zones_mode;
    uint64_t mine;      /* zones "mine only": the local player's key */
    uintptr_t mods;     /* explosion modifier table */
    uint32_t filter;
    int budget;         /* landings worked out this frame, at most 8 */
} ShellScan;

/* One live projectile of the pool: is it a barrage shell or an eagle bomb, and where does it land? */
static void shell_frame(ShellScan* sc, uint32_t slot)
{
    uintptr_t sys = sc->sys;
    uint32_t src, origin = 0;
    if (!rd_u32((const void*)(FI(projectile_pool_source_stride) * slot + FI(projectile_pool_source) + sys), &src))
        return;
    uintptr_t meta = FI(projectile_pool_meta_stride) * slot + FI(projectile_pool_meta) + sys;
    rd_u32(AT(meta, projectile_pool_origin), &origin);
    if (sc->n < 1)
        return;
    int j = -1;
    for (int k = 0; k < sc->n && j < 0; k++) {
        if (sc->ids[k] == origin)
            j = k;
        if (sc->ids[k] == src)
            j = k;
    }
    if (j < 0)
        return;
    int eagle = -1, eagle_bomb = 0;
    if (j >= sc->barrages) {
        for (int k = 0; k < 16; k++)
            if (g_eagles[k].id != 0 && g_eagles[k].id == sc->ids[j])
                eagle = k;
        if (eagle >= 0) {
            EagleWatch* e = &g_eagles[eagle];
            e->bombs_seen = 1;
            e->bomb_time = g_game.hud.clock;
            eagle_bomb = 1;
            if (e->settled && e->zone.is_rect)
                return; /* a strafing run's zone is drawn whole */
        }
    }
    if (sc->zones_mode == 1) {
        uint64_t owner;
        if (!rd_u64((const void*)meta, &owner) || owner != sc->mine)
            return;
    }
    ShellTrack* tr = &g_shells[slot];
    if (tr->id_plus1 != src + 1) {
        tr->id_plus1 = src + 1;
        tr->resolved = 0;
        tr->hit_count = 0;
        tr->has_hit = 0;
    } else if (tr->resolved) {
        shell_draw(slot, tr, eagle_bomb);
        return;
    }
    if (sc->budget <= 0)
        return;
    sc->budget--;

    /* fly it on, testing the ground every 3 steps; the landing counts once 4 predictions agree */
    uintptr_t motion = FI(projectile_pool_motion_stride) * slot + FI(projectile_pool_motion) + sys;
    float pos[3], vel[3];
    markers_flight_t flight;
    if (!motion || !rd_vec3((const void*)motion, pos) ||
        !rd_vec3((const void*)(FI(projectile_record_velocity) + motion), vel) ||
        !rd_f32(AT(motion, projectile_live_gravity), &flight.p[0]) ||
        !rd_f32(AT(motion, projectile_live_drag), &flight.p[1]) ||
        !rd_f32(AT(motion, projectile_live_mass), &flight.p[2]) ||
        !rd_u32(AT(motion, projectile_live_substeps), &flight.steps)) {
        tr->hit_count = 0;
        tr->has_hit = 0;
        return;
    }
    float prev[3];
    copy3(prev, pos);
    for (int k = 1; k <= 1800; k++) {
        if (!projectile_step(&flight, pos, vel))
            break;
        if (k % 3 != 0)
            continue;
        float dx = pos[0] - prev[0], dy = pos[1] - prev[1], dz = pos[2] - prev[2];
        float l2 = dx * dx + dy * dy + dz * dz;
        if (l2 > 0.0f) {
            float l = sqrtf(l2);
            float dir[3] = {dx / l, dy / l, dz / l};
            float hit[3], normal[3];
            if (world_ray_nearest(sc->filter, prev, dir, l, 0, hit, normal)) {
                if (!tr->has_hit || !(dist3(hit, tr->hit) < 0.5f)) {
                    tr->hit_count = 0;
                    tr->has_hit = 1;
                    copy3(tr->hit, hit);
                    return;
                }
                int agreed = tr->hit_count++;
                copy3(tr->hit, hit);
                tr->has_hit = 1;
                if (agreed < 3)
                    return;
                uint32_t expire = 0, impact = 0, cluster;
                rd_u32(AT(meta, projectile_pool_expire), &expire);
                rd_u32(AT(meta, projectile_pool_impact), &impact);
                float outer, inner;
                if (!explosion_radii(expire ? expire : impact, &outer, &inner, &cluster) || cluster != 0)
                    return;
                if (sc->mods) {
                    float s = GFN(explosion_modifier_of)(sc->mods, src, FU32(explosion_scale_key));
                    if (s > 0.0f && isfinite(s)) {
                        outer *= s;
                        inner *= s;
                    }
                }
                copy3(tr->pos, tr->hit);
                tr->outer = outer;
                tr->inner = inner;
                tr->resolved = 1;
                if (g_eagle_logs < 8 && eagle_bomb) {
                    g_eagle_logs++;
                    float ex = tr->hit[0] - g_eagles[eagle].zone.pos[0], ey = tr->hit[1] - g_eagles[eagle].zone.pos[1];
                    bh_log("eagle strike: a bomb will land %.1f m from the target (blast %.1f m)",
                           (double)sqrtf(ex * ex + ey * ey), (double)outer);
                }
                shell_draw(slot, tr, eagle_bomb);
                return;
            }
        }
        copy3(prev, pos);
    }
    tr->hit_count = 0;
    tr->has_hit = 0;
}

/* Barrage shells and eagle bombs in flight, newest first. Returns the number of running barrages. */
static int strike_shells(int zones_mode)
{
    uint32_t ids[48];
    int nb, ne;
    strike_entities(ids, &nb, &ne);
    uintptr_t sys = rd_global(FI(projectile_system));
    uint32_t cap = (uint32_t)FI(projectile_pool_capacity);
    int n = nb + ne;
    if (n == 0 || !sys || cap > SHELL_SLOTS)
        return nb;
    uint32_t count, cursor;
    if (!rd_u32(AT(sys, projectile_pool_count), &count) || !rd_u32(AT(sys, projectile_pool_cursor), &cursor) ||
        count > cap)
        return nb;
    uintptr_t filters = rd_ptr(AT(sys, projectile_filter_table));
    ShellScan sc = {sys, ids, n, nb, zones_mode, 0, 0, 0, 8};
    if (!filters || !rd_u32(AT(filters, projectile_filter_default), &sc.filter))
        return nb;
    sc.mine = zones_mode == 1 ? game_local_stratagem_key() : 0;
    sc.mods = rd_global(FI(explosion_modifier_table));
    if (cap == 0 || (int)count <= 0)
        return nb;
    int seen = 0;
    for (uint32_t i = 0;;) {
        uint32_t slot = (~i + cap + cursor) % cap;
        uint16_t state;
        if (!rd_u16((const void*)(FI(projectile_pool_states) + sys + FI(projectile_pool_state_stride) * slot), &state) ||
            !(FU32(projectile_pool_active) & state)) {
            g_shells[slot].id_plus1 = 0;
        } else {
            shell_frame(&sc, slot);
            seen++;
        }
        i++;
        if (i >= cap || !(seen < (int)count))
            break;
    }
    return nb;
}

/* The call zones (callzone_add): a fresh one shows for 0.25 s after it was last seen; a barrage's stays while
   barrages run and it was seen in the last 12 s or shelled in the last 4 s. */
static void draw_call_zones(int barrages)
{
    for (int k = 0; k < MARKERS_CALLZONES; k++) {
        markers_callzone_t* z = &g_callzones[k];
        if (!z->active)
            continue;
        float now = g_game.hud.clock;
        float age = now - z->seen_time;
        int keep = 0;
        if (barrages != 0 && z->barrage != 0)
            keep = now - z->called_time < 4.0f || age < 12.0f;
        if ((0.0f <= age && age < 0.25f) || keep)
            zone_draw_circle(100 + 2 * k, z->pos, z->radius, z->inner);
        else
            z->active = 0;
    }
}

/* An eagle's zone counts once four in a row agree (same place within 0.5 m, heading within 0.05 rad).
   1: it settled just now. */
static int eagle_settle(EagleWatch* w, uint32_t i, uintptr_t replicas)
{
    uintptr_t rep = FI(eagle_replica_stride) * i + replicas;
    float target[3], origin[2];
    if (!rd_vec3((const void*)(FI(eagle_plan_target) + rep), target) ||
        !rd_f32(AT(rep, eagle_pattern_origin), &origin[0]) ||
        !rd_f32((const void*)(rep + FI(eagle_pattern_origin) + 4), &origin[1]))
        return 0;
    float dx = target[0] - origin[0], dy = target[1] - origin[1];
    float l = sqrtf(dx * dx + dy * dy);
    markers_zone_t z;
    if (!(l > 0.5f) || !isfinite(l) || !eagle_strike_zone(&w->pattern, target, dx / l, dy / l, dx / l, dy / l, &z)) {
        w->settle_count = 0;
        return 0;
    }
    float turn = remainderf(z.heading - w->candidate.heading, 6.2831855f);
    if (!w->candidate.valid || !(dist3(z.pos, w->candidate.pos) < 0.5f) || !(fabsf(turn) < 0.05f)) {
        w->settle_count = 0;
        w->candidate = z;
        return 0;
    }
    int n = w->settle_count++;
    w->candidate = z;
    if (n < 3)
        return 0;
    w->zone = z;
    w->settled = 1;
    return 1;
}

/* Eagle strikes in flight: their zone while they run (strafing runs: until 0.6 s after their last bomb), and a
   log line about each once it is gone. */
static void eagle_runs(int zones_mode)
{
    uint32_t count = 0;
    uintptr_t rows = 0, runtime = 0, replicas = 0;
    uintptr_t m = rd_global(FI(eagle_manager));
    if (m)
        rows = rd_ptr(AT(m, eagle_records));
    if (rows) {
        uint32_t cap;
        if (rd_u32(AT(m, eagle_count), &count) && rd_u32(AT(m, eagle_capacity), &cap) && count <= 16 && count <= cap) {
            if (count != 0) {
                runtime = rd_ptr(AT(m, eagle_runtime));
                replicas = rd_ptr(AT(m, eagle_replica_rows));
            }
        } else {
            count = 0;
        }
    }
    uintptr_t attackers = 0;
    uint64_t mine = 0;
    if (zones_mode == 1) {
        attackers = rd_global(FI(attack_owner_manager));
        mine = game_local_stratagem_key();
    }
    uintptr_t mods = rd_global(FI(explosion_modifier_table));
    uint32_t seen[16];
    int n_seen = 0;
    if (count != 0 && runtime && replicas)
        for (uint32_t i = 0; i < count; i++) {
            uintptr_t e = rd_ptr((const void*)(rows + (uint32_t)(i * 8)));
            uint32_t id;
            if (!e || !rd_u32(AT(e, eagle_entity_id), &id))
                continue;
            seen[n_seen++] = id;
            if (zones_mode == 1 && (!attackers || GFN(attack_owner_of)(attackers, id) != mine))
                continue;
            uint8_t started = 1, progressing = 0;
            uintptr_t rt = FI(eagle_runtime_stride) * i + runtime;
            rd_u8(AT(rt, eagle_started), &started);
            rd_u8(AT(rt, eagle_progressing), &progressing);
            int s = -1;
            for (int k = 0; k < 16; k++)
                if (g_eagles[k].id == id)
                    s = k;
            if (s < 0) {
                for (int k = 0; k < 16; k++)
                    if (g_eagles[k].id == 0) {
                        s = k;
                        break;
                    }
                if (s < 0)
                    continue;
                EagleWatch* w = &g_eagles[s];
                memset((char*)w + 4, 0, sizeof *w - 4);
                w->id = id;
                w->drawable = eagle_strike_info(rd_u64_or0((const void*)e), &w->pattern);
                if (((uint8_t)w->drawable & (mods != 0)) == 1) {
                    float sc = GFN(explosion_modifier_of)(mods, id, FU32(explosion_scale_key));
                    float isc = GFN(explosion_modifier_of)(mods, id, FU32(explosion_inner_scale_key));
                    if (isfinite(sc) && sc > 0.0f) {
                        w->pattern.outer *= sc;
                        w->pattern.inner *= sc;
                    }
                    if (isfinite(isc) && isc > 0.0f)
                        w->pattern.inner *= isc;
                }
            }
            EagleWatch* w = &g_eagles[s];
            if (!w->drawable)
                continue;
            if (!w->settled && !eagle_settle(w, i, replicas))
                continue;
            int recent; /* only while its bombs fall (strafing runs) */
            if (progressing == 0 && started != 0) {
                if (!w->bombs_seen)
                    continue;
                recent = 1;
            } else {
                recent = w->bombs_seen != 0;
            }
            if (recent && (g_game.hud.clock - w->bomb_time > 0.6f || !w->zone.is_rect))
                continue;
            zone_draw(6000 + s * 2, &w->zone);
        }

    for (int k = 0; k < 16; k++) {
        EagleWatch* w = &g_eagles[k];
        if (w->id == 0)
            continue;
        int still_there = 0;
        for (int j = 0; j < n_seen; j++)
            if (seen[j] == w->id)
                still_there = 1;
        if (still_there)
            continue;
        if (g_eagle_logs < 8) {
            g_eagle_logs++;
            if (!w->drawable) {
                bh_log("eagle strike: an eagle this mod does not draw (not a bomb pattern or strafing run)");
            } else {
                const char* shape = !w->settled ? "never settled," : w->zone.is_rect ? "run" : "circle";
                bh_log("eagle strike: %s %.1f x %.1f m, heading %.0f deg, %s; its bombs were %sseen", shape,
                       (double)w->zone.length, (double)w->zone.width, (double)(w->zone.heading * 57.29578f),
                       w->pattern.mode == (int32_t)FI(eagle_strafing_mode) ? "strafing" : "bomb pattern",
                       w->bombs_seen ? "" : "not ");
            }
        }
        w->id = 0;
    }
}

/* ---- the frame ------------------------------------------------------------------------------------ */

/* Everything off, or no world / diver: drop what is shown. */
static void markers_off(void)
{
    arc_lines_release();
    ground_clear();
    if (ui_alive(&g_ping_distance_box))
        ui_show(&g_ping_distance_box, 0);
    ui_destroy(&g_ping_distance_text);
    ui_destroy(&g_ping_distance_box);
    g_ping_distance_parent = 0;
    g_arc.valid = 0;
}

/* The two line objects (0: dashed path, 1: markers) of this world. 0: the game would not make them. */
static int arc_lines_ready(uintptr_t world)
{
    if (g_arc_lines.world == world && g_arc_lines.line[0] && g_arc_lines.line[1])
        return 1;
    if (g_arc_lines.world && g_arc_lines.world != world) {
        g_arc_lines.line[0] = 0;
        g_arc_lines.line[1] = 0;
        g_arc_lines.extra = 0;
    }
    g_arc_lines.world = world;
    g_arc_lines.line[0] = GFN(line_object_create)(world, 0, 0);
    g_arc_lines.line[1] = GFN(line_object_create)(world, 1, 0);
    return g_arc_lines.line[0] && g_arc_lines.line[1];
}

void markers_frame(const BhSelfPanel* panel)
{
    (void)panel;
    world_pings_frame();
    int arc_mode = (int)g_set.marker_arc;
    int impact_mode = (int)g_set.marker_impact;
    double range = g_set.marker_throw_range;
    int zones_mode = (int)g_set.marker_call_zones;
    uintptr_t world = 0;
    uintptr_t scenes = rd_global(FI(hud_scene_manager));
    if (scenes)
        world = rd_ptr(AT(scenes, game_world_at));
    int drawing = arc_mode != 0 || impact_mode != 0 || zones_mode != 0;
    if ((!drawing && range == 0.0) || !g_game.hud.ready || !world || !g_game.diver.active) {
        markers_off();
        return;
    }

    g_aim.valid = entity_position(g_game.diver.avatar, g_aim.pos);
    ground_begin(world);
    g_throw_fail_line = 0;
    g_arc.valid = 0;
    g_arc.count = 0;
    g_arc.hit_found = 0;
    g_arc.blast_kind = 0;
    g_arc.blast_owner = 0xffffffffu;
    g_arc.show_range = 0;
    g_exo_stratagem = 0;
    if (g_game.diver.switching != 1)
        find_arc();
    log_no_arc();
    range_text(range);

    if (!drawing) {
        arc_lines_release();
        ground_fade(g_game.hud.clock);
        return;
    }
    if (!arc_lines_ready(world)) {
        bh_log("markers: the game would not make a line object");
        arc_lines_release();
        ground_fade(g_game.hud.clock);
        return;
    }
    GFN(line_object_reset)(g_arc_lines.line[0]);
    GFN(line_object_reset)(g_arc_lines.line[1]);

    if (g_arc.valid) {
        if ((unsigned)(arc_mode - 1) < 2) /* arc and blast, arc only */
            draw_arc_path();
        if ((arc_mode & ~2) == 1) /* arc and blast, blast only */
            draw_arc_blast();
        if (impact_mode != 0)
            draw_landing_marker(impact_mode);
    }
    if (zones_mode != 0) {
        held_beacon_zone();
        watch_beacons();
        comms_beacons(zones_mode);
        held_eagle_preview();
        int barrages = strike_shells(zones_mode);
        draw_call_zones(barrages);
        eagle_runs(zones_mode);
    }
    ground_fade(g_game.hud.clock);
    GFN(line_object_dispatch)(world, g_arc_lines.line[0]);
    GFN(line_object_dispatch)(world, g_arc_lines.line[1]);
}
