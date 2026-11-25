/* Beelzebub's Better Hud: world markers, part 2: the throw arc and the parts dispatchers.
 *
 * The throw arc: throw_physics_lookup() reads a throwable's flight physics, throw_launch_solve()
 * works out where and how fast it leaves the hand, arc_simulate() flies it in 1/60 s frames until a
 * ground ray hits; markers.c draws the result. g_throw_fail_line records where the last attempt
 * gave up (a line number in markers.c).
 */
#include <math.h>
#include <string.h>

#include "markers_world.h"
#include "markers.h"
#include "parts.h"
#include "reticle.h"

#define FRAME_DT 0.016666668f /* one 60 Hz frame */

/* ---- globals -------------------------------------------------------------------------------------- */
markers_arc_t g_arc;
markers_aim_t g_aim;
markers_arc_lines_t g_arc_lines;
ui_widget g_ping_distance_box;
ui_widget g_ping_distance_text;
uint64_t g_ping_distance_parent;
int32_t g_throw_fail_line;
static uint32_t s_ray_hits[0x200];                      /* the game's raycast hit records */

/* projectile_drops() results: does a projectile fired at this speed drop 1.2 m by 100 m? */
static struct {
    int64_t key;
    float speed;
    uint32_t drops;
} s_drop_cache[16];
static int32_t s_drop_cache_next;

static float s_flight_buf[256];                         /* projectile record for the flight step */

/* throw_physics_lookup() cache for the last item asked about */
static struct {
    uint64_t item;
    int32_t ok;
    uint16_t motion[2];
    int32_t has_second;
    float switch_time;
    uintptr_t throwable;
} s_phys;

markers_arc_cache_t g_arc_cache;

/* ---- arc lines, distance text --------------------------------------------------------------------- */

/* let the game free the two arc line objects. */
void arc_lines_release(void)
{
    if (g_arc_lines.world) {
        for (int i = 0; i < 2; i++) {
            uintptr_t line = g_arc_lines.line[i];
            if (!line)
                continue;
            GFN(line_object_reset)(line);
            GFN(line_object_dispatch)(g_arc_lines.world, line);
            GFN(line_object_destroy)(g_arc_lines.world, line);
        }
    }
    memset(&g_arc_lines, 0, sizeof g_arc_lines);
}

/* a call zone circle (ring id) and, when it is clearly smaller, its inner circle (id+1);
 * each in its "you are inside" colour when the aim point is in it. */
void zone_draw_circle(int id, const float pos[3], float radius, float inner)
{
    if (!(radius > 0.0f))
        return;

    uint64_t colour = 0xf0ea00296e17429cull;
    if (g_aim.valid) {
        float dx = g_aim.pos[0] - pos[0], dy = g_aim.pos[1] - pos[1];
        if (radius * radius >= dx * dx + dy * dy && radius >= fabsf(g_aim.pos[2] - pos[2]))
            colour = 0x43d981e210513663ull;
    }
    ground_place(id, pos, radius + radius, radius + radius, 0.0f, colour);

    if (inner > 0.0f && radius * 0.95f > inner) {
        colour = 0xe8ed1ba7d118f52bull;
        if (g_aim.valid) {
            float dx = g_aim.pos[0] - pos[0], dy = g_aim.pos[1] - pos[1];
            if (inner * inner >= dx * dx + dy * dy && inner >= fabsf(g_aim.pos[2] - pos[2]))
                colour = 0xe04c58431ba6c1bdull;
        }
        ground_place(id + 1, pos, inner + inner, inner + inner, 0.0f, colour);
    }
}

/* drop everything the world markers hold (mission end, unload). */
void markers_world_reset(void)
{
    arc_lines_release();
    ground_clear();
    ui_destroy(&g_ping_distance_text);
    ui_destroy(&g_ping_distance_box);
    g_ping_distance_parent = 0;
    world_pings_reset();
    g_arc.valid = 0;
}

