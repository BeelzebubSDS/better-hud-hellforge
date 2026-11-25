/* Beelzebub's Better Hud: stratagems on the floating HUD.
 *
 * - Stratagem cards: our own copies of the game's stratagem card widget (strat_card_*).
 * - Stratagem List: while the diver enters a code or holds a beacon, a copy of the game's stratagem list floats
 *   beside him (the game's own panel is hidden meanwhile), with the beacon's card under it.
 * - Mouse Wheel Pick: with the list open the wheel picks a ready stratagem (optionally skipping SOS and Eagle
 *   Rearm, starting from the last pick); confirm has the diver enter its code, one arrow at a time at a human
 *   pace (the "dial").
 * - Stratagem Timers: cards for stratagems that are not ready, beside the gauges.
 */
#include <math.h>
#include <string.h>

#include "parts.h"
#include "hud3d.h"
#include "input.h"

#define LIST_ROW(base, i) ((uintptr_t)(FI(stratagem_list_row_size) * (int64_t)(i) + FI(stratagem_list_first_row)) + (base))

/* ---- the code entry the wheel drives --------------------------------------- */

static struct {
    float pace;             /* the diver's health (self panel): arrows go faster as it nears 1 */
    int32_t active;         /* a pick is in the game's code entry */
    int32_t row;            /* its list row */
    uint32_t number;        /* its stratagem */
    int32_t count;          /* arrows in its code */
    int32_t done;           /* arrows entered (-1: not entering) */
    float delay;            /* seconds to the next arrow */
    float speed;
    uint32_t trigger_saved; /* the stratagem button state we held back */
    int32_t trigger_held;
    uint32_t last_number;   /* last pick (Wheel Remembers) */
    int32_t has_last;
    int32_t consumed;       /* we hold the game's action consumed */
    int32_t seen;           /* the wheel ran this frame */
    uint32_t press_at[5];   /* [1..4]: where each arrow's press flag sits in the controller */
    int32_t press_resolved;
    uint32_t arrows[64];    /* the code */
    uint32_t rng;           /* xorshift state */
} s_dial = {.pace = NAN, .done = -1, .rng = 0x9e3779b9u};

/* ---- what the game's stratagem input shows --------------------------------- */

static int32_t s_list_open;      /* our list replaces the game's this frame */
static int32_t s_ball;           /* the stratagem ball is in hand */
static int32_t s_input_open;     /* the code entry is open */
static int32_t s_input_found;
static uint8_t s_panel_input;    /* the game's panel takes input */
static uintptr_t s_stratagem_hud;
static uintptr_t s_input;        /* the local controller's code entry */
static uintptr_t s_game_list;    /* the game's own stratagem list */
static int32_t s_beacon_found;
static uint32_t s_beacon_row;    /* stratagem row of the beacon in hand / code entered */
static uintptr_t s_beacon_record;

static int32_t s_rows_frame;
static uintptr_t s_rows;

/* ---- the list's widgets ---------------------------------------------------- */

static ui_widget s_list_root;
static ui_widget s_list_inner;
static ui_widget s_list;         /* block holding the game's stratagem panel */
static strat_card s_beacon_card;
static uintptr_t s_list_obj;     /* the stratagem list in it */
static int32_t s_list_built_frame;
static int32_t s_list_ticked;
static uint32_t s_list_prev_state[16];
static uintptr_t s_dimmed[16];   /* cards dimmed until ready */
static int32_t s_dimmed_count;
static plane_frame* s_list_frame; /* frame the list was built in */
static uintptr_t s_hidden_panel; /* the game's stratagem panel we made invisible */

/* ---- timer cards ------------------------------------------------------------ */

static ui_widget s_cards_root;
static plane_frame* s_cards_frame;
static strat_card s_cards[16];
static float s_cards_pos[2];
static int32_t s_cards_slid;
static Hold s_cards_idle;          /* idle tracker; count 0: not started */
static int32_t s_cards_idle_state;

static const int32_t s_corner[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}}; /* by Gauge Sides */

/* ---- cards ---------------------------------------------------------------------------------------------- */

/* the card's progress span: the source card's when its fill has no width yet, else unset */
static void strat_card_copy_span(uintptr_t dst, uintptr_t src)
{
    uint32_t span = (uint32_t)FI(component_card_span_unset);
    float fill;
    if (!rd_f32((const void*)((uintptr_t)FI(widget_local_position) + (uintptr_t)FI(stratagem_card_fill_0) + src + 4), &fill) ||
        fill <= 0.0f)
        rd_u32((const void*)(src + (uintptr_t)FI(component_card_denominator)), &span);
    wr_mem((void*)(dst + (uintptr_t)FI(component_card_denominator)), &span, 4);
}

/* gives a card (ours, or a row of our list) the game's materials and fonts */
static void strat_card_style(uintptr_t card)
{
    uintptr_t m0 = (uintptr_t)FI(stratagem_card_mask_0), m1 = (uintptr_t)FI(stratagem_card_mask_1);
    uintptr_t m2 = (uintptr_t)FI(stratagem_card_mask_2), m3 = (uintptr_t)FI(stratagem_card_mask_3);
    uintptr_t f0 = (uintptr_t)FI(stratagem_card_fill_0), fn = (uintptr_t)FI(stratagem_card_fill_name);
    uintptr_t bf = (uintptr_t)FI(stratagem_card_badge_fill), bb = (uintptr_t)FI(stratagem_card_badge_back);
    GFN(widget_material_set)(m0 + card, g_fact_u64[11], 0);
    GFN(widget_material_set)(m1 + card, g_fact_u64[11], 0);
    GFN(widget_material_set)(m2 + card, g_fact_u64[11], 0);
    GFN(widget_material_set)(m3 + card, g_fact_u64[11], 0);
    GFN(widget_material_set)(f0 + card, g_fact_u64[10], 0);
    GFN(widget_material_set)(fn + card, g_fact_u64[10], 0);
    GFN(widget_material_set)(bf + card, g_fact_u64[10], 0);
    GFN(widget_material_set)(bb + card, g_fact_u64[10], 0);
    GFN(picture_set)((uintptr_t)FI(stratagem_card_noise) + card, g_fact_u64[12], g_fact_u64[26], 0);
    GFN(text_font_set)((uintptr_t)FI(stratagem_card_count_text) + card, (int32_t)FI(world_text_font),
                       (int32_t)FI(world_text_flat), (int32_t)FI(stratagem_card_text_style), 1.0f, 0);
    GFN(text_font_set)((uintptr_t)FI(stratagem_card_uses_text) + card, (int32_t)FI(stratagem_card_uses_font),
                       (int32_t)FI(world_text_flat), (int32_t)FI(stratagem_card_text_style), 1.0f, 0);
}

