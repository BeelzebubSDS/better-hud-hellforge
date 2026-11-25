/* Beelzebub's Better Hud: shared declarations.
 *
 * Game facts for game build 25480438 (offsets, values, signatures, function types) are in game_facts.h
 * and game_facts_data.c.
 */
#ifndef BHUD_H
#define BHUD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "game_facts.h"

#define BHUD_VERSION "0.1.9"
#define BHUD_NAME "Beelzebub's Better Hud"
#define BHUD_ID "beelzebub.better-hud"

/* ---- log (facts.c) -------------------------------------------------------------------------------- */
/* Lines go to the HellForge mod log once bh_set_log() has a sink, else to stderr. */
void bh_set_log(void (*sink)(const char* line));
void bh_log(const char* fmt, ...);

/* ---- game facts (facts.c) ------------------------------------------------------------------------- */
/* Copies the recorded values, resolves the game's modules, confirms every game function by its
 * signature and re-finds numeric facts in the game's code. 0: the mod stays off (logged why). */
int facts_init(int build_ok); /* build_ok: unused (the HellForge build check) */
int facts_rescan(void);       /* the fact check alone (unused) */
uintptr_t game_rva(uintptr_t rva); /* game.dll base + rva */
uintptr_t exe_rva(uintptr_t rva);  /* helldivers2.exe base + rva */

/* 64-bit values the game's code holds (resource/picture ids), re-read like the numeric facts; the parts
 * index them directly (e.g. [8] the HUD picture material, [25] the stim picture). */
#define FACT_U64_COUNT 34
extern uint64_t g_fact_u64[FACT_U64_COUNT];

/* ---- guarded memory reads (facts.c) --------------------------------------------------------------- */
/* Every read of game memory goes through these: each checks the range is committed and readable
 * (rd_ok) and returns false/0 instead of faulting. */
void rd_frame_begin(void);                            /* once per frame: forget cached page checks */
int rd_ok(const void* p, size_t n, int write);        /* 1: n bytes at p may be read (or written) */
bool rd_mem(const void* src, void* dst, size_t n);
bool wr_mem(void* dst, const void* src, size_t n);
uintptr_t rd_ptr(const void* p);                      /* 0 unless a plausible user-mode pointer */
bool rd_u8(const void* p, uint8_t* out);
bool rd_u16(const void* p, uint16_t* out);
bool rd_u32(const void* p, uint32_t* out);
bool rd_i32(const void* p, int32_t* out);
bool rd_u64(const void* p, uint64_t* out);
bool rd_f32(const void* p, float* out);               /* false for NaN/inf too */

/* ---- game reads shared by every part (game.c) ----------------------------------------------------- */
uintptr_t rd_global(uintptr_t rva);                   /* rd_ptr(game_rva(rva)) */
int rd_bit(uintptr_t base, int bit);                  /* -1: unreadable */
float ratio01(float value, float max);                /* value/max clamped to 0..1; NaN when unknown */
int map_find(uintptr_t map, uint32_t key, uint32_t none); /* the game's open-addressing map; -1: none */
uintptr_t entity_record(int id);
uint64_t rd_u64_or0(const void* p);

/* address of a field: base + a fact's offset */
#define AT(base, fact) ((const void*)((uintptr_t)(base) + (uintptr_t)FI(fact)))

#endif
