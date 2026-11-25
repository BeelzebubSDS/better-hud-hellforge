/* The squad panel additions: per squadmate (and the
 * own diver) a card on the game's squad entry with the death / latest ping / booster picture; per squadmate a
 * strip of called-stratagem cards and fill cells over the game's stims, ammo and backpack slots. */
#include <math.h>
#include <string.h>

#include "reticle.h"
#include "parts.h"

/* What one squad entry shows this frame (0x128 bytes, built on the stack). */
typedef struct SquadRec
{
    uintptr_t entry;       /* 0x00: the game's squad entry widget */
    uintptr_t strip;       /* 0x08: the widget the stratagem strip hangs on (a shown slot, else the weapon) */
    uint32_t player;       /* 0x10 */
    uint32_t avatar;       /* 0x14 */
    int32_t dead;          /* 0x18: -1 unknown */
    uint32_t pad0;
    uint64_t picture;      /* 0x20: material of the status picture (death) */
    uint64_t texture;      /* 0x28: ping / booster picture */
    uint64_t material;     /* 0x30 */
    int32_t booster;       /* 0x38 */
    float stim;            /* 0x3c: fill 0..1, NaN unknown */
    float ammo;            /* 0x40 */
    float pack;            /* 0x44 */
    int32_t stim_ok;       /* 0x48 */
    int32_t ammo_ok;       /* 0x4c */
    int32_t pack_ok;       /* 0x50 */
    uint32_t pack_item;    /* 0x54: the worn backpack */
    int32_t pack_item_ok;  /* 0x58 */
    uint32_t pad1;
    uintptr_t calls[8];    /* 0x60: the avatar's stratagem call markers */
    int32_t ncalls;        /* 0xa0 */
    uint32_t rows[8];      /* 0xa4: stratagem row of each call */
    int32_t has[8];        /* 0xc4 */
    uintptr_t records[8];  /* 0xe8 */
} SquadRec;
_Static_assert(sizeof(SquadRec) == 0x128, "SquadRec is 0x128 bytes");

typedef struct SquadCell /* a fill bar over one of the game's cells */
{
    ui_widget part;
    uintptr_t bound; /* the game widget it was made on */
} SquadCell;

typedef struct SquadRow /* 0x1200 bytes per row */
{
    ui_widget card;        /* 0x000 container on the squad entry */
    ui_widget spare;         /* 0x100 picture, kept empty */
    ui_widget icon;          /* 0x200 ping / booster picture */
    ui_widget status;        /* 0x300 death picture */
    uintptr_t card_for;    /* 0x400 */
    ui_widget strip;       /* 0x408 container for the call cards */
    uintptr_t strip_for;   /* 0x508 */
    strat_card calls[8];   /* 0x510 */
    uint8_t pad0[8];
    SquadCell cells[3];    /* 0xe98: stims, ammo, backpack */
    int32_t rebuilt;       /* 0x11b0 */
    float stim, ammo, pack;           /* 0x11b4 */
    int32_t stim_ok, ammo_ok, pack_ok; /* 0x11c0 */
    uint32_t pad1;
    uintptr_t seen_entry;  /* 0x11d0 */
    uint32_t seen_player;  /* 0x11d8 */
    uint32_t seen_avatar;  /* 0x11dc */
    uint32_t seen_pack;    /* 0x11e0 */
    uint32_t pad2;
    uint64_t seen_picture; /* 0x11e8 */
    uint64_t seen_texture; /* 0x11f0 */
    uint64_t seen_material;/* 0x11f8 */
} SquadRow;
_Static_assert(sizeof(SquadRow) == 0x1200, "SquadRow is 0x1200 bytes");
_Static_assert(offsetof(SquadRow, cells) == 0xe98, "SquadRow.cells");
_Static_assert(offsetof(SquadRow, seen_material) == 0x11f8, "SquadRow.seen_material");

static SquadRow squadRows[4]; /* three squadmates, then the own diver */
static float squadNext;       /* next refresh of the cell values */
static float squadClock;

typedef struct PingTexture { uint64_t picture, texture; } PingTexture;
static PingTexture pingTextures[32]; /* resolved ping pictures (0: not loaded) */
static int pingTextureCount;