/* ui callback: build the ping distance box and its text under g_ping_distance_parent. */
void ping_distance_build(void* unused)
{
    (void)unused;
    ui_widget parent;
    memset(&parent, 0, sizeof parent);
    parent.obj = g_ping_distance_parent;
    parent.live = 1;

    if (!ui_make_container(&g_ping_distance_box))
        return;
    ui_size(&g_ping_distance_box, 0.0f, 0.0f);
    ui_attach(&parent, &g_ping_distance_box);
    if (!ui_make_label(&g_ping_distance_text, (int)FI(ping_distance_font), (int)FI(world_text_flat),
                       (int)FI(world_text_style), (int)FI(ping_distance_template)))
        return;
    ui_attach(&g_ping_distance_box, &g_ping_distance_text);
    ui_anchor(&g_ping_distance_text, 0.5f, 0.5f);
    ui_pivot(&g_ping_distance_text, 0.5f, 0.5f);
    ui_pos(&g_ping_distance_text, 0.0f, -30.0f);
    ui_layer(&g_ping_distance_text, (int)FI(ping_distance_layer));
    ui_color(&g_ping_distance_text, 1.0f, 1.0f, 1.0f);
}

/* an entity's world position (its unit's root node). */
bool entity_position(int entity, float out[3])
{
    if (entity == -1)
        return false;
    uintptr_t rec = entity_record(entity);
    if (!rec)
        return false;
    uint32_t unit = 0;
    if (!rd_u32(AT(rec, record_engine_unit), &unit) || unit == 0)
        return false;
    const float* p = (const float*)GFN(unit_world_position)(unit, 0);
    if (!p)
        return false;
    return rd_f32(p, &out[0]) && rd_f32(p + 1, &out[1]) && rd_f32(p + 2, &out[2]);
}

/* ---- throw physics -------------------------------------------------------------------------------- */

/* the motion index of the physics actor named actor_name in a physics resource. */
static bool physics_actor_motion(uintptr_t resource, uint32_t actor_name, uint16_t* motion)
{
    int32_t block = 0;
    if (!rd_i32(AT(resource, physics_actor_block), &block))
        return false;
    uintptr_t base = resource + (intptr_t)block;
    uint32_t count = 0;
    if (!rd_u32(AT(base, physics_actor_count), &count) || count - 1 >= 0x100)
        return false;
    for (uint32_t i = 0; i < count; i++) {
        int32_t rel = 0;
        if (!rd_i32((const void*)(base + FI(physics_actor_entries) + 4 * (uintptr_t)i), &rel))
            return false;
        uintptr_t actor = base + (intptr_t)rel;
        uint32_t name = 0;
        if (rd_u32(AT(actor, physics_actor_name), &name) && name == actor_name) {
            uint32_t tmpl = 0;
            if (!rd_u32(AT(actor, physics_actor_template), &tmpl))
                return false;
            uintptr_t t = GFN(physics_template_of)(tmpl);
            if (!t)
                return false;
            return rd_u16(AT(t, physics_template_motion), motion);
        }
    }
    return false;
}

/* one motion stage from the game's motion library. */
static int motion_params(uint32_t motion, const float gravity[3], markers_motion_t* out)
{
    uintptr_t lib = rd_ptr((const void*)exe_rva(FI(physics_motion_library)));
    if (!lib)
        return 0;
    uintptr_t rows = rd_ptr(AT(lib, physics_motion_rows));
    if (!rows)
        return 0;
    uintptr_t row = rows + FI(physics_motion_stride) * (uintptr_t)(motion & 0xffff);
    float g = 0.0f;
    if (!rd_f32(AT(row, physics_motion_gravity), &g) || !rd_f32(AT(row, physics_motion_speed), &out->max_speed) ||
        !rd_f32(AT(row, physics_motion_damping), &out->damping))
        return 0;
    out->accel[0] = gravity[0] * g;
    out->accel[1] = gravity[1] * g;
    out->accel[2] = g * gravity[2];
    return 1;
}

/* the flight physics of the thrown item (cached per item). *throwable: its throwable
 * record. 0: unknown (g_throw_fail_line says why). */
