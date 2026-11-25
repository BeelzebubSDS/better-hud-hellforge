/* Beelzebub's Better Hud: the game-state readers.
 *
 * What the HUD shows comes from here: the game's own HUD (whether the mission HUD is up, the self panel's numbers and
 * colours), the local diver (which avatar, alive, first person, aiming, seated), the held weapon (rounds, heat, charge,
 * weapon settings, fire mode), grenades, the backpack and the reload. Every read is guarded (bhud.h): a value that
 * cannot be read stays "unknown" (-1, NaN) and the HUD leaves that part out. */
#include "game.h"

#include <math.h>
#include <string.h>

BhGame g_game;

#define P(x) ((const void*)(uintptr_t)(x))

/* ---- shared helpers (bhud.h) ---------------------------------------------------------------------------------------- */
uintptr_t rd_global(uintptr_t rva)
{
    return rd_ptr(P(game_rva(rva)));
}

int rd_bit(uintptr_t base, int bit)
{
    uint8_t b;
    if (bit < 0) return -1;
    if (!rd_u8(P(base + ((unsigned)bit >> 3)), &b)) return -1;
    return (b >> (bit & 7) & 1) != 0;
}

float ratio01(float value, float max)
{
    if (!isfinite(value)) return NAN;
    if (!(max > 0.0f) || !isfinite(max)) return NAN;
    float r = value / max;
    float c = r <= 1.0f ? r : 1.0f;
    return r < 0.0f ? 0.0f : c;
}

int map_find(uintptr_t map, uint32_t key, uint32_t none)
{
    uint32_t cap;
    struct { uint32_t key; int32_t value; } kv;
    if (!map || key == none) return -1;
    if (!rd_ptr(P(map))) return -1;
    if (!rd_u32(AT(map, map_capacity), &cap) || cap == 0) return -1;
    uintptr_t entry = GFN(open_map_find)(map, key, 1);
    if (!entry) return -1;
    if (!rd_mem(P(entry), &kv, sizeof kv) || kv.key != key) return -1;
    return kv.value != (int32_t)FI(map_missing) ? kv.value : -1;
}

uintptr_t entity_record(int id)
{
    if (id == -1) return 0;
    return GFN(entity_record)((uint32_t)id);
}

uint64_t rd_u64_or0(const void* p)
{
    uint64_t v = 0;
    if (p) rd_u64(p, &v);
    return v;
}

/* a bit of an action word block; -1 when the block is not there or unreadable */
static int action_bit(uintptr_t base, int bit)
{
    return base ? rd_bit(base, bit) : -1;
}

static bool rd_rgb(uintptr_t at, float out[3])
{
    return rd_f32(P(at), &out[0]) && rd_f32(P(at + 4), &out[1]) && rd_f32(P(at + 8), &out[2]);
}

/* the row of `key` in a manager's open map: rows + index * stride, 0 when not found (unused) */
uintptr_t game_row_of(uintptr_t manager_rva, uintptr_t map_at, int key, uintptr_t rows_at, uintptr_t stride, int* index)
{
    if (index) *index = -1;
    uintptr_t m = rd_ptr(P(game_rva(manager_rva)));
    if (!m) return 0;
    int i = map_find(m + map_at, (uint32_t)key, g_game.hud.lookup_invalid);
    if (index) *index = i;
    if (i < 0) return 0;
    uintptr_t rows = rd_ptr(P(m + rows_at));
    if (!rows) return 0;
    return (uintptr_t)(uint32_t)i * stride + rows;
}

/* the item in an inventory slot of an avatar, -1 (unused: callers read it where they need it) */
int game_item_of_slot(uintptr_t inventory, int avatar, int slot)
{
    uint32_t out = 0xffffffffu;
    if (slot != -1 && avatar != -1 && inventory) GFN(item_of_slot)(inventory, &out, (uint32_t)avatar, (uint32_t)slot);
    return (int)out;
}

/* the weapon an entity wields (plain, or the one that fires), -1 (unused: callers read it where they need it) */
int game_wielded(int entity, int fire)
{
    uintptr_t m = rd_global((uintptr_t)FI(weapon_wielder_manager));
    uint32_t out = 0xffffffffu;
    if (entity != -1 && m)
        GFN(wielder_get)(m, &out, (uint32_t)entity, (uint32_t)FI(wield_slot_zero),
                         (uint32_t)(int32_t)(fire ? F(wield_flag_fire) : F(wield_flag_plain)));
    return (int)out;
}

/* ---- the game's HUD ------------------------------------------------------------------------------------------------- */
int game_read_hud(int full)
{
    BhHud* h = &g_game.hud;
    uint32_t scene;
    uint8_t lang, built, gate = 0;
    uint32_t shown;

    h->hud = 0;
    h->mission_hud = 0;
    h->self_panel = 0;
    h->self_shown = 0;
    h->ready = 0;
    h->opacity = 0.0f;
    h->_pad44 = 0;
    h->in_mission = -1;
    h->_pad14 = 0;
    h->dt = NAN;
    h->clock = NAN;

    if (!rd_u32(P(game_rva((uintptr_t)FI(hud_local_invalid))), &h->local_invalid)) h->local_invalid = 0xffffffffu;
    if (!rd_u32(P(game_rva((uintptr_t)FI(stratagem_invalid_avatar))), &h->avatar_invalid)) h->avatar_invalid = 0xffffffffu;
    if (!rd_u32(P(game_rva((uintptr_t)FI(invalid_id))), &h->invalid_id)) h->invalid_id = 0xffffffffu;
    if (!rd_u32(P(game_rva((uintptr_t)FI(entity_lookup_invalid))), &h->lookup_invalid)) h->lookup_invalid = 0xffffffffu;

    uintptr_t scenes = rd_global((uintptr_t)FI(hud_scene_manager));
    if (!scenes) return 0;
    if (!rd_u32(AT(scenes, hud_scene), &scene)) return 0;
    h->in_mission = (int32_t)scene == (int32_t)FI(hud_scene_mission);
    if (!h->in_mission) return 0;
    h->hud = rd_global((uintptr_t)FI(roots_hud_manager_rva));
    if (!h->hud) return 0;
    h->mission_hud = h->hud + (uintptr_t)FI(hud_widgets_mission_hud);
    h->self_panel = h->mission_hud + (uintptr_t)FI(hud_widgets_panels_self_panel_at);
    if (!full) return 0;

    /* not while the game switches its language (the HUD is rebuilt) */
    uintptr_t language = rd_global((uintptr_t)FI(ui_language_manager));
    if (!language) return 0;
    if (!rd_u8(AT(language, ui_language_switch), &lang)) return 0;
    if (lang) return 0;

    if (!rd_u8(AT(h->hud, hud_built), &built) || !built || !rd_u32(P(h->self_panel), &shown))
    {
        h->self_shown = 0;
        return 0;
    }
    h->self_shown = shown != 0;
    if (!shown) return 0;
    bool ok = rd_u8(AT(h->mission_hud, hud_gate_ready), &gate);
    h->ready = gate && ok;
    if (!rd_f32(AT(h->self_panel, widget_inherited_opacity), &h->opacity)) h->opacity = NAN;
    uintptr_t clock = rd_global((uintptr_t)FI(stratagem_slots_clock_global));
    if (!clock || !rd_f32(AT(clock, hud_dt_at), &h->dt)) h->dt = NAN;
    if (!rd_f32(AT(h->mission_hud, hud_clock), &h->clock)) h->clock = NAN;
    return 1;
}

