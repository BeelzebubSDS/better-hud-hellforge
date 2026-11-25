/* The early per-frame pass: weapon panel additions, the game's own crosshair
 * for the AMR in third person and for backpack-fed weapons, and the kill pop on the hit marker. The squad
 * panel part of the same pass is in squad.c. */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "reticle.h"
#include "hud3d.h"

/* ---- weapon panel additions ------------------------------------------------------ */
/* Row A (rounds left text + settings icons) beside the weapon block; row D (fire mode + zeroing icons) beside
 * the weapon panel. mask bit 1 rounds, 2 settings, 4 fire mode, 8 zeroing. */
static ui_widget tagRowA;
static ui_widget tagRowAInner;
static ui_widget tagText;
static ui_widget tagRowD;
static OptionCell tagCells[3];    /* settings, fire mode, zeroing */
static void* tagLayA;
static void* tagLayText;
static void* tagLayCell0;
static void* tagLayD;
static void* tagLayCell1;
static void* tagLayCell2;
static uintptr_t tagBlock;     /* the weapon block the rows hang on */
static uintptr_t tagPanel;     /* the weapon panel */
static unsigned tagMask;
static int tagLayoutPending;   /* the panel was widened; ask the game to lay it out */
static int tagLayoutAsked;
static float tagNextText;
static float tagClock;

/* ---- reticle -------------------------------------------------------------------- */
typedef struct CrosshairSwap
{
    uint32_t* at;  /* the weapon data's crosshair type */
    uint32_t was;  /* put back when it still reads now */
    uint32_t now;
} CrosshairSwap;
static int reticleRifleDone;
static int reticleLinkedDone;
static CrosshairSwap reticleSwaps[2][16]; /* [0] the rifle, [1] backpack-fed weapons */
static int reticleSwapCount[2];

/* ---- kill pop -------------------------------------------------------------------------------------------- */
static float killLastClock = NAN; /* the hit marker clock of the last kill seen */
static float killSlide[16];       /* the game's slide state (0x40 bytes, never read here) */

typedef struct CrosshairRow /* one row of the game's crosshair table */
{
    uint32_t key, mode, flags;
} CrosshairRow;

/* ==== weapon panel additions ============================================================================== */

/* Builds the rows (inside the weapon block's GUI context). */
static void tag_build(void* unused)
{
    (void)unused;
    unsigned mask = tagMask;
    ui_widget block = {0}, panel = {0};
    block.obj = tagBlock;
    block.live = 1;
    panel.obj = tagPanel;
    panel.live = 1;
    if (mask & 3)
    {
        if (!ui_make_container(&tagRowA)) return;
        if (!ui_make_container(&tagRowAInner)) return;
        ui_size(&tagRowA, 0.0f, 0.0f);
        ui_anchor(&tagRowA, 1.0f, 0.5f);
        ui_pos(&tagRowA, 6.0f, 0.0f);
        ui_size(&tagRowAInner, 0.0f, 0.0f);
        ui_anchor(&tagRowAInner, 0.0f, 0.0f);
        ui_pivot(&tagRowAInner, 0.0f, 0.5f);
        ui_attach(&tagRowA, &tagRowAInner);
        ui_layout_make(&tagLayA, &tagRowAInner, (int)FI(layout_right), -1.0f, 0, -1.0f);
        if ((mask & 1) &&
            ui_make_text(&tagText, (int)FI(hud_text_font), (int)FI(hud_text_variant), (int)FI(hud_text_variant), 0, 0))
        {
            ui_layer(&tagText, (int)FI(hud_text_layer));
            ui_attach(&tagRowAInner, &tagText);
            ui_layout_make(&tagLayText, &tagText, 0, 8.0f, (int)FI(layout_right), -1.0f);
            ui_layout_add(&tagLayA, &tagLayText);
            GFN(measure_widget)(tagText.obj);
        }
        OptionCell* p;
        if ((mask & 2) && (p = option_cell_create(&tagCells[0], &tagRowAInner)) != NULL)
        {
            GFN(widget_material_set)(p->w.obj + FI(option_cell_picture), RES_CELL_MAT, 0);
            ui_layout_make(&tagLayCell0, &p->w, 0, 8.0f, (int)FI(layout_right), -1.0f);
            ui_layout_add(&tagLayA, &tagLayCell0);
        }
        ui_attach(&block, &tagRowA);
    }
    if ((mask & 0xc) && ui_make_container(&tagRowD))
    {
        ui_size(&tagRowD, 0.0f, 0.0f);
        ui_anchor(&tagRowD, 1.0f, 0.5f);
        ui_pivot(&tagRowD, 0.0f, 0.5f);
        ui_layout_make(&tagLayD, &tagRowD, (int)FI(layout_right), -1.0f, 0, 6.0f);
        OptionCell* p;
        if ((mask & 4) && (p = option_cell_create(&tagCells[1], &tagRowD)) != NULL)
        {
            GFN(widget_material_set)(p->w.obj + FI(option_cell_picture), RES_CELL_MAT, 0);
            ui_layout_make(&tagLayCell1, &p->w, 0, 8.0f, (int)FI(layout_right), -1.0f);
            ui_layout_add(&tagLayD, &tagLayCell1);
        }
        if ((mask & 8) && (p = option_cell_create(&tagCells[2], &tagRowD)) != NULL)
        {
            GFN(widget_material_set)(p->w.obj + FI(option_cell_picture), RES_CELL_MAT, 0);
            ui_layout_make(&tagLayCell2, &p->w, 0, 8.0f, (int)FI(layout_right), -1.0f);
            ui_layout_add(&tagLayD, &tagLayCell2);
        }
        ui_attach(&panel, &tagRowD);
    }
}