static float maskBend[4];   /* game values copied once */
static float maskFace[2];
static float maskWhite[4];
static int maskLoaded;

/* booster -> its picture */
static const struct { uint64_t booster, picture; } kBoosterPictures[] = {
    {0x13e43cadfa5c61aeull, 0xeb830100fcc0d344ull}, {0x20d02b065ad3b523ull, 0xee365e2a38718230ull},
    {0x354c889ff4400b85ull, 0xddb3a33c6193da19ull}, {0x496624a78ecb236cull, 0xdbbec44fb22894e5ull},
    {0x7118cbc8fcf28c80ull, 0xc940ef0992f96eabull}, {0x7399004594ea3e08ull, 0xa90bcf5f34e6a853ull},
    {0x780edbf159d3e23aull, 0xdc3c2d0d640fb17eull}, {0x78cc2a31d3500e48ull, 0x4af0f0c21541dc61ull},
    {0x7af183e128935f59ull, 0xa4e641d7c52d167eull}, {0x883534150115b630ull, 0x5c8e04a9899bdbd0ull},
    /* {0x892a57ac2544a87c, 0xc2754ca1ee5bd114} is left out on purpose: that booster gets no picture
     * (20 entries). */
    {0x94a2eeaced1e8163ull, 0x9b43d2d6afa5469full}, {0xa9c52a2333dfcb68ull, 0x9125c79e974d1a71ull},
    {0xab2c6cd508356314ull, 0x47a37b6ae0f59a12ull}, {0xb84f31bbd276d34bull, 0x9bc13b9461886204ull},
    {0xc3050d68489c8c9cull, 0x0ba00e4e8d82ab40ull}, {0xc35cd043395bc2f5ull, 0xf457363f9e0e926cull},
    {0xc43230c8378d0d96ull, 0x89a8e0d821643b8dull}, {0xe6ef43728ad05d17ull, 0x5b442eb0129117e6ull},
    {0xf6156e4d847924d7ull, 0x0ed61a06448f0e24ull}, {0xf8ee4f1775b54b75ull, 0x7819e5f8661ab27full},
};

/* ==== widgets ============================================================================================ */

typedef struct AttachCtx { ui_widget* parent; ui_widget* child; } AttachCtx;
static void attach_cb(void* arg)
{
    AttachCtx* a = (AttachCtx*)arg;
    ui_attach(a->parent, a->child);
}

typedef struct CardCtx { SquadRow* row; int self; } CardCtx;
static void card_build_cb(void* arg)
{
    CardCtx* c = (CardCtx*)arg;
    SquadRow* row = c->row;
    ui_widget entry = {0};
    entry.obj = row->card_for;
    entry.live = 1;
    if (!ui_make_container(&row->card)) return;
    ui_attach(&entry, &row->card);
    ui_size(&row->card, 0.0f, 0.0f);
    ui_anchor(&row->card, 0.0f, 1.0f);
    ui_pos(&row->card, c->self == 0 ? -10.0f : 0.0f, 12.0f);
    if (ui_make_picture(&row->spare))
    {
        ui_size(&row->spare, 36.0f, 36.0f);
        ui_pivot(&row->spare, 0.5f, 0.5f);
        ui_layer(&row->spare, (int)FI(squad_picture_layer));
        ui_attach(&row->card, &row->spare);
    }
    if (ui_make_picture(&row->status))
    {
        ui_size(&row->status, 36.0f, 36.0f);
        ui_pivot(&row->status, 0.5f, 0.5f);
        ui_layer(&row->status, (int)FI(squad_picture_layer));
        ui_attach(&row->card, &row->status);
    }
    if (ui_make_picture(&row->icon))
    {
        ui_size(&row->icon, 22.32f, 22.32f);
        ui_pivot(&row->icon, 0.5f, 0.5f);
        ui_layer(&row->icon, (int)FI(squad_picture_layer) + 1);
        ui_attach(&row->card, &row->icon);
    }
    row->seen_picture = 0;
    row->seen_texture = 0;
    row->seen_material = 0;
}