int game_map_open(void)
{
    uint8_t open = 0;
    if (!g_game.hud.hud) return 0;
    bool ok = rd_u8(AT(g_game.hud.hud, hud_map_open_at), &open);
    return open && ok;
}

bool game_health_colour(float rgb[3])
{
    if (!g_game.hud.ready) return false;
    uintptr_t fill = (uintptr_t)FI(health_bar_fill) + (uintptr_t)FI(self_panel_health_bar) + g_game.hud.self_panel;
    return rd_rgb(fill + (uintptr_t)FI(widget_local_colour), rgb);
}

/* the self panel's text colours (a colour that cannot be read is the magazine's) and the weapon block's opacity */
bool game_panel_colours(float magazine[3], float throwable[3], float reserve[3], float stims[3], float* opacity,
                        int throwable_held)
{
    uintptr_t panel = g_game.hud.self_panel;
    float o;
    if (!g_game.hud.ready) return false;
    bool ok = rd_rgb((uintptr_t)FI(self_magazine_fill) + panel + (uintptr_t)FI(widget_local_colour), magazine);
    if (!rd_rgb((uintptr_t)FI(self_throwable_text) + panel + (uintptr_t)FI(widget_local_colour), throwable))
        memcpy(throwable, magazine, 3 * sizeof(float));
    if (!rd_rgb((uintptr_t)FI(self_reserve_text) + panel + (uintptr_t)FI(widget_local_colour), reserve))
        memcpy(reserve, magazine, 3 * sizeof(float));
    if (!rd_rgb((uintptr_t)FI(self_stims_text) + panel + (uintptr_t)FI(widget_local_colour), stims))
        memcpy(stims, magazine, 3 * sizeof(float));
    *opacity = 1.0f;
    if (rd_f32(P((uintptr_t)FI(widget_local_opacity) + (uintptr_t)FI(self_weapon_block) + panel), &o)) *opacity = o;
    if (throwable_held && rd_f32(P((uintptr_t)FI(widget_local_opacity) + (uintptr_t)FI(self_throwable_text) + panel), &o))
        *opacity = o;
    return ok;
}

bool game_magazine_outline_size(float size[2])
{
    if (!g_game.hud.ready) return false;
    uintptr_t at = (uintptr_t)FI(hud_widgets_size_x) + (uintptr_t)FI(panel_magazine_outline) + g_game.hud.self_panel;
    return rd_f32(P(at), &size[0]) && rd_f32(P(at + 4), &size[1]);
}

uint64_t game_throwable_picture(float size[2])
{
    uint64_t picture = 0;
    if (!g_game.hud.ready || !rd_u64(AT(g_game.hud.self_panel, self_panel_throwable_picture), &picture)) return 0;
    uintptr_t at = (uintptr_t)FI(hud_widgets_size_x) + (uintptr_t)FI(self_panel_throwable_icon) + g_game.hud.self_panel;
    if (!rd_f32(P(at), &size[0]) || !rd_f32(P(at + 4), &size[1]))
    {
        size[0] = 0.0f;
        size[1] = 0.0f;
    }
    return picture;
}

uint64_t game_weapon_picture(void)
{
    uint64_t picture = 0;
    if (g_game.hud.ready) rd_u64(AT(g_game.hud.self_panel, self_panel_weapon_picture), &picture);
    return picture;
}

void game_read_self_panel(BhSelfPanel* p)
{
    uintptr_t panel = g_game.hud.self_panel;
    int32_t slot = -1, state, i32;
    uint32_t u32;
    uint8_t b = 0;
    bool ok;

    memset(p, 0, sizeof *p);
    p->rounds = -1;
    p->gauge = NAN;
    p->held_throwables = -1;
    p->grenades = -1;
    p->reserve = -1;
    p->stims = -1;
    p->pack_gauge = NAN;
    p->health = NAN;
    p->stamina = NAN;
    if (!g_game.hud.ready) return;

    ok = rd_u32(AT(panel, hud_self_last_slot), (uint32_t*)&slot);
    p->throwable_held = ok && slot == (int32_t)FI(throwable_slot);
    if (rd_i32(AT(panel, hud_weapon_ammo_state), &state) &&
        !(p->no_ammo = state == (int32_t)FI(hud_ammo_none_state)))
    {
        p->rounds = rd_i32(AT(panel, hud_weapon_count_shown), &i32) ? i32 : -1;
        if (!rd_f32(AT(panel, ammo_gauge), &p->gauge)) p->gauge = NAN;
        ok = rd_u8(AT(panel, self_panel_magazine_low), &b);
        p->magazine_low = b && ok;
    }
    int32_t throwables = rd_i32(AT(panel, hud_self_throwables), &i32) ? i32 : -1;
    if (p->throwable_held) p->held_throwables = throwables;
    else p->grenades = throwables;

    int bit = (int)(int64_t)F(widget_shown_bit);
    if (bit < 0 || !rd_u8(P(((uint32_t)(bit >> 3) & 0xfffffff) + (uintptr_t)FI(spare_widget) + panel), &b))
        p->reserve_shown = 0;
    else
    {
        p->reserve_shown = (1 << (bit & 7) & b) != 0;
        if (p->reserve_shown)
        {
            if (!p->throwable_held && rd_u32(AT(panel, hud_weapon_reserve_shown), &u32)) p->reserve = (int32_t)u32;
            ok = rd_u8(AT(panel, self_panel_reserve_low), &b);
            p->reserve_low = b && ok;
        }
    }
    p->stims = rd_i32(AT(panel, self_panel_stims), &i32) ? i32 : -1;
    ok = rd_u8(AT(panel, self_panel_pack_low), &b);
    p->pack_low = b && ok;
    if (!rd_f32(P((uintptr_t)FI(health_bar_drawn) + (uintptr_t)FI(self_panel_health_bar) + panel), &p->health))
        p->health = NAN;
    ok = rd_u8(AT(panel, self_panel_health_danger), &b);
    p->health_danger = b && ok;
    if (!rd_f32(P((uintptr_t)FI(stamina_panel_share) + (uintptr_t)FI(hud_widgets_stamina_panel_at) + g_game.hud.mission_hud),
                &p->stamina))
        p->stamina = NAN;
    if (!rd_f32(AT(panel, self_panel_gauge_shown), &p->pack_gauge)) p->pack_gauge = NAN;
    bit = (int)FI(widget_shown_bit);
    p->pack_shown = 0;
    if (bit >= 0 && rd_u8(P(((uint32_t)((uint64_t)FI(widget_shown_bit) >> 3) & 0xfffffff) + panel +
                            (uintptr_t)FI(self_panel_pack_cell)),
                          &b))
        p->pack_shown = (b >> (bit & 7) & 1) != 0;
}