static void tag_destroy(void)
{
    ui_destroy(&tagRowA);
    ui_destroy(&tagRowD);
    ui_destroy(&tagRowAInner);
    ui_destroy(&tagText);
    option_cell_destroy(&tagCells[0]);
    option_cell_destroy(&tagCells[1]);
    option_cell_destroy(&tagCells[2]);
}

/* After the panel was widened: sets the game's "lay out the weapon panel" request once, then waits for the
 * game to clear it. */
static void tag_layout_request(void)
{
    uint8_t cur;
    if ((tagLayoutAsked || tagLayoutPending) && g_game.hud.self_shown && rd_u8(AT(g_game.hud.self_panel, self_weapon_layout_request), &cur))
    {
        if (!tagLayoutAsked)
        {
            uint8_t want = (uint8_t)FI(self_layout_request_on);
            if (cur != want) wr_mem((void*)(g_game.hud.self_panel + FI(self_weapon_layout_request)), &want, 1);
            tagLayoutAsked = 1;
        }
        else
        {
            if (cur != 0) return;
            tagLayoutPending = 0;
            tagLayoutAsked = 0;
        }
    }
}

static void tag_frame(const BhSelfPanel* self, float dt)
{
    unsigned mask = (g_set.classic_rounds != 0.0) | (g_set.classic_functions != 0.0) << 1 |
                    (g_set.classic_firemode != 0.0) << 2 | (g_set.classic_zeroing != 0.0) << 3;
    if (mask == 0 || !g_game.hud.self_shown) goto off;
    uintptr_t panel = g_game.hud.self_panel + FI(self_weapon_widget);
    uintptr_t block = g_game.hud.self_panel + FI(self_weapon_block);
    float shown = 0.0f;
    bool shownOk = rd_f32(AT(panel, hud_widgets_shown), &shown);
    bool visible = shownOk && shown > 0.0f;
    if (block == 0) goto off;
    tagClock += dt;
    if (tagBlock != block || tagPanel != panel || tagMask != mask || (tagRowA.live && !ui_alive(&tagRowA)) ||
        (tagRowD.live && !ui_alive(&tagRowD)))
    {
        tag_destroy();
        tagNextText = 0.0f;
        tagBlock = block;
        tagPanel = panel;
        tagMask = mask;
        ui_in_context(block, 0, tag_build, NULL);
    }
    if (!visible)
    {
        if (tagRowA.live) ui_show(&tagRowA, 0);
        if (tagRowD.live) ui_show(&tagRowD, 0);
        option_cell_show(&tagCells[0], 0, 0, 0, 0);
        option_cell_show(&tagCells[1], 0, 0, 0, 0);
        option_cell_show(&tagCells[2], 0, 0, 0, 0);
        tag_layout_request();
        return;
    }
    if (tagRowA.live) ui_show(&tagRowA, 1);
    if (tagRowD.live) ui_show(&tagRowD, 1);
    if (!(tagClock < tagNextText))
    {
        if (g_set.classic_rounds != 0.0 && tagText.live)
        {
            char buf[16];
            const char* text = buf;
            if (g_game.weapon.heat_index < 0)
            {
                int rounds = self->rounds;
                int pct = game_heat_percent(self);
                if (rounds >= 0) snprintf(buf, sizeof buf, "%d", rounds);
                else if (pct >= 0) snprintf(buf, sizeof buf, "%d%%", pct);
                else text = NULL;
            }
            else
            {
                int pct = game_heat_percent(self);
                if (pct >= 0) snprintf(buf, sizeof buf, "%d%%", pct);
                else text = NULL;
            }
            ui_text(&tagText, text);
        }
        tagNextText = tagClock + 0.033333335f;
    }
    for (int i = 0; i < 3; i++)
        option_cell_show(&tagCells[i], g_game.weapon.axis_known[i], g_game.weapon.axis_id[i], g_game.weapon.axis_value[i],
                         g_game.weapon.axis_pick[i]);
    if (tagRowD.live) ui_layout_place(&tagLayD);
    if (!tagRowAInner.live) goto request;
    ui_layout_place(&tagLayA);

    /* widen the weapon panel so row A fits: its right edge + 10 */
    block = tagBlock;
    panel = tagPanel;
    float blockPos[2], blockSize[2], blockFactor[2], innerSize[2], panelSize[2], innerPos[2], rowPos[2];
    if (rd_ptr(AT(block, widget_parent)) != panel) goto request;
    if (rd_ptr(AT(tagRowA.obj, widget_parent)) != block) goto request;
    if (!rd_f32(AT(block, widget_local_position), &blockPos[0])) goto request;
    if (!rd_f32((const uint8_t*)AT(block, widget_local_position) + 4, &blockPos[1])) goto request;
    if (!rd_f32(AT(block, widget_local_size), &blockSize[0])) goto request;
    if (!rd_f32((const uint8_t*)AT(block, widget_local_size) + 4, &blockSize[1])) goto request;
    if (!rd_f32(AT(block, widget_size_factor), &blockFactor[0])) goto request;
    if (!rd_f32((const uint8_t*)AT(block, widget_size_factor) + 4, &blockFactor[1])) goto request;
    if (!rd_f32(AT(tagRowAInner.obj, widget_local_size), &innerSize[0])) goto request;
    if (!rd_f32((const uint8_t*)AT(tagRowAInner.obj, widget_local_size) + 4, &innerSize[1])) goto request;
    if (!rd_f32(AT(panel, widget_local_size), &panelSize[0])) goto request;
    if (!rd_f32((const uint8_t*)AT(panel, widget_local_size) + 4, &panelSize[1])) goto request;
    if (!rd_f32(AT(tagRowAInner.obj, widget_local_position), &innerPos[0])) goto request;
    if (!rd_f32((const uint8_t*)AT(tagRowAInner.obj, widget_local_position) + 4, &innerPos[1])) goto request;
    if (!rd_f32(AT(tagRowA.obj, widget_local_position), &rowPos[0])) goto request;
    if (!rd_f32((const uint8_t*)AT(tagRowA.obj, widget_local_position) + 4, &rowPos[1])) goto request;
    if (!(innerSize[0] > 0.0f)) goto request;
    float width = ceilf((innerSize[0] + innerPos[0] + rowPos[0] + blockSize[0]) * blockFactor[0] + blockPos[0]) + 10.0f;
    if (panelSize[0] != width)
    {
        uint64_t size;
        float wh[2] = {width, panelSize[1]};
        memcpy(&size, wh, sizeof size);
        GFN(widget_size_set)(panel, size);
    }
    tagLayoutPending = 1;
    tagLayoutAsked = 0;
    return;

request:
    tag_layout_request();
    return;

off:
    if (tagBlock)
    {
        tag_destroy();
        tagBlock = 0;
        tagPanel = 0;
    }
    tag_layout_request();
}