int throw_physics_lookup(uint64_t item, markers_throw_phys_t* out, uintptr_t* throwable)
{
    if (s_phys.item != item) {
        s_phys.ok = 0;
        s_phys.motion[0] = s_phys.motion[1] = 0;
        s_phys.has_second = 0;
        s_phys.switch_time = 0.0f;
        s_phys.throwable = 0;
        s_phys.item = item;

        uintptr_t thr = GFN(throwable_find)(item);
        uintptr_t comp = GFN(unit_component_by_key)(item);
        uint64_t name = 0;
        if (comp && thr && rd_u64(AT(comp, unit_component_name), &name) && name) {
            uintptr_t res = GFN(physics_resource_by_name)(FU32(physics_resource_kind), name);
            uint32_t actor = 0;
            if (res && rd_u32(AT(thr, physics_actor_name), &actor) &&
                physics_actor_motion(res, actor, &s_phys.motion[0])) {
                s_phys.ok = 1;
                s_phys.throwable = thr;
                uint32_t next = 0;
                float t = 0.0f;
                if (rd_u32(AT(thr, physics_next_actor), &next) && next != 0 &&
                    rd_f32(AT(thr, physics_actor_time), &t) && t > 0.0f) {
                    if (!physics_actor_motion(res, next, &s_phys.motion[1])) {
                        s_phys.ok = 0; /* a second stage we cannot read: no arc at all */
                    } else {
                        s_phys.has_second = 1;
                        s_phys.switch_time = t;
                    }
                }
            }
        }
    }

    if (!s_phys.ok) {
        g_throw_fail_line = 0x62;
        return 0;
    }
    *throwable = s_phys.throwable;

    uintptr_t qworld = rd_global(FI(physics_query_world));
    if (qworld) {
        uint32_t idx = GFN(physics_world_index)(qworld);
        if (idx != 0xffffffffu && idx != g_game.hud.invalid_id) {
            int fail = 0x69;
            uintptr_t world = rd_ptr((const void*)exe_rva(FI(physics_world_stride) * (uintptr_t)idx + FI(physics_worlds)));
            const float* g = world ? (const float*)AT(world, physics_gravity_at) : NULL;
            float gravity[3];
            if (world && g && rd_f32(g, &gravity[0]) && rd_f32(g + 1, &gravity[1]) && rd_f32(g + 2, &gravity[2])) {
                if (rd_u32(AT(world, physics_steps_at), &out->steps) && out->steps - 0x41u >= 0xffffffc0u) {
                    if (!motion_params(s_phys.motion[0], gravity, &out->m[0])) {
                        fail = 0x6a;
                    } else {
                        out->has_second = s_phys.has_second;
                        out->switch_time = s_phys.switch_time;
                        if (!s_phys.has_second)
                            return 1;
                        if (motion_params(s_phys.motion[1], gravity, &out->m[1]))
                            return 1;
                        fail = 0x6c;
                    }
                }
            }
            g_throw_fail_line = fail;
            return 0;
        }
    }
    g_throw_fail_line = 0x66;
    return 0;
}

/* ---- launch --------------------------------------------------------------------------------------- */

/* where the throw leaves the hand (pos) and its starting velocity (vel), the raycast
 * filter of its projectile and how long until it is released (*release_delay, 0: now). */
