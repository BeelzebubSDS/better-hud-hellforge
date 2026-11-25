/* Beelzebub's Better Hud: stratagem call zones.
 *
 * When a barrage or strike is called, markers.c asks callzone_add() to remember where; the zone's
 * size comes from the stratagem's shell: the blast of its impact (or expiry) explosion, plus the
 * barrage spread. Eagle strikes are sized from their attack pattern. zone_draw() draws a zone as a
 * circle (with its inner blast ring) or as a rotated rectangle.
 */
#include <math.h>
#include <string.h>

#include "markers_world.h"
#include "reticle.h"

markers_callzone_t g_callzones[MARKERS_CALLZONES];
static int32_t s_callzone_logs;

/* callzone_size_of() results per stratagem */
static struct {
    uint32_t stratagem;
    int32_t ok;
    float radius;
    float inner;
    uint32_t barrage;
} s_size_cache[32];
static int32_t s_size_logs;
static int32_t s_size_cache_next;

/* the key of a stratagem's first delivery (0: none). */
uint64_t stratagem_delivery_key(uint32_t stratagem)
{
    if (stratagem != 0 && stratagem < (uint32_t)(int)FI(stratagem_kind_end) + 0x30u) {
        uintptr_t info = rd_ptr((const void*)game_rva(FI(stratagem_info_stride) * (uintptr_t)stratagem + FI(stratagem_info_table)));
        uint32_t n = 0;
        uint64_t key = 0;
        if (info) {
            if (!rd_u32(AT(info, stratagem_delivery_count), &n) || n == 0)
                return 0;
            const void* arr = (const void*)rd_ptr(AT(info, stratagem_delivery_array));
            if (arr && rd_u64(arr, &key))
                return key;
        }
    }
    return 0;
}

/* an explosion's blast radii; *cluster: it spawns child explosions. 0: no blast. */
int explosion_radii(uint32_t explosion, float* outer, float* inner, uint32_t* cluster)
{
    if (explosion != 0 && explosion < (uint32_t)FI(explosion_kind_count)) {
        uintptr_t table = game_rva(FI(explosion_info_table));
        uintptr_t info = rd_ptr((const void*)(FI(explosion_info_stride) * (uintptr_t)explosion + table));
        uint32_t children = 0;
        if (info && rd_f32(AT(info, explosion_radius_inner), inner) && rd_f32(AT(info, explosion_radius_outer), outer)) {
            if (0.0f < *outer) {
                rd_u32(AT(info, area_children), &children);
                *cluster = (uint32_t)(children != 0);
                return 1;
            }
            return 0;
        }
    }
    return 0;
}

/* the impact and expiry explosions of a projectile kind */
static void projectile_explosions(uint32_t projectile, uint32_t* impact, uint32_t* expire)
{
    uintptr_t table = game_rva(FI(projectile_info_table));
    uintptr_t info = rd_ptr((const void*)(FI(projectile_info_stride) * (uintptr_t)projectile + table));
    *impact = 0;
    *expire = 0;
    if (info) {
        rd_u32(AT(info, projectile_explosion_impact), impact);
        rd_u32(AT(info, projectile_explosion_expire), expire);
    }
}

/* the danger radius of a called barrage/strike: its spread plus its shell's blast.
 * *inner: the blast's inner radius (single strikes only); *barrage: it has a spread. Cached. */
int callzone_size_of(uint32_t stratagem, float* radius, float* inner, uint32_t* barrage)
{
    for (int i = 0; i < 32; i++) {
        if (s_size_cache[i].stratagem == stratagem) {
            *radius = s_size_cache[i].radius;
            *inner = s_size_cache[i].inner;
            *barrage = s_size_cache[i].barrage;
            return s_size_cache[i].ok;
        }
    }

    float in = 0.0f, size = 0.0f;
    uint32_t is_barrage = 0;
    int ok = 0;
    uint64_t delivery = stratagem_delivery_key(stratagem);
    uintptr_t owner = rd_global(FI(roots_entity_owner_rva));
    if (owner != 0 && delivery != 0) {
        if (rd_ptr(AT(owner, bombardment_default_table))) {
            uintptr_t bomb = GFN(bombardment_default_of)(delivery);
            float spread = 0.0f;
            uint32_t projectile = 0;
            if (bomb && rd_f32(AT(bomb, bombardment_preview_spread), &spread) && 0.0f <= spread &&
                rd_u32(AT(bomb, bombardment_preview_projectile), &projectile)) {
                uint32_t impact = 0, expire = 0;
                if (projectile != 0)
                    projectile_explosions(projectile, &impact, &expire);
                float outer;
                uint32_t cluster;
                if (explosion_radii(impact, &outer, &in, &cluster) || explosion_radii(expire, &outer, &in, &cluster)) {
                    if (!(spread <= 0.0f))
                        in = 0.0f;
                    size = spread + outer;
                    is_barrage = (uint32_t)(0.0f < spread);
                    ok = 1;
                } else {
                    if (s_size_logs < 6) {
                        s_size_logs++;
                        bh_log("call zone: stratagem %u is a barrage this mod cannot size (no blast on its shell)",
                               stratagem);
                    }
                    /* (caches whatever inner radius the failed blast reads left in 'in') */
                }
            }
        }
    }

    int n = s_size_cache_next;
    s_size_cache[n].stratagem = stratagem;
    s_size_cache[n].ok = ok;
    s_size_cache[n].radius = size;
    s_size_cache[n].inner = in;
    s_size_cache[n].barrage = is_barrage;
    s_size_cache_next = (n + 1) % 32;
    *radius = size;
    *inner = in;
    *barrage = is_barrage;
    return ok;
}