/* ==== reticle ============================================================================================= */

/* Changes the weapon data's crosshair type from `from` to `to` (only for weapons with no sight) and remembers
 * it in list `which` to put back later. */
static void reticle_swap(unsigned which, uintptr_t data, uint32_t from, uint32_t to)
{
    for (int i = 0; i < (int)FI(sight_count); i++)
    {
        uint32_t sight = 0, value = 0;
        const uint8_t* at = (const uint8_t*)(data + FI(sight_at) + FI(sight_stride) * i);
        if (!rd_u32(at, &sight)) return;
        if (!rd_u32(at + FI(sight_value), &value)) return;
        if (sight != 0 || value != 0) return; /* it has a sight of its own */
    }
    uint32_t* type = (uint32_t*)(data + FI(crosshair_type));
    uint32_t cur;
    if (rd_u32(type, &cur) && cur == from && wr_mem(type, &to, 4))
    {
        int n = reticleSwapCount[which];
        if (n < 16)
        {
            reticleSwapCount[which] = n + 1;
            reticleSwaps[which][n].at = type;
            reticleSwaps[which][n].was = from;
            reticleSwaps[which][n].now = to;
        }
    }
}

/* Puts back every crosshair type this DLL changed (where it still reads as changed). */
void reticle_restore(void)
{
    uint32_t cur;
    int n = reticleSwapCount[0];
    for (int i = 0; i < n; n = reticleSwapCount[0], i++)
    {
        CrosshairSwap* s = &reticleSwaps[0][i];
        if (rd_u32(s->at, &cur) && cur == s->now) wr_mem(s->at, &s->was, 4);
    }
    if (n != 0) bh_log("reticle: %d crosshair(s) put back", n);
    reticleSwapCount[0] = 0;
    reticleRifleDone = 0;

    n = reticleSwapCount[1];
    for (int i = 0; i < n; n = reticleSwapCount[1], i++)
    {
        CrosshairSwap* s = &reticleSwaps[1][i];
        if (rd_u32(s->at, &cur) && cur == s->now) wr_mem(s->at, &s->was, 4);
    }
    if (n != 0) bh_log("reticle: %d crosshair(s) put back", n);
    reticleSwapCount[1] = 0;
    reticleLinkedDone = 0;
}