static void strip_build_cb(void* arg)
{
    SquadRow* row = (SquadRow*)arg;
    ui_widget parent = {0};
    parent.obj = row->strip_for;
    parent.live = 1;
    if (ui_make_container(&row->strip))
    {
        ui_size(&row->strip, 0.0f, 0.0f);
        ui_anchor(&row->strip, 1.0f, 0.5f);
        ui_attach(&parent, &row->strip);
    }
}

typedef struct CallCtx { SquadRow* row; int index; } CallCtx;
static void call_card_build_cb(void* arg)
{
    CallCtx* c = (CallCtx*)arg;
    strat_card* p = strat_card_make(&c->row->calls[c->index], &c->row->strip, (int)FI(component_card_squad_layer), 0);
    if (!p) return;
    ui_anchor(&p->w, 1.0f, 0.5f);
    ui_pivot(&p->w, 0.0f, 0.5f);
    ui_pos(&p->w, (float)c->index * 52.0f + 8.0f, 0.0f);
    GFN(widget_opacity_set)(p->w.obj + FI(stratagem_uses_widget), 0.0f);
}

typedef struct CellCtx { ui_widget* part; uintptr_t widget; float w, h; } CellCtx;
static void cell_build_cb(void* arg)
{
    CellCtx* c = (CellCtx*)arg;
    ui_widget parent = {0};
    parent.obj = c->widget;
    parent.live = 1;
    ui_widget* p = c->part;
    if (!ui_make_picture(p)) return;
    ui_picture(p, RES_BLUR_TEX, RES_BLUR_MAT);
    ui_uv(p, 0.5f, 0.5f, 0.5f, 0.5f);
    ui_color(p, FF(squad_bracket_vector_1), FF(squad_bracket_vector_2), FF(squad_bracket_vector_3));
    ui_opacity(p, 0.3f);
    ui_layer(p, (int)FI(squad_cell_blur_layer));
    ui_size(p, c->w, c->h);
    ui_anchor(p, 0.5f, 0.0f);
    ui_pivot(p, 0.5f, 0.0f);
    ui_pos(p, 0.0f, 0.0f);
    ui_attach(&parent, p);
}

/* A fill over the game's cell widget, scaled to v; remade when the widget changed or the row was rebuilt. */
static void cell_frame(SquadCell* cell, uintptr_t widget, int on, float v, int rebuilt)
{
    if (rebuilt || !cell->part.live || cell->bound != widget)
    {
        ui_destroy(&cell->part);
        cell->bound = 0;
        float w, h;
        if (!rd_f32(AT(widget, widget_local_size), &w)) return;
        if (!rd_f32((const uint8_t*)AT(widget, widget_local_size) + 4, &h)) return;
        CellCtx ctx = {&cell->part, widget, w, h};
        ui_in_context(widget, 0, cell_build_cb, &ctx);
        cell->bound = widget;
    }
    int shown = 0;
    if (on && !(v <= 0.0f))
    {
        ui_scale(&cell->part, 1.0f, v);
        shown = 1;
    }
    ui_show(&cell->part, shown);
}

/* The game's look for ping pictures (ping material) and for the death / alternative pictures. */
static void picture_mask(ui_widget* p, uint64_t material)
{
    if (!maskLoaded)
    {
        if (!rd_mem((const void*)game_rva((uintptr_t)FI(picture_bend_data)), maskBend, 0x10) ||
            !rd_mem((const void*)game_rva((uintptr_t)FI(picture_face_data)), maskFace, 8))
        {
            maskLoaded = 0;
            return;
        }
        maskLoaded = rd_mem((const void*)game_rva((uintptr_t)FI(mask_white)), maskWhite, 0x10);
        if (!maskLoaded) return;
    }
    if (material == RES_MASK_PING)
    {
        ui_param_vec4(p, (int)FI(mask_c0), maskWhite[0], maskWhite[1], maskWhite[2], maskWhite[3]);
        ui_param_vec4(p, (int)FI(mask_c1), maskWhite[0], maskWhite[1], maskWhite[2], maskWhite[3]);
        ui_param_vec4(p, (int)FI(mask_c2), maskBend[0], maskBend[1], maskBend[2], maskBend[3]);
    }
    else if (material == RES_DEAD || material == RES_PIC_MAT1)
    {
        ui_param_vec4(p, (int)FI(picture_bend_key), maskBend[0], maskBend[1], maskBend[2], maskBend[3]);
        ui_param_pair(p, (int)FI(picture_face_key), maskFace[0], maskFace[1]);
    }
}

