/* Beelzebub's Better Hud: pings we place in the game's comms ring: the death marker, enemy callers
 * and enemy reinforcements.
 *
 * The death marker is a quiet ping where you died; it lasts until you get back there (5 m) or 15 s
 * after you land again. Enemy callers: a ping on each enemy that is running an ability known to
 * call reinforcements, lasting until the call comes; which abilities do that (and how far into them)
 * is learned while playing and kept in "<settings name>-calls.txt". Enemy reinforcements: a ping
 * where each active reinforcement encounter will bring its next wave.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "markers_world.h"
#include "parts.h"

#define FRAME_DT 0.016666668f

/* One of our pings in the game's comms ring (0x28 bytes). */
typedef struct ping {
    uintptr_t entry;            /* its ring entry */
    uintptr_t comms;            /* the comms global the ring belongs to */
    int32_t kind;
    int32_t pad;
    uint64_t picture;           /* what the entry showed when we made it (to see it is still ours) */
    int32_t live;
    int32_t pad2;
} ping_t;

/* Changes ping_mark() makes to a ping (0x58 bytes). */
typedef struct ping_mark {
    int32_t set_label;
    uint32_t label;
    int32_t set_picture;
    int32_t pad0;
    uint64_t picture;
    int32_t set_tint;
    float tint[4];
    int32_t set_point;
    float point[3];             /* dropped onto the ground of 'ground' */
    int32_t pad1;
    uintptr_t ground;
    int32_t set_life;
    float life;                 /* seconds from now */
    int32_t renew;              /* 1: also bring back a ping that has run out, while its slot is unused */
    int32_t pad2;
} ping_mark_t;
_Static_assert(sizeof(ping_t) == 0x28, "ping_t");
_Static_assert(sizeof(ping_mark_t) == 0x58, "ping_mark_t");

/* What should be marked for one enemy (0x24 bytes). */
typedef struct marker_want {
    int32_t key;                /* the enemy entity */
    uint32_t target;            /* entity the ping follows (0: none) */
    uint32_t on_target;         /* comms_insert's follow flag */
    int32_t has_point;
    float point[3];
    int32_t version;            /* changes when the ping must be renewed */
    float life;                 /* seconds the ping should last */
} marker_want_t;

/* A placed marker (0x60 bytes). */
typedef struct marker_slot {
    int32_t key;
    int32_t pad;
    ping_t ping;
    int32_t placed;
    int32_t version;
    int32_t tried_version;      /* version of the last placement attempt */
    int32_t failed;             /* the ring did not take it */
    float point[3];
    int32_t point_set;
    int32_t tinted;
    int32_t seen;               /* generation it was last wanted */
    int32_t missed;             /* syncs it was not wanted since */
    int32_t placements;
} marker_slot_t;
_Static_assert(sizeof(marker_slot_t) == 0x60, "marker_slot_t");

#define MARKER_SLOTS 48
typedef struct marker_list {
    marker_slot_t slot[MARKER_SLOTS];
    int32_t count;
    int32_t generation;
    int32_t sound;              /* play the enemy ping sound on placement */
    int32_t grace;              /* syncs an unwanted marker survives */
} marker_list_t;

/* An enemy ability running now. */
typedef struct ability_run {
    uint32_t owner;
    uint32_t ability;
    float time;                 /* seconds into it */
    float speed;
} ability_run_t;

/* A learned calling ability. */
typedef struct calling_ability {
    uint32_t ability;
    float calls_at;             /* seconds into it when the call comes */
} calling_ability_t;

/* What each caller last ran. */
typedef struct caller_history {
    uint32_t owner;
    uint32_t ability;
    float time;
    int32_t runs;               /* times it (re)started an ability: the ping version */
} caller_history_t;

static marker_list_t s_callers = { .sound = 1, .grace = 4 };
static marker_list_t s_reinforcements = { .sound = 0, .grace = 30 };