/* the kind of a beacon (a thrown stratagem ball) from the beacon manager's map; kind
 * picks which "no entity" key the map uses. 0: unknown. */
uint32_t beacon_kind_of(int beacon, int kind)
{
    uintptr_t mgr = rd_global(FI(beacon_manager));
    if (!mgr)
        return 0;
    int row = map_find(mgr + FI(beacon_map), (uint32_t)beacon, kind != 0 ? g_game.hud.lookup_invalid : g_game.hud.invalid_id);
    if (row < 0)
        return 0;
    uintptr_t entries = rd_ptr(AT(mgr, beacon_entries));
    uint32_t v = 0;
    if (!entries)
        return 0;
    rd_u32((const void*)(entries + FI(beacon_kind_at) + FI(beacon_entry_size) * (uintptr_t)(uint32_t)row), &v);
    return v;
}

/* remember a called barrage/strike at pos (or refresh the one already there). */
void callzone_add(uint32_t stratagem, const float pos[3])
{
    float radius, inner;
    uint32_t barrage;
    if (!callzone_size_of(stratagem, &radius, &inner, &barrage))
        return;

    int free_slot = -1;
    for (int i = 0; i < MARKERS_CALLZONES; i++) {
        markers_callzone_t* z = &g_callzones[i];
        if (!z->active) {
            if (free_slot < 0)
                free_slot = i;
        } else if (z->stratagem == stratagem &&
                   (z->pos[0] - pos[0]) * (z->pos[0] - pos[0]) + (z->pos[1] - pos[1]) * (z->pos[1] - pos[1]) < 9.0f) {
            z->seen_time = g_game.hud.clock;
            return;
        }
    }
    if (free_slot < 0)
        return;

    markers_callzone_t* z = &g_callzones[free_slot];
    z->active = 1;
    z->stratagem = stratagem;
    z->barrage = barrage;
    z->radius = radius;
    z->inner = inner;
    z->pos[0] = pos[0];
    z->pos[1] = pos[1];
    z->pos[2] = pos[2];
    float now = g_game.hud.clock;
    z->called_time = now;
    z->seen_time = now;
    if (s_callzone_logs < 6) {
        s_callzone_logs++;
        bh_log("call zone: stratagem %u called (%s, %.1f m)", stratagem, barrage == 0 ? "single strike" : "barrage",
               (double)radius);
    }
}

/* an eagle strike's shape from its defaults (strafing run or bomb pattern). */
int eagle_strike_info(uint64_t key, markers_eagle_t* out)
{
    uintptr_t owner = rd_global(FI(roots_entity_owner_rva));
    if (owner == 0 || key == 0)
        return 0;
    if (!rd_ptr(AT(owner, eagle_default_table)))
        return 0;
    uintptr_t eagle = GFN(eagle_default_of)(key);
    uint32_t projectile = 0;
    memset(out, 0, sizeof *out);
    if (!eagle)
        return 0;
    if (!rd_u32(AT(eagle, eagle_mode_at), (uint32_t*)&out->mode))
        return 0;
    rd_u32(AT(eagle, eagle_pattern_at), &out->pattern);
    rd_u32(AT(eagle, eagle_projectile), &projectile);
    rd_f32(AT(eagle, guide_length), &out->length);
    if (!rd_f32((const void*)(FI(eagle_heading_read) + FI(eagle_heading_block) + eagle - FI(eagle_heading_copy)), &out->heading) ||
        !isfinite(out->heading))
        out->heading = 0.0f;

    uint32_t explosion = 0, cluster = 0;
    if (out->mode == (int)FI(eagle_strafing_mode)) {
        /* the strafing run's gun: its weapon default's projectile */
        uintptr_t reg = rd_ptr(AT(owner, projectile_registry_table));
        projectile = 0;
        if (reg) {
            uintptr_t weapon = GFN(projectile_weapon_default_of)(key);
            projectile = 0;
            if (weapon) {
                rd_u32(AT(weapon, projectile_type), &projectile);
                goto by_projectile;
            }
        }
        projectile = 0;
        goto sized;
    } else if (out->mode != (int)FI(eagle_pattern_bomb_mode)) {
        return 0;
    }
by_projectile:
    if (projectile != 0) {
        uint32_t impact, expire;
        uintptr_t table = game_rva(FI(projectile_info_table));
        uintptr_t info = rd_ptr((const void*)(FI(projectile_info_stride) * (uintptr_t)projectile + table));
        if (info) {
            impact = 0;
            expire = 0;
            rd_u32(AT(info, projectile_explosion_impact), &impact);
            rd_u32(AT(info, projectile_explosion_expire), &expire);
            explosion = impact != 0 ? impact : expire;
        }
    }
sized:
    if (!explosion_radii(explosion, &out->outer, &out->inner, &cluster))
        return 0;
    if (cluster != 0) {
        /* cluster bombs: a fixed 5 m per bomb */
        out->outer = 5.0f;
        out->inner = 0.0f;
    }
    return 1;
}