int throw_launch_solve(float pos[3], float vel[3], uint32_t* filter, float* release_delay, uintptr_t throwable)
{
    float fwd[3];
    uintptr_t cam = rd_global(FI(camera_manager));
    const float* cf = cam ? (const float*)AT(cam, camera_forward_at) : NULL;
    if (!cam || !cf || !rd_f32(cf, &fwd[0]) || !rd_f32(cf + 1, &fwd[1]) || !rd_f32(cf + 2, &fwd[2])) {
        g_throw_fail_line = 0xa5;
        return 0;
    }
    float len2 = fwd[0] * fwd[0] + fwd[1] * fwd[1] + fwd[2] * fwd[2];
    if (!(len2 > 0.0f)) {
        g_throw_fail_line = 0xa7;
        return 0;
    }
    float len = sqrtf(len2);
    fwd[2] /= len;
    fwd[0] /= len;
    fwd[1] /= len;

    /* short (underhand) throw or long one */
    bool is_short = false;
    uintptr_t tsm = rd_global(FI(throw_states_manager));
    if (tsm)
        is_short = GFN(avatar_flag_of)(tsm, (uint32_t)g_game.diver.avatar, FU32(throw_short_bit));

    uintptr_t settings;
    if (!(g_game.diver.avatars != 0 && g_game.diver.index >= 0) ||
        !(settings = rd_ptr((const void*)(FI(avatar_settings_slot_stride) * (uintptr_t)(uint32_t)g_game.diver.index +
                                          g_game.diver.avatars + FI(avatar_settings_slots_at))))) {
        g_throw_fail_line = 0xb0;
        return 0;
    }
    settings = GFN(avatar_settings_open)(settings);
    float fixed_speed = 0.0f;
    float angle, power, degree, energy_scale, reach, nudge_scale, energy_min, energy_max;
    if (!settings ||
        !rd_f32((const void*)(settings + (is_short ? FI(throw_short_angle_at) : FI(throw_long_angle_at))), &angle) ||
        !rd_f32((const void*)(settings + (is_short ? FI(throw_short_power_at) : FI(throw_long_power_at))), &power)) {
        g_throw_fail_line = 0xb0;
        return 0;
    }
    if (!rd_f32((const void*)game_rva(FI(throw_degree_at)), &degree) ||
        !rd_f32((const void*)game_rva(FI(throw_energy_scale_at)), &energy_scale) ||
        !rd_f32((const void*)game_rva(FI(throw_reach_at)), &reach) ||
        !rd_f32((const void*)game_rva(FI(throw_nudge_scale_at)), &nudge_scale)) {
        g_throw_fail_line = 0xb2;
        return 0;
    }
    if (!rd_f32(AT(throwable, throw_energy_min_at), &energy_min) ||
        !rd_f32(AT(throwable, throw_energy_max_at), &energy_max)) {
        g_throw_fail_line = 0xb3;
        return 0;
    }
    rd_f32(AT(throwable, throw_fixed_speed_at), &fixed_speed);

    /* tilt the view direction up by the throw angle */
    float dir[3] = { fwd[0], fwd[1], fwd[2] };
    float up[3] = { fwd[2] * -fwd[0], fwd[2] * -fwd[1], 1.0f - fwd[2] * fwd[2] };
    float ulen2 = up[0] * up[0] + up[1] * up[1] + up[2] * up[2];
    if (ulen2 > 0.0f) {
        float ulen = sqrtf(ulen2);
        float a = angle * degree;
        float c = cosf(a), s = sinf(a);
        dir[0] = c * fwd[0] + s * (up[0] / ulen);
        dir[1] = c * fwd[1] + s * (up[1] / ulen);
        dir[2] = fwd[2] * c + (up[2] / ulen) * s;
    }

    /* from the shoulder, a little forward and to the right */
    uintptr_t rec = entity_record(g_game.diver.avatar);
    uint32_t unit = 0;
    if (!rec || !rd_u32(AT(rec, record_engine_unit), &unit) || unit == 0) {
        g_throw_fail_line = 0xc0;
        return 0;
    }
    float shoulder[3];
    int32_t node = GFN(unit_node)(unit, FU32(shoulder_node_name));
    if (node < 0 || !rd_vec3((const void*)GFN(unit_world_position)(unit, node), shoulder)) {
        g_throw_fail_line = 0xc3;
        return 0;
    }
    float h2 = fwd[0] * fwd[0] + fwd[1] * fwd[1];
    if (!(h2 > 0.0f)) {
        g_throw_fail_line = 0xc5;
        return 0;
    }
    float h = sqrtf(h2);
    float right[2] = { fwd[1] / h, -fwd[0] / h };
    float start[3];
    start[0] = (fwd[0] * 0.55f + shoulder[0]) + right[0] * 0.35f - reach * dir[0];
    start[1] = (fwd[1] * 0.55f + shoulder[1]) + right[1] * 0.35f - reach * dir[1];
    start[2] = ((fwd[2] * 0.55f + shoulder[2]) + 0.25f) - reach * dir[2];

    uintptr_t tm = rd_global(FI(throwable_manager));
    uintptr_t tmr;
    uint32_t launch_filter = 0;
    if (!tm || !(tmr = rd_ptr((const void*)tm)) || !rd_u32(AT(tmr, throw_launch_filter_at), &launch_filter)) {
        g_throw_fail_line = 0xce;
        return 0;
    }

    /* do not start inside a wall: shorten the reach to what the ray finds */
    float ray_len = 1.0f;
    rd_f32((const void*)game_rva(FI(fire_speed_unit)), &ray_len);
    float hit[3], normal[3];
    if (world_ray_nearest(launch_filter, start, dir, ray_len, 0, hit, normal)) {
        float d = sqrtf((hit[0] - start[0]) * (hit[0] - start[0]) + (hit[1] - start[1]) * (hit[1] - start[1]) +
                        (hit[2] - start[2]) * (hit[2] - start[2])) * nudge_scale;
        if (reach > d)
            reach = d;
    }

    float speed = fixed_speed;
    if (!(speed > 0.0f)) {
        /* running into or away from the throw adds or takes power */
        uintptr_t mm = rd_global(FI(throw_mover_manager_at));
        if (mm) {
            int row = map_find(mm + FI(throw_mover_map), (uint32_t)g_game.diver.avatar, g_game.hud.invalid_id);
            uintptr_t rows;
            float mv[3], move_floor, move_add, move_sub;
            if (row >= 0 && (rows = rd_ptr(AT(mm, throw_mover_rows))) &&
                rd_vec3((const void*)(rows + FI(throw_mover_velocity) + FI(throw_mover_stride) * (uintptr_t)(uint32_t)row), mv) &&
                rd_f32(AT(throwable, throw_move_floor_at), &move_floor) &&
                rd_f32(AT(throwable, throw_move_add_at), &move_add) &&
                rd_f32(AT(throwable, throw_move_sub_at), &move_sub) &&
                sqrtf(mv[0] * mv[0] + mv[1] * mv[1] + mv[2] * mv[2]) >= move_floor) {
                float along = mv[0] * dir[0] + mv[1] * dir[1] + mv[2] * dir[2];
                float add = move_add;
                if (!(along > 0.0f))
                    add = (along < 0.0f) ? -move_sub : 0.0f;
                power = add + power;
            }
        }
        float energy = (energy_max - energy_min) * power + energy_min;
        energy = energy > 0.0f ? energy : 0.0f;
        speed = sqrtf(energy * energy_scale);
    }
    GFN(throw_boost_apply)(0, (uint32_t)g_game.diver.avatar, &speed);

    int fail = 0xe8;
    if (speed > 0.0f && isfinite(speed)) {
        pos[0] = dir[0] * reach + start[0];
        vel[0] = dir[0] * speed;
        pos[1] = dir[1] * reach + start[1];
        vel[1] = dir[1] * speed;
        pos[2] = reach * dir[2] + start[2];
        vel[2] = dir[2] * speed;

        uintptr_t ps = rd_global(FI(projectile_system));
        uintptr_t table;
        fail = 0xec;
        if (ps && (table = rd_ptr(AT(ps, projectile_filter_table))) && rd_u32(AT(table, projectile_filter_base), filter)) {
            *release_delay = 0.0f;
            float held = g_game.weapon.fuse_left;
            if (!isfinite(held))
                held = NAN;
            if (!isfinite(held) || !(held > 0.0f))
                return 1;
            uint32_t bits = FU32(throw_release_delay_bits); /* an f32 kept as its bit pattern */
            float release;
            memcpy(&release, &bits, 4);
            held = held - release;
            *release_delay = held;
            fail = 0xf6;
            if (held > 0.0f)
                return 1;
        }
    }
    g_throw_fail_line = fail;
    return 0;
}