static char s_calls_path[0x44c];
static int32_t s_known_count;
static int32_t s_history_count;
static ping_t s_death[8];
static float s_death_expiry[8];                         /* lifetime set at landing */
static int32_t s_death_timed[8];
static int32_t s_death_count;
static struct {
    int32_t placed;                                     /* this death is marked */
    int32_t ring_full_logged;
} s_death_state;
static float s_next_reinforcements;
static float s_next_callers;
static float s_clock;
static ability_run_t s_abilities[256];
static int32_t s_known_callers[64];                     /* enemies calling last sync */
static uint8_t s_calls_loaded;
static int32_t s_learned_count;
static calling_ability_t s_learned[64];
static caller_history_t s_history[128];
static _Alignas(16) float s_red_tint[4];

static const char k_calls_header[] =
    "# Beelzebub's Better Hud: enemy abilities that call reinforcements, and how far into them the call comes\n";
_Static_assert(sizeof k_calls_header - 1 == 0x69, "calls header length");

/* the learning file sits next to the settings file: "<name>-calls.txt". */
void calls_file_set_path(const char* settings_path)
{
    snprintf(s_calls_path, sizeof s_calls_path, "%s", settings_path);
    char* dot = strrchr(s_calls_path, '.');
    if (dot)
        snprintf(dot, (size_t)(s_calls_path + sizeof s_calls_path - dot), "-calls.txt");
}

/* ---- pings ---------------------------------------------------------------------------------------- */

/* the ring entry still holds our ping. */
static bool ping_alive(const ping_t* p)
{
    int32_t kind, owner;
    uint64_t picture;
    if (!p->live)
        return false;
    if (!rd_u32(AT(p->entry, comms_kind), (uint32_t*)&kind) || kind != p->kind)
        return false;
    if (!rd_u32(AT(p->entry, comms_owner), (uint32_t*)&owner) || owner != 0)
        return false;
    if (!rd_u64(AT(p->entry, comms_picture), &picture))
        return false;
    return picture == p->picture;
}

/* let the game drop a ping now: its elapsed time = its lifetime */
static void ping_expire(const ping_t* p)
{
    uint32_t life;
    if (ping_alive(p) && rd_u32(AT(p->entry, comms_lifetime), &life))
        wr_mem((void*)(p->entry + FI(comms_elapsed)), &life, 4);
}

/* insert a ping of kind at pos into the comms ring. 1: made, 0: failed,
 * -1: the ring did not take it (full). */
static int ping_create(ping_t* p, int kind, const float pos[3], uint32_t target, uint8_t on_target, int sound)
{
    memset(p, 0, sizeof *p);
    uintptr_t comms = rd_global(FI(comms_global));
    uintptr_t owner = game_local_stratagem_key();
    uint32_t last, now;
    int32_t got;
    if (!owner || !comms)
        return 0;
    if (!rd_u32(AT(comms, comms_last), &last))
        return 0;
    float at[3] = { pos[0], pos[1], pos[2] };
    GFN(comms_insert)(comms, owner, (uint32_t)kind, at, target, on_target, 0, 0, 0, 0);

    uint32_t ring = (uint32_t)(int)FI(comms_ring_mask) + 1u;
    uintptr_t entry = FI(comms_stride) * (uintptr_t)(last % ring) + comms + FI(comms_at);
    if (!rd_u32(AT(comms, comms_last), &now) || now != (last + 1) % ring)
        return -1;
    if (!rd_u32(AT(entry, comms_kind), (uint32_t*)&got) || got != kind)
        return 0;
    if (sound)
        GFN(menu_play_sound)(0, FU32(enemy_ping_sound));
    p->entry = entry;
    p->comms = comms;
    p->kind = kind;
    p->live = 1;
    rd_u64(AT(entry, comms_picture), &p->picture);
    return 1;
}

/* apply m to a ping. *life_out: the new lifetime when set_life. 0: not ours any more,
 * or it ran out (and may not be renewed). */