/* the zone of an eagle strike at pos: a strafing run is a rectangle along (run_x,run_y)
 * from pos; a bomb pattern is the box around its points (rotated by (fwd_x,fwd_y)), or a circle
 * when the pattern is a single point. */
int eagle_strike_zone(const markers_eagle_t* e, const float pos[3], float fwd_x, float fwd_y,
                      float run_x, float run_y, markers_zone_t* out)
{
    memset(out, 0, sizeof *out);
    out->pos[0] = pos[0];
    out->pos[1] = pos[1];
    out->pos[2] = pos[2];
    out->outer = e->outer;
    out->inner = e->inner;

    if (e->mode == (int)FI(eagle_strafing_mode)) {
        float run = e->length;
        if (run <= 0.0f)
            return 0;
        out->is_rect = 1;
        float d = e->outer + e->outer;
        out->length = d + run;
        out->width = d;
        out->heading = atan2f(run_y, run_x);
        out->pos[0] = run_x * run * 0.5f + out->pos[0];
        out->pos[1] = run_y * e->length * 0.5f + out->pos[1];
    } else {
        uint32_t count = 0;
        uintptr_t pattern = (uintptr_t)(uint32_t)e->pattern * FI(eagle_pattern_stride) + game_rva(FI(eagle_pattern_table));
        if (!rd_u32(AT(pattern, eagle_pattern_count), &count) || count == 0)
            return 0;
        int fits = (int)((FI(eagle_pattern_stride) - FI(eagle_pattern_points)) / FI(eagle_pattern_point_stride));
        if (fits < (int)count)
            return 0;

        float min_x = 1.0e9f, min_y = 1.0e9f, max_x = -1.0e9f, max_y = -1.0e9f;
        for (uint32_t i = 0; i < count; i++) {
            const float* p = (const float*)(FI(eagle_pattern_point_stride) * (uintptr_t)i + FI(eagle_pattern_points) + pattern);
            float x, y;
            if (!rd_f32(p, &x) || !rd_f32(p + 1, &y) || !isfinite(x) || !isfinite(y))
                return 0;
            min_x = fminf(min_x, x);
            min_y = fminf(min_y, y);
            max_x = fmaxf(max_x, x);
            max_y = fmaxf(max_y, y);
        }
        if (min_x == 0.0f && max_x == 0.0f && min_y == 0.0f && max_y == 0.0f) {
            float d = e->outer + e->outer;
            out->width = d;
            out->length = d;
        } else {
            float half = e->inner;
            if (half <= 0.5f)
                half = e->outer * 0.5f;
            float cx = (max_x + min_x) * 0.5f;
            float cy = (max_y + min_y) * 0.5f;
            out->is_rect = 1;
            out->length = half + half + (max_x - min_x);
            out->width = half + half + (max_y - min_y);
            out->heading = atan2f(fwd_y, fwd_x);
            float x = out->pos[0], y = out->pos[1];
            out->pos[0] = x + cx * fwd_x + -cy * fwd_y;
            out->pos[1] = y + cx * fwd_y + cy * fwd_x;
        }
    }
    out->valid = 1;
    return 1;
}

/* draw a zone with marker id (circles use id and id+1). */
void zone_draw(int id, const markers_zone_t* z)
{
    if (!z->valid)
        return;
    float length = z->length;
    if (!z->is_rect) {
        zone_draw_circle(id, z->pos, length * 0.5f, z->inner);
        return;
    }
    float width = z->width, heading = z->heading;
    uint64_t colour = 0xa6fea5850fb63352ull;
    if (g_aim.valid) {
        float dx = g_aim.pos[0] - z->pos[0];
        float dy = g_aim.pos[1] - z->pos[1];
        float c = cosf(heading), s = sinf(heading);
        if (length * 0.5f >= fabsf(dx * c + dy * s) && width * 0.5f >= fabsf(dy * c - dx * s) &&
            fminf(width, length) * 0.5f + 3.0f >= fabsf(g_aim.pos[2] - z->pos[2]))
            colour = 0xf1f078bf93d957abull;
    }
    ground_place(id, z->pos, length, width, heading, colour);
}