/* ---- arc ------------------------------------------------------------------------------------------ */

/* reuse the cached arc when the same throw was simulated less than 0.1 s ago from
 * (nearly) the same place at (nearly) the same velocity. */
bool arc_cache_reuse(uintptr_t key, const float pos[3], const float vel[3], float max_time)
{
    if (!g_arc_cache.valid || g_arc_cache.key != key || !(g_arc_cache.max_time == max_time))
        return false;
    float now = g_game.hud.clock;
    if (!(now >= g_arc_cache.time) || !(0.1f > now - g_arc_cache.time))
        return false;
    float speed = sqrtf(vel[0] * vel[0] + vel[1] * vel[1] + vel[2] * vel[2]);
    float dvx = vel[0] - g_arc_cache.vel[0], dvy = vel[1] - g_arc_cache.vel[1], dvz = vel[2] - g_arc_cache.vel[2];
    float dpx = pos[0] - g_arc_cache.pos[0], dpy = pos[1] - g_arc_cache.pos[1], dpz = pos[2] - g_arc_cache.pos[2];
    float dv = sqrtf(dvx * dvx + dvy * dvy + dvz * dvz);
    float dp = sqrtf(dpx * dpx + dpy * dpy + dpz * dpz);
    if (speed * 0.001f < dv || 0.01f < dp)
        return false;
    memcpy(&g_arc, &g_arc_cache.arc, sizeof g_arc);
    return true;
}

static void arc_push(const float p[3])
{
    int n = g_arc.count++;
    g_arc.pts[n][2] = p[2];
    g_arc.pts[n][0] = p[0];
    g_arc.pts[n][1] = p[1];
}