strat_card* strat_card_make(strat_card* c, ui_widget* parent, int layer, int style)
{
    if (!ui_make_raw(&c->w, (uint32_t)FI(component_card_size))) return NULL;
    GFN(component_card_create)(c->w.obj, 0, 0, 0, layer, 0);
    if (style) strat_card_style(c->w.obj);
    ui_attach(parent, &c->w);
    ui_show(&c->w, 0);
    c->made_frame = g_hud3d_frame;
    c->live = 0;
    c->slid = 0;
    c->visible = 0;
    c->scale = -1.0f;
    int ok = 0;
    if (rd_f32((const void*)((uintptr_t)FI(widget_local_size) + c->w.obj), &c->width))
        ok = rd_f32((const void*)(c->w.obj + (uintptr_t)FI(widget_local_size) + 4), &c->height);
    c->size_ok = ok;
    return c;
}

/* shows the card for a stratagem row and runs the game's card logic on it */
void strat_card_tick(strat_card* c, float dt, int on, int row, uintptr_t record, int state)
{
    if (!ui_alive(&c->w)) return;
    if (dt <= 0.0f || on == 0 || record == 0) {
        ui_show(&c->w, 0);
        c->live = 0;
        return;
    }
    if (c->made_frame == g_hud3d_frame) return; /* not on the frame it was made */
    uintptr_t obj = c->w.obj;
    int32_t r = row;
    if (c->live == 0 || c->row != row) wr_mem((void*)((uintptr_t)FI(component_card_row) + obj), &r, 4);
    ui_show(&c->w, 1);
    if (state == (int)FI(component_card_cooling)) {
        float fill;
        if (rd_f32((const void*)((uintptr_t)FI(widget_local_position) + (uintptr_t)FI(stratagem_card_fill_0) + obj + 4), &fill) &&
            0.0f < fill) {
            uint32_t span = (uint32_t)FI(component_card_span_unset);
            wr_mem((void*)((uintptr_t)FI(component_card_denominator) + obj), &span, 4);
        }
    }
    if (state == (int)FI(component_card_zone0)) {
        /* the card logic draws from the game's random state there: leave it as it was */
        uint64_t saved;
        int ok = rd_mem((const void*)game_rva((uintptr_t)FI(game_random)), &saved, 8);
        GFN(component_card_tick)(obj, dt, state, record);
        if (ok) wr_mem((void*)game_rva((uintptr_t)FI(game_random)), &saved, 8);
    } else {
        GFN(component_card_tick)(obj, dt, state, record);
    }
    c->row = r;
    c->live = 1;
}

void strat_card_destroy(strat_card* c)
{
    ui_destroy(&c->w);
    c->live = 0;
}

/* ---- stratagem rows ------------------------------------------------------------------------------------- */

uintptr_t stratagem_rows_record(void)
{
    if (s_rows_frame == g_hud3d_frame) return s_rows;
    s_rows_frame = g_hud3d_frame;
    s_rows = 0;
    if (g_game.diver.avatar != -1) {
        if ((uint32_t)g_game.diver.avatar == g_game.hud.avatar_invalid) return 0;
        if (g_game.diver.players == 0) return 0;
        uintptr_t slots = rd_global((uintptr_t)FI(stratagem_slots_global));
        uint64_t me = game_local_stratagem_key();
        uint32_t n;
        if (slots != 0 && rd_u32((const void*)((uintptr_t)FI(player_history_count) + slots), &n) &&
            n - 1 < (uint32_t)FI(player_history_limit) && me != 0) {
            for (uint64_t i = 0; i < n; i++) {
                const void* p = (const void*)((uintptr_t)FI(player_history_stride) * i + slots);
                uint64_t id;
                if (!rd_u64(p, &id)) break;
                if (id == me) {
                    s_rows = (uintptr_t)p + (uintptr_t)FI(player_history_data);
                    return s_rows;
                }
            }
        }
    }
    return 0;
}

/* the rows record when it has a row (unused) */
uintptr_t stratagem_row_record(uint32_t row)
{
    uintptr_t rec;
    uint32_t v;
    if (row < (uint32_t)FI(stratagem_row_cap) && (rec = stratagem_rows_record()) != 0)
        return rd_u32((const void*)((uintptr_t)FI(stratagem_row_record) + rec + (uintptr_t)FI(stratagem_row_stride) * row), &v)
                   ? rec
                   : 0;
    return 0;
}

int stratlist_is_open(void)
{
    return s_list_open;
}

/* ---- the code entry ------------------------------------------------------------------------------------- */

static uintptr_t start_trigger(void)
{
    uintptr_t sys = rd_global((uintptr_t)FI(input_system_rva));
    if (sys == 0) return 0;
    return (uintptr_t)(FI(stratagem_press_shift) * FI(stratagem_start_trigger_row)) + sys;
}

/* gives the stratagem button back and forgets the pick */
static void dial_stop(void)
{
    if (s_dial.trigger_held) {
        uintptr_t t = start_trigger();
        if (t != 0) wr_mem((void*)t, &s_dial.trigger_saved, 4);
    }
    s_dial.active = 0;
    s_dial.count = 0;
    s_dial.done = -1;
    s_dial.trigger_held = 0;
    s_dial.delay = 0.0f;
    s_dial.speed = 0.0f;
}

static uint32_t xorshift32(uint32_t x)
{
    x = x << 13 ^ x;
    x = x >> 17 ^ x;
    return x << 5 ^ x;
}

/* seconds to the next arrow */
static float dial_step_delay(void)
{
    s_dial.rng = xorshift32(s_dial.rng);
    return ((float)(s_dial.rng & 0xffffff) * 5.9604645e-08f * 0.4f + 0.8f) * s_dial.speed * 0.09f;
}