/* the heat shown as a percentage (100 cold .. 0 overheated), -1 for a weapon without heat */
int game_heat_percent(const BhSelfPanel* p)
{
    if (g_game.weapon.heat_index < 0) return -1;
    if (!isfinite(p->gauge)) return -1;
    float g = 0.0f;
    if (p->gauge >= 0.0f) g = p->gauge <= 1.0f ? p->gauge : 1.0f;
    return (int)((1.0f - g) * 100.0f + 0.5f);
}

/* ---- the local player and diver ------------------------------------------------------------------------------------- */
/* the camera's current entry (its ring of entries), 0 */
static uintptr_t camera_entry(void)
{
    uint32_t head, tail;
    uintptr_t cam = rd_global((uintptr_t)FI(camera_manager));
    if (!cam || !rd_u32(AT(cam, camera_head), &head) || !rd_u32(AT(cam, camera_tail), &tail)) return 0;
    if (head == tail) return cam + (uintptr_t)FI(camera_fallback);
    return cam + (uintptr_t)FI(camera_entries) +
           (uintptr_t)FI(camera_stride) * ((uint32_t)(head - 1) % (uint32_t)((int32_t)FI(camera_mask) + 1));
}

void game_read_local_player(void)
{
    BhDiver* d = &g_game.diver;
    uint16_t mode;
    uint8_t paused;
    uint32_t count, player;

    d->avatar = -1;
    d->player = -1;
    d->players = 0;
    if (!g_game.hud.ready) return;
    uintptr_t cam = camera_entry();
    if (!cam || !rd_u16(P(cam), &mode) || (int16_t)mode == (int16_t)FI(camera_spectator)) return;
    if (!rd_u8(AT(g_game.hud.mission_hud, hud_local_pause), &paused) || paused) return;
    uintptr_t players = rd_global((uintptr_t)FI(roots_player_manager_rva));
    uint32_t avatar = 0xffffffffu;
    if (!players) return;
    if (!rd_u32(AT(players, roster_local_count), &count) || !count) return;
    uintptr_t local = rd_ptr(AT(players, roster_pointers));
    if (!local) return;
    if (!rd_u32(AT(local, roster_id), &player) || player == g_game.hud.local_invalid ||
        player == g_game.hud.avatar_invalid)
        return;
    GFN(avatar_of_player)(players, &avatar, player);
    if (avatar != g_game.hud.local_invalid)
    {
        d->avatar = (int32_t)avatar;
        d->player = (int32_t)player;
        d->players = players;
    }
}

/* the local player's stratagem key block (player manager + stratagem_slots_key_from_at), 0 */
uint64_t game_local_stratagem_key(void)
{
    uint32_t count;
    uint64_t key = 0;
    uintptr_t players = rd_global((uintptr_t)FI(roots_player_manager_rva));
    if (!players) return 0;
    if (!rd_u32(AT(players, roster_local_count), &count) || !count) return 0;
    rd_u64(AT(players, stratagem_slots_key_from_at), &key);
    return key;
}

/* full: read the controller (actions, view); alive_check: read the drop-in state even without full */
void game_read_diver(int full, int alive_check)
{
    BhDiver* d = &g_game.diver;
    const int avatar = d->avatar;
    uint32_t id = 0;

    /* everything after the player is reset; the seat (game_read_seat, earlier this frame) is kept */
    int32_t seated = d->seated, driver = d->driver;
    uintptr_t seat = d->seat;
    memset((char*)d + offsetof(BhDiver, avatars), 0, sizeof *d - offsetof(BhDiver, avatars));
    d->seated = seated, d->driver = driver, d->seat = seat;
    d->weapon = -1, d->fire_weapon = -1;
    d->index = -1;
    d->dead = -1, d->landed = -1;
    d->first_person = d->third_person = d->aiming = d->switching = -1;
    d->throw_holding = -1;
    if (avatar == -1) return;

    uintptr_t health = rd_global((uintptr_t)FI(health_manager));
    if (health) d->dead = GFN(dead_of)(health, (uint32_t)avatar);
    if (full || (alive_check && !d->dead))
    {
        d->avatars = rd_global((uintptr_t)FI(roots_avatar_manager_rva));
        if (d->avatars)
            d->index = map_find(d->avatars + (uintptr_t)FI(roots_avatar_manager_map), (uint32_t)avatar,
                                g_game.hud.invalid_id);
        if (full && d->index >= 0)
        {
            uintptr_t row = (uintptr_t)FI(roots_avatar_manager_controller_stride) * (uint32_t)d->index +
                            (uintptr_t)FI(roots_avatar_manager_controller_base) + d->avatars;
            bool ok = rd_u32(AT(row, avatar_controller_dive_identity_offset), &id);
            d->controlled = ok && (int32_t)id == avatar;
            if (d->controlled)
            {
                d->actions = row + (uintptr_t)FI(avatar_action_words);
                int fp = action_bit(d->actions, (int)FI(first_person_action_bit));
                d->first_person = fp;
                if (fp >= 0) d->third_person = fp ^ 1;
                d->aiming = action_bit(d->actions, (int)FI(aim_action_bit));
                /* (the word's address is checked, not the block's: a missing block reads at a small address and fails) */
                d->switching = action_bit((uintptr_t)FI(switch_action_word) + d->actions, (int)FI(switch_action_bit));
                d->throw_holding = action_bit((uintptr_t)FI(throw_holding_word) +
                                                  (uintptr_t)FI(roots_avatar_manager_controller_stride) *
                                                      (uintptr_t)(intptr_t)d->index +
                                                  d->avatars,
                                              (int)FI(throw_holding_bit));
            }
        }
    }

    int dead = d->dead;
    if (dead == 0 && d->index >= 0)
    {
        if (alive_check || d->controlled) d->landed = !GFN(dropping_of)(d->avatars, (uint32_t)d->index);
    }
    d->active = 0;
    if (d->controlled && dead == 0 && d->landed == 1 && isfinite(g_game.hud.opacity))
        d->active = g_game.hud.opacity > 0.0f;
}

void game_read_diver_actions(void)
{
    BhDiver* d = &g_game.diver;
    if (!d->actions) return;
    d->throwing = 0;
    if (d->throw_holding == 1 && rd_bit(d->actions, (int)FI(throw_action_bit)) == 1) d->throwing = 1;
    int melee = 0;
    if ((uintptr_t)FI(melee_action_word) + d->actions)
        melee = rd_bit((uintptr_t)FI(melee_action_word) + d->actions, (int)FI(melee_action_bit)) == 1;
    d->melee = melee;
    int fire = 0;
    if ((uintptr_t)FI(fire_action_word) + d->actions)
        fire = rd_bit((uintptr_t)FI(fire_action_word) + d->actions, (int)FI(fire_action_bit)) == 1;
    d->busy = d->melee != 0 || fire || d->throwing != 0 || d->first_person == 1 || d->aiming == 1;
    d->firing = fire;
}