/* fly the throw from pos at vel in 1/60 s frames (phys->steps sub-steps each),
 * recording every second frame into g_arc; every few frames a ray between checkpoints looks for the
 * ground. Stops at the hit, after max_time (> 0), or after 900 frames. 1: g_arc is valid. */
int arc_simulate(const markers_throw_phys_t* phys, float pos[3], float vel[3], float max_time,
                 uint32_t filter, uint32_t ray_flags)
{
    const float z0 = pos[2];
    float check[3] = { pos[0], pos[1], pos[2] }; /* last ray checkpoint */
    const float start_x = pos[0], start_y = pos[1];
    arc_push(pos);

    float t = 0.0f;
    int since_check = 0;
    uint32_t frame = 0;
    int keep = g_arc.count; /* points up to the last checkpoint */
    float hit[3], normal[3];
    bool reached;

    for (;;) {
        int count = g_arc.count;
        const markers_motion_t* m = &phys->m[0];
        if (phys->has_second && phys->switch_time <= t)
            m = &phys->m[1];
        uint32_t steps = phys->steps;
        float vmax = m->max_speed;

        float vx = vel[0], vy = vel[1], vz = vel[2];
        if (vmax > 0.0f) {
            float v2 = vz * vz + vx * vx + vy * vy;
            if (vmax * vmax < v2) {
                float k = vmax / sqrtf(v2);
                vz *= k;
                vx *= k;
                vy *= k;
                vel[0] = vx;
                vel[1] = vy;
                vel[2] = vz;
            }
        }
        if (steps != 0) {
            float dt = FRAME_DT / (float)steps;
            do {
                vx = m->accel[0] * dt + vel[0];
                vel[0] = vx;
                vy = m->accel[1] * dt + vel[1];
                vel[1] = vy;
                vz = m->accel[2] * dt + vel[2];
                vel[2] = vz;
                if (m->max_speed > 0.0f) {
                    float v2 = vz * vz + vx * vx + vy * vy;
                    if (vmax * vmax < v2) {
                        float k = m->max_speed / sqrtf(v2);
                        vx *= k;
                        vel[0] = vx;
                        vel[1] = vy * k;
                        vel[2] = vz * k;
                    }
                }
                pos[0] = vx * dt + pos[0];
                pos[1] = vel[1] * dt + pos[1];
                pos[2] = vel[2] * dt + pos[2];
            } while (--steps != 0);
            vx = vel[0];
            vy = vel[1];
            vz = vel[2];
        }
        float damp = m->damping * FRAME_DT;
        if (1.0f <= damp)
            damp = 1.0f;
        damp = 1.0f - damp;
        vel[0] = damp * vx;
        vel[1] = damp * vy;
        vel[2] = vz * damp;

        t += FRAME_DT;
        reached = max_time <= t && 0.0f < max_time;
        float z = pos[2];
        if (since_check > 1 || reached || z < z0 + -500.0f) {
            float seg[3] = { pos[0] - check[0], pos[1] - check[1], z - check[2] };
            float len2 = seg[2] * seg[2] + seg[0] * seg[0] + seg[1] * seg[1];
            if (0.0f < len2) {
                float len = sqrtf(len2);
                float dir[3] = { seg[0] / len, seg[1] / len, seg[2] / len };
                if (world_ray_nearest(filter, check, dir, len, ray_flags, hit, normal)) {
                    g_arc.hit_found = 1;
                    g_arc.hit[0] = hit[0];
                    g_arc.hit[1] = hit[1];
                    g_arc.hit[2] = hit[2];
                    g_arc.normal[0] = normal[0];
                    g_arc.normal[1] = normal[1];
                    g_arc.normal[2] = normal[2];
                    goto finish; /* keeps the points up to the checkpoint before the hit */
                }
            }
            check[0] = pos[0];
            check[1] = pos[1];
            check[2] = pos[2];
            since_check = 0;
            count = g_arc.count;
        } else {
            since_check++;
        }
        if ((frame & 1) != 0 && count < MARKERS_ARC_POINTS)
            arc_push(pos);
        if (reached)
            break;
        if (z < z0 + -500.0f) {
            g_throw_fail_line = 0x165;
            return 0;
        }
        frame++;
        if (since_check == 0)
            keep = g_arc.count;
        if (frame == 900)
            goto timed_out;
    }
    /* ran out of time in the air: land where it is, facing up */
    g_arc.hit[2] = pos[2];
    g_arc.hit[0] = pos[0];
    g_arc.hit[1] = pos[1];
    g_arc.normal[0] = 0.0f;
    g_arc.normal[1] = 0.0f;
    g_arc.normal[2] = 1.0f;
timed_out:
    keep = g_arc.count;
    if (!g_arc.hit_found && (max_time <= 0.0f || t < max_time)) {
        g_throw_fail_line = 0x167;
        return 0;
    }
finish:
    g_arc.count = keep;
    if (keep < MARKERS_ARC_POINTS)
        arc_push(g_arc.hit);
    {
        float dx = g_arc.hit[0] - start_x, dy = g_arc.hit[1] - start_y, dz = g_arc.hit[2] - z0;
        g_arc.length = sqrtf(dz * dz + dx * dx + dy * dy);
    }
    g_arc.valid = 1;
    return 1;
}