/* keeps the game's stratagem action consumed while we enter the code */
static void dial_consume(void)
{
    uintptr_t sys = rd_global((uintptr_t)FI(input_system_rva));
    if (sys == 0) return;
    const void* entry = (const void*)GFN(action_consumed_entry)(sys, g_fact_u64[0]);
    uint32_t v;
    if (entry != NULL && rd_u32(entry, &v) && v != 0) return;
    GFN(action_consume)(sys, g_fact_u64[0], FF(action_consume_seconds_0));
    s_dial.consumed = 1;
}

/* the stratagem's code into s_dial.arrows; its length, or 0 */
static int stratagem_code(uint32_t number)
{
    uintptr_t ctx = rd_global((uintptr_t)FI(stratagem_code_context));
    uint32_t count = 0, avatar, absent;
    if (ctx == 0 || !rd_u32((const void*)((uintptr_t)FI(stratagem_input_avatar) + s_input), &avatar)) return 0;
    int ok = rd_u32((const void*)game_rva((uintptr_t)FI(avatar_absent)), &absent);
    if ((!ok || avatar != absent) && avatar != g_game.hud.invalid_id) {
        GFN(stratagem_code_of)(ctx, avatar, number, 0, s_dial.arrows, &count, 0);
        if (count - 1u < (uint32_t)FI(stratagem_input_capacity)) return (int)count;
    }
    return 0;
}

/* the picked code is in the entry: start entering it, after a short human pause */
static void dial_begin(void)
{
    static const uint8_t zero[256];
    if (g_set.hud3d_wheel_memory != 0.0) {
        s_dial.last_number = s_dial.number;
        s_dial.has_last = 1;
    }
    wr_mem((void*)s_input, zero, (size_t)FI(stratagem_input_arrows)); /* entry count back to 0 */
    float pace = s_dial.pace, f;
    if (isfinite(pace)) {
        float m = (1.0f < pace) ? 1.0f : pace;
        f = (pace < 0.0f) ? 2.0f : 2.0f - m;
    } else {
        f = 1.0f;
    }
    uint32_t x = xorshift32(s_dial.rng);
    s_dial.done = 0;
    float speed = ((float)(x & 0xffffff) * 5.9604645e-08f + 1.0f) * f;
    s_dial.speed = speed;
    float base = speed * 0.09f;
    x = xorshift32(x);
    s_dial.rng = x;
    s_dial.delay = ((float)(x & 0xffffff) * 5.9604645e-08f * 0.4f + 0.8f) * base;
    dial_consume();
}

/* one arrow when the pause is over; returns when the frame's work is done */
static void dial_step(float dt)
{
    uint32_t n, number;
    if (!rd_u32((const void*)s_input, &n) || (int32_t)n != s_dial.done ||
        !rd_u32((const void*)((uintptr_t)FI(stratagem_input_number) + s_input), &number) || number != 0) {
        dial_stop(); /* the player took over */
        return;
    }
    dial_consume();
    if (0.0f < s_dial.delay) {
        s_dial.delay = s_dial.delay - dt;
        if (0.0f < s_dial.delay) return;
    }
    if (s_dial.done == 0) {
        s_dial.count = stratagem_code(s_dial.number);
        if (s_dial.count == 0) {
            dial_stop();
            return;
        }
    }
    if (input_any_key()) return;
    if (!s_dial.press_resolved) {
        for (int k = 0; k < 4; k++) {
            int32_t idx = GFN(stratagem_action_index)(g_fact_u64[27 + k]);
            uint32_t at = 0;
            if (-1 < idx) at = (uint32_t)((int32_t)FI(stratagem_press_base) + (int32_t)FI(stratagem_press_shift) * idx);
            s_dial.press_at[1 + k] = at;
        }
        s_dial.press_resolved = 1;
    }
    uintptr_t pad = (uintptr_t)(FI(stratagem_press_stride) * (int64_t)g_game.diver.index) + g_game.diver.avatars;
    for (int k = 1; k <= 4; k++) { /* wait until no arrow is down */
        uint8_t down;
        if (s_dial.press_at[k] != 0 && rd_u8((const void*)(pad + s_dial.press_at[k]), &down) && down != 0) return;
    }
    uint32_t arrow = (uint8_t)s_dial.arrows[s_dial.done];
    if (arrow - 5u >= 0xfffffffcu && s_dial.press_at[arrow] != 0) { /* 1..4 */
        uint8_t one = 1;
        wr_mem((void*)(pad + s_dial.press_at[arrow]), &one, 1);
        GFN(stratagem_arrow_press)(s_input);
        s_dial.done++;
        if (s_dial.done < s_dial.count) s_dial.delay = dial_step_delay() + s_dial.delay;
        else dial_stop();
        return;
    }
    dial_stop();
}