void game_read_seat(void)
{
    BhDiver* d = &g_game.diver;
    uint32_t occupant = 0, role;
    d->seated = 0;
    d->driver = 0;
    d->seat = 0;
    uintptr_t seats = rd_global((uintptr_t)FI(seater_manager));
    if (!seats || d->avatar == -1) return;
    int i = map_find((uintptr_t)FI(seater_map) + seats, (uint32_t)d->avatar, g_game.hud.invalid_id);
    if (i < 0) return;
    uintptr_t rows = rd_ptr(AT(seats, seater_rows_at));
    if (!rows) return;
    d->seat = (uintptr_t)FI(seater_row_shift) * (uint32_t)i + rows;
    bool ok = rd_u32(P(d->seat), &occupant);
    d->seated = occupant != g_game.hud.avatar_invalid && ok;
    int driver = 0;
    if (d->seated && rd_u32(AT(d->seat, seat_role_at), &role)) driver = (int32_t)role == (int32_t)FI(seat_role_driver);
    d->driver = driver;
}

void game_read_wielded(void)
{
    BhDiver* d = &g_game.diver;
    int avatar = d->avatar;
    uint32_t out;

    uintptr_t m = rd_global((uintptr_t)FI(weapon_wielder_manager));
    int weapon = -1;
    if (avatar != -1 && m)
    {
        out = 0xffffffffu;
        GFN(wielder_get)(m, &out, (uint32_t)avatar, (uint32_t)FI(wield_slot_zero), (uint32_t)(int32_t)F(wield_flag_plain));
        weapon = (int)out;
    }
    d->weapon = weapon;
    avatar = d->avatar;
    m = rd_global((uintptr_t)FI(weapon_wielder_manager));
    int fire = -1;
    if (avatar != -1 && m)
    {
        out = 0xffffffffu;
        GFN(wielder_get)(m, &out, (uint32_t)avatar, (uint32_t)FI(wield_slot_zero), (uint32_t)(int32_t)F(wield_flag_fire));
        fire = (int)out;
    }
    d->fire_weapon = fire;
    d->weapon_record = d->weapon == -1 ? 0 : GFN(entity_record)((uint32_t)d->weapon);
}

/* Where the 3D HUD hangs: the weapon's muzzle while aiming in third person, else the diver's head. Also decides
 * whether the 3D HUD may show at all this frame (no terminal, no weapon wheel, not driving, the panel bright). */
void game_read_anchor(int reloading)
{
    BhDiver* d = &g_game.diver;
    uint8_t bright = 1, wheel_closed = 1;
    uint32_t terminal = (uint32_t)(int32_t)FI(avatar_terminal_none);
    uint32_t fire_count, fire_unit, left, right;
    int32_t node;

    d->hud_visible = 0;
    d->near_camera = 0;
    d->fires = 0;
    d->avatar_unit = 0;
    d->anchor_unit = 0;
    d->anchor_node = -1;
    if (!d->active) return;
    if (d->first_person == 1 || d->seated) d->near_camera = 1;
    rd_u8(AT(g_game.hud.self_panel, self_panel_bright), &bright);
    rd_u8(AT(g_game.hud.hud, hud_weapon_wheel_closed), &wheel_closed);
    rd_u32(P((uintptr_t)FI(avatar_terminal_stride) * (uintptr_t)(intptr_t)d->index + (uintptr_t)FI(avatar_terminal_at) +
             d->avatars),
           &terminal);
    if (!bright || d->driver || !wheel_closed || (int32_t)terminal != (int32_t)FI(avatar_terminal_none)) return;
    d->hud_visible = 1;
    if (d->third_person != 1) return;

    if (d->avatar != -1)
    {
        uintptr_t rec = GFN(entity_record)((uint32_t)d->avatar);
        if (rec) rd_u32(AT(rec, record_engine_unit), &d->avatar_unit);
    }

    const int weapon = d->weapon;
    if (!reloading && d->aiming == 1 && d->switching != 1)
    {
        uintptr_t m = rd_global((uintptr_t)FI(weapon_data_manager));
        int i;
        uintptr_t rows;
        if (m && (i = map_find((uintptr_t)FI(weapon_data_map) + m, (uint32_t)weapon, g_game.hud.lookup_invalid)) >= 0 &&
            (rows = rd_ptr(AT(m, weapon_data_r1_at))) != 0)
        {
            uintptr_t row = rows + (uintptr_t)FI(weapon_data_r1_stride) * (uint32_t)i;
            if (row)
            {
                fire_count = 0, fire_unit = 0, left = 0, right = 0;
                bool count_ok = rd_u32(AT(row, weapon_data_fire_count), &fire_count);
                if (d->weapon_record) rd_u32(AT(d->weapon_record, record_engine_unit), &fire_unit);
                uintptr_t records = rd_ptr(AT(rd_global((uintptr_t)FI(weapon_data_manager)), weapon_data_records));
                uintptr_t data;
                if (records &&
                    (data = rd_ptr(P((uintptr_t)FI(weapon_data_record_stride) * (uint32_t)i + records))) != 0 &&
                    (data = GFN(weapon_data_open)(data)) != 0)
                {
                    rd_u32(AT(data, weapon_function_left), &left);
                    rd_u32(AT(data, weapon_function_right), &right);
                }
                /* a detonator weapon (its own function) keeps the HUD at the head */
                if (fire_unit && (int32_t)left != (int32_t)FI(weapon_function_detonator) &&
                    (int32_t)right != (int32_t)FI(weapon_function_detonator) && count_ok &&
                    (d->fires = fire_count != 0) && rd_i32(AT(row, weapon_data_fire_node), &node))
                {
                    d->anchor_unit = fire_unit;
                    d->anchor_node = node;
                    return;
                }
            }
        }
    }
    if (!d->avatar_unit) return;
    node = GFN(unit_node)(d->avatar_unit, (uint32_t)FI(avatar_head_node));
    if (node < 1) return;
    d->anchor_unit = d->avatar_unit;
    d->anchor_node = node;
}

/* ---- the held weapon ------------------------------------------------------------------------------------------------ */
void game_weapon_reset(void)
{
    BhWeapon* w = &g_game.weapon;
    memset(w, 0, sizeof *w);
    w->pack_item = -1;
    w->grenade = -1;
    w->item = -1;
    w->heat_index = -1;
    w->_unused_e0 = NAN;
    w->fuse_seconds = w->fuse_left = NAN;
    w->charge = w->overcharge = NAN;
    w->reload = w->arc_wait = NAN;
    w->pack_charge = w->pack_wait = NAN;
    w->pack_rounds = w->pack_feeds = -1;
    w->fuse_pick_seconds = -1;
}

/* The weapon the HUD describes: the self panel's shown slot (a vehicle's own weapon while seated), else the slot the
 * avatar used last. */