/* ==== what each entry shows =============================================================================== */

/* Death picture, else the latest ping's picture, else the player's booster. */
static void card_picture(SquadRec* rec, uintptr_t roster)
{
    if (rec->dead != 0)
    {
        if (rec->dead == 1) rec->picture = RES_DEAD;
        return;
    }
    uintptr_t ping;
    uint32_t style;
    uint64_t picture;
    if (rec->avatar != g_game.hud.invalid_id && (ping = comms_latest_from(rec->avatar)) != 0 && rd_u32(AT(ping, comms_picture_style), &style) &&
        style <= 2 && rd_u64(AT(ping, comms_picture), &picture) && picture != 0)
    {
        uint64_t type = RES_TYPE_TEXTURE;
        uint64_t material = style == 0 ? RES_PIC_MAT : style == 1 ? RES_PIC_MAT1 : RES_MASK_PING;
        uint64_t texture = 0;
        int i;
        for (i = 0; i < pingTextureCount; i++)
            if (pingTextures[i].picture == picture) break;
        if (i < pingTextureCount)
            texture = pingTextures[i].texture;
        else
        {
            uintptr_t global = rd_ptr((const void*)exe_rva((uintptr_t)FI(resource_global)));
            if (global)
            {
                uintptr_t owner = rd_ptr(AT(global, resource_owner));
                if (owner)
                {
                    uint64_t name = picture, out = 0;
                    if (GFN(resource_open)(owner, &type, &name, &out) != 0)
                        texture = GFN(material_texture_lookup)(picture, (uint32_t)FI(picture_texture_usage));
                }
            }
            if (pingTextureCount < 32)
            {
                pingTextures[pingTextureCount].picture = picture;
                pingTextures[pingTextureCount].texture = texture;
                pingTextureCount++;
            }
        }
        if (texture)
        {
            rec->texture = texture;
            rec->material = material;
            return;
        }
    }
    int row;
    uint32_t slot;
    if (roster && rec->player != (uint32_t)-1 && rec->player != g_game.hud.invalid_id &&
        (row = map_find(roster + FI(roster_rows_map), rec->player, g_game.hud.invalid_id)) >= 0 &&
        rd_u32((const void*)(roster + FI(roster_rows_at) + FI(roster_rows_stride) * (uint64_t)(uint32_t)row), &slot) &&
        slot < (uint32_t)FI(booster_slots))
    {
        uintptr_t table = game_rva((uintptr_t)FI(booster_table));
        uint64_t booster;
        if (rd_u64((const void*)(table + FI(booster) + FI(booster_stride) * (uint64_t)slot), &booster) && booster != 0)
        {
            for (size_t i = 0; i < sizeof kBoosterPictures / sizeof kBoosterPictures[0]; i++)
                if (kBoosterPictures[i].booster == booster)
                {
                    rec->texture = kBoosterPictures[i].picture;
                    rec->material = RES_PIC_MAT;
                    rec->booster = 1;
                    return;
                }
        }
    }
}

/* value 0..1 at p; NaN when unreadable or negative */
static float cell_ratio(const void* p)
{
    float v;
    if (!rd_f32(p, &v)) return NAN;
    return 0.0f <= v ? (1.0f < v ? 1.0f : v) : NAN;
}

/* ==== rows ================================================================================================= */

static void row_hide_card(SquadRow* row)
{
    ui_destroy(&row->icon);
    ui_destroy(&row->status);
    ui_destroy(&row->spare);
    ui_destroy(&row->card);
    row->card_for = 0;
}

static void row_hide_strip(SquadRow* row)
{
    for (int k = 0; k < 8; k++) strat_card_destroy(&row->calls[k]);
    ui_destroy(&row->strip);
    row->strip_for = 0;
}

static void row_hide_cells(SquadRow* row)
{
    for (int k = 0; k < 3; k++)
    {
        ui_destroy(&row->cells[k].part);
        row->cells[k].bound = 0;
    }
}