/* the wheel moved: pick the next ready stratagem and put its code in the entry */
static void wheel_pick(float wheel)
{
    struct { int32_t row; uint32_t number; float y; } cand[64];
    int n = 0;
    for (int64_t i = 0; i < (int)FI(stratagem_list_rows); i++) {
        uintptr_t r = LIST_ROW(s_list_obj, i);
        uint32_t number, state;
        uint8_t visible;
        float y;
        if (!rd_u32((const void*)((uintptr_t)FI(stratagem_row_number) + r), &number) || number == 0) continue;
        if (g_set.hud3d_wheel_skip_sos != 0.0 && (int)number == (int)FI(sos_stratagem)) continue;
        if (g_set.hud3d_wheel_skip_rearm != 0.0 && (int)number == (int)FI(eagle_rearm_stratagem)) continue;
        if (!rd_u8((const void*)((uintptr_t)FI(stratagem_row_visible) + r), &visible) || visible == 0) continue;
        if (!rd_u32((const void*)((uintptr_t)FI(component_card_state) + (uintptr_t)FI(stratagem_row_card) + r), &state) ||
            (int)state != (int)FI(component_card_ready))
            continue;
        if (!rd_f32((const void*)(r + (uintptr_t)FI(widget_local_position) + 4), &y)) continue;
        if (n >= 64) break; /* at most 64 rows (the game has 16) */
        /* top of the list first, ties by row */
        int j = n;
        while (j > 0 && (y > cand[j - 1].y || (y == cand[j - 1].y && i < cand[j - 1].row))) {
            cand[j] = cand[j - 1];
            j--;
        }
        cand[j].row = (int32_t)i;
        cand[j].number = number;
        cand[j].y = y;
        n++;
    }
    if (n == 0) return;

    int cur = -1, mem = -1, pick;
    for (int i = 0; i < n; i++) {
        if (s_dial.active && cand[i].row == s_dial.row) cur = i;
        if (s_dial.has_last && cand[i].number == s_dial.last_number) mem = i;
    }
    if (cur < 0 && mem >= 0) {
        pick = mem;
    } else if (cur >= 0) {
        int want = cur + (wheel < 0.0f ? 2 : 0) - 1; /* wheel down: next */
        pick = want < 0 ? 0 : (want < n - 1 ? want : n - 1);
    } else {
        pick = (0.0f <= wheel) ? n - 1 : 0;
    }
    int row = cand[pick].row;
    if (s_dial.active && row == s_dial.row) return;
    uint32_t number = cand[pick].number;
    int count = stratagem_code(number);
    if (count == 0) return;

    uint8_t buf[512] = {0};
    int64_t off = FI(stratagem_input_arrows);
    if (off < 4 || off + count > (int64_t)sizeof buf) return; /* bounds guard */
    memcpy(buf, &count, 4);
    for (int k = 0; k < count; k++) buf[off + k] = (uint8_t)s_dial.arrows[k];
    wr_mem((void*)s_input, buf, (size_t)(off + count));
    GFN(widget_opacity_set)((uintptr_t)FI(stratagem_row_card) + LIST_ROW(s_list_obj, row), FF(stratagem_card_restore_0));
    s_dial.active = 1;
    s_dial.row = row;
    s_dial.number = number;
    s_dial.count = count;
}

/* ---- the game's stratagem input ------------------------------------------------------------------------- */

static void input_find(void)
{
    int check;
    s_stratagem_hud = (uintptr_t)FI(hud_widgets_panels_stratagem_hud_at) + g_game.hud.mission_hud;
    if (rd_u8((const void*)((uintptr_t)FI(stratagem_panel_input) + s_stratagem_hud), &s_panel_input) && s_panel_input != 0) {
        s_input_open = 1;
        check = 0;
    } else {
        check = s_input_open == 0;
    }
    s_input_found = 1;
    s_game_list = (uintptr_t)FI(stratagem_list) + s_stratagem_hud;
    s_input = (uintptr_t)(FI(roots_avatar_manager_controller_stride) * (int64_t)g_game.diver.index + FI(stratagem_input)) +
              g_game.diver.avatars;
    if (check) {
        uint32_t number;
        if (rd_u32((const void*)(s_input + (uintptr_t)FI(stratagem_input_number)), &number) && number != 0 &&
            rd_u32((const void*)((uintptr_t)FI(stratagem_input_row) + s_input), &s_beacon_row))
            s_beacon_found = 1;
    }
}

/* the stratagem ball / beacon in hand and the code entry */
static void input_scan(int on)
{
    s_game_list = 0;
    s_beacon_found = 0;
    s_beacon_row = 0;
    s_stratagem_hud = 0;
    s_input = 0;
    s_ball = 0;
    s_input_open = 0;
    s_input_found = 0;
    s_panel_input = 0;
    s_beacon_record = 0;
    if (g_game.diver.index < 0 || g_game.diver.active == 0 || g_game.hud.self_shown == 0 || on == 0) return;
    uint32_t slot, idx;
    uintptr_t bm = 0;
    int got = rd_u32((const void*)((uintptr_t)(FI(roots_avatar_manager_controller_stride) * (int64_t)(uint32_t)g_game.diver.index +
                                               FI(avatar_wanted_slot)) + g_game.diver.avatars), &slot);
    s_ball = got && (int)slot == (int)FI(stratagem_ball_slot);
    if (s_ball) {
        idx = 0xffffffffu;
    } else {
        bm = rd_global((uintptr_t)FI(beacon_manager));
        if (bm == 0) return;
        idx = (uint32_t)map_find((uintptr_t)FI(beacon_map) + bm, (uint32_t)g_game.weapon.grenade, g_game.hud.lookup_invalid);
        if ((int)idx < 0) return;
    }
    input_find();
    if (s_input_open) return;
    if (s_beacon_found == 0) {
        uintptr_t entries;
        if (((int)idx < 0 && ((bm = rd_global((uintptr_t)FI(beacon_manager))) == 0 ||
                              (int)(idx = (uint32_t)map_find((uintptr_t)FI(beacon_map) + bm, (uint32_t)g_game.weapon.grenade, g_game.hud.lookup_invalid)) < 0)) ||
            (entries = rd_ptr((const void*)((uintptr_t)FI(beacon_entries) + bm))) == 0 ||
            !rd_u32((const void*)(entries + (uintptr_t)FI(beacon_row) + (uintptr_t)FI(beacon_entry_size) * idx), &s_beacon_row)) {
            if (s_beacon_found == 0) {
                s_beacon_record = 0;
                return;
            }
        } else {
            s_beacon_found = 1;
        }
    }
    uint32_t row = s_beacon_row, v;
    uintptr_t rec;
    if ((uint32_t)FI(stratagem_row_cap) <= row || (rec = stratagem_rows_record()) == 0 ||
        !rd_u32((const void*)((uintptr_t)FI(stratagem_row_record) + rec + (uintptr_t)FI(stratagem_row_stride) * row), &v)) {
        s_beacon_record = 0;
        return;
    }
    s_beacon_record = rec;
}

/* ---- the list --------------------------------------------------------------------------------------------- */

static uintptr_t game_stratagem_panel(void)
{
    if (g_game.hud.self_shown == 0) return 0;
    return (uintptr_t)FI(stratagem_panel_group) + (uintptr_t)FI(hud_widgets_panels_stratagem_hud_at) + g_game.hud.mission_hud;
}

static void list_destroy(void)
{
    strat_card_destroy(&s_beacon_card);
    ui_destroy(&s_list);
    ui_destroy(&s_list_inner);
    ui_destroy(&s_list_root);
}