void game_read_weapon(void)
{
    BhWeapon* w = &g_game.weapon;
    BhDiver* d = &g_game.diver;
    uint32_t slot = 0xffffffffu, out, last;
    int item;
    uintptr_t record = 0;

    if (d->avatar == -1) return;
    rd_u32(AT(g_game.hud.self_panel, hud_self_last_slot), &slot);
    w->inventory = rd_global((uintptr_t)FI(inventory_manager));
    if (d->seated && d->weapon_record)
    {
        uint64_t key = 0;
        rd_u64(P(d->weapon_record), &key);
        if (GFN(book_entry_of)(key) && d->weapon != -1)
        {
            item = d->weapon;
            goto have_item;
        }
    }
    item = -1;
    if (w->inventory && d->avatar != -1 && slot != 0xffffffffu)
    {
        out = 0xffffffffu;
        GFN(item_of_slot)(w->inventory, &out, (uint32_t)d->avatar, slot);
        item = (int)out;
    }
have_item:;
    uintptr_t data = rd_global((uintptr_t)FI(weapon_data_manager));
    if (data && (int32_t)slot != (int32_t)FI(throwable_slot) &&
        map_find(data + (uintptr_t)FI(weapon_data_map), (uint32_t)item, g_game.hud.lookup_invalid) >= 0)
    {
        if (item == d->weapon)
        {
            record = d->weapon_record;
            if (record) goto found;
        }
        else if (item != -1)
        {
            record = GFN(entity_record)((uint32_t)item);
            if (record) goto found;
        }
    }

    /* not a weapon in the shown slot: the avatar's last weapon slot */
    item = -1;
    record = 0;
    uintptr_t avatars = rd_global((uintptr_t)FI(roots_avatar_manager_rva));
    if (avatars)
    {
        int i = map_find((uintptr_t)FI(roots_avatar_manager_map) + avatars, (uint32_t)d->avatar, g_game.hud.invalid_id);
        if (i >= 0 &&
            rd_u32(P((uintptr_t)FI(roots_avatar_manager_controller_stride) * (uint32_t)i + avatars +
                     (uintptr_t)FI(avatar_last_weapon_slot)),
                   &last) &&
            w->inventory && d->avatar != -1 && last != 0xffffffffu)
        {
            out = 0xffffffffu;
            GFN(item_of_slot)(w->inventory, &out, (uint32_t)d->avatar, last);
            item = (int)out;
            if (item != -1 && (uint32_t)item != g_game.hud.lookup_invalid)
                record = item == d->weapon ? d->weapon_record : GFN(entity_record)((uint32_t)item);
        }
    }
found:
    if (item == -1 || (uint32_t)item == g_game.hud.lookup_invalid) return;
    w->item = item;
    w->record = record;
    if (!record) return;
    uintptr_t heat = rd_global((uintptr_t)FI(weapon_heat_manager));
    if (heat) w->heat_index = map_find(heat + (uintptr_t)FI(weapon_heat_map), (uint32_t)item, g_game.hud.lookup_invalid);
}

/* the empty and full ammo icons of the weapon's data */
bool game_ammo_icons(uint64_t* empty, uint64_t* full)
{
    uint64_t key = 0;
    if (!g_game.weapon.record) return false;
    rd_u64(P(g_game.weapon.record), &key);
    if (!g_game.weapon.record) return false;
    uintptr_t data = GFN(weapon_data_find)(key);
    if (!data) return false;
    return rd_u64(AT(data, weapon_data_instance_ammo_icon_empty), empty) &&
           rd_u64(AT(data, weapon_data_instance_ammo_icon), full);
}

/* The weapon's settings (its "functions": light, sight, fuse...): three axes, each with its current option and, when
 * pick is set, the current option's icon data (found once per weapon/option and cached). */
static struct
{
    uintptr_t manager;
    int32_t weapon;
    int32_t axis;
    int32_t value;
    int32_t valid;
    uint64_t pick;
} s_axisCache[3];

void game_read_weapon_axes(int pick)
{
    BhWeapon* w = &g_game.weapon;
    const int weapon = g_game.diver.weapon;
    const int64_t axisAt[3] = {FI(weapon_data_r1_axis_1), FI(weapon_data_r1_axis_2), FI(weapon_data_r1_axis_3)};
    const int64_t option[3] = {FI(option_slot_1), FI(option_slot_2), FI(option_slot_3)};
    const int64_t rowsOf[3] = {FI(axis_rows_1), FI(axis_rows_2), FI(axis_rows_3)};
    uint32_t axis;
    int i;
    uintptr_t r1;

    uintptr_t m = rd_global((uintptr_t)FI(weapon_data_manager));
    if (!m || (i = map_find((uintptr_t)FI(weapon_data_map) + m, (uint32_t)weapon, g_game.hud.lookup_invalid)) < 0 ||
        !(r1 = rd_ptr(AT(m, weapon_data_r1_at))))
    {
        memset(s_axisCache, 0, sizeof s_axisCache);
        return;
    }
    uintptr_t row = (uintptr_t)FI(weapon_data_r1_stride) * (uint32_t)i + r1;
    uintptr_t modes = rd_ptr(AT(m, weapon_data_at));
    if (modes)
        rd_u32(P(modes + (uintptr_t)FI(weapon_data_raw_mode) + (uintptr_t)FI(weapon_data_stride) * (uint32_t)i),
               (uint32_t*)&w->fire_mode);
    rd_u32(AT(row, weapon_data_fire_count), (uint32_t*)&w->fire_count);
    for (int a = 0; a < 3; a++)
    {
        if (!rd_u32(P((uintptr_t)axisAt[a] + row), &axis)) continue;
        int value = (int)GFN(axis_value)(m, (uint32_t)weapon, (uint32_t)(int32_t)option[a]);
        w->axis_known[a] = 1;
        w->axis_id[a] = (int32_t)axis;
        w->axis_value[a] = value;
        if (!pick) continue;
        uint64_t found;
        if (!s_axisCache[a].valid || s_axisCache[a].manager != m || s_axisCache[a].weapon != weapon ||
            s_axisCache[a].axis != (int32_t)axis || s_axisCache[a].value != value)
        {
            /* the current option's data, kept only when the axis has another option to switch to */
            found = 0;
            int64_t n = rowsOf[a];
            if (n >= 1)
            {
                bool other = false;
                for (uint64_t k = 0; k != (uint64_t)n; k++)
                {
                    uint64_t data = 0;
                    int32_t candidate = GFN(axis_candidate)(m, (uint32_t)weapon, axis, (uint32_t)k, &data);
                    if (candidate == (int32_t)FI(candidate_none)) break;
                    uint64_t next = found ? found : data;
                    if (candidate != value)
                    {
                        other = true;
                        next = found;
                    }
                    found = next;
                }
                if (!other) found = 0;
            }
            s_axisCache[a].manager = m;
            s_axisCache[a].weapon = weapon;
            s_axisCache[a].axis = (int32_t)axis;
            s_axisCache[a].value = value;
            s_axisCache[a].valid = 1;
            s_axisCache[a].pick = found;
        }
        else
            found = s_axisCache[a].pick;
        w->axis_pick[a] = found;
    }
}