static int ping_mark(ping_t* p, const ping_mark_t* m, float* life_out)
{
    if (!ping_alive(p))
        return 0;
    if (m->set_label)
        wr_mem((void*)(p->entry + FI(comms_label)), &m->label, 4);
    if (m->set_picture && wr_mem((void*)(p->entry + FI(comms_picture)), &m->picture, 8))
        p->picture = m->picture;
    if (m->set_tint)
        wr_mem((void*)(p->entry + FI(comms_tint)), m->tint, 0x10);
    if (m->set_point) {
        float pt[3] = { m->point[0], m->point[1], m->point[2] };
        float z = m->point[2];
        GFN(ground_height)(m->ground, pt, &z, 1, 0, 0);
        float out[3] = { m->point[0], m->point[1], z };
        wr_mem((void*)(p->entry + FI(comms_point)), out, 0xc);
    }
    if (m->set_life) {
        float elapsed = NAN, life = NAN;
        rd_f32(AT(p->entry, comms_elapsed), &elapsed);
        rd_f32(AT(p->entry, comms_lifetime), &life);
        if (!(life > elapsed)) {
            uint32_t first, last;
            if (!m->renew)
                return 0;
            if (!rd_u32(AT(p->comms, comms_first), &first) || !rd_u32(AT(p->comms, comms_last), &last))
                return 0;
            /* the entry's slot must still lie inside the ring's live window */
            uint32_t idx = (uint32_t)((uint64_t)(p->entry - (FI(comms_at) + p->comms)) / (uint64_t)FI(comms_stride));
            uint32_t ring = (uint32_t)(int)FI(comms_ring_mask) + 1u;
            if (!((idx - first) % ring < (last - first) % ring))
                return 0;
        }
        float until = elapsed + m->life;
        wr_mem((void*)(p->entry + FI(comms_lifetime)), &until, 4);
        if (life_out)
            *life_out = until;
    }
    return 1;
}

static void red_tint_load(void)
{
    s_red_tint[0] = FF(comms_label_red_0);
    s_red_tint[1] = FF(comms_label_red_1);
    s_red_tint[2] = FF(comms_label_red_2);
    s_red_tint[3] = FF(comms_label_red_3);
}

/* ---- death marker --------------------------------------------------------------------------------- */

/* keep, time or drop the death pings. dead: 1 while dead; landed: 1 once landed again
 * (-1 while dead or unknown). */
static void death_pings_update(int enabled, int state, int dead, int landed)
{
    if (dead != 1) {
        s_death_state.placed = 0;
        s_death_state.ring_full_logged = 0;
    }
    int kept = 0;
    for (int i = 0; i < s_death_count; i++) {
        ping_t* p = &s_death[i];
        if (state == 0 || enabled == 0) {
            ping_expire(p);
            p->live = 0;
            continue;
        }
        if (landed == 1 && s_death_timed[i] == 0) {
            ping_mark_t m;
            memset(&m, 0, sizeof m);
            m.set_life = 1;
            m.life = 15.0f;
            float until = NAN;
            int ok = ping_mark(p, &m, &until);
            s_death_timed[i] = 1;
            s_death_expiry[i] = until;
            if (!ok)
                continue;
        } else if (s_death_timed[i] != 0 && dead != 1 && isfinite(s_death_expiry[i])) {
            float elapsed = NAN;
            rd_f32(AT(p->entry, comms_elapsed), &elapsed);
            if (elapsed >= s_death_expiry[i])
                continue; /* ran out: the game drops it */
            float distance = NAN;
            rd_f32(AT(p->entry, comms_distance), &distance);
            if (5.0f >= distance) {
                /* back where you died */
                ping_expire(p);
                p->live = 0;
                continue;
            }
        }
        s_death[kept] = *p;
        s_death_expiry[kept] = s_death_expiry[i];
        s_death_timed[kept] = s_death_timed[i];
        kept++;
    }
    s_death_count = kept;
}