/* ui_in_context callback: the list's widgets, in the list frame */
static void stratlist_build(void* unused)
{
    plane_frame* frame = s_list_frame;
    if (!ui_make_container(&s_list_root) || !ui_make_container(&s_list_inner)) return;
    ui_size(&s_list_root, 140.0f, 90.0f);
    ui_opacity(&s_list_root, 0.0f);
    ui_attach(&frame->w, &s_list_root);
    ui_size(&s_list_inner, 140.0f, 90.0f);
    ui_attach(&s_list_root, &s_list_inner);
    if (ui_make_raw(&s_list, (uint32_t)((int)FI(stratagem_list_slots) * (int)FI(stratagem_list_row_size) +
                                        (int)FI(stratagem_list_first_row) + (int)FI(stratagem_list)))) {
        uintptr_t blk = s_list.obj;
        s_list_obj = (uintptr_t)FI(stratagem_list) + blk;
        GFN(stratagem_panel_create)(blk, 0, 0x3f8000003f000000ull, 0, 0x3f5ef9db3f228f5cull);
        ui_scale(&s_list, 0.6f, 0.6f);
        GFN(widget_opacity_set)((uintptr_t)FI(stratagem_panel_root) + blk, FF(stratagem_list_opacity_0));
        GFN(widget_pivot_set)(s_list_obj, 0);
        GFN(widget_opacity_set)((uintptr_t)FI(stratagem_panel_bracket) + blk, 0.0f);
        float shadow[4] = {FF(stratagem_arrow_shadow_color_0), FF(stratagem_arrow_shadow_color_1),
                           FF(stratagem_arrow_shadow_color_2), FF(stratagem_arrow_shadow_color_3)};
        float offset[4] = {FF(shadow_offset_0), FF(shadow_offset_1), 0.0f, 0.0f};
        for (int64_t i = 0; i < (int)FI(stratagem_list_rows); i++) {
            uintptr_t r = LIST_ROW(s_list_obj, i);
            strat_card_style((uintptr_t)FI(stratagem_row_card) + r);
            GFN(widget_material_set)((uintptr_t)FI(blur_picture) + (uintptr_t)FI(stratagem_row_blur) + r, g_fact_u64[9], 0);
            GFN(text_font_set)((uintptr_t)FI(stratagem_row_name) + r, (int32_t)FI(stratagem_row_name_font),
                               (int32_t)FI(world_text_flat), (int32_t)FI(stratagem_row_text_style), 1.0f, 0);
            GFN(text_font_set)((uintptr_t)FI(stratagem_row_state) + r, (int32_t)FI(stratagem_row_state_font),
                               (int32_t)FI(world_text_flat), (int32_t)FI(stratagem_row_text_style), 1.0f, 0);
            for (int64_t a = 0; a < (int)FI(stratagem_row_arrows); a++) {
                uintptr_t w = (uintptr_t)(FI(stratagem_row_arrow_size) * a + FI(stratagem_row_arrow)) + r;
                GFN(picture_set)(w, g_fact_u64[2], g_fact_u64[3], 0);
                if (GFN(widget_material_get)(w) != 0) {
                    GFN(material_var_set)(w, (uint32_t)FI(shadow_color_key), shadow);
                    GFN(material_pair_set)(w, (uint32_t)FI(shadow_offset_key), offset);
                }
            }
        }
        ui_attach(&s_list_inner, &s_list);
        ui_show(&s_list, 0);
        s_list_built_frame = g_hud3d_frame;
        s_list_ticked = 0;
        s_dimmed_count = 0;
    }
    strat_card* c = strat_card_make(&s_beacon_card, &s_list_root, (int)FI(stratagem_row_card_layer), 1);
    if (c != NULL) {
        ui_anchor(&c->w, 0.5f, 0.5f);
        ui_pivot(&c->w, 0.5f, 0.5f);
        ui_scale(&c->w, 0.6f, 0.6f);
        GFN(widget_opacity_set)((uintptr_t)FI(stratagem_uses_widget) + c->w.obj, 0.0f);
    }
}

/* runs the game's list logic on our list. The first tick copies the cards' state from the game's own list;
 * dim: rows the wheel can not pick (not ready, SOS/Rearm when skipped) are dimmed. */