/* the charge of a charge weapon (railgun, quasar...), else a heat weapon's charge */
void game_read_charge(void)
{
    BhWeapon* w = &g_game.weapon;
    uintptr_t record = g_game.diver.weapon_record;
    const int weapon = g_game.diver.weapon;
    uint8_t flag;
    uint32_t stage;
    float elapsed, full, limit, burst, charge, firing;
    if (!record) return;

    uintptr_t m = rd_global((uintptr_t)FI(weapon_charge_manager));
    int i;
    uintptr_t rows, row;
    if (m && (i = map_find((uintptr_t)FI(weapon_charge_map) + m, (uint32_t)weapon, g_game.hud.lookup_invalid)) >= 0 &&
        (rows = rd_ptr(AT(m, weapon_charge_rows_at))) != 0 &&
        (row = rows + (uint32_t)i * (uintptr_t)FI(weapon_charge_rows_stride)) != 0 &&
        rd_u8(AT(row, weapon_charge_charging), &flag) && flag)
    {
        w->charging = 1;
        elapsed = NAN, full = NAN, limit = NAN;
        rd_f32(AT(row, weapon_charge_elapsed), &elapsed);
        uintptr_t c = GFN(charge_open)(record);
        if (c)
        {
            rd_f32(AT(c, charge_full_at), &full);
            if (w->fire_mode == (int32_t)FI(charge_unbound_mode))
            {
                /* a weapon that charges past full: its burst value while over, else its limit */
                float total = NAN;
                if (!rd_u8(AT(c, charge_explodes_flag), &flag) || !flag)
                {
                    if (rd_u32(AT(c, charge_burst_stage), &stage) && (int32_t)stage == (int32_t)FI(charge_over_stage) &&
                        rd_f32(AT(c, charge_burst_value), &burst) && burst > 0.0f)
                    {
                        limit = burst;
                        total = burst;
                    }
                }
                if (!isfinite(total))
                {
                    rd_f32(AT(c, charge_limit), &limit);
                    total = limit;
                }
                (void)limit;
                w->charge = ratio01(elapsed, total);
            }
            else
                w->charge = ratio01(elapsed, full);
            if (isfinite(full) && isfinite(elapsed) && full <= elapsed) w->overcharge = w->charge;
        }
    }
    if (isfinite(w->charge)) return;

    uintptr_t heat = rd_global((uintptr_t)FI(weapon_heat_manager));
    if (!heat) return;
    i = map_find((uintptr_t)FI(weapon_heat_map) + heat, (uint32_t)g_game.diver.weapon, g_game.hud.lookup_invalid);
    if (i < 0) return;
    uintptr_t h = GFN(heat_open)(record);
    if (!h || !rd_u8(AT(h, weapon_heat_charge_resets), &flag) || !flag) return;
    uintptr_t charges = rd_ptr(AT(heat, weapon_heat_charge_at));
    if (!charges) return;
    if (!rd_f32(P(charges + (uintptr_t)FI(weapon_heat_charge) + (uintptr_t)FI(weapon_heat_charge_stride) * (uint32_t)i),
                &charge) ||
        !(charge > 0.0f))
        return;
    if (rd_f32(AT(h, weapon_heat_firing_charge), &firing)) w->charge = ratio01(charge, firing);
}

/* ---- grenades ------------------------------------------------------------------------------------------------------- */
void game_read_grenade(int on)
{
    BhWeapon* w = &g_game.weapon;
    uint32_t out, mode, pickIndex;
    uint8_t armed;
    float pick;
    if (!on || g_game.diver.avatar == -1) return;
    if (!w->inventory) w->inventory = rd_global((uintptr_t)FI(inventory_manager));

    const int avatar = g_game.diver.avatar;
    const int slot = (int)FI(throwable_slot);
    if (avatar == -1 || !w->inventory || slot == -1)
        w->grenade = -1;
    else
    {
        out = 0xffffffffu;
        GFN(item_of_slot)(w->inventory, &out, (uint32_t)avatar, (uint32_t)slot);
        w->grenade = (int32_t)out;
        if (w->grenade != -1 && g_game.diver.throw_holding == 1)
            w->fuse_seconds = GFN(throwable_fuse_seconds)(0, (uint32_t)w->grenade);
    }

    /* an armed throwable in hand: its remaining fuse */
    uintptr_t ex = rd_global((uintptr_t)FI(explosive_manager));
    if (ex)
    {
        int i = map_find((uintptr_t)FI(explosive_map_at) + ex, (uint32_t)w->grenade, g_game.hud.lookup_invalid);
        uintptr_t rows, row;
        if (i >= 0 && (rows = rd_ptr(AT(ex, explosive_rows_at))) != 0 &&
            (row = rows + (uint32_t)i * (uintptr_t)FI(explosive_row_stride)) != 0 &&
            rd_u8(AT(row, explosive_armed_at), &armed) && armed && rd_u32(AT(row, explosive_mode_at), &mode) &&
            (int32_t)mode != (int32_t)FI(explosive_external_mode))
            rd_f32(AT(row, explosive_remaining_at), &w->fuse_left);
    }

    /* a weapon with a fuse setting (the throwable launcher's pick) */
    uintptr_t th = rd_global((uintptr_t)FI(throwable_manager));
    if (!th) return;
    int i = map_find((uintptr_t)FI(throwable_map) + th, (uint32_t)g_game.diver.weapon, g_game.hud.lookup_invalid);
    if (i < 0) return;
    uintptr_t fuses = rd_ptr(AT(th, throwable_fuse_rows));
    if (!fuses) return;
    if (!rd_u32(P(fuses + (uintptr_t)FI(throwable_fuse_mode) + (uintptr_t)FI(throwable_fuse_row_stride) * (uint32_t)i),
                &mode) ||
        (int32_t)mode != (int32_t)FI(throwable_fuse_mode_pick))
        return;
    uintptr_t states = rd_ptr(AT(th, throwable_fuse_states));
    if (!states) return;
    uintptr_t state = states + (uintptr_t)FI(throwable_fuse_state_stride) * (uint32_t)i;
    if (!rd_u32(P((uintptr_t)FI(throwable_fuse_pick) + state), &pickIndex)) return;
    if (!rd_f32(P((uintptr_t)FI(throwable_fuse_copy_stride) * pickIndex + state + (uintptr_t)FI(throwable_fuse_copies)),
                &pick) ||
        !(pick > 0.0f))
        return;
    w->fuse_pick_seconds = (int32_t)floorf(pick);
    w->fuse_mode = (int32_t)mode;
    w->fuse_pick = (int32_t)pickIndex;
    w->fuse_weapon = g_game.diver.weapon;
}

/* An armed throwable's fuse left (0..1); without one, the grenades left of the capacity. NaN when neither. */
float game_grenade_fuse_ratio(int count)
{
    BhWeapon* w = &g_game.weapon;
    float a, b;
    if (isfinite(w->fuse_left))
    {
        float total = w->fuse_seconds;
        if (!(total > 0.0f))
        {
            total = NAN;
            uintptr_t rec;
            if (w->grenade != -1 && (rec = GFN(entity_record)((uint32_t)w->grenade)) != 0)
            {
                uintptr_t ex = GFN(explosive_data_of)(rec);
                total = NAN;
                if (ex && rd_f32(AT(ex, explosive_blast_delay_at), &a) && rd_f32(AT(ex, explosive_arm_delay_at), &b))
                    total = a + b;
            }
        }
        float r = ratio01(w->fuse_left, total);
        if (isfinite(r)) return r;
    }
    if (count < 0 || !w->inventory || g_game.diver.avatar == -1) return NAN;
    int capacity = GFN(throwable_capacity)(w->inventory, (uint32_t)g_game.diver.avatar);
    if (!isfinite((float)count) || !isfinite((float)capacity) || capacity <= 0) return NAN;
    return ratio01((float)count, (float)capacity);
}