/* ---- enemy markers -------------------------------------------------------------------------------- */

static void marker_list_clear(marker_list_t* L)
{
    for (int i = 0; i < L->count; i++) {
        marker_slot_t* s = &L->slot[i];
        if (!s->placed)
            continue;
        ping_expire(&s->ping);
        s->ping.live = 0;
    }
    L->count = 0;
}

/* bring a placed marker up to date; 0: it is gone and must be placed again */
static int marker_refresh(marker_slot_t* s, const marker_want_t* w, uintptr_t ground)
{
    ping_mark_t m;
    bool moved = false;
    if (w->has_point && ground != 0 && s->point_set) {
        if (w->point[0] == s->point[0] && w->point[1] == s->point[1]) {
            moved = s->point[2] != w->point[2];
        } else {
            memset(&m, 0, sizeof m);
            m.set_point = 1;
            memcpy(m.point, w->point, sizeof m.point);
            m.ground = ground;
            if (s->version != w->version) {
                moved = true;
                goto renew;
            }
            if (!ping_mark(&s->ping, &m, NULL))
                return 0;
            memcpy(s->point, w->point, sizeof s->point);
            return 1;
        }
    }
    if (!moved && s->version == w->version)
        return 1;
    memset(&m, 0, sizeof m);
    if (moved) {
        m.set_point = 1;
        memcpy(m.point, w->point, sizeof m.point);
        m.ground = ground;
        if (s->version == w->version) {
            if (!ping_mark(&s->ping, &m, NULL))
                return 0;
            memcpy(s->point, w->point, sizeof s->point);
            return 1;
        }
    }
renew:
    m.set_life = 1;
    m.life = w->life;
    m.renew = 1;
    if (!ping_mark(&s->ping, &m, NULL))
        return 0;
    if (moved)
        memcpy(s->point, w->point, sizeof s->point);
    s->version = w->version;
    return 1;
}

/* make the list's pings match what is wanted now: place new ones (labelled, with the
 * faction picture, red, lasting w->life), move / renew the others; drop the ones not wanted for
 * more than the list's grace. */
static void marker_list_sync(marker_list_t* L, const marker_want_t* wants, int n, int32_t label, uint64_t picture,
                             uintptr_t ground)
{
    static const float k_no_point[3] = { 0.0f, 0.0f, 0.0f };
    L->generation++;

    for (int i = 0; i < n; i++) {
        const marker_want_t* w = &wants[i];
        marker_slot_t* s = NULL;
        for (int j = 0; j < L->count; j++)
            if (L->slot[j].key == w->key)
                s = &L->slot[j];
        if (!s) {
            if (L->count > MARKER_SLOTS - 1)
                continue;
            s = &L->slot[L->count++];
            memset(s, 0, sizeof *s);
            s->key = w->key;
        }

        bool place = !s->placed;
        if (!place && !marker_refresh(s, w, ground)) {
            s->placed = 0;
            place = true;
        }
        if (place) {
            if (s->failed && s->tried_version == w->version) {
                s->seen = L->generation; /* the ring was full for this version: do not retry */
                s->missed = 0;
                continue;
            }
            int r = ping_create(&s->ping, (int)FI(quiet_mark_kind), w->has_point ? w->point : k_no_point, w->target,
                                (uint8_t)w->on_target, L->sound);
            s->placed = (int32_t)(0 < r);
            s->version = w->version;
            s->failed = (int32_t)(r < 0);
            s->tried_version = w->version;
            if (0 < r) {
                if (w->has_point) {
                    memcpy(s->point, w->point, sizeof s->point);
                    s->point_set = 1;
                }
                ping_mark_t m;
                memset(&m, 0, sizeof m);
                m.set_label = (int32_t)(label != 0);
                m.label = (uint32_t)label;
                m.set_picture = (int32_t)(picture != 0);
                m.picture = picture;
                red_tint_load();
                m.set_tint = 1;
                memcpy(m.tint, s_red_tint, sizeof m.tint);
                m.set_life = 1;
                m.life = w->life;
                ping_mark(&s->ping, &m, NULL);
                s->tinted = 0;
            }
            if (!s->placed) {
                s->seen = L->generation;
                s->missed = 0;
                continue;
            }
            if (++s->placements == 4)
                bh_log("enemy reinforcements: a marker had to be placed again 3 times (it keeps disappearing)");
        }

        s->seen = L->generation;
        s->missed = 0;
        /* outline it red once the game has finished showing it as fresh */
        if (s->placed && !s->tinted && ping_alive(&s->ping) &&
            rd_bit(s->ping.entry + FI(comms_flags), (int)FI(comms_fresh_bit)) == 0) {
            red_tint_load();
            if (ping_alive(&s->ping) && rd_bit(s->ping.entry + FI(comms_flags), (int)FI(comms_fresh_bit)) == 0) {
                float rgb[3] = { s_red_tint[1], s_red_tint[2], s_red_tint[3] };
                ping_tint(s->ping.comms, s->ping.entry, -1, rgb);
            }
            s->tinted = 1;
        }
    }

    int kept = 0;
    for (int j = 0; j < L->count; j++) {
        marker_slot_t* s = &L->slot[j];
        if (s->seen == L->generation || s->missed++ < L->grace) {
            L->slot[kept++] = *s;
        } else if (s->placed) {
            ping_expire(&s->ping);
            s->ping.live = 0;
        }
    }
    L->count = kept;
}