static void stratlist_tick(float dt, int input, int dim)
{
    if (!ui_alive(&s_list) || s_list_built_frame == g_hud3d_frame) return;
    if (input != 0) {
        GFN(stratagem_list_input)(s_list_obj, s_panel_input);
        if (s_panel_input == 0) s_dimmed_count = 0;
        if (0.0f < dt && g_game.diver.player != -1) {
            ui_show(&s_list, 1);
            int first_tick = s_list_ticked == 0 && s_game_list != 0;
            for (int i = 0; i < s_dimmed_count; i++) { /* undim the ones now ready */
                uint32_t st;
                if (rd_u32((const void*)((uintptr_t)FI(component_card_state) + s_dimmed[i]), &st) &&
                    (int)st == (int)FI(component_card_ready)) {
                    GFN(widget_opacity_set)(s_dimmed[i], FF(stratagem_card_restore_0));
                    s_dimmed[i] = s_dimmed[s_dimmed_count - 1];
                    s_dimmed_count--;
                    i--;
                }
            }
            int32_t arg = g_game.diver.player;
            uint64_t rnd;
            if (!first_tick) {
                int ok = rd_mem((const void*)game_rva((uintptr_t)FI(game_random)), &rnd, 8);
                GFN(stratagem_list_tick)(s_list_obj, dt, (uint32_t)arg, FF(stratagem_open_full_0));
                if (ok) wr_mem((void*)game_rva((uintptr_t)FI(game_random)), &rnd, 8);
            } else {
                for (int64_t i = 0; i < (int)FI(stratagem_list_rows); i++)
                    rd_u32((const void*)((uintptr_t)FI(component_card_state) + (uintptr_t)FI(stratagem_row_card) +
                                         LIST_ROW(s_list_obj, i)), &s_list_prev_state[i]);
                arg = g_game.diver.player;
                int ok = rd_mem((const void*)game_rva((uintptr_t)FI(game_random)), &rnd, 8);
                GFN(stratagem_list_tick)(s_list_obj, dt, (uint32_t)arg, FF(stratagem_open_full_0));
                if (ok) wr_mem((void*)game_rva((uintptr_t)FI(game_random)), &rnd, 8);
                if ((int)FI(stratagem_list_rows) < 1) {
                    s_list_ticked = 1;
                    return;
                }
                for (int64_t i = 0; i < (int)FI(stratagem_list_rows); i++) {
                    uintptr_t at = (uintptr_t)(FI(stratagem_list_row_size) * i + FI(stratagem_list_first_row));
                    uintptr_t row = s_list_obj + at;
                    uintptr_t card = row + (uintptr_t)FI(stratagem_row_card);
                    uintptr_t game_card = at + s_game_list + (uintptr_t)FI(stratagem_row_card);
                    uint32_t number = 0, st, own;
                    uint8_t visible = 0;
                    if (rd_u32((const void*)((uintptr_t)FI(component_card_state) + game_card), &st) &&
                        ((int)st == (int)FI(component_card_calling) || (int)st == (int)FI(component_card_cooling))) {
                        if (st == s_list_prev_state[i]) {
                            float fill;
                            if ((int)st == (int)FI(component_card_cooling) &&
                                rd_f32((const void*)((uintptr_t)FI(widget_local_position) + (uintptr_t)FI(stratagem_card_fill_0) + card + 4), &fill) &&
                                0.0f < fill) {
                                uint32_t span = (uint32_t)FI(component_card_span_unset);
                                wr_mem((void*)((uintptr_t)FI(component_card_denominator) + card), &span, 4);
                            }
                        } else {
                            strat_card_copy_span(card, game_card); /* the game's progress so far */
                        }
                    }
                    rd_u32((const void*)((uintptr_t)FI(stratagem_row_number) + row), &number);
                    rd_u8((const void*)((uintptr_t)FI(stratagem_row_visible) + row), &visible);
                    if (number == 0 ||
                        ((g_set.hud3d_wheel_skip_sos == 0.0 || (int)number != (int)FI(sos_stratagem)) &&
                         (g_set.hud3d_wheel_skip_rearm == 0.0 || (int)number != (int)FI(eagle_rearm_stratagem)))) {
                        if (dim != 0 && rd_u32((const void*)((uintptr_t)FI(component_card_state) + card), &own) &&
                            (int)own != (int)FI(component_card_ready) && number != 0 && visible != 0 && s_dimmed_count < 16) {
                            GFN(widget_opacity_set)(card, FF(stratagem_card_dim_0));
                            s_dimmed[s_dimmed_count++] = card;
                        }
                    } else {
                        GFN(widget_opacity_set)(card, FF(stratagem_card_dim_0));
                    }
                }
            }
            if ((int)FI(stratagem_list_rows) < 1) {
                s_list_ticked = 1;
                return;
            }
            /* names the game bent onto a curve: flat again */
            for (int64_t i = 0; i < (int)FI(stratagem_list_rows); i++) {
                uintptr_t name = (uintptr_t)FI(stratagem_row_name) + LIST_ROW(s_list_obj, i);
                uint8_t curved;
                if (rd_u8((const void*)((uintptr_t)FI(string_text_curved) + name), &curved) && curved != 0)
                    GFN(text_font_set)(name, (int32_t)FI(stratagem_row_name_font), (int32_t)FI(world_text_flat),
                                       (int32_t)FI(stratagem_row_text_style), 1.0f, 0);
            }
            s_list_ticked = 1;
            return;
        }
    }
    ui_show(&s_list, 0);
    s_list_ticked = 0;
}

/* Places and runs the list for this frame (fixed: the HUD sits by the crosshair). 0: the frame is off. */
int stratlist_frame(int fixed, float dt)
{
    static const float list_x[2] = {0.75f, 0.7f};      /* entering a code / holding a beacon */
    static const float list_smooth[2] = {0.4f, 0.15f};
    int holding = s_input_open == 0;
    hud3d_place place;
    memset(&place, 0, sizeof place);
    place.mode = fixed;
    if (fixed) {
        place.x = 0.0f;
        place.y = -0.6f;
    } else {
        place.x = list_x[holding];
        place.y = 0.0f;
    }
    place.smooth = list_smooth[holding];
    if (!hud3d_frame_place(&g_hud3d_plane, &g_hud3d_list_frame, &place, g_game.diver.anchor_unit, g_game.diver.anchor_node, dt)) {
        ui_opacity(&s_list_root, 0.0f);
        return 0;
    }
    if (g_set.hud3d_call_list == 0.0) return 1;
    if (s_list_frame != &g_hud3d_list_frame || !ui_alive(&s_list_root)) {
        list_destroy();
        s_list_ticked = 0;
        s_dimmed_count = 0;
        s_list_frame = &g_hud3d_list_frame;
        ui_in_context(g_hud3d_list_frame.w.obj, 0, stratlist_build, NULL);
    }
    ui_show(&s_list_root, 1);
    ui_pos(&s_list_inner, 100.0f, -100.0f);
    ui_show(&s_list_inner, s_input_open);

    double wheel_on = g_set.hud3d_wheel;
    int dim = wheel_on != 0.0;
    if (wheel_on != 0.0 && s_input_open != 0 && s_list_ticked != 0) {
        s_dial.seen = 1;
        if (input_mouse_ready()) {
            if (s_dial.done >= 0) {
                dial_step(dt);
            } else {
                float wheel = input_wheel();
                if (wheel != 0.0f && 0 < (int)FI(stratagem_list_rows)) wheel_pick(wheel);
                if (s_dial.active) {
                    /* hold the stratagem button back while a pick waits for confirm */
                    uintptr_t t = start_trigger();
                    uint32_t v, n, number;
                    if (t != 0 && rd_u32((const void*)t, &v) && (int)v == (int)FI(stratagem_start_hold)) {
                        uint32_t z = 0;
                        wr_mem((void*)t, &z, 4);
                        s_dial.trigger_saved = v;
                        s_dial.trigger_held = 1;
                    } else if (s_dial.trigger_held != 0 || input_left_released() != 0) {
                        if (rd_u32((const void*)s_input, &n) && (int32_t)n == s_dial.count &&
                            rd_u32((const void*)((uintptr_t)FI(stratagem_input_number) + s_input), &number) && number == 0)
                            dial_begin();
                        else
                            dial_stop();
                    }
                }
            }
        }
    }
    stratlist_tick(dt, 1, dim);
    strat_card_tick(&s_beacon_card, dt, s_beacon_found, (int)s_beacon_row, s_beacon_record, (int)FI(component_card_ready));
    ui_fade(&s_list_root, 1, FF(widget_fade_alpha_0), FF(widget_fade_seconds_0));
    return 1;
}