/* the nearest usable hit of the game's raycast from along dir for len metres
 * (near misses, skipped materials and shields that let it through are ignored). */
bool world_ray_nearest(uint32_t filter, const float from[3], const float dir[3], float len,
                       uint32_t ray_flags, float hit[3], float normal[3])
{
    if (!(0.0f < len))
        return false;
    int stride = (int)(FI(raycast_hit_stride) / 4);
    uint32_t max_hits = 16;
    if ((uint32_t)FI(projectile_path_hits) - 0x11u > 0xffffffefu)
        max_hits = (uint32_t)FI(projectile_path_hits);
    if (!(0 < stride && (int)(max_hits * stride) < 0x201))
        return false;

    uint32_t n = GFN(world_raycast)(filter, from, dir, len, ray_flags, s_ray_hits, max_hits);
    if (n < max_hits)
        max_hits = n;
    if (max_hits == 0)
        return false;

    int mat_at = (int)((FI(hit_record_material_at) - FI(hit_record_at)) / 4);
    int64_t nrm_at = (int)((FI(hit_record_normal_at) - FI(hit_record_at)) / 4);
    float best = -1.0f;
    uint64_t i = 0;
    for (uint32_t k = max_hits; k != 0; k--, i += stride) {
        uint32_t idx = (uint32_t)i;
        const uint32_t* rec = &s_ray_hits[idx];
        int32_t mat = (int32_t)rec[mat_at];
        if (mat == (int)FI(near_miss_material) || mat == (int)FI(skip_hit_material))
            continue;
        if (mat == (int)FI(shield_material) && !GFN(shield_blocks)(0, rec))
            continue;
        float p[3];
        memcpy(p, rec, sizeof p);
        if (!isfinite(p[0]) || !isfinite(p[1]) || !isfinite(p[2]))
            continue;
        float dx = p[0] - from[0], dy = p[1] - from[1], dz = p[2] - from[2];
        float d2 = dz * dz + dx * dx + dy * dy;
        if (best < 0.0f || d2 < best) {
            hit[0] = p[0];
            hit[1] = p[1];
            hit[2] = p[2];
            memcpy(normal, &s_ray_hits[idx + nrm_at], 3 * sizeof(float));
            best = d2;
        }
    }
    return 0.0f <= best;
}

/* an f32 at a game.dll rva, NaN when unreadable. */
float game_f32_or_nan(uintptr_t rva)
{
    float v = NAN;
    rd_f32((const void*)game_rva(rva), &v);
    return v;
}

/* does a projectile fired at speed drop at least 1.2 m by 100 m (or by the time it
 * slows below the game's floor, runs max_time, or 1023 frames)? Cached for 16 key/speed pairs. */