/* the enemy abilities running now (up to 256). */
static int abilities_scan(void)
{
    int n = 0;
    uintptr_t mgr = rd_global(FI(ability_manager));
    if (!mgr)
        return 0;
    uintptr_t rows = rd_ptr(AT(mgr, ability_rows));
    uintptr_t owners = rd_ptr(AT(mgr, ability_owners));
    uint32_t count = 0;
    if (!owners || !rows || !rd_u32(AT(mgr, ability_count), &count) || count == 0)
        return 0;
    for (uint32_t i = 0; i < count && n < 256; i++) {
        uintptr_t row = FI(ability_stride) * (uintptr_t)i + rows;
        uint8_t running = 0;
        uint32_t id = 0, owner = 0;
        float t, speed;
        if (!rd_u8(AT(row, ability_running), &running) || !running)
            continue;
        if (!rd_u32(AT(row, ability_id), &id) || id == 0)
            continue;
        if (!rd_f32(AT(row, ability_time), &t) || !rd_f32(AT(row, ability_speed), &speed))
            continue;
        uintptr_t orec = rd_ptr((const void*)(FI(ability_owner_stride) * (uintptr_t)i + owners));
        if (!orec || !rd_u32(AT(orec, ability_owner_entity), &owner))
            continue;
        s_abilities[n].owner = owner;
        s_abilities[n].ability = id;
        s_abilities[n].time = t;
        s_abilities[n].speed = speed;
        n++;
    }
    return n;
}

static void calls_file_write(void)
{
    if (s_calls_path[0] == '\0')
        return;
    FILE* f = fopen(s_calls_path, "w");
    if (!f)
        return;
    fwrite(k_calls_header, 0x69, 1, f);
    for (int i = 0; i < s_learned_count; i++)
        fprintf(f, "%u %.3f\n", s_learned[i].ability, (double)s_learned[i].calls_at);
    fclose(f);
}

/* An enemy just started calling reinforcements: whatever ability it is running now (time t in) is a
 * calling ability that calls t seconds in. */