/* Once per session (per option change): the third-person rifle crosshair (the table row with the hidden mode)
 * becomes crosshair 0 for the one weapon using it, and backpack-fed weapons get the first-person variant of
 * their crosshair. */
static void reticle_frame(void)
{
    if (g_set.classic_reticle == 0.0)
    {
        reticle_restore();
        return;
    }
    if (reticleRifleDone && reticleLinkedDone) return;
    uintptr_t roots = rd_global((uintptr_t)FI(roots_entity_owner_rva));
    if (!roots) return;
    uintptr_t registry = rd_ptr(AT(roots, weapon_data_registry_table));
    if (!registry) return;
    int64_t count = FI(crosshair_count);
    if (count > 64) return;

    CrosshairRow table[64];
    for (int64_t i = 0; i < (int)count; i++)
    {
        const uint8_t* row = (const uint8_t*)(game_rva((uintptr_t)FI(crosshair_table)) + FI(crosshair_stride) * i);
        if (!rd_u32(row + FI(crosshair_key), &table[i].key) || !rd_u32(row + FI(crosshair_mode), &table[i].mode) ||
            !rd_u32(row + FI(crosshair_flags), &table[i].flags))
            return;
        count = FI(crosshair_count);
    }
    int n = (int)count;
    if (n == 0) return;

    if (!reticleRifleDone)
    {
        reticleRifleDone = 1;
        int found = 0;
        int hidden = -1;
        for (int i = 0; i < n; i++)
            if (table[i].mode == (uint32_t)FI(crosshair_hidden_mode))
            {
                if (hidden >= 0) goto rifle_missing; /* not unique */
                hidden = i;
            }
        if (hidden >= 0 && (int32_t)FI(weapon_data_registry_last) >= 0)
        {
            uintptr_t data = 0;
            for (int64_t i = 0;; i++)
            {
                const uint8_t* slot = (const uint8_t*)(registry + FI(registry_slot_stride) * i);
                uint64_t key;
                uint32_t row, type;
                if (rd_u64(slot, &key) && key != 0 && rd_u32(slot + FI(registry_slot_row), &row))
                {
                    uintptr_t d = registry + FI(weapon_data_registry_head) + FI(weapon_data_registry_size) * (uint64_t)row;
                    if (rd_u32(AT(d, crosshair_type), &type))
                    {
                        if (type == table[hidden].key) data = d;
                        found += type == table[hidden].key;
                    }
                }
                if (!(i < (int)FI(weapon_data_registry_last))) break;
            }
            if (found == 1)
            {
                reticle_swap(0, data, table[hidden].key, table[0].key);
                goto linked;
            }
        }
        else
            found = 0;
    rifle_missing:
        bh_log("reticle: the third-person rifle crosshair was not found once (%d)", found);
    }

linked:
    if (reticleLinkedDone) return;
    uintptr_t linkedTable = rd_ptr(AT(roots, linked_ammo_registry_table));
    if (!linkedTable) return;
    reticleLinkedDone = 1;
    for (int64_t s = 0; s < (int)FI(linked_ammo_registry_slots); s++)
    {
        uint64_t key;
        if (!rd_u64((const void*)(linkedTable + FI(linked_ammo_registry_slot_stride) * s), &key) || key == 0) continue;
        uintptr_t data = GFN(weapon_data_find)(key);
        if (!data) continue;
        uint32_t type;
        if (!rd_u32(AT(data, crosshair_type), &type) || n <= 0) continue;
        int u = -1;
        for (int i = 0; i < n; i++)
            if (table[i].key == type)
            {
                if (u >= 0) goto next_slot;
                u = i;
            }
        if (u < 0) continue;
        int v = -1;
        for (int i = 0; i < n; i++)
            if (table[i].mode == table[u].mode && table[i].flags == ((uint32_t)FI(crosshair_first_person_flag) | table[u].flags))
            {
                if (v >= 0) goto next_slot;
                v = i;
            }
        if (v >= 0 && table[v].key != type) reticle_swap(1, data, type, table[v].key);
    next_slot:;
    }
}