/* ---- the backpack --------------------------------------------------------------------------------------------------- */
static float fire_speed_unit(void)
{
    float v = 1.0f;
    rd_f32(P(game_rva((uintptr_t)FI(fire_speed_unit))), &v);
    return v;
}

/* A pack whose item runs a minigame countdown (a recharge): the countdown left of its total; *busy = 1 while it runs.
 * NaN when the pack has no row; the game's unit value (1) when the countdown is not running. */
static float pack_countdown(int item, int* busy)
{
    uint32_t step, kind, total;
    float left;
    uint64_t key = 0;
    uintptr_t m = rd_global((uintptr_t)FI(minigame_manager));
    if (!m) return NAN;
    int i = map_find((uintptr_t)FI(minigame_map) + m, (uint32_t)item, g_game.hud.invalid_id);
    if (i < 0) return NAN;
    uintptr_t rows = rd_ptr(AT(m, minigame_rows_at));
    uintptr_t entities = rd_ptr(AT(m, minigame_entities_at));
    if (rows && entities)
    {
        uintptr_t stride = (uintptr_t)FI(minigame_rows_stride);
        uintptr_t entity = rd_ptr(P((uintptr_t)FI(minigame_entity_stride) * (uint32_t)i + entities));
        if (entity)
        {
            rd_u64(P(entity), &key);
            uintptr_t settings;
            if (key && (settings = GFN(minigame_settings)(key)) != 0)
            {
                uintptr_t row = stride * (uint32_t)i + rows;
                if (rd_u32(AT(row, minigame_step), &step))
                {
                    uintptr_t entry = (uintptr_t)FI(minigame_entry_stride) * step + settings;
                    if (rd_u32(P(entry), &kind) && (int32_t)kind == (int32_t)FI(minigame_kind_countdown))
                    {
                        if (rd_f32(AT(row, minigame_countdown_left), &left) && left > 0.0f)
                        {
                            float r = rd_u32(AT(entry, minigame_countdown_info), &total) ? ratio01(left, (float)total) : NAN;
                            *busy = 1;
                            if (isfinite(r)) return r;
                        }
                        return fire_speed_unit();
                    }
                }
            }
        }
    }
    return fire_speed_unit();
}

/* A shield pack: 1 when it has a row (its recharge 0..1 in pack_wait and *busy while it is broken and waits),
 * 0 / -1 otherwise (-1: no row, or unreadable). */
static int pack_shield(int item, int* busy)
{
    uint32_t goidValue;
    uint32_t entity;
    uint8_t broken = 0;
    float left, total;
    uintptr_t shields = rd_global((uintptr_t)FI(shield_manager));
    if (!shields) return -1;
    int i = map_find((uintptr_t)FI(shield_map) + shields, (uint32_t)item, g_game.hud.invalid_id);
    if (i < 0)
    {
        /* the shield of a linked entity (its game object id) */
        uintptr_t links = rd_global((uintptr_t)FI(shield_link_manager));
        if (!links) return -1;
        int l = map_find((uintptr_t)FI(shield_link_map) + links, (uint32_t)item, g_game.hud.lookup_invalid);
        if (l < 0) return -1;
        uintptr_t goids = rd_ptr(AT(links, shield_link_goids));
        entity = 0xffffffffu;
        if (!goids) return -1;
        if (!rd_u32(P(goids + (uintptr_t)FI(shield_link_goid_at) + (uintptr_t)FI(shield_link_goid_stride) * (uint32_t)l),
                    &goidValue))
            return -1;
        GFN(entity_of_goid)(&entity, goidValue);
        i = map_find((uintptr_t)FI(shield_map) + shields, entity, g_game.hud.invalid_id);
        if (i < 0) return -1;
    }
    uintptr_t rows = rd_ptr(AT(shields, shield_rows_at));
    if (!rows) return -1;
    bool ok = rd_u8(P(rows + (uintptr_t)FI(shield_broken) + (uintptr_t)FI(shield_rows_stride) * (uint32_t)i), &broken);
    if (!ok || !broken) return ok ? 0 : -1;

    uintptr_t waits = rd_ptr(AT(shields, shield_waits_at));
    left = 0.0f;
    total = NAN;
    if (waits && rd_f32(P(waits + (uintptr_t)FI(shield_wait_left) + (uintptr_t)FI(shield_wait_stride) * (uint32_t)i), &left) &&
        left > 0.0f)
    {
        uintptr_t records = rd_ptr(AT(shields, shield_records));
        float t = NAN;
        if (records)
        {
            uintptr_t rec = rd_ptr(P((uintptr_t)FI(shield_records_stride) * (uint32_t)i + records));
            uintptr_t s;
            if (rec && (s = GFN(shield_open)(rec)) != 0)
            {
                rd_f32(AT(s, shield_wait_total), &total);
                t = total;
            }
        }
        g_game.weapon.pack_wait = ratio01(left, t);
        *busy = 1;
    }
    return 1;
}

/* The backpack: a supply pack's deposits left (and whether it feeds the held weapon), a shield's or drone's recharge,
 * or the self panel's own pack gauge. */