/* Once a frame before the HUD: the game's input, the list on or off, the game's own panel hidden while ours
 * shows. self: the self panel this frame (its health paces the wheel pick). */
void stratlist_begin_frame(const BhSelfPanel* self)
{
    double list_on = g_set.hud3d_call_list;
    s_dial.pace = self->health;
    if (s_dial.consumed) {
        s_dial.consumed = 0;
        uintptr_t sys = rd_global((uintptr_t)FI(input_system_rva));
        if (sys != 0) GFN(action_release)(sys, g_fact_u64[0]);
    }
    if (s_dial.seen == 0) dial_stop();
    s_dial.seen = 0;
    if (g_set.hud3d_wheel_memory == 0.0) s_dial.has_last = 0;

    if (list_on == 0.0) {
        input_scan(g_set.hud3d_cooldowns != 0.0);
        s_list_open = 0;
        uintptr_t panel = game_stratagem_panel();
        if (s_hidden_panel != 0) {
            if (s_hidden_panel == panel) GFN(widget_opacity_set)(panel, FF(widget_opacity_default_0));
            s_hidden_panel = 0;
        }
        list_destroy();
        s_list_ticked = 0;
        s_dimmed_count = 0;
        s_list_frame = NULL;
        return;
    }
    input_scan(1);
    int found = s_input_found;
    s_list_open = found != 0;
    uintptr_t panel = game_stratagem_panel();
    if (s_hidden_panel != 0) {
        if (found != 0 && s_hidden_panel == panel) goto shown;
        if (s_hidden_panel == panel) GFN(widget_opacity_set)(panel, FF(widget_opacity_default_0));
        s_hidden_panel = 0;
    }
    if (found != 0 && panel != 0) {
        GFN(widget_opacity_set)(panel, 0.0f);
        s_hidden_panel = panel;
    }
shown:
    if (s_list_open == 0) {
        if (s_list_ticked != 0 && ui_alive(&s_list) && ui_alive(&s_list) && s_list_built_frame != g_hud3d_frame) {
            ui_show(&s_list, 0);
            s_list_ticked = 0;
        }
        if (s_list_root.live) {
            ui_opacity(&s_list_root, 0.0f);
            ui_show(&s_list_root, 0);
        }
        if (ui_alive(&s_beacon_card.w)) {
            ui_show(&s_beacon_card.w, 0);
            s_beacon_card.live = 0;
        }
    }
}

void stratlist_release(void)
{
    dial_stop();
    if (s_dial.consumed) {
        s_dial.consumed = 0;
        uintptr_t sys = rd_global((uintptr_t)FI(input_system_rva));
        if (sys != 0) GFN(action_release)(sys, g_fact_u64[0]);
    }
    uintptr_t panel = game_stratagem_panel();
    if (s_hidden_panel != 0) {
        if (s_hidden_panel == panel) GFN(widget_opacity_set)(panel, FF(widget_opacity_default_0));
        s_hidden_panel = 0;
    }
    list_destroy();
    s_list_frame = NULL;
    s_list_ticked = 0;
    s_dimmed_count = 0;
}

void stratlist_release_on_unload(void)
{
    stratlist_release();
}

/* ---- timer cards ------------------------------------------------------------------------------------------ */

void timer_cards_hide(void)
{
    if (s_cards_root.live) ui_opacity(&s_cards_root, 0.0f);
    s_cards_slid = 0;
}

static void timer_cards_release(void)
{
    for (int i = 0; i < 16; i++) strat_card_destroy(&s_cards[i]);
    ui_destroy(&s_cards_root);
    s_cards_frame = NULL;
}

/* ui_in_context callbacks */
static void timer_cards_build_root(void* unused)
{
    if (!ui_make_container(&s_cards_root)) return;
    ui_size(&s_cards_root, 0.0f, 0.0f);
    ui_anchor(&s_cards_root, 0.5f, 0.5f);
    ui_pivot(&s_cards_root, 0.5f, 0.5f);
    ui_opacity(&s_cards_root, 0.0f);
    ui_attach(&s_cards_frame->w, &s_cards_root);
}

static void timer_cards_build_card(void* arg)
{
    strat_card* c = strat_card_make((strat_card*)arg, &s_cards_root, (int)FI(stratagem_row_card_layer), 1);
    if (c == NULL) return;
    ui_anchor(&c->w, 0.5f, 0.5f);
    ui_pivot(&c->w, 0.5f, 0.5f);
}

/* Cards for the stratagems that are not ready, in a row beside the gauge (have_gauge: gauge_pos/size are the
 * gauge's), mission stratagems first. 1: some shown. */