/* ==== kill pop ============================================================================================ */

/* When the hit marker's latest hit is a kill, grows the fixed hit marker to 1.5x and back. */
static void killpop_frame(void)
{
    if (g_set.classic_kill_pop != 0.0 && g_game.hud.ready)
    {
        uintptr_t at = g_game.hud.mission_hud + FI(hud_widgets_panels_crosshair_at);
        int32_t kind;
        float clock;
        if (rd_i32(AT(at, crosshair_hit_kind), &kind) && kind == (int32_t)FI(crosshair_hit_kill_kind) &&
            rd_f32(AT(at, crosshair_hit_clock), &clock))
        {
            float prev = killLastClock;
            killLastClock = clock;
            if (!isfinite(prev) || prev < clock)
            {
                uintptr_t marker = at + FI(crosshair_fixed_at);
                uint32_t w;
                if (rd_u32((const void*)marker, &w) && w != 0)
                {
                    const uint64_t one = 0x3f8000003f800000ull, big = 0x3fc000003fc00000ull; /* (1, 1), (1.5, 1.5) */
                    GFN(widget_scale_slide)(marker, one, big, 1, 0.0f, 0.0f, killSlide);
                    GFN(widget_scale_slide)(marker, big, one, 1, 0.25f < clock ? 0.25f : clock, 0.0f, killSlide);
                }
            }
            return;
        }
    }
    killLastClock = NAN;
}

/* ==== the pass ============================================================================================ */

bool early_wanted(void)
{
    return g_set.classic_rounds != 0.0 || g_set.classic_functions != 0.0 || g_set.classic_firemode != 0.0 ||
           g_set.classic_zeroing != 0.0 || g_set.classic_reticle != 0.0 || g_set.classic_squad != 0.0 ||
           g_set.classic_kill_pop != 0.0;
}

void early_frame(const BhSelfPanel* panel)
{
    float dt = g_game.hud.dt;
    if (!isfinite(dt)) dt = 0.016666668f;
    tag_frame(panel, dt);
    reticle_frame();
    killpop_frame();
    squad_frame(dt);
}

void early_reset(void)
{
    tag_destroy();
    tagBlock = 0;
    tagPanel = 0;
    tag_layout_request();
    squad_clear();
    killLastClock = NAN;
}

void early_stop(void)
{
    early_reset();
    reticle_restore();
}

/* 1 when the game's resource manager has (type, name) loaded. (Not called.) */
bool resource_loaded(uint64_t type, uint64_t name)
{
    uintptr_t global = rd_ptr((const void*)exe_rva((uintptr_t)FI(resource_global)));
    if (!global) return false;
    uintptr_t owner = rd_ptr(AT(global, resource_owner));
    if (!owner) return false;
    uint64_t out = 0;
    return GFN(resource_open)(owner, &type, &name, &out) != 0;
}