static void row_clear(SquadRow* row)
{
    row_hide_card(row);
    row_hide_strip(row);
    row_hide_cells(row);
    row->seen_entry = 0;
}

void squad_clear(void)
{
    for (int r = 0; r < 4; r++) row_clear(&squadRows[r]);
}

/* Reads squad entry e into rec (refresh: the cell values too). */
static void squad_read(SquadRec* rec, uintptr_t e, int refresh, uintptr_t* inventory)
{
    uint32_t v;
    rec->entry = e;
    rec->dead = -1;
    if (!rd_u32(AT(e, hud_squad_player), &rec->player)) rec->player = (uint32_t)-1;
    if (!rd_u32(AT(e, hud_squad_avatar), &rec->avatar)) rec->avatar = (uint32_t)-1;
    if (rd_u32(AT(e, hud_squad_death), &v)) rec->dead = v != 0;
    rec->strip = e + FI(squad_weapon_object);
    uintptr_t slot = e + FI(squad_slot_base) + FI(squad_slot_stride) * 2;
    if (rd_bit(slot, (int)FI(widget_shown_bit)) == 1 ||
        rd_bit(slot = FI(squad_slot_stride) + FI(squad_slot_base) + e, (int)FI(widget_shown_bit)) == 1 ||
        rd_bit(slot = FI(squad_slot_base) + e, (int)FI(widget_shown_bit)) == 1)
        rec->strip = slot;
    if (!refresh) return;
    rec->stim = cell_ratio((const void*)(e + FI(squad_cell_share) + FI(squad_stim_cell)));
    rec->stim_ok = isfinite(rec->stim);
    rec->ammo = cell_ratio((const void*)(e + FI(squad_cell_share) + FI(squad_weapon_object)));
    rec->ammo_ok = isfinite(rec->ammo);
    if (rec->strip == e + FI(squad_weapon_object)) return;
    rec->pack = cell_ratio((const void*)(e + FI(squad_cell_share) + FI(squad_slot_base)));
    rec->pack_ok = isfinite(rec->pack);
    if (*inventory == 0)
    {
        *inventory = rd_global((uintptr_t)FI(inventory_manager));
        if (*inventory == 0) return;
    }
    uint32_t pack = (uint32_t)-1;
    if (rec->avatar != (uint32_t)-1)
    {
        GFN(worn_pack)(*inventory, &pack, rec->avatar);
        rec->pack_item = pack;
        rec->pack_item_ok = 1;
    }
}

/* The avatar's called stratagems: each call marker's beacon -> its stratagem row and record. */
static void squad_calls(SquadRec* rec, bool resolve, uintptr_t beacons, uintptr_t entries, uintptr_t slots)
{
    int n = comms_calls_from(rec->avatar, rec->calls, 8);
    rec->ncalls = n;
    for (int k = 0; k < rec->ncalls; k++)
    {
        rec->has[k] = 0;
        rec->records[k] = 0;
        if (!resolve) continue;
        uint32_t beacon;
        if (!rd_u32(AT(rec->calls[k], marker_beacon), &beacon)) continue;
        int idx = map_find(beacons + FI(beacon_map), beacon, g_game.hud.invalid_id);
        if (idx < 0) continue;
        uintptr_t entry = FI(beacon_entry_size) * (uint64_t)(uint32_t)idx + entries;
        uint64_t key;
        if (!rd_u64(AT(entry, beacon_key), &key)) continue;
        if (!rd_u32(AT(entry, beacon_row), &rec->rows[k])) continue;
        if (rec->rows[k] >= (uint32_t)FI(stratagem_row_cap)) continue;
        rec->has[k] = 1;
        uintptr_t record = GFN(stratagem_record)(slots, key);
        uint32_t probe;
        if (record && rd_u32((const void*)(record + FI(stratagem_row_record) + FI(stratagem_row_stride) * (uint64_t)rec->rows[k]), &probe))
            rec->records[k] = record;
    }
}