uint32_t projectile_drops(uintptr_t key, const markers_flight_t* flight, float speed, float max_time)
{
    for (int i = 0; i < 16; i++)
        if (s_drop_cache[i].key == (int64_t)key && s_drop_cache[i].speed == speed)
            return s_drop_cache[i].drops;

    float pos[3] = { 0.0f, 0.0f, 0.0f };
    float vel[3] = { speed, 0.0f, 0.0f };
    float speed_floor = NAN;
    rd_f32((const void*)game_rva(FI(projectile_speed_floor)), &speed_floor);

    if (projectile_step(flight, pos, vel)) {
        uint32_t frames = 0;
        float t = 0.0f, prev_drop = 0.0f, prev_x = 0.0f;
        bool ok;
        do {
            float x = pos[0];
            float drop = -pos[2];
            t += FRAME_DT;
            if (100.0f <= x && prev_x < x) {
                drop = ((100.0f - prev_x) * (drop - prev_drop)) / (x - prev_x) + prev_drop;
                goto store;
            }
            if (0.0f < max_time && max_time <= t)
                goto store;
            if (isfinite(speed_floor) &&
                sqrtf(vel[2] * vel[2] + vel[0] * vel[0] + vel[1] * vel[1]) / speed < speed_floor)
                goto store;
            if (frames > 0x3fe)
                goto store;
            frames++;
            ok = projectile_step(flight, pos, vel);
            prev_drop = drop;
            prev_x = x;
            continue;
        store: {
            uint32_t drops = (uint32_t)(1.2f <= drop);
            int n = s_drop_cache_next;
            s_drop_cache[n].key = (int64_t)key;
            s_drop_cache[n].speed = speed;
            s_drop_cache[n].drops = drops;
            s_drop_cache_next = (n + 1) % 16;
            return drops;
        }
        } while (ok);
    }
    return 0;
}

/* one 1/60 s frame of the game's own projectile flight step. */
bool projectile_step(const markers_flight_t* flight, float pos[3], float vel[3])
{
    int64_t v = FI(projectile_record_velocity) / 4;
    int vel_at = ((uint32_t)v - 3u < 0xf7u) ? (int)(uint32_t)v : -1;
    if (vel_at < 0 || flight->steps - 0x41u < 0xffffffc0u)
        return false;

    memcpy(s_flight_buf, pos, 3 * sizeof(float));
    memcpy(&s_flight_buf[vel_at], vel, 3 * sizeof(float));
    GFN(projectile_flight_step)(0, &s_flight_buf[vel_at], s_flight_buf, 0, flight->p[0], flight->p[1],
                                flight->p[2], flight->steps, FRAME_DT / (float)flight->steps);
    memcpy(pos, s_flight_buf, 3 * sizeof(float));
    memcpy(vel, &s_flight_buf[vel_at], 3 * sizeof(float));
    return isfinite(pos[0]) && isfinite(pos[1]) && isfinite(pos[2]);
}

/* world_ray_nearest() between two points. */
bool world_ray_between(uint32_t filter, const float from[3], const float to[3], uint32_t ray_flags,
                       float hit[3], float normal[3])
{
    float d[3] = { to[0] - from[0], to[1] - from[1], to[2] - from[2] };
    float len2 = d[2] * d[2] + d[0] * d[0] + d[1] * d[1];
    if (!(0.0f < len2))
        return false;
    float len = sqrtf(len2);
    float dir[3] = { d[0] / len, d[1] / len, d[2] / len };
    return world_ray_nearest(filter, from, dir, len, ray_flags, hit, normal);
}

/* ---- parts dispatchers (called by the frame) ------------------------------------------------------ */

/* does any part want the frame even without the floating HUD? */
bool parts_frame_wanted(void)
{
    if (g_set.hud3d_call_list == 0.0 && g_set.hud3d_cooldowns == 0.0 &&
        g_set.marker_caller_colours == 0.0) {
        if (early_wanted())
            return true;
        return settings_markers_on() != 0;
    }
    return true;
}

/* the squad panel side of the frame. */
void parts_squad_frame(const BhSelfPanel* panel)
{
    comms_scan((g_set.marker_caller_colours != 0.0) | (g_set.classic_squad != 0.0) |
               (g_set.marker_grave != 0.0));
    stratlist_begin_frame(panel);
    pings_frame(g_set.marker_caller_colours != 0.0);
}

/* the world side of the frame: reticle/ground (A), then the markers frame. */
void parts_world_frame(const BhSelfPanel* panel)
{
    early_frame(panel);
    markers_frame(panel);
}

int parts_list_state(void)
{
    return stratlist_is_open();
}

/* the stratagem list is on and open. */
bool parts_list_shown(void)
{
    int open = stratlist_is_open();
    return g_set.hud3d_call_list != 0.0 && open != 0;
}

/* drop the state of every part (mission end / HUD off). */
void parts_reset_all(void)
{
    stratlist_release();
    pings_reset();
    early_reset();
    markers_world_reset();
}

/* release every part's resources (unload). */
void parts_release_all(void)
{
    stratlist_release_on_unload();
    early_stop();
    markers_world_reset();
}