void game_read_backpack(const BhSelfPanel* p, int pack_feeds_on)
{
    BhWeapon* w = &g_game.weapon;
    const int shown = p->pack_shown;
    const int reserveShown = p->reserve_shown;
    float gauge = p->pack_gauge;
    int keepItem;
    uint32_t pack = 0xffffffffu;
    int busy;
    float charge;

    if (!shown)
    {
        if (reserveShown) return;
        keepItem = 1;
    }
    else
    {
        keepItem = reserveShown != 0;
        w->pack_charge = gauge;
    }
    uintptr_t inventory = rd_global((uintptr_t)FI(inventory_manager));
    if (!inventory || g_game.diver.avatar == -1) return;
    GFN(worn_pack)(inventory, &pack, (uint32_t)g_game.diver.avatar);
    const int item = (int)pack;
    if (item == -1 || pack == g_game.hud.lookup_invalid) return;

    uintptr_t rec = GFN(entity_record)(pack);
    uintptr_t deposit = rec ? GFN(deposit_open)(rec) : 0;
    if (!deposit)
    {
        if (!shown || w->pack_feeds == 1) return;
        busy = 0;
        if (gauge > 0.0f)
        {
            charge = NAN;
            goto done;
        }
        if (pack_shield(item, &busy) == 1)
        {
            w->pack_charge = NAN;
            w->pack_busy = busy;
            return;
        }
        charge = NAN;
        goto done;
    }

    /* a supply pack: its deposits left, and whether it feeds the weapon in hand */
    uintptr_t deposits = rd_global((uintptr_t)FI(deposit_manager));
    int row = deposits ? map_find((uintptr_t)FI(deposit_map) + deposits, pack, g_game.hud.lookup_invalid) : -1;
    uint64_t weaponKey = 0, feeds = 0;
    uintptr_t drows;
    uint32_t remaining;
    if (g_game.diver.weapon_record)
    {
        rd_u64(P(g_game.diver.weapon_record), &weaponKey);
        if (weaponKey && !reserveShown && rd_u64(AT(deposit, deposit_instance_feeds_resource), &feeds) && feeds == weaponKey)
        {
            if (row >= 0 && (drows = rd_ptr(AT(deposits, deposit_rows_at))) != 0 &&
                rd_u32(P((uintptr_t)FI(deposit_remaining) + (uintptr_t)FI(deposit_rows_stride) * (uint32_t)row + drows),
                       &remaining))
                w->pack_rounds = (int32_t)remaining;
            w->pack_feeds = w->pack_rounds >= 0 && pack_feeds_on;
        }
    }
    if (!keepItem && w->pack_feeds < 0) w->pack_item = item;
    if (!shown || w->pack_feeds == 1) return;

    busy = 0;
    uint64_t path = 0;
    /* the drone branch is taken whenever the path field is readable (its value is not checked) */
    if (!rd_u64(AT(deposit, deposit_drone_path), &path))
    {
        charge = pack_countdown(item, &busy);
        goto done;
    }
    uint32_t drone = 0xffffffffu;
    if (deposits)
    {
        GFN(drone_of_deposit)(deposits, &drone, pack);
        if (drone != 0xffffffffu && drone != g_game.hud.avatar_invalid)
        {
            /* the drone's arc weapon: its wait of its interval */
            uintptr_t wielders = rd_global((uintptr_t)FI(weapon_wielder_manager));
            uint32_t arc = 0xffffffffu;
            if (wielders)
            {
                uint32_t out = 0xffffffffu;
                GFN(wielder_get)(wielders, &out, drone, (uint32_t)FI(wield_slot_zero), (uint32_t)(int32_t)F(wield_flag_plain));
                arc = out;
            }
            uintptr_t arcs = rd_global((uintptr_t)FI(arc_weapon_manager));
            int i;
            if (arcs && (i = map_find((uintptr_t)FI(arc_weapon_map) + arcs, arc, g_game.hud.lookup_invalid)) >= 0)
            {
                uintptr_t rows = rd_ptr(AT(arcs, arc_weapon_rows_at));
                uintptr_t r;
                float wait, interval;
                if (rows && (r = rows + (uint32_t)i * (uintptr_t)FI(arc_weapon_rows_stride)) != 0 &&
                    rd_f32(AT(r, arc_weapon_wait), &wait) && rd_f32(AT(r, arc_weapon_interval), &interval))
                {
                    float ratio = ratio01(wait, interval);
                    busy = wait > 0.0f;
                    w->pack_wait = ratio;
                }
                w->pack_charge = NAN;
                w->pack_busy = busy;
                return;
            }
        }
    }
    charge = NAN;
done:
    if (!isfinite(charge)) charge = gauge;
    w->pack_busy = busy;
    w->pack_charge = charge;
}

/* the backpack feeds the held weapon (a supply pack, or the pack the weapon is linked to) */
int game_pack_feeds_weapon(void)
{
    BhWeapon* w = &g_game.weapon;
    int feeds = w->pack_feeds;
    if (feeds < 0)
    {
        feeds = 0;
        if (w->pack_item != -1 && g_game.diver.weapon != -1)
        {
            uint32_t target = 0xffffffffu;
            GFN(linked_ammo_target)(0, &target, (uint32_t)g_game.diver.weapon);
            feeds = (int32_t)target == w->pack_item;
        }
    }
    return feeds;
}

/* an arc weapon (no ammunition, a fire count): its recharge, unless a charge is shown */
void game_read_arc(int no_ammo, int fire_count)
{
    float wait, interval;
    if (!(fire_count > 0 && no_ammo)) return;
    if (isfinite(g_game.weapon.charge)) return;
    uintptr_t arcs = rd_global((uintptr_t)FI(arc_weapon_manager));
    if (!arcs) return;
    int i = map_find((uintptr_t)FI(arc_weapon_map) + arcs, (uint32_t)g_game.diver.fire_weapon, g_game.hud.lookup_invalid);
    if (i < 0) return;
    uintptr_t rows = rd_ptr(AT(arcs, arc_weapon_rows_at));
    uintptr_t r;
    if (!rows || !(r = rows + (uint32_t)i * (uintptr_t)FI(arc_weapon_rows_stride))) return;
    if (!rd_f32(AT(r, arc_weapon_wait), &wait)) return;
    if (!rd_f32(AT(r, arc_weapon_interval), &interval)) return;
    g_game.weapon.arc_wait = ratio01(wait, interval);
}

/* ---- the reload ----------------------------------------------------------------------------------------------------- */
void game_read_reload(void)
{
    BhWeapon* w = &g_game.weapon;
    BhDiver* d = &g_game.diver;
    uint32_t ability;
    uintptr_t m = rd_global((uintptr_t)FI(reload_manager));
    if (!m || d->fire_weapon == -1)
    {
        w->reloading = 0;
        return;
    }
    const int weapon = d->fire_weapon;
    w->reloading = GFN(reloading)(m, (uint32_t)weapon);
    if (!w->reloading || d->avatar == -1) return;
    uintptr_t rec = d->weapon_record;
    if (weapon != d->weapon)
    {
        if (weapon == -1) return;
        rec = GFN(entity_record)((uint32_t)weapon);
    }
    if (!rec) return;
    uintptr_t reload = GFN(reload_open)(rec);
    if (!reload || !rd_u32(AT(reload, weapon_reload_instance_reload_ability), &ability) || !ability) return;
    int frame = GFN(ability_frame)(0, (uint32_t)d->avatar);
    /* the reload script's length: a game function at a fixed rva (not one of the signed GFN functions) */
    int32_t (*scriptLength)(uint32_t) = (int32_t (*)(uint32_t))game_rva((uintptr_t)FI(reload_script_length));
    int length = scriptLength(ability);
    if (frame < 0 || length <= 0) return;
    float r = NAN;
    if (isfinite((float)frame) && isfinite((float)length))
    {
        float q = (float)frame / (float)length;
        r = q <= 1.0f ? q : 1.0f;
    }
    w->reload = r;
}

/* ---- the camera ----------------------------------------------------------------------------------------------------- */
bool rd_vec3(const float* p, float out[3])
{
    if (!p) return false;
    return rd_f32(p, &out[0]) && rd_f32(p + 1, &out[1]) && rd_f32(p + 2, &out[2]);
}

bool game_camera_eye(float out[3])
{
    uintptr_t cam = rd_global((uintptr_t)FI(camera_manager));
    if (!cam) return false;
    const float* eye = (const float*)(cam + (uintptr_t)FI(camera_eye_at));
    if (!eye) return false;
    return rd_f32(eye, &out[0]) && rd_f32(eye + 1, &out[1]) && rd_f32(eye + 2, &out[2]);
}