/* The card: made on the entry (moved when the entry changed), with its pictures. */
static void row_card(SquadRow* row, const SquadRec* rec, int self)
{
    if (!ui_alive(&row->card))
    {
        row_hide_card(row);
        row->rebuilt = 1;
        row->card_for = rec->entry;
        CardCtx ctx = {row, self};
        ui_in_context(rec->entry, 0, card_build_cb, &ctx);
    }
    else if (row->card_for != rec->entry)
    {
        GFN(widget_detach)(row->card.obj);
        ui_widget entry = {0};
        entry.obj = rec->entry;
        entry.live = 1;
        AttachCtx ctx = {&entry, &row->card};
        ui_in_context(rec->entry, 0, attach_cb, &ctx);
        row->card_for = rec->entry;
    }
    ui_show(&row->card, rec->player != (uint32_t)-1);

    int shown = 0;
    if (rec->picture)
    {
        shown = 1;
        if (row->seen_picture != rec->picture)
        {
            ui_material(&row->status, rec->picture);
            picture_mask(&row->status, rec->picture);
            row->seen_picture = rec->picture;
        }
    }
    ui_show(&row->status, shown);

    if (rec->texture)
    {
        ui_picture(&row->icon, rec->texture, rec->material);
        if (row->seen_texture != rec->texture || row->seen_material != rec->material)
        {
            picture_mask(&row->icon, rec->material);
            row->seen_texture = rec->texture;
            row->seen_material = rec->material;
        }
        float size = rec->booster == 0 ? 36.0f : 44.0f;
        ui_size(&row->icon, size, size);
        ui_color(&row->icon, 1.0f, 1.0f, 1.0f);
    }
    else
        ui_picture(&row->icon, 0, 0);
    ui_picture(&row->spare, 0, 0);
}

/* The strip of called-stratagem cards. */
static void row_strip(SquadRow* row, const SquadRec* rec, float dt)
{
    if (!ui_alive(&row->strip))
    {
        for (int k = 0; k < 8; k++) strat_card_destroy(&row->calls[k]);
        row->strip_for = rec->strip;
        ui_in_context(rec->strip, 0, strip_build_cb, row);
    }
    else if (row->strip_for != rec->strip)
    {
        GFN(widget_detach)(row->strip.obj);
        ui_widget parent = {0};
        parent.obj = rec->strip;
        parent.live = 1;
        AttachCtx ctx = {&parent, &row->strip};
        ui_in_context(rec->strip, 0, attach_cb, &ctx);
        row->strip_for = rec->strip;
    }
    ui_show(&row->strip, rec->ncalls > 0);
    for (int k = 0; k < 8; k++)
    {
        if (k < rec->ncalls)
        {
            if (ui_alive(&row->calls[k].w))
                strat_card_tick(&row->calls[k], dt, rec->has[k], (int)rec->rows[k], rec->records[k], (int)FI(component_card_calling));
            else
            {
                CallCtx ctx = {row, k};
                ui_in_context(rec->strip, 0, call_card_build_cb, &ctx);
            }
        }
        else
            strat_card_tick(&row->calls[k], 0.0f, 0, 0, 0, 0);
    }
}

/* The stims / ammo / backpack fills (values taken on refresh frames only). */
static void row_cells(SquadRow* row, const SquadRec* rec, int refresh)
{
    uintptr_t slotCell = rec->entry + FI(squad_slot_base);
    if (row->rebuilt || row->seen_entry != rec->entry || row->seen_player != rec->player || row->seen_avatar != rec->avatar)
    {
        row->pack_ok = 0;
        row->stim_ok = 0;
        row->ammo_ok = 0;
        row->seen_entry = 0;
    }
    if (refresh)
    {
        int packOk = 0;
        if (rec->pack_item_ok)
        {
            if (rec->pack_item == row->seen_pack)
                packOk = rec->pack_ok;
            else
            {
                /* another backpack: the game's slot fill is stale until it updates it */
                int32_t unset = (int32_t)FI(squad_cell_unset);
                wr_mem((void*)(slotCell + FI(squad_cell_share)), &unset, 4);
            }
        }
        row->seen_pack = rec->pack_item;
        row->stim = rec->stim;
        row->stim_ok = rec->stim_ok;
        row->ammo = rec->ammo;
        row->ammo_ok = rec->ammo_ok;
        row->pack = rec->pack;
        row->pack_ok = packOk;
        row->seen_entry = rec->entry;
        row->seen_player = rec->player;
        row->seen_avatar = rec->avatar;
    }
    cell_frame(&row->cells[0], rec->entry + FI(squad_stim_cell), row->stim_ok, row->stim, row->rebuilt);
    cell_frame(&row->cells[1], rec->entry + FI(squad_weapon_object), row->ammo_ok, row->ammo, row->rebuilt);
    cell_frame(&row->cells[2], slotCell, row->pack_ok, row->pack, row->rebuilt);
}