static void calls_learn_from(uint32_t owner, int n_abilities)
{
    for (int i = 0; i < n_abilities; i++) {
        const ability_run_t* a = &s_abilities[i];
        if (a->owner != owner || !(a->speed > 0.0f))
            continue;
        uint32_t id = a->ability;
        float t = a->time;
        int k;
        for (k = 0; k < s_learned_count; k++)
            if (s_learned[k].ability == id)
                break;
        if (k < s_learned_count) {
            float old = s_learned[k].calls_at;
            if (fabsf(old - t) < 0.05f)
                continue;
            s_learned[k].calls_at = t < old ? t : old;
        } else {
            if (s_learned_count > 0x3f)
                continue;
            s_learned[s_learned_count].ability = id;
            s_learned[s_learned_count].calls_at = t;
            s_learned_count++;
            bh_log("enemy callers: learned a calling ability (%u, calls %.2f s in)", id, (double)t);
        }
        calls_file_write();
    }
}

/* once per frame: the death marker, then (in a mission with Enemy Reinforcements on)
 * the enemy caller pings every 0.25 s and the reinforcement pings every 1/30 s. */
void world_pings_frame(void)
{
    float dt = g_game.hud.dt;
    if (!isfinite(dt))
        dt = FRAME_DT;

    /* ---- death marker */
    bool marker_off = g_set.marker_grave == 0.0;
    int state = g_game.hud.in_mission;
    int dead = -1, landed = -1;
    if (!(state != 1 || g_game.diver.avatar == -1 || marker_off)) {
        landed = g_game.diver.landed;
        dead = g_game.diver.dead;
    }
    landed = (dead != 0 ? -1 : 0) | landed;
    death_pings_update(g_set.marker_grave != 0.0, state, dead, landed);

    uintptr_t rec;
    uint32_t unit = 0;
    if (dead == 1 && !marker_off && s_death_state.placed == 0 && s_death_count <= 7 &&
        (rec = entity_record(g_game.diver.avatar)) != 0 && rd_u32(AT(rec, record_engine_unit), &unit) && unit != 0) {
        int32_t node = GFN(unit_node)(unit, FU32(avatar_head_node));
        if (node > 0) {
            const float* head = (const float*)GFN(unit_world_position)(unit, node);
            float pos[3];
            if (head && rd_f32(head, &pos[0]) && rd_f32(head + 1, &pos[1]) && rd_f32(head + 2, &pos[2])) {
                ping_t ping;
                int r = ping_create(&ping, (int)FI(quiet_mark_kind), pos, 0, 0, 0);
                if (r < 0) {
                    if (s_death_state.ring_full_logged == 0)
                        bh_log("death marker: the ping ring is full");
                    s_death_state.ring_full_logged = 1;
                } else {
                    s_death_state.placed = 1;
                    if (r != 0) {
                        ping_mark_t m;
                        memset(&m, 0, sizeof m);
                        m.set_label = 1;
                        m.label = FU32(dead_label);
                        m.set_picture = 1;
                        m.picture = g_fact_u64[22];
                        if (ping_mark(&ping, &m, NULL)) {
                            s_death[s_death_count] = ping;
                            s_death_timed[s_death_count] = 0;
                            s_death_expiry[s_death_count] = NAN;
                            s_death_count++;
                        }
                    }
                }
            }
        }
    }

    /* ---- enemy callers and reinforcements */
    if (state == 0 || g_set.marker_reinforcements == 0.0) {
        marker_list_clear(&s_callers);
        marker_list_clear(&s_reinforcements);
        s_known_count = 0;
        s_history_count = 0;
        s_next_reinforcements = 0.0f;
        s_next_callers = 0.0f;
        s_clock = 0.0f;
        return;
    }
    if (state != 1)
        return;

    if (s_calls_loaded == 0) {
        s_calls_loaded = 1;
        FILE* f;
        if (s_calls_path[0] != '\0' && (f = fopen(s_calls_path, "r")) != NULL) {
            while (s_learned_count < 0x40) {
                uint32_t id;
                float at;
                if (fscanf(f, "%u %f", &id, &at) != 2)
                    break;
                if (0.0f < at && at < 120.0f) {
                    s_learned[s_learned_count].ability = id;
                    s_learned[s_learned_count].calls_at = at;
                    s_learned_count++;
                }
            }
            fclose(f);
        }
    }

    float clock = dt + s_clock;
    float next_callers = s_next_callers, next_reinforcements = s_next_reinforcements;
    s_clock = clock;
    if (!(clock >= next_callers) && !(clock >= next_reinforcements))
        return;

    /* reinforcement encounters: where each brings its next wave; and which enemies are calling */
    int n_abilities = -1;
    int n_reinf = 0;
    marker_want_t reinf[32];
    uintptr_t enc = rd_global(FI(encounter_manager));
    uint32_t enc_count = 0;
    if (!enc || !rd_u32(AT(enc, encounter_count), &enc_count) || enc_count == 0) {
        s_known_count = 0;
    } else {
        uintptr_t rows = rd_ptr(AT(enc, encounter_rows));
        uintptr_t points = rd_ptr(AT(enc, encounter_points));
        uintptr_t owners = rd_ptr(AT(enc, encounter_owners));
        int32_t known[64];
        int n_known = 0;
        if (rows && points && owners) {
            for (uint32_t i = 0; i < enc_count && n_reinf < 32; i++) {
                uintptr_t row = FI(encounter_stride) * (uintptr_t)i + rows;
                int32_t kind;
                uint8_t active;
                float next_wave;
                uint32_t owner;
                if (!rd_u32(AT(row, encounter_kind), (uint32_t*)&kind) || kind != (int)FI(encounter_enemy_call_kind))
                    continue;
                if (!rd_u8(AT(row, encounter_active), &active) || !active)
                    continue;
                if (!rd_f32(AT(row, encounter_next_wave), &next_wave))
                    continue;
                uintptr_t orec = rd_ptr((const void*)(FI(encounter_owner_stride) * (uintptr_t)i + owners));
                if (!orec || !rd_u32(AT(orec, encounter_owner_entity), &owner))
                    continue;

                if (n_known < 64)
                    known[n_known++] = (int32_t)owner;
                bool is_new = true;
                for (int k = 0; k < s_known_count; k++)
                    if (s_known_callers[k] == (int32_t)owner)
                        is_new = false;
                if (is_new && n_abilities < 0)
                    n_abilities = abilities_scan();
                if (is_new && n_abilities > 0)
                    calls_learn_from(owner, n_abilities);

                uintptr_t pts = FI(encounter_points_stride) * (uintptr_t)i + points;
                uint32_t n_pts, next_pt, order, waves;
                float p[3];
                if (!rd_u32(AT(pts, encounter_point_count), &n_pts))
                    continue;
                if (!rd_u32(AT(row, encounter_next_point), &next_pt) || next_pt >= n_pts)
                    continue;
                if (!rd_u32((const void*)(FI(encounter_point_order_width) * (uintptr_t)next_pt + FI(encounter_point_order) + pts), &order) ||
                    order >= n_pts)
                    continue;
                const float* pp = (const float*)(FI(encounter_point_stride) * (FI(encounter_point_base) + (uintptr_t)order) + pts);
                if (!rd_f32(pp, &p[0]) || !rd_f32(pp + 1, &p[1]) || !rd_f32(pp + 2, &p[2]))
                    continue;
                if (!rd_u32(AT(row, encounter_waves_done), &waves))
                    continue;
                marker_want_t* w = &reinf[n_reinf++];
                w->key = (int32_t)owner;
                w->target = 0;
                w->on_target = 0;
                w->has_point = 1;
                memcpy(w->point, p, sizeof p);
                w->version = (int32_t)waves;
                w->life = next_wave > 0.0f ? next_wave : 0.0f;
            }
        }
        memcpy(s_known_callers, known, (size_t)n_known * 4);
        s_known_count = n_known;
    }

    /* the faction: wave label and ping picture */
    uintptr_t director = rd_global(FI(enemy_faction_director));
    uint32_t faction_set = 0, faction = 0;
    int64_t wave_label = FI(enemy_wave_label);
    uint64_t picture = 0;
    if (director && rd_u32(AT(director, enemy_faction_set), &faction_set)) {
        if (rd_u32(AT(director, enemy_faction), &faction)) {
            if (faction_set != 0) {
                if (faction == (uint32_t)(int)FI(faction_bugs))
                    wave_label = FI(bug_breach_label);
                else if (faction == (uint32_t)(int)FI(faction_squids))
                    wave_label = FI(squid_ships_label);
                else if (faction == (uint32_t)(int)FI(faction_bots))
                    wave_label = FI(bot_drop_label);
            }
            if (faction & (uint32_t)FI(faction_bugs_bit))
                picture = g_fact_u64[6];
            else
                picture = g_fact_u64[5 + 2 * ((faction & (uint32_t)FI(faction_bots_bit)) == 0)];
        }
    }

    /* the callers' pings are labelled with the reinforce stratagem's name */
    uintptr_t srec = rd_ptr((const void*)game_rva(FI(stratagem_record_stride) * FI(reinforce_stratagem) + FI(stratagem_records)));
    uint32_t reinforce_name = 0;
    if (srec)
        rd_u32(AT(srec, stratagem_record_name), &reinforce_name);
    uintptr_t ground = rd_global(FI(ground_world));

    if (clock >= next_callers) {
        marker_want_t calls[32];
        int n_calls = 0;
        uintptr_t ed = rd_global(FI(encounter_director));
        float cooldown;
        if (ed && rd_f32(AT(ed, encounter_call_cooldown), &cooldown) && !(0.0f < cooldown)) {
            if (n_abilities < 0)
                n_abilities = abilities_scan();
            for (int i = 0; i < n_abilities && n_calls < 32; i++) {
                const ability_run_t* a = &s_abilities[i];
                float calls_at = NAN;
                for (int k = 0; k < s_learned_count; k++) {
                    if (s_learned[k].ability == a->ability) {
                        calls_at = s_learned[k].calls_at;
                        break;
                    }
                }

                /* count how often this enemy (re)started an ability: the ping's version */
                int runs = 1;
                int h;
                for (h = 0; h < s_history_count; h++)
                    if (s_history[h].owner == a->owner)
                        break;
                if (h < s_history_count) {
                    caller_history_t* c = &s_history[h];
                    if (c->ability != a->ability || c->time > a->time) {
                        c->ability = a->ability;
                        runs = ++c->runs;
                    } else {
                        runs = c->runs;
                    }
                    c->time = a->time;
                } else if (s_history_count < 0x80) {
                    caller_history_t* c = &s_history[s_history_count++];
                    c->owner = a->owner;
                    c->ability = a->ability;
                    c->time = a->time;
                    c->runs = 1;
                }

                if (isfinite(calls_at) && a->speed > 0.0f && a->time < calls_at) {
                    marker_want_t* w = &calls[n_calls++];
                    memset(w, 0, sizeof *w);
                    w->key = (int32_t)a->owner;
                    w->target = a->owner;
                    w->on_target = 1;
                    w->version = runs;
                    w->life = (calls_at - a->time) / a->speed;
                }
            }
        }
        marker_list_sync(&s_callers, calls, n_calls, (int32_t)reinforce_name, picture, ground);
        s_next_callers = s_clock + 0.25f;
    }
    if (next_reinforcements <= clock) {
        marker_list_sync(&s_reinforcements, reinf, n_reinf, (int32_t)wave_label, picture, ground);
        s_next_reinforcements = s_clock + 0.033333335f;
    }
}

/* forget every ping (they are expired in the game). */
void world_pings_reset(void)
{
    s_death_state.placed = 0;
    s_death_state.ring_full_logged = 0;
    for (int i = 0; i < s_death_count; i++) {
        ping_expire(&s_death[i]);
        s_death[i].live = 0;
    }
    s_death_count = 0;
    marker_list_clear(&s_callers);
    marker_list_clear(&s_reinforcements);
    s_known_count = 0;
    s_history_count = 0;
}