int timer_cards_frame(plane_frame* frame, int have_gauge, const float* gauge_pos, const float* gauge_size,
                      float slide_k, float slide_min)
{
    if (g_set.hud3d_cooldowns == 0.0) {
        timer_cards_release();
        hold_clear(&s_cards_idle);
        return 0;
    }
    if (s_cards_idle.count == 0) hold_init(&s_cards_idle, 1);
    double activity = (double)s_input_open;
    uint8_t active = 1;
    s_cards_idle_state = (int32_t)hold_update(&s_cards_idle, g_game.diver.active ? g_game.hud.clock : NAN, &activity, &active,
                                                 s_input_open, (float)g_set.hud3d_idle_delay);
    if (s_cards_frame != frame || !ui_alive(&s_cards_root)) {
        timer_cards_release();
        s_cards_frame = frame;
        if (!ui_in_context(frame->w.obj, 0, timer_cards_build_root, NULL)) return 0;
        s_cards_slid = 0;
    }

    uintptr_t record = stratagem_rows_record();
    uint32_t nrows = 0;
    if (record == 0 || !rd_u32((const void*)((uintptr_t)FI(stratagem_record_rows) + record), &nrows)) goto none;
    {
        int idle = (int)g_set.hud3d_idle;
        uintptr_t list = (uintptr_t)(FI(stratagem_list_first_row) + FI(stratagem_list) + FI(hud_widgets_panels_stratagem_hud_at)) +
                         g_game.hud.mission_hud;
        float alpha = (float)g_set.hud3d_opacity;
        float dt = isfinite(g_game.hud.dt) ? g_game.hud.dt : 0.016666668f;
        int32_t mission[16];
        uint32_t state[16];
        int32_t forced[16];

        for (int i = 0; i < 16; i++) {
            strat_card* c = &s_cards[i];
            mission[i] = -1;
            uint8_t raised = 0, m;
            if ((uint32_t)i < nrows &&
                rd_u32((const void*)((uintptr_t)FI(component_card_state) + (uintptr_t)FI(stratagem_row_card) + list +
                                     (uintptr_t)FI(stratagem_list_row_size) * i), &state[i])) {
                rd_u8((const void*)((uintptr_t)FI(stratagem_row_raised) + list + (uintptr_t)FI(stratagem_list_row_size) * i), &raised);
                int shown = c->live != 0 || c->visible != 0;
                int st = (int)state[i], ok = 1;
                if (st != (int)FI(component_card_calling) && st != (int)FI(component_card_cooling) &&
                    st != (int)FI(component_card_zone0) && st != (int)FI(component_card_zone1) &&
                    st != (int)FI(component_card_unavailable))
                    ok = raised != 0 && shown && st == (int)FI(component_card_ready);
                forced[i] = s_cards_idle_state == 1 || raised != 0;
                if (ok && (forced[i] || 0 < idle || shown) &&
                    rd_u8((const void*)((uintptr_t)FI(stratagem_row_mission) + record + (uintptr_t)FI(stratagem_row_stride) * i), &m) &&
                    (m == 0 || st == (int)FI(component_card_calling))) {
                    mission[i] = m;
                    continue;
                }
            }
            if (c->live != 0 || c->visible != 0) {
                if (ui_alive(&c->w)) {
                    ui_show(&c->w, 0);
                    c->live = 0;
                }
                c->slid = 0;
                c->visible = 0;
            }
        }

        strat_card* placed[16];
        int n = 0;
        float max_w = 0.0f, max_h = 0.0f;
        for (int pass = 0; pass < 2; pass++) { /* mission stratagems first */
            for (int i = 0; i < 16; i++) {
                strat_card* c = &s_cards[i];
                if (mission[i] < 0 || (mission[i] != 0) == pass) continue;
                if (!ui_alive(&c->w)) {
                    ui_in_context(s_cards_frame->w.obj, 0, timer_cards_build_card, c);
                    continue;
                }
                if (c->size_ok == 0) continue;
                int show = forced[i] != 0 || 0 < idle;
                if (show && c->visible == 0) ui_opacity(&c->w, 0.0f);
                ui_fade(&c->w, show, (forced[i] != 0 || idle != 1) ? alpha : alpha * 0.5f, FF(widget_fade_seconds_0));
                c->visible = show;
                if (!show) { /* fading out: keep it while it has any opacity */
                    float o;
                    int ok = rd_f32((const void*)((uintptr_t)FI(widget_local_opacity) + c->w.obj), &o);
                    c->visible = ok && 0.0f < o;
                    if (!c->visible) {
                        if (c->live != 0) {
                            if (ui_alive(&c->w)) {
                                ui_show(&c->w, 0);
                                c->live = 0;
                            }
                            c->slid = 0;
                            c->visible = 0;
                        }
                        continue;
                    }
                }
                if (c->scale != 0.5f) {
                    ui_scale(&c->w, 0.5f, 0.5f);
                    c->scale = 0.5f;
                }
                int was = c->live;
                strat_card_tick(c, dt, 1, i, record, (int)state[i]);
                if (was == 0) {
                    if (c->live == 0) continue;
                    if ((int)state[i] == (int)FI(component_card_calling) || (int)state[i] == (int)FI(component_card_cooling)) {
                        /* just appeared mid-countdown: take the game's progress */
                        strat_card_copy_span(c->w.obj, (uintptr_t)FI(stratagem_row_card) + list +
                                                           (uintptr_t)FI(stratagem_list_row_size) * i);
                        if (c->live == 0) continue;
                    }
                } else if (c->live == 0) {
                    continue;
                }
                placed[n++] = c;
                float hw = (c->width + 4.0f) * 0.5f, hh = (c->height + -0.0f) * 0.5f;
                max_w = (hw > max_w) ? hw : max_w; /* maxps: NaN keeps the old */
                max_h = (hh > max_h) ? hh : max_h;
            }
        }
        if (n == 0) goto none;

        ui_fade(&s_cards_root, 1, 1.0f, FF(widget_fade_seconds_0));
        int corner = (int)g_set.hud3d_layout & 3;
        float x, y;
        if (have_gauge) {
            float a = fabsf(gauge_pos[0]);
            x = ((float)s_corner[corner][0] * a - gauge_pos[0]) * 91.0f;
            y = (float)s_corner[corner][1] * a * 91.0f;
        } else {
            x = 0.0f;
            y = 0.0f;
        }
        if (s_corner[corner][0] != 0) y = y - (max_h * 0.5f + (gauge_size[1] * 0.5f + 20.0f));
        else x = x + ((float)n * max_w * 0.5f + (gauge_size[0] * 0.5f + 20.0f));
        part_follow(&s_cards_root, s_cards_pos, &s_cards_slid, x, y, slide_k, slide_min);
        float half = (float)(n - 1) * 0.5f;
        for (int i = 0; i < n; i++)
            part_follow(&placed[i]->w, placed[i]->pos, &placed[i]->slid, ((float)i - half) * max_w, 0.0f, slide_k,
                          slide_min);
        return 1;
    }
none:
    if (s_cards_root.live) ui_opacity(&s_cards_root, 0.0f);
    s_cards_slid = 0;
    return 0;
}