void squad_frame(float dt)
{
    float nextOld = squadNext;
    if (g_set.classic_squad == 0.0 || !g_game.hud.self_shown)
    {
        squad_clear();
        squadNext = 0.0f;
        return;
    }
    float clock = squadClock + dt;
    if (squadNext <= clock) squadNext = clock + 0.25f;
    squadClock = clock;
    int refresh = !(clock < nextOld);

    uintptr_t roster = rd_global((uintptr_t)FI(roster_rows_global));
    uintptr_t beacons = rd_global((uintptr_t)FI(beacon_manager));
    uintptr_t slots = rd_global((uintptr_t)FI(stratagem_slots_global));
    uintptr_t entries = beacons ? rd_ptr(AT(beacons, beacon_entries)) : 0;

    SquadRec recs[4];
    memset(recs, 0, sizeof recs);
    int shown[4] = {0, 0, 0, 0};
    uintptr_t panel = g_game.hud.mission_hud + FI(hud_widgets_panels_squad_panel_at);
    uint32_t panelOn;
    if (rd_u32((const void*)panel, &panelOn) && panelOn != 0 && (int)FI(hud_squad_count) > 0)
    {
        uintptr_t inventory = 0;
        bool resolve = slots != 0 && entries != 0 && beacons != 0;
        for (int i = 0;; i++)
        {
            uintptr_t e = panel + FI(hud_squad_first) + FI(hud_squad_stride) * (uint64_t)i;
            if (rd_bit(e, (int)FI(widget_shown_bit)) == 1)
            {
                SquadRec* rec = &recs[i];
                shown[i] = 1;
                squad_read(rec, e, refresh, &inventory);
                card_picture(rec, roster);
                if (rec->avatar != (uint32_t)-1 && rec->avatar != g_game.hud.invalid_id) squad_calls(rec, resolve, beacons, entries, slots);
            }
            if (i + 1 >= (int)FI(hud_squad_count) || i >= 2) break;
        }
    }

    /* the own diver: the weapon panel's block, else the health block, while shown */
    SquadRec self;
    memset(&self, 0, sizeof self);
    bool selfMissing = g_game.diver.avatar == -1 || g_game.hud.ready == 0;
    if (!selfMissing)
    {
        uintptr_t e = g_game.hud.self_panel + FI(self_weapon_widget);
        float v = 0.0f;
        if (!rd_f32(AT(e, hud_widgets_shown), &v) || !(v > 0.0f))
        {
            e = g_game.hud.self_panel + FI(self_health_widget);
            bool ok = rd_f32(AT(e, hud_widgets_shown), &v);
            if (!(v > 0.0f)) e = 0;
            if (!ok) e = 0;
        }
        self.entry = e;
        self.player = g_game.diver.player;
        self.avatar = g_game.diver.avatar;
        self.dead = g_game.diver.dead;
        card_picture(&self, roster);
    }

    for (int r = 0; r < 4; r++)
    {
        SquadRow* row = &squadRows[r];
        int isSelf = r == 3;
        const SquadRec* rec = NULL;
        bool clearAll = true;
        row->rebuilt = 0;
        if (isSelf ? !selfMissing : shown[r] != 0)
        {
            rec = isSelf ? &self : &recs[r];
            clearAll = false;
        }
        if (rec && rec->entry)
            row_card(row, rec, isSelf);
        else
            row_hide_card(row);
        if (isSelf) return;
        if (clearAll)
        {
            row_hide_strip(row);
            row_hide_cells(row);
            row->seen_pack = 0;
            row->seen_entry = 0;
            continue;
        }
        if (rec->strip)
            row_strip(row, rec, dt);
        else
            row_hide_strip(row);
        row_cells(row, rec, refresh);
    }
}
