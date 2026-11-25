/* Beelzebub's Better Hud: game facts, the log and guarded memory reads.
 *
 * facts_init() starts from the values recorded for game build 25480438 (fact_recorded), then looks for
 * every signature of fact_signatures[] in the game's executable sections and re-reads the numbers each
 * one holds (value_rules[]), so offsets and rvas follow small game patches. A fact read twice with two
 * different values is "conflicting" and keeps its recorded value. Then each of the 181 game functions
 * must start with its recorded bytes (or a hook another mod placed) or the mod stays off.
 *
 * FactSignature fields:
 *   kind  module the signature is searched in: 0 game.dll, 1 helldivers2.exe
 *   a     anchor offset: the 4 bytes at sig+a (fully masked) are the hash key used to find candidates
 *   b     anchor length: how many fully masked bytes start at a (not read)
 *   c     -1: search the whole module; else a fact id: the signature is only checked at g_facts[c] + d
 *   d     offset added to fact c (dependent signatures)
 *   e     first value rule (value_rules[e .. e+f-1]) read from the match
 *   f     number of value rules
 * GameFunctionFact: flags = module (0 game.dll, else helldivers2.exe); extra = offset (int32) from the
 * function start where sig/mask apply.
 */
#include <windows.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bhud.h"

/* ---- log ------------------------------------------------------------------------------------------ */

static void (*s_log_sink)(const char* line);

void bh_set_log(void (*sink)(const char* line)) { s_log_sink = sink; }

void bh_log(const char* fmt, ...)
{
    char line[0x800];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (s_log_sink == NULL)
        fprintf(stderr, "%s\n", line);
    else
        s_log_sink(line);
}

/* ---- state ---------------------------------------------------------------------------------------- */

double g_facts[FACT_COUNT];
uint64_t g_fact_u64[FACT_U64_COUNT];

static HMODULE s_exe_module;           /* helldivers2.exe */
static HMODULE s_game_module;          /* game.dll */
static int s_functions_confirmed;      /* set once all 181 game functions are confirmed */
static uintptr_t s_game_fn[GFN_COUNT]; /* resolved game functions (facts_fn) */

enum { FACT_KEPT = 0, FACT_FOUND = 1, FACT_CONFLICT = 2 };
static uint8_t s_fact_status[FACT_COUNT];         /* FACT_KEPT / FACT_FOUND / FACT_CONFLICT */
static uint8_t s_fact_u64_status[FACT_U64_COUNT];

/* one signature, decoded from hex, with what the scan found */
typedef struct ParsedSig {
    uint8_t bytes[0x500];
    uint8_t mask[0x500];
    int32_t len;      /* bytes; -1: unusable (too long, or sig and mask lengths differ) */
    uint32_t key;     /* the 4 anchor bytes at sig+a */
    int32_t found;
    uint64_t rva;     /* where it was found, relative to the module base */
    int32_t ambiguous; /* found at two different places */
} ParsedSig;          /* 0xa20 bytes */

static ParsedSig* s_parsed;  /* [FACT_SIG_COUNT], only during facts_check */
static int32_t* s_sig_next;  /* [FACT_SIG_COUNT] hash chains */
static int32_t s_sig_heads[0x1000];

/* the game's modules as read from their PE headers */
typedef struct ModuleInfo {
    uintptr_t base;
    uint64_t image_size;
    struct { uint64_t rva, size; } sec[16]; /* readable executable sections */
    int32_t nsec;
} ModuleInfo;

/* how a value rule turns the matched bytes into a number */
enum ValueKind {
    VK_TERMS = -1,       /* combined from rule_terms[] */
    VK_UINT = 0,         /* little-endian unsigned integer of width bytes */
    VK_INT = 1,          /* signed integer of width bytes */
    VK_RIP_TARGET = 2,   /* rva of a rip-relative target: match rva + addend + signed rel */
    VK_MATCH_RVA = 3,    /* rva of the matched byte at off */
    VK_F32 = 4,          /* float at off */
    VK_SIB_SCALE = 5,    /* 1 << (sib >> 6) */
    VK_LEA_FACTOR = 6,   /* (1 << (sib >> 6)) + 1, the factor of lea r,[r+r*s] */
    VK_SHIFT_POW2 = 7,   /* 1 << imm8 (imm8 <= 31) */
};

typedef struct ValueRule {
    int32_t fact;       /* FactId, or the g_fact_u64 index when is_u64 */
    int32_t is_u64;     /* the 8 bytes at off go to g_fact_u64[fact] */
    int32_t kind;       /* enum ValueKind */
    int32_t off;        /* offset in the match */
    int32_t width;      /* bytes (VK_UINT/VK_INT/VK_RIP_TARGET) */
    int32_t addend;     /* VK_RIP_TARGET: end of the instruction relative to the match */
    int32_t term_start; /* VK_TERMS: first rule_terms[] entry */
    int32_t term_count;
} ValueRule;

typedef struct RuleTerm {
    int32_t kind, off, width, addend;
} RuleTerm;

typedef struct FloatArrayFact {
    int32_t dst;   /* first fact that receives the floats */
    int32_t count;
    int32_t src;   /* fact holding the array's game.dll rva */
} FloatArrayFact;

/* value rules: 1315 records of 0x20 bytes (indexed by FactSignature.e .. e+f-1) */
static const ValueRule value_rules[1315] = {
    {FACT_ability_frame, 0, VK_RIP_TARGET, 3, 4, 7, 0, 0}, /* 0 */
    {FACT_ability_manager, 0, VK_RIP_TARGET, 9, 4, 13, 0, 0}, /* 1 */
    {FACT_ability_map, 0, VK_UINT, 69, 1, 70, 0, 0}, /* 2 */
    {FACT_ability_owner_entity, 0, VK_UINT, 14, 1, 15, 0, 0}, /* 3 */
    {FACT_ability_id, 0, VK_UINT, 4, 0, 4, 0, 0}, /* 4 */
    {FACT_ability_count, 0, VK_UINT, 3, 1, 4, 0, 0}, /* 5 */
    {FACT_ability_owner_stride, 0, VK_SIB_SCALE, 174, 1, 175, 0, 0}, /* 6 */
    {FACT_ability_owners, 0, VK_UINT, 163, 1, 164, 0, 0}, /* 7 */
    {FACT_ability_rows, 0, VK_UINT, 157, 1, 158, 0, 0}, /* 8 */
    {FACT_ability_running, 0, VK_UINT, 178, 1, 180, 0, 0}, /* 9 */
    {FACT_ability_speed, 0, VK_UINT, 212, 1, 213, 0, 0}, /* 10 */
    {FACT_ability_stride, 0, VK_UINT, 167, 4, 171, 0, 0}, /* 11 */
    {FACT_ability_time, 0, VK_UINT, 202, 1, 203, 0, 0}, /* 12 */
    {FACT_action_consume, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 13 */
    {FACT_action_consume, 0, VK_RIP_TARGET, 21, 4, 25, 0, 0}, /* 14 */
    {FACT_action_consume_seconds_at, 0, VK_RIP_TARGET, 4, 4, 8, 0, 0}, /* 15 */
    {FACT_action_consumed_entry, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 16 */
    {FACT_action_consumed_entry, 0, VK_RIP_TARGET, 6, 4, 10, 0, 0}, /* 17 */
    {FACT_action_release, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 18 */
    {FACT_action_release, 0, VK_RIP_TARGET, 1, 4, 5, 0, 0}, /* 19 */
    {FACT_action_script_can_reload_rva, 0, VK_RIP_TARGET, 17, 4, 21, 0, 0}, /* 20 */
    {FACT_action_script_chamber_rva, 0, VK_RIP_TARGET, 4, 4, 8, 0, 0}, /* 21 */
    {FACT_action_script_cock_rva, 0, VK_RIP_TARGET, 11, 4, 15, 0, 0}, /* 22 */
    {FACT_action_script_count_rva, 0, VK_RIP_TARGET, 11, 4, 15, 0, 0}, /* 23 */
    {FACT_action_script_empty_rva, 0, VK_RIP_TARGET, 10, 4, 14, 0, 0}, /* 24 */
    {FACT_action_script_insert_rva, 0, VK_RIP_TARGET, 11, 4, 15, 0, 0}, /* 25 */
    {FACT_action_script_jump_table, 0, VK_UINT, 4, 4, 8, 0, 0}, /* 26 */
    {FACT_action_script_mag_full_rva, 0, VK_RIP_TARGET, 66, 4, 70, 0, 0}, /* 27 */
    {FACT_action_script_reloadable_rva, 0, VK_RIP_TARGET, 6, 4, 10, 0, 0}, /* 28 */
    {FACT_action_script_room_rva, 0, VK_RIP_TARGET, 13, 4, 17, 0, 0}, /* 29 */
    {FACT_action_script_seek_rva, 0, VK_RIP_TARGET, 2, 4, 6, 0, 0}, /* 30 */
    {FACT_action_script_set_stage_bit_rva, 0, VK_RIP_TARGET, 13, 4, 17, 0, 0}, /* 31 */
    {FACT_action_script_stage_bit_rva, 0, VK_RIP_TARGET, 7, 4, 11, 0, 0}, /* 32 */
    {FACT_action_script_all_full_rva, 0, VK_RIP_TARGET, 18, 4, 22, 0, 0}, /* 33 */
    {FACT_action_script_switch_kind_rva, 0, VK_RIP_TARGET, 50, 4, 54, 0, 0}, /* 34 */
    {0, 1, VK_UINT, 2, 8, 10, 0, 0}, /* 35 */
    {FACT_arc_weapon_manager, 0, VK_RIP_TARGET, 5, 4, 9, 0, 0}, /* 36 */
    {FACT_arc_weapon_interval, 0, VK_UINT, 604, 1, 605, 0, 0}, /* 37 */
    {FACT_arc_weapon_map, 0, VK_UINT, 3, 1, 4, 0, 0}, /* 38 */
    {FACT_arc_weapon_rows_at, 0, VK_UINT, 85, 1, 86, 0, 0}, /* 39 */
    {FACT_arc_weapon_rows_stride, 0, VK_TERMS, 0, 0, 0, 0, 2}, /* 40 */
    {FACT_arc_weapon_wait, 0, VK_UINT, 610, 1, 611, 0, 0}, /* 41 */
    {FACT_weapon_assisted_reload_assist_need, 0, VK_UINT, 4, 1, 5, 0, 0}, /* 42 */
    {FACT_assisted_reload_find, 0, VK_RIP_TARGET, 6, 4, 10, 0, 0}, /* 43 */
    {FACT_attack_owner_manager, 0, VK_RIP_TARGET, 29, 4, 33, 0, 0}, /* 44 */
    {FACT_attack_owner_of, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 45 */
    {FACT_area_children, 0, VK_UINT, 18, 1, 19, 0, 0}, /* 46 */
    {FACT_area_drift, 0, VK_UINT, 5, 1, 6, 0, 0}, /* 47 */
    {FACT_avatar_action_words, 0, VK_UINT, 8, 4, 12, 0, 0}, /* 48 */
    {FACT_avatar_controller_dive_identity_offset, 0, VK_UINT, 22, 4, 26, 0, 0}, /* 49 */
    {FACT_dropping_of, 0, VK_RIP_TARGET, 10, 4, 14, 0, 0}, /* 50 */
    {FACT_switch_action_bit, 0, VK_UINT, 26, 1, 27, 0, 0}, /* 51 */
    {FACT_switch_action_word, 0, VK_UINT, 11, 1, 12, 0, 0}, /* 52 */
    {FACT_avatar_terminal_at, 0, VK_UINT, 8, 4, 16, 0, 0}, /* 53 */
    {FACT_avatar_terminal_none, 0, VK_UINT, 12, 4, 16, 0, 0}, /* 54 */
    {FACT_avatar_terminal_stride, 0, VK_UINT, 3, 1, 4, 0, 0}, /* 55 */
    {FACT_avatar_wanted_slot, 0, VK_UINT, 10, 4, 14, 0, 0}, /* 56 */
    {FACT_weapon_data_open, 0, VK_RIP_TARGET, 1, 4, 5, 0, 0}, /* 57 */
    {FACT_beacon_entries, 0, VK_UINT, 3, 1, 4, 0, 0}, /* 58 */
    {FACT_beacon_entry_size, 0, VK_TERMS, 0, 0, 0, 2, 2}, /* 59 */
    {FACT_beacon_kind_at, 0, VK_UINT, 17, 1, 18, 0, 0}, /* 60 */
    {FACT_beacon_key, 0, VK_UINT, 4, 1, 5, 0, 0}, /* 61 */
    {FACT_beacon_row, 0, VK_UINT, 4, 1, 5, 0, 0}, /* 62 */
    {FACT_blur_picture, 0, VK_UINT, 3, 4, 7, 0, 0}, /* 63 */
    {9, 1, VK_UINT, 120, 8, 128, 0, 0}, /* 64 */
    {FACT_bombardment_capacity, 0, VK_UINT, 49, 1, 50, 0, 0}, /* 65 */
    {FACT_bombardment_default_of, 0, VK_MATCH_RVA, 0, 0, 3, 0, 0}, /* 66 */
    {FACT_bombardment_default_table, 0, VK_UINT, 18, 4, 22, 0, 0}, /* 67 */
    {FACT_guide_salvos, 0, VK_UINT, 13, 1, 14, 0, 0}, /* 68 */
    {FACT_guide_shots, 0, VK_UINT, 6, 1, 7, 0, 0}, /* 69 */
    {FACT_guide_heading, 0, VK_UINT, 11, 4, 15, 0, 0}, /* 70 */
    {FACT_guide_centered, 0, VK_UINT, 5, 4, 9, 0, 0}, /* 71 */
    {FACT_guide_salvo_interval, 0, VK_UINT, 189, 1, 190, 0, 0}, /* 72 */
    {FACT_guide_shot_interval, 0, VK_UINT, 168, 1, 169, 0, 0}, /* 73 */
    {FACT_bombardment_manager, 0, VK_RIP_TARGET, 30, 4, 34, 0, 0}, /* 74 */
    {FACT_bombardment_preview_projectile, 0, VK_UINT, 4, 1, 5, 0, 0}, /* 75 */
    {FACT_bombardment_preview_spread, 0, VK_UINT, 286, 1, 287, 0, 0}, /* 76 */
    {FACT_bombardment_entity_id, 0, VK_UINT, 10, 1, 11, 0, 0}, /* 77 */
    {FACT_bombardment_records, 0, VK_UINT, 3, 1, 4, 0, 0}, /* 78 */
    {FACT_bombardment_count, 0, VK_UINT, 5, 1, 7, 0, 0}, /* 79 */
    {FACT_booster, 0, VK_UINT, 44, 1, 45, 0, 0}, /* 80 */
    {FACT_booster_slots, 0, VK_UINT, 29, 1, 30, 0, 0}, /* 81 */
    {FACT_booster_stride, 0, VK_UINT, 39, 1, 40, 0, 0}, /* 82 */
    {FACT_booster_table, 0, VK_RIP_TARGET, 3, 4, 7, 0, 0}, /* 83 */
    {1, 1, VK_UINT, 12, 8, 20, 0, 0}, /* 84 */
    {FACT_c4_hand_node_name, 0, VK_UINT, 6, 4, 10, 0, 0}, /* 85 */
    {FACT_ability_frame, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 86 */
    {FACT_avatar_flag_of, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 87 */
    {FACT_avatar_settings_open, 0, VK_MATCH_RVA, 0, 0, 4, 0, 0}, /* 88 */
    {FACT_axis_candidate, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 89 */
    {FACT_axis_value, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 90 */
    {FACT_charge_open, 0, VK_MATCH_RVA, 0, 0, 4, 0, 0}, /* 91 */
    {FACT_comms_insert, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 92 */
    {FACT_dead_of, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 93 */
    {FACT_deposit_open, 0, VK_MATCH_RVA, 0, 0, 4, 0, 0}, /* 94 */
    {FACT_drone_of_deposit, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 95 */
    {FACT_dropping_of, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 96 */
    {FACT_explosive_data_of, 0, VK_MATCH_RVA, 0, 0, 4, 0, 0}, /* 97 */
    {FACT_ground_height, 0, VK_MATCH_RVA, 0, 0, 3, 0, 0}, /* 98 */
    {FACT_heat_open, 0, VK_MATCH_RVA, 0, 0, 4, 0, 0}, /* 99 */
    {FACT_item_of_slot, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 100 */
    {FACT_linked_ammo_target, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 101 */
    {FACT_minigame_settings, 0, VK_MATCH_RVA, 0, 0, 3, 0, 0}, /* 102 */
    {FACT_option_cell_shade, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 103 */
    {FACT_shadow_alpha_mul_key, 0, VK_UINT, 32, 4, 36, 0, 0}, /* 104 */
    {FACT_widget_inherited_opacity, 0, VK_UINT, 30, 1, 31, 0, 0}, /* 105 */
    {FACT_player_colour, 0, VK_MATCH_RVA, 0, 0, 4, 0, 0}, /* 106 */
    {FACT_player_of_avatar, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 107 */
    {FACT_player_record, 0, VK_MATCH_RVA, 0, 0, 4, 0, 0}, /* 108 */
    {FACT_reload_open, 0, VK_MATCH_RVA, 0, 0, 4, 0, 0}, /* 109 */
    {FACT_reloading, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 110 */
    {FACT_rounds_open, 0, VK_MATCH_RVA, 0, 0, 4, 0, 0}, /* 111 */
    {FACT_shield_open, 0, VK_MATCH_RVA, 0, 0, 4, 0, 0}, /* 112 */
    {FACT_player_history_count, 0, VK_UINT, 3, 4, 7, 0, 0}, /* 113 */
    {FACT_player_history_data, 0, VK_UINT, 52, 1, 53, 0, 0}, /* 114 */
    {FACT_player_history_stride, 0, VK_UINT, 30, 4, 34, 0, 0}, /* 115 */
    {FACT_stratagem_record, 0, VK_MATCH_RVA, 0, 0, 7, 0, 0}, /* 116 */
    {FACT_throw_boost_apply, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 117 */
    {FACT_throwable_capacity, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 118 */
    {FACT_throwable_fuse_seconds, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 119 */
    {FACT_weapon_data_open, 0, VK_MATCH_RVA, 0, 0, 4, 0, 0}, /* 120 */
    {FACT_widget_fade, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 121 */
    {FACT_wielder_get, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 122 */
    {FACT_camera_entries, 0, VK_UINT, 52, 4, 56, 0, 0}, /* 123 */
    {FACT_camera_fallback, 0, VK_UINT, 29, 4, 33, 0, 0}, /* 124 */
    {FACT_camera_head, 0, VK_UINT, 12, 4, 16, 0, 0}, /* 125 */
    {FACT_camera_manager, 0, VK_RIP_TARGET, 3, 4, 7, 0, 0}, /* 126 */
    {FACT_camera_mask, 0, VK_UINT, 39, 1, 40, 0, 0}, /* 127 */
    {FACT_camera_spectator, 0, VK_UINT, 64, 1, 65, 0, 0}, /* 128 */
    {FACT_camera_stride, 0, VK_UINT, 43, 4, 47, 0, 0}, /* 129 */
    {FACT_camera_tail, 0, VK_UINT, 19, 4, 23, 0, 0}, /* 130 */
    {FACT_camera_eye_at, 0, VK_UINT, 39, 1, 40, 0, 0}, /* 131 */
    {FACT_camera_pose_at, 0, VK_UINT, 8, 1, 9, 0, 0}, /* 132 */
    {FACT_camera_fov, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 133 */
    {FACT_camera_fov_set, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 134 */
    {FACT_camera_subject_avatar, 0, VK_UINT, 11, 1, 12, 0, 0}, /* 135 */
    {FACT_camera_fov_view, 0, VK_UINT, 0, 0, 3, 0, 0}, /* 136 */
    {FACT_camera_world_pose, 0, VK_MATCH_RVA, 0, 0, 4, 0, 0}, /* 137 */
    {FACT_camera_world_to_screen, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 138 */
    {FACT_can_fire, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 139 */
    {FACT_candidate_none, 0, VK_INT, 8, 4, 12, 0, 0}, /* 140 */
    {FACT_charge_open, 0, VK_RIP_TARGET, 1, 4, 5, 0, 0}, /* 141 */
    {FACT_weapon_charge_charging, 0, VK_UINT, 13, 1, 15, 0, 0}, /* 142 */
    {FACT_weapon_charge_elapsed, 0, VK_UINT, 18, 1, 23, 0, 0}, /* 143 */
    {FACT_charge_burst_stage, 0, VK_UINT, 66, 4, 70, 0, 0}, /* 144 */
    {FACT_charge_burst_value, 0, VK_UINT, 5, 4, 9, 0, 0}, /* 145 */
    {FACT_charge_over_stage, 0, VK_UINT, 51, 4, 55, 0, 0}, /* 146 */
    {FACT_charge_explodes_flag, 0, VK_UINT, 8, 4, 13, 0, 0}, /* 147 */
    {FACT_charge_floor_at, 0, VK_UINT, 4, 0, 4, 0, 0}, /* 148 */
    {FACT_charge_type_full_at, 0, VK_UINT, 15, 1, 16, 0, 0}, /* 149 */
    {FACT_charge_type_low_at, 0, VK_UINT, 45, 1, 46, 0, 0}, /* 150 */
    {FACT_charge_type_over_at, 0, VK_UINT, 80, 1, 81, 0, 0}, /* 151 */
    {FACT_charge_unbound_mode, 0, VK_UINT, 7, 1, 8, 0, 0}, /* 152 */
    {FACT_weapon_charge_rows_at, 0, VK_UINT, 15, 1, 16, 0, 0}, /* 153 */
    {2, 1, VK_UINT, 28, 8, 36, 0, 0}, /* 154 */
    {3, 1, VK_UINT, 5, 8, 13, 0, 0}, /* 155 */
    {FACT_choice_arrow_uv_width_at, 0, VK_RIP_TARGET, 14, 4, 18, 0, 0}, /* 156 */
    {FACT_beacon_manager, 0, VK_RIP_TARGET, 23, 4, 27, 0, 0}, /* 157 */
    {FACT_beacon_map, 0, VK_UINT, 53, 1, 54, 0, 0}, /* 158 */
    {FACT_comms_call_kind, 0, VK_UINT, 3, 1, 4, 0, 0}, /* 159 */
    {FACT_marker_beacon, 0, VK_UINT, 9, 1, 10, 0, 0}, /* 160 */
    {FACT_hud_design_height_at, 0, VK_RIP_TARGET, 30, 4, 34, 0, 0}, /* 161 */
    {FACT_hud_design_width_at, 0, VK_RIP_TARGET, 5, 4, 9, 0, 0}, /* 162 */
    {FACT_comms_distance, 0, VK_UINT, 5, 1, 6, 0, 0}, /* 163 */
    {FACT_ping_edge_height_div_at, 0, VK_RIP_TARGET, 4, 4, 8, 0, 0}, /* 164 */
    {FACT_ping_edge_width_div_at, 0, VK_RIP_TARGET, 24, 4, 28, 0, 0}, /* 165 */
    {FACT_comms_first, 0, VK_UINT, 7, 1, 8, 0, 0}, /* 166 */
    {FACT_comms_last, 0, VK_UINT, 11, 1, 12, 0, 0}, /* 167 */
    {FACT_comms_flags, 0, VK_UINT, 3, 1, 4, 0, 0}, /* 168 */
    {FACT_comms_fresh_bit, 0, VK_UINT, 19, 1, 20, 0, 0}, /* 169 */
    {FACT_comms_global, 0, VK_RIP_TARGET, 58, 4, 62, 0, 0}, /* 170 */
    {FACT_ground_height, 0, VK_RIP_TARGET, 16, 4, 20, 0, 0}, /* 171 */
    {FACT_ground_world, 0, VK_RIP_TARGET, 3, 4, 7, 0, 0}, /* 172 */
    {FACT_comms_insert, 0, VK_RIP_TARGET, 5, 4, 9, 0, 0}, /* 173 */
    {FACT_comms_label_red_at, 0, VK_RIP_TARGET, 7, 4, 11, 0, 0}, /* 174 */
    {FACT_comms_label, 0, VK_UINT, 14, 1, 15, 0, 0}, /* 175 */
    {FACT_comms_tint, 0, VK_UINT, 10, 1, 11, 0, 0}, /* 176 */
    {FACT_comms_lifetime, 0, VK_UINT, 5, 1, 6, 0, 0}, /* 177 */
    {FACT_hud_marker_layer, 0, VK_UINT, 23, 4, 27, 0, 0}, /* 178 */
    {FACT_comms_owner, 0, VK_UINT, 8, 1, 9, 0, 0}, /* 179 */
    {FACT_comms_picture, 0, VK_UINT, 26, 1, 27, 0, 0}, /* 180 */
    {FACT_picture_texture_usage, 0, VK_UINT, 8, 4, 12, 0, 0}, /* 181 */
    {FACT_comms_picture_style, 0, VK_UINT, 3, 1, 4, 0, 0}, /* 182 */
    {FACT_enemy_ping_sound, 0, VK_UINT, 6, 4, 10, 0, 0}, /* 183 */
    {FACT_comms_point, 0, VK_UINT, 8, 1, 9, 0, 0}, /* 184 */
    {FACT_comms_at, 0, VK_UINT, 13, 1, 14, 0, 0}, /* 185 */
    {FACT_comms_ring_mask, 0, VK_UINT, 29, 1, 30, 0, 0}, /* 186 */
    {FACT_comms_stride, 0, VK_UINT, 9, 1, 10, 0, 0}, /* 187 */
    {FACT_component_card_cooling, 0, VK_UINT, 21, 1, 22, 0, 0}, /* 188 */
    {FACT_component_card_create, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 189 */
    {FACT_component_card_create, 0, VK_RIP_TARGET, 14, 4, 18, 0, 0}, /* 190 */
    {FACT_stratagem_row_card_layer, 0, VK_UINT, 9, 4, 13, 0, 0}, /* 191 */
    {FACT_component_card_denominator, 0, VK_UINT, 17, 4, 21, 0, 0}, /* 192 */
    {FACT_component_card_ready, 0, VK_UINT, 6, 4, 10, 0, 0}, /* 193 */
    {FACT_component_card_row, 0, VK_UINT, 6, 4, 10, 0, 0}, /* 194 */
    {FACT_component_card_size, 0, VK_UINT, 3, 4, 7, 0, 0}, /* 195 */
    {FACT_component_card_span_unset, 0, VK_UINT, 11, 4, 15, 0, 0}, /* 196 */
    {FACT_component_card_squad_layer, 0, VK_UINT, 7, 4, 11, 0, 0}, /* 197 */
    {FACT_component_card_state, 0, VK_UINT, 9, 4, 13, 0, 0}, /* 198 */
    {FACT_component_card_tick, 0, VK_MATCH_RVA, 0, 0, 3, 0, 0}, /* 199 */
    {FACT_component_card_tick, 0, VK_RIP_TARGET, 4, 4, 8, 0, 0}, /* 200 */
    {FACT_minigame_countdown_info, 0, VK_UINT, 12, 4, 16, 0, 0}, /* 201 */
    {FACT_crosshair_first_person_flag, 0, VK_UINT, 12, 1, 13, 0, 0}, /* 202 */
    {FACT_crosshair_flags, 0, VK_UINT, 11, 1, 13, 0, 0}, /* 203 */
    {FACT_crosshair_fixed_at, 0, VK_UINT, 12, 4, 16, 0, 0}, /* 204 */
    {FACT_crosshair_fill_layer, 0, VK_UINT, 184, 4, 188, 0, 0}, /* 205 */
    {4, 1, VK_UINT, 49, 8, 57, 0, 0}, /* 206 */
    {FACT_crosshair_track_layer, 0, VK_UINT, 1, 4, 5, 0, 0}, /* 207 */
    {FACT_crosshair_hidden_mode, 0, VK_UINT, 21, 1, 22, 0, 0}, /* 208 */
    {FACT_crosshair_mode, 0, VK_UINT, 18, 1, 19, 0, 0}, /* 209 */
    {FACT_crosshair_hit_clock, 0, VK_UINT, 2, 4, 10, 0, 0}, /* 210 */
    {FACT_crosshair_hit_kill_kind, 0, VK_UINT, 16, 4, 20, 0, 0}, /* 211 */
    {FACT_crosshair_hit_kind, 0, VK_UINT, 11, 4, 15, 0, 0}, /* 212 */
    {FACT_crosshair_key, 0, VK_UINT, 5, 0, 5, 0, 0}, /* 213 */
    {FACT_crosshair_type, 0, VK_UINT, 42, 4, 46, 0, 0}, /* 214 */
    {FACT_sight_at, 0, VK_UINT, 3, 4, 7, 0, 0}, /* 215 */
    {FACT_sight_count, 0, VK_UINT, 36, 1, 37, 0, 0}, /* 216 */
    {FACT_sight_stride, 0, VK_UINT, 33, 1, 34, 0, 0}, /* 217 */
    {FACT_sight_value, 0, VK_UINT, 25, 1, 26, 0, 0}, /* 218 */
    {FACT_crosshair_count, 0, VK_UINT, 23, 1, 24, 0, 0}, /* 219 */
    {FACT_crosshair_stride, 0, VK_UINT, 20, 1, 21, 0, 0}, /* 220 */
    {FACT_crosshair_table, 0, VK_RIP_TARGET, 3, 4, 7, 0, 0}, /* 221 */
    {FACT_deposit_find, 0, VK_RIP_TARGET, 35, 4, 39, 0, 0}, /* 222 */
    {FACT_deposit_open, 0, VK_RIP_TARGET, 1, 4, 5, 0, 0}, /* 223 */
    {FACT_deposit_remaining, 0, VK_UINT, 36, 0, 36, 0, 0}, /* 224 */
    {FACT_deposit_rows_at, 0, VK_UINT, 32, 1, 33, 0, 0}, /* 225 */
    {FACT_deposit_rows_stride, 0, VK_SIB_SCALE, 24, 1, 29, 0, 0}, /* 226 */
    {FACT_deposit_drone_path, 0, VK_UINT, 7, 1, 9, 0, 0}, /* 227 */
    {FACT_deposit_instance_feeds_resource, 0, VK_UINT, 8, 4, 12, 0, 0}, /* 228 */
    {FACT_roots_entity_owner_rva, 0, VK_RIP_TARGET, 8, 4, 12, 0, 0}, /* 229 */
    {FACT_deposit_manager, 0, VK_RIP_TARGET, 13, 4, 17, 0, 0}, /* 230 */
    {FACT_deposit_map, 0, VK_UINT, 91, 1, 92, 0, 0}, /* 231 */
    {FACT_eagle_capacity, 0, VK_UINT, 54, 1, 55, 0, 0}, /* 232 */
    {FACT_eagle_default_of, 0, VK_MATCH_RVA, 0, 0, 3, 0, 0}, /* 233 */
    {FACT_eagle_default_table, 0, VK_UINT, 18, 4, 22, 0, 0}, /* 234 */
    {FACT_eagle_count, 0, VK_UINT, 3, 1, 4, 0, 0}, /* 235 */
    {FACT_eagle_records, 0, VK_UINT, 78, 1, 79, 0, 0}, /* 236 */
    {FACT_eagle_runtime, 0, VK_UINT, 106, 1, 107, 0, 0}, /* 237 */
    {FACT_eagle_runtime_stride, 0, VK_UINT, 96, 4, 100, 0, 0}, /* 238 */
    {FACT_eagle_settings_of, 0, VK_RIP_TARGET, 89, 4, 93, 0, 0}, /* 239 */
    {FACT_eagle_entity_id, 0, VK_UINT, 2, 1, 3, 0, 0}, /* 240 */
    {FACT_eagle_manager, 0, VK_RIP_TARGET, 18, 4, 22, 0, 0}, /* 241 */
    {FACT_eagle_mode_at, 0, VK_UINT, 12, 1, 14, 0, 0}, /* 242 */
    {FACT_eagle_pattern_bomb_mode, 0, VK_UINT, 13, 1, 14, 0, 0}, /* 243 */
    {FACT_eagle_pattern_count, 0, VK_UINT, 78, 0, 78, 0, 0}, /* 244 */
    {FACT_eagle_pattern_at, 0, VK_UINT, 135, 1, 136, 0, 0}, /* 245 */
    {FACT_eagle_pattern_stride, 0, VK_UINT, 168, 1, 169, 0, 0}, /* 246 */
    {FACT_eagle_pattern_table, 0, VK_RIP_TARGET, 3, 4, 7, 0, 0}, /* 247 */
    {FACT_eagle_pattern_origin, 0, VK_UINT, 267, 0, 267, 0, 0}, /* 248 */
    {FACT_eagle_plan_target, 0, VK_UINT, 195, 1, 196, 0, 0}, /* 249 */
    {FACT_eagle_replica_rows, 0, VK_UINT, 25, 1, 26, 0, 0}, /* 250 */
    {FACT_eagle_replica_stride, 0, VK_UINT, 3, 1, 4, 0, 0}, /* 251 */
    {FACT_guide_length, 0, VK_UINT, 191, 1, 192, 0, 0}, /* 252 */
    {FACT_eagle_pattern_point_stride, 0, VK_SIB_SCALE, 7, 1, 9, 0, 0}, /* 253 */
    {FACT_eagle_pattern_points, 0, VK_UINT, 8, 1, 9, 0, 0}, /* 254 */
    {FACT_eagle_degrees_at, 0, VK_RIP_TARGET, 428, 4, 432, 0, 0}, /* 255 */
    {FACT_eagle_heading_block, 0, VK_UINT, 3, 1, 4, 0, 0}, /* 256 */
    {FACT_eagle_heading_copy, 0, VK_INT, 23, 1, 24, 0, 0}, /* 257 */
    {FACT_eagle_heading_read, 0, VK_INT, 413, 1, 414, 0, 0}, /* 258 */
    {FACT_eagle_progressing, 0, VK_UINT, 3, 1, 4, 0, 0}, /* 259 */
    {FACT_eagle_started, 0, VK_UINT, 108, 1, 109, 0, 0}, /* 260 */
    {FACT_eagle_projectile, 0, VK_UINT, 11, 1, 12, 0, 0}, /* 261 */
    {FACT_eagle_rearm_stratagem, 0, VK_UINT, 9, 1, 10, 0, 0}, /* 262 */
    {FACT_eagle_strafing_mode, 0, VK_UINT, 7, 1, 8, 0, 0}, /* 263 */
    {FACT_encounter_call_cooldown, 0, VK_UINT, 6, 4, 10, 0, 0}, /* 264 */
    {FACT_encounter_director, 0, VK_RIP_TARGET, 9, 4, 13, 0, 0}, /* 265 */
    {FACT_encounter_enemy_call_kind, 0, VK_UINT, 0, 0, 2, 0, 0}, /* 266 */
    {FACT_encounter_kind, 0, VK_UINT, 9, 1, 10, 0, 0}, /* 267 */
    {FACT_encounter_manager, 0, VK_RIP_TARGET, 7, 4, 11, 0, 0}, /* 268 */
    {FACT_encounter_owner_entity, 0, VK_UINT, 52, 1, 53, 0, 0}, /* 269 */
    {FACT_encounter_owner_stride, 0, VK_SIB_SCALE, 49, 1, 50, 0, 0}, /* 270 */
    {FACT_encounter_owners, 0, VK_UINT, 29, 4, 33, 0, 0}, /* 271 */
    {FACT_encounter_count, 0, VK_UINT, 3, 4, 8, 0, 0}, /* 272 */
    {FACT_encounter_rows, 0, VK_UINT, 104, 4, 108, 0, 0}, /* 273 */
    {FACT_encounter_stride, 0, VK_UINT, 93, 1, 94, 0, 0}, /* 274 */
    {FACT_encounter_next_point, 0, VK_UINT, 38, 1, 39, 0, 0}, /* 275 */
    {FACT_encounter_point_base, 0, VK_UINT, 53, 4, 57, 0, 0}, /* 276 */
    {FACT_encounter_point_count, 0, VK_UINT, 72, 4, 76, 0, 0}, /* 277 */
    {FACT_encounter_point_order, 0, VK_UINT, 43, 4, 47, 0, 0}, /* 278 */
    {FACT_encounter_point_order_width, 0, VK_SIB_SCALE, 42, 1, 47, 0, 0}, /* 279 */
    {FACT_encounter_point_stride, 0, VK_SHIFT_POW2, 65, 1, 66, 0, 0}, /* 280 */
    {FACT_encounter_points, 0, VK_UINT, 14, 4, 18, 0, 0}, /* 281 */
    {FACT_encounter_points_stride, 0, VK_UINT, 3, 4, 7, 0, 0}, /* 282 */
    {FACT_encounter_active, 0, VK_UINT, 56, 1, 58, 0, 0}, /* 283 */
    {FACT_encounter_next_wave, 0, VK_UINT, 84, 1, 85, 0, 0}, /* 284 */
    {FACT_encounter_waves_done, 0, VK_UINT, 3, 1, 4, 0, 0}, /* 285 */
    {FACT_bot_drop_label, 0, VK_UINT, 55, 4, 59, 0, 0}, /* 286 */
    {FACT_bug_breach_label, 0, VK_UINT, 69, 4, 73, 0, 0}, /* 287 */
    {FACT_enemy_faction, 0, VK_UINT, 35, 4, 39, 0, 0}, /* 288 */
    {FACT_enemy_faction_director, 0, VK_RIP_TARGET, 15, 4, 19, 0, 0}, /* 289 */
    {FACT_enemy_faction_set, 0, VK_UINT, 27, 4, 31, 0, 0}, /* 290 */
    {FACT_enemy_wave_label, 0, VK_UINT, 20, 4, 24, 0, 0}, /* 291 */
    {FACT_faction_bots, 0, VK_UINT, 51, 1, 52, 0, 0}, /* 292 */
    {FACT_faction_bugs, 0, VK_UINT, 41, 1, 42, 0, 0}, /* 293 */
    {FACT_faction_squids, 0, VK_UINT, 46, 1, 47, 0, 0}, /* 294 */
    {FACT_squid_ships_label, 0, VK_UINT, 62, 4, 66, 0, 0}, /* 295 */
    {FACT_entity_lookup_invalid, 0, VK_RIP_TARGET, 6, 4, 10, 0, 0}, /* 296 */
    {FACT_entity_record, 0, VK_MATCH_RVA, 0, 0, 4, 0, 0}, /* 297 */
    {FACT_entity_none_at, 0, VK_RIP_TARGET, 13, 4, 17, 0, 0}, /* 298 */
    {FACT_entity_of_unit, 0, VK_MATCH_RVA, 0, 0, 4, 0, 0}, /* 299 */
    {FACT_explosion_info_stride, 0, VK_SIB_SCALE, 14, 1, 19, 0, 0}, /* 300 */
    {FACT_explosion_info_table, 0, VK_UINT, 15, 4, 19, 0, 0}, /* 301 */
    {FACT_explosion_inner_scale_key, 0, VK_UINT, 50, 4, 54, 0, 0}, /* 302 */
    {FACT_explosion_kind_count, 0, VK_UINT, 1, 4, 5, 0, 0}, /* 303 */
    {FACT_explosion_modifier_of, 0, VK_RIP_TARGET, 41, 4, 45, 0, 0}, /* 304 */
    {FACT_explosion_modifier_table, 0, VK_RIP_TARGET, 31, 4, 35, 0, 0}, /* 305 */
    {FACT_explosion_radius_inner, 0, VK_UINT, 83, 1, 84, 0, 0}, /* 306 */
    {FACT_explosion_radius_outer, 0, VK_UINT, 98, 1, 99, 0, 0}, /* 307 */
    {FACT_explosion_scale_key, 0, VK_UINT, 24, 4, 28, 0, 0}, /* 308 */
    {FACT_explosion_modifier_of, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 309 */
    {FACT_explosion_inner_upgrade, 0, VK_UINT, 94, 4, 98, 0, 0}, /* 310 */
    {FACT_explosion_outer_upgrade, 0, VK_UINT, 8, 4, 12, 0, 0}, /* 311 */
    {FACT_explosive_data_by_key, 0, VK_RIP_TARGET, 20, 4, 24, 0, 0}, /* 312 */
    {FACT_explosive_data_of, 0, VK_RIP_TARGET, 1, 4, 5, 0, 0}, /* 313 */
    {FACT_explosive_kind_at, 0, VK_UINT, 286, 1, 287, 0, 0}, /* 314 */
    {FACT_explosive_manager, 0, VK_RIP_TARGET, 3, 4, 7, 0, 0}, /* 315 */
    {FACT_explosive_map_at, 0, VK_UINT, 43, 1, 44, 0, 0}, /* 316 */
    {FACT_explosive_arm_delay_at, 0, VK_UINT, 23, 1, 24, 0, 0}, /* 317 */
    {FACT_explosive_armed_at, 0, VK_UINT, 140, 1, 142, 0, 0}, /* 318 */
    {FACT_explosive_blast_delay_at, 0, VK_UINT, 17, 1, 18, 0, 0}, /* 319 */
    {FACT_explosive_mode_at, 0, VK_UINT, 34, 1, 35, 0, 0}, /* 320 */
    {FACT_explosive_remaining_at, 0, VK_UINT, 28, 1, 29, 0, 0}, /* 321 */
    {FACT_explosive_row_stride, 0, VK_SHIFT_POW2, 3, 1, 4, 0, 0}, /* 322 */
    {FACT_explosive_rows_at, 0, VK_UINT, 8, 1, 9, 0, 0}, /* 323 */
    {FACT_explosive_external_mode, 0, VK_TERMS, 0, 0, 0, 4, 2}, /* 324 */
    {FACT_faction_includes, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 325 */
    {FACT_faction_bots_bit, 0, VK_UINT, 35, 1, 36, 0, 0}, /* 326 */
    {5, 1, VK_UINT, 25, 8, 33, 0, 0}, /* 327 */
    {FACT_faction_bugs_bit, 0, VK_UINT, 8, 1, 9, 0, 0}, /* 328 */
    {6, 1, VK_UINT, 13, 8, 21, 0, 0}, /* 329 */
    {7, 1, VK_UINT, 40, 8, 48, 0, 0}, /* 330 */
    {FACT_fire_action_bit, 0, VK_UINT, 42, 1, 43, 0, 0}, /* 331 */
    {FACT_fire_action_word, 0, VK_UINT, 4, 1, 5, 0, 0}, /* 332 */
    {12, 1, VK_UINT, 12, 8, 20, 0, 0}, /* 333 */
    {FACT_axis_rows_1, 0, VK_UINT, 22, 1, 23, 0, 0}, /* 334 */
    {FACT_axis_rows_2, 0, VK_UINT, 214, 1, 215, 0, 0}, /* 335 */
    {FACT_option_slot_2, 0, VK_UINT, 61, 4, 65, 0, 0}, /* 336 */
    {FACT_weapon_data_r1_axis_2, 0, VK_UINT, 101, 4, 105, 0, 0}, /* 337 */
    {FACT_axis_candidate, 0, VK_RIP_TARGET, 75, 4, 79, 0, 0}, /* 338 */
    {FACT_axis_rows_3, 0, VK_UINT, 153, 1, 154, 0, 0}, /* 339 */
    {FACT_axis_value, 0, VK_RIP_TARGET, 14, 4, 18, 0, 0}, /* 340 */
    {FACT_layout_place, 0, VK_RIP_TARGET, 180, 4, 184, 0, 0}, /* 341 */
    {FACT_option_cell_fill, 0, VK_RIP_TARGET, 135, 4, 139, 0, 0}, /* 342 */
    {FACT_option_cell_size, 0, VK_UINT, 147, 4, 151, 0, 0}, /* 343 */
    {FACT_option_slot_1, 0, VK_UINT, 190, 0, 193, 0, 0}, /* 344 */
    {FACT_option_slot_3, 0, VK_UINT, 2, 4, 6, 0, 0}, /* 345 */
    {FACT_weapon_data_r1_at, 0, VK_UINT, 9, 1, 10, 0, 0}, /* 346 */
    {FACT_weapon_data_r1_axis_3, 0, VK_UINT, 40, 4, 44, 0, 0}, /* 347 */
    {FACT_game_world_at, 0, VK_UINT, 5, 4, 9, 0, 0}, /* 348 */
    {FACT_gauge_angle_key, 0, VK_UINT, 80, 4, 84, 0, 0}, /* 349 */
    {FACT_gauge_percent_key, 0, VK_UINT, 1, 4, 5, 0, 0}, /* 350 */
    {FACT_gui_context_slots, 0, VK_UINT, 2, 1, 3, 0, 0}, /* 351 */
    {FACT_gui_move, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 352 */
    {FACT_health_bar_drawn, 0, VK_UINT, 6, 4, 10, 0, 0}, /* 353 */
    {FACT_health_bar_fill, 0, VK_UINT, 10, 4, 14, 0, 0}, /* 354 */
    {FACT_dead_of, 0, VK_RIP_TARGET, 13, 4, 17, 0, 0}, /* 355 */
    {FACT_health_manager, 0, VK_RIP_TARGET, 13, 4, 17, 0, 0}, /* 356 */
    {FACT_heat_find, 0, VK_RIP_TARGET, 27, 4, 31, 0, 0}, /* 357 */
    {FACT_heat_open, 0, VK_RIP_TARGET, 5, 4, 9, 0, 0}, /* 358 */
    {FACT_weapon_heat_charge, 0, VK_UINT, 50, 1, 51, 0, 0}, /* 359 */
    {FACT_weapon_heat_charge_at, 0, VK_UINT, 3, 1, 4, 0, 0}, /* 360 */
    {FACT_weapon_heat_charge_stride, 0, VK_TERMS, 0, 0, 0, 6, 2}, /* 361 */
    {FACT_weapon_heat_firing_charge, 0, VK_UINT, 69, 4, 73, 0, 0}, /* 362 */
    {FACT_roots_entity_owner_rva, 0, VK_RIP_TARGET, 8, 4, 12, 0, 0}, /* 363 */
    {FACT_weapon_heat_charge_resets, 0, VK_UINT, 7, 4, 12, 0, 0}, /* 364 */
    {FACT_faction_manager, 0, VK_RIP_TARGET, 3, 4, 7, 0, 0}, /* 365 */
    {FACT_faction_map, 0, VK_UINT, 16, 4, 20, 0, 0}, /* 366 */
    {FACT_hostile_of, 0, VK_RIP_TARGET, 149, 4, 153, 0, 0}, /* 367 */
    {FACT_hit_record_at, 0, VK_UINT, 3, 4, 7, 0, 0}, /* 368 */
    {FACT_hit_record_material_at, 0, VK_UINT, 4, 4, 8, 0, 0}, /* 369 */
    {FACT_near_miss_material, 0, VK_UINT, 9, 4, 13, 0, 0}, /* 370 */
    {FACT_hit_record_normal_at, 0, VK_UINT, 6, 4, 10, 0, 0}, /* 371 */
    {FACT_hit_record_flags_at, 0, VK_UINT, 4, 4, 12, 0, 0}, /* 372 */
    {FACT_hit_record_unit_at, 0, VK_UINT, 16, 4, 20, 0, 0}, /* 373 */
    {FACT_speedtree_hit_flag, 0, VK_UINT, 8, 4, 12, 0, 0}, /* 374 */
    {FACT_skip_hit_material, 0, VK_UINT, 6, 4, 10, 0, 0}, /* 375 */
    {FACT_shield_blocks, 0, VK_RIP_TARGET, 32, 4, 36, 0, 0}, /* 376 */
    {FACT_shield_material, 0, VK_UINT, 8, 4, 12, 0, 0}, /* 377 */
    {FACT_water_material, 0, VK_UINT, 8, 4, 12, 0, 0}, /* 378 */
    {FACT_hostile_of, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 379 */
    {FACT_hud_ammo_none_state, 0, VK_UINT, 11, 4, 15, 0, 0}, /* 380 */
    {FACT_hud_built, 0, VK_UINT, 2, 4, 7, 0, 0}, /* 381 */
    {FACT_hud_clock, 0, VK_UINT, 4, 4, 8, 0, 0}, /* 382 */
    {FACT_hud_cyan_at, 0, VK_RIP_TARGET, 5, 4, 9, 0, 0}, /* 383 */
    {FACT_hud_local_invalid, 0, VK_RIP_TARGET, 11, 4, 15, 0, 0}, /* 384 */
    {FACT_hud_local_pause, 0, VK_UINT, 12, 1, 14, 0, 0}, /* 385 */
    {FACT_root_dirty_mask, 0, VK_UINT, 3, 1, 4, 0, 0}, /* 386 */
    {FACT_hud_scene_mission, 0, VK_UINT, 5, 1, 6, 0, 0}, /* 387 */
    {FACT_hud_scene, 0, VK_UINT, 26, 4, 30, 0, 0}, /* 388 */
    {FACT_hud_scene_manager, 0, VK_RIP_TARGET, 7, 4, 11, 0, 0}, /* 389 */
    {FACT_hud_self_throwables, 0, VK_UINT, 5, 4, 9, 0, 0}, /* 390 */
    {FACT_hud_squad_avatar, 0, VK_UINT, 2, 4, 6, 0, 0}, /* 391 */
    {FACT_hud_squad_count, 0, VK_UINT, 9, 1, 10, 0, 0}, /* 392 */
    {FACT_hud_squad_death, 0, VK_UINT, 8, 4, 13, 0, 0}, /* 393 */
    {FACT_hud_squad_first, 0, VK_UINT, 6, 4, 10, 0, 0}, /* 394 */
    {FACT_hud_squad_stride, 0, VK_UINT, 8, 4, 12, 0, 0}, /* 395 */
    {FACT_hud_dt_at, 0, VK_UINT, 4, 1, 5, 0, 0}, /* 396 */
    {FACT_hud_gate_ready, 0, VK_UINT, 11, 4, 16, 0, 0}, /* 397 */
    {FACT_hud_weapon_ammo_state, 0, VK_UINT, 9, 4, 17, 0, 0}, /* 398 */
    {FACT_book_entry_of, 0, VK_RIP_TARGET, 1, 4, 5, 0, 0}, /* 399 */
    {FACT_throwable_slot, 0, VK_UINT, 16, 1, 17, 0, 0}, /* 400 */
    {FACT_hud_weapon_count_shown, 0, VK_UINT, 8, 4, 12, 0, 0}, /* 401 */
    {FACT_avatar_last_weapon_slot, 0, VK_UINT, 17, 4, 21, 0, 0}, /* 402 */
    {FACT_seater_manager, 0, VK_RIP_TARGET, 3, 4, 7, 0, 0}, /* 403 */
    {FACT_seater_map, 0, VK_UINT, 52, 1, 53, 0, 0}, /* 404 */
    {FACT_seater_row_shift, 0, VK_SHIFT_POW2, 89, 1, 90, 0, 0}, /* 405 */
    {FACT_seater_rows_at, 0, VK_UINT, 93, 1, 94, 0, 0}, /* 406 */
    {FACT_hud_self_last_slot, 0, VK_UINT, 7, 4, 11, 0, 0}, /* 407 */
    {FACT_hud_widgets_mission_hud, 0, VK_UINT, 8, 4, 12, 0, 0}, /* 408 */
    {FACT_hud_widgets_panels_crosshair_at, 0, VK_UINT, 16, 4, 20, 0, 0}, /* 409 */
    {FACT_hud_widgets_panels_self_panel_at, 0, VK_UINT, 8, 1, 9, 0, 0}, /* 410 */
    {FACT_hud_widgets_panels_squad_panel_at, 0, VK_UINT, 23, 4, 27, 0, 0}, /* 411 */
    {FACT_hud_widgets_panels_stratagem_hud_at, 0, VK_UINT, 7, 4, 11, 0, 0}, /* 412 */
    {FACT_hud_widgets_shown, 0, VK_UINT, 10, 1, 11, 0, 0}, /* 413 */
    {FACT_hud_widgets_stamina_panel_at, 0, VK_UINT, 17, 4, 21, 0, 0}, /* 414 */
    {FACT_impact_lift_at, 0, VK_RIP_TARGET, 7, 4, 11, 0, 0}, /* 415 */
    {FACT_input_system_rva, 0, VK_RIP_TARGET, 6, 4, 10, 0, 0}, /* 416 */
    {FACT_inventory_manager, 0, VK_RIP_TARGET, 3, 4, 7, 0, 0}, /* 417 */
    {FACT_item_of_slot, 0, VK_RIP_TARGET, 4, 4, 8, 0, 0}, /* 418 */
    {FACT_lab_eagle_beacon_origin, 0, VK_UINT, 26, 1, 27, 0, 0}, /* 419 */
    {FACT_lab_eagle_beacon_runtime, 0, VK_UINT, 3, 1, 4, 0, 0}, /* 420 */
    {FACT_lab_eagle_beacon_stride, 0, VK_UINT, 7, 1, 8, 0, 0}, /* 421 */
    {FACT_lab_eagle_beacon_ready, 0, VK_UINT, 4, 0, 5, 0, 0}, /* 422 */
    {FACT_lab_eagle_owner_at, 0, VK_UINT, 8, 1, 10, 0, 0}, /* 423 */
    {FACT_lab_eagle_owner_mask, 0, VK_UINT, 9, 1, 10, 0, 0}, /* 424 */
    {FACT_lab_eagle_released, 0, VK_UINT, 75, 1, 77, 0, 0}, /* 425 */
    {FACT_lab_eagle_replica_rows, 0, VK_UINT, 65, 1, 66, 0, 0}, /* 426 */
    {FACT_lab_eagle_replica_stride, 0, VK_UINT, 3, 1, 4, 0, 0}, /* 427 */
    {FACT_label_template_set, 0, VK_RIP_TARGET, 6, 4, 10, 0, 0}, /* 428 */
    {FACT_label_text_make, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 429 */
    {FACT_label_text_last, 0, VK_UINT, 25, 4, 29, 0, 0}, /* 430 */
    {FACT_layout_add, 0, VK_MATCH_RVA, 0, 0, 4, 0, 0}, /* 431 */
    {FACT_layout_down, 0, VK_UINT, 18, 4, 22, 0, 0}, /* 432 */
    {FACT_layout_gap, 0, VK_UINT, 94, 1, 95, 0, 0}, /* 433 */
    {FACT_layout_gap_down, 0, VK_UINT, 64, 1, 65, 0, 0}, /* 434 */
    {FACT_layout_gap_right, 0, VK_UINT, 4, 1, 5, 0, 0}, /* 435 */
    {FACT_layout_align, 0, VK_UINT, 23, 1, 28, 0, 0}, /* 436 */
    {FACT_layout_centre, 0, VK_UINT, 24, 4, 28, 0, 0}, /* 437 */
    {FACT_layout_dirty, 0, VK_UINT, 36, 1, 38, 0, 0}, /* 438 */
    {FACT_layout_dirty_on, 0, VK_UINT, 37, 1, 38, 0, 0}, /* 439 */
    {FACT_layout_flags, 0, VK_UINT, 31, 1, 34, 0, 0}, /* 440 */
    {FACT_layout_flags_on, 0, VK_UINT, 32, 2, 34, 0, 0}, /* 441 */
    {FACT_layout_kind, 0, VK_UINT, 3, 1, 4, 0, 0}, /* 442 */
    {FACT_layout_last, 0, VK_UINT, 85, 1, 86, 0, 0}, /* 443 */
    {FACT_layout_size, 0, VK_UINT, 73, 1, 74, 0, 0}, /* 444 */
    {FACT_layout_widget, 0, VK_UINT, 14, 0, 14, 0, 0}, /* 445 */
    {FACT_layout_padding, 0, VK_UINT, 17, 1, 18, 0, 0}, /* 446 */
    {FACT_layout_place, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 447 */
    {FACT_layout_right, 0, VK_UINT, 18, 4, 22, 0, 0}, /* 448 */
    {FACT_line_object_add_circle, 0, VK_RIP_TARGET, 61, 4, 65, 0, 0}, /* 449 */
    {FACT_line_object_add_line, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 450 */
    {FACT_line_object_create, 0, VK_MATCH_RVA, 0, 0, 3, 0, 0}, /* 451 */
    {FACT_line_object_destroy, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 452 */
    {FACT_line_object_dispatch, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 453 */
    {FACT_line_object_reset, 0, VK_MATCH_RVA, 0, 0, 4, 0, 0}, /* 454 */
    {FACT_linked_ammo_registry_slot_stride, 0, VK_SHIFT_POW2, 65, 1, 66, 0, 0}, /* 455 */
    {FACT_linked_ammo_registry_slots, 0, VK_UINT, 105, 1, 106, 0, 0}, /* 456 */
    {FACT_linked_ammo_registry_table, 0, VK_UINT, 13, 4, 17, 0, 0}, /* 457 */
    {FACT_roots_entity_owner_rva, 0, VK_RIP_TARGET, 3, 4, 7, 0, 0}, /* 458 */
    {FACT_linked_ammo_target, 0, VK_RIP_TARGET, 1, 4, 5, 0, 0}, /* 459 */
    {FACT_loot_backref, 0, VK_UINT, 84, 1, 85, 0, 0}, /* 460 */
    {FACT_loot_capacity, 0, VK_UINT, 45, 1, 46, 0, 0}, /* 461 */
    {FACT_loot_count, 0, VK_UINT, 23, 1, 24, 0, 0}, /* 462 */
    {FACT_loot_manager, 0, VK_RIP_TARGET, 13, 4, 17, 0, 0}, /* 463 */
    {FACT_magazine_find, 0, VK_RIP_TARGET, 24, 4, 28, 0, 0}, /* 464 */
    {FACT_roots_entity_owner_rva, 0, VK_RIP_TARGET, 8, 4, 12, 0, 0}, /* 465 */
    {FACT_map_marker_frame, 0, VK_UINT, 11, 4, 15, 0, 0}, /* 466 */
    {FACT_map_marker_clip, 0, VK_UINT, 21, 4, 25, 0, 0}, /* 467 */
    {13, 1, VK_INT, 57, 8, 65, 0, 0}, /* 468 */
    {FACT_map_marker_scalar, 0, VK_RIP_TARGET, 4, 4, 8, 0, 0}, /* 469 */
    {14, 1, VK_INT, 77, 8, 85, 0, 0}, /* 470 */
    {FACT_map_marker_clip_key, 0, VK_UINT, 230, 4, 234, 0, 0}, /* 471 */
    {FACT_map_marker_scalar_key, 0, VK_UINT, 155, 4, 159, 0, 0}, /* 472 */
    {FACT_map_marker_layer, 0, VK_UINT, 6, 4, 10, 0, 0}, /* 473 */
    {FACT_map_marker_pool_slots, 0, VK_UINT, 5, 4, 9, 0, 0}, /* 474 */
    {FACT_map_missing, 0, VK_INT, 51, 4, 55, 0, 0}, /* 475 */
    {FACT_static_position_array, 0, VK_UINT, 3, 1, 4, 0, 0}, /* 476 */
    {FACT_static_position_x, 0, VK_UINT, 21, 0, 21, 0, 0}, /* 477 */
    {FACT_map_view_map_frame, 0, VK_UINT, 11, 4, 15, 0, 0}, /* 478 */
    {FACT_map_view_center_x, 0, VK_UINT, 129, 4, 133, 0, 0}, /* 479 */
    {FACT_map_view_pan_x, 0, VK_UINT, 65, 4, 69, 0, 0}, /* 480 */
    {FACT_map_view_zoom, 0, VK_UINT, 5, 4, 9, 0, 0}, /* 481 */
    {FACT_comms_elapsed, 0, VK_UINT, 5, 1, 6, 0, 0}, /* 482 */
    {FACT_comms_kind, 0, VK_UINT, 3, 0, 3, 0, 0}, /* 483 */
    {FACT_material_float_set, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 484 */
    {FACT_material_pair_set, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 485 */
    {FACT_material_scalar_set, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 486 */
    {FACT_material_texture_lookup, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 487 */
    {16, 1, VK_INT, 8, 8, 16, 0, 0}, /* 488 */
    {FACT_resource_global, 0, VK_RIP_TARGET, 34, 4, 38, 0, 0}, /* 489 */
    {FACT_resource_owner, 0, VK_UINT, 53, 4, 57, 0, 0}, /* 490 */
    {32, 1, VK_INT, 4, 8, 12, 0, 0}, /* 491 */
    {FACT_material_texture_set, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 492 */
    {FACT_material_var_set, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 493 */
    {FACT_measure_widget, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 494 */
    {FACT_avatar_melee_lock_at, 0, VK_UINT, 6, 4, 11, 0, 0}, /* 495 */
    {FACT_melee_action_bit, 0, VK_UINT, 19, 1, 20, 0, 0}, /* 496 */
    {FACT_melee_action_word, 0, VK_UINT, 4, 1, 5, 0, 0}, /* 497 */
    {FACT_melee_unlock_rva, 0, VK_RIP_TARGET, 52, 4, 56, 0, 0}, /* 498 */
    {FACT_menu_build_native_rows, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 499 */
    {FACT_menu_panel_x, 0, VK_UINT, 79, 4, 83, 0, 0}, /* 500 */
    {FACT_menu_row_step, 0, VK_RIP_TARGET, 52, 4, 56, 0, 0}, /* 501 */
    {FACT_menu_categories, 0, VK_UINT, 2, 4, 6, 0, 0}, /* 502 */
    {FACT_menu_category_button, 0, VK_UINT, 20, 4, 24, 0, 0}, /* 503 */
    {FACT_menu_category_labels, 0, VK_RIP_TARGET, 9, 4, 13, 0, 0}, /* 504 */
    {FACT_menu_category_record, 0, VK_UINT, 271, 1, 272, 0, 0}, /* 505 */
    {FACT_menu_category_stride, 0, VK_UINT, 264, 4, 268, 0, 0}, /* 506 */
    {FACT_menu_category_text, 0, VK_UINT, 56, 4, 60, 0, 0}, /* 507 */
    {FACT_menu_category_select, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 508 */
    {FACT_menu_current_category, 0, VK_UINT, 11, 4, 15, 0, 0}, /* 509 */
    {FACT_menu_previous_category, 0, VK_UINT, 17, 4, 21, 0, 0}, /* 510 */
    {FACT_menu_describe_setting, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 511 */
    {FACT_menu_description_body, 0, VK_UINT, 109, 4, 113, 0, 0}, /* 512 */
    {FACT_menu_description_body_height, 0, VK_UINT, 260, 4, 264, 0, 0}, /* 513 */
    {FACT_menu_description_body_scale, 0, VK_UINT, 275, 4, 279, 0, 0}, /* 514 */
    {FACT_menu_description_box, 0, VK_UINT, 29, 4, 33, 0, 0}, /* 515 */
    {FACT_menu_description_frame, 0, VK_UINT, 267, 4, 271, 0, 0}, /* 516 */
    {FACT_menu_description_gap, 0, VK_RIP_TARGET, 216, 4, 220, 0, 0}, /* 517 */
    {FACT_menu_description_left, 0, VK_RIP_TARGET, 198, 4, 202, 0, 0}, /* 518 */
    {FACT_menu_description_margin, 0, VK_RIP_TARGET, 309, 4, 313, 0, 0}, /* 519 */
    {FACT_menu_description_pad, 0, VK_RIP_TARGET, 301, 4, 305, 0, 0}, /* 520 */
    {FACT_menu_description_show, 0, VK_RIP_TARGET, 363, 4, 367, 0, 0}, /* 521 */
    {FACT_menu_description_title, 0, VK_UINT, 135, 4, 139, 0, 0}, /* 522 */
    {FACT_menu_description_title_height, 0, VK_UINT, 172, 4, 176, 0, 0}, /* 523 */
    {FACT_menu_description_title_scale, 0, VK_UINT, 187, 4, 191, 0, 0}, /* 524 */
    {FACT_menu_description_width, 0, VK_RIP_TARGET, 283, 4, 287, 0, 0}, /* 525 */
    {FACT_menu_descriptor_description, 0, VK_UINT, 95, 1, 97, 0, 0}, /* 526 */
    {FACT_menu_opacity_full, 0, VK_RIP_TARGET, 240, 4, 244, 0, 0}, /* 527 */
    {FACT_menu_description_show, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 528 */
    {FACT_menu_descriptor, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 529 */
    {FACT_menu_descriptor_size, 0, VK_UINT, 69, 4, 73, 0, 0}, /* 530 */
    {FACT_menu_descriptor_widget_type, 0, VK_UINT, 13, 1, 14, 0, 0}, /* 531 */
    {FACT_menu_slider_kind, 0, VK_UINT, 24, 1, 25, 0, 0}, /* 532 */
    {FACT_menu_dialog_cancel_action, 0, VK_UINT, 50, 4, 54, 0, 0}, /* 533 */
    {FACT_menu_dialog_cancelled, 0, VK_UINT, 91, 4, 95, 0, 0}, /* 534 */
    {FACT_menu_group_actions, 0, VK_UINT, 3, 1, 4, 0, 0}, /* 535 */
    {FACT_menu_dialog_decision, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 536 */
    {FACT_menu_native_tabs, 0, VK_UINT, 17, 4, 21, 0, 0}, /* 537 */
    {FACT_menu_tab_label_table, 0, VK_RIP_TARGET, 24, 4, 28, 0, 0}, /* 538 */
    {FACT_menu_tab_bar, 0, VK_UINT, 3, 4, 7, 0, 0}, /* 539 */
    {FACT_menu_tab_current, 0, VK_UINT, 26, 4, 30, 0, 0}, /* 540 */
    {FACT_menu_tab_select, 0, VK_RIP_TARGET, 19, 4, 23, 0, 0}, /* 541 */
    {FACT_menu_tab_stride, 0, VK_UINT, 33, 4, 37, 0, 0}, /* 542 */
    {FACT_menu_tab_text, 0, VK_UINT, 40, 4, 44, 0, 0}, /* 543 */
    {FACT_menu_escape_screen, 0, VK_UINT, 10, 4, 14, 0, 0}, /* 544 */
    {FACT_menu_system, 0, VK_RIP_TARGET, 3, 4, 7, 0, 0}, /* 545 */
    {FACT_menu_escape_type, 0, VK_UINT, 38, 1, 39, 0, 0}, /* 546 */
    {FACT_menu_stack, 0, VK_UINT, 24, 4, 28, 0, 0}, /* 547 */
    {FACT_menu_stack_count, 0, VK_UINT, 9, 4, 13, 0, 0}, /* 548 */
    {FACT_menu_ui_state, 0, VK_RIP_TARGET, 3, 4, 7, 0, 0}, /* 549 */
    {FACT_menu_finish_simple, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 550 */
    {FACT_menu_panel_scroll, 0, VK_UINT, 19, 4, 23, 0, 0}, /* 551 */
    {FACT_menu_scroll_extent, 0, VK_RIP_TARGET, 134, 4, 138, 0, 0}, /* 552 */
    {FACT_menu_scroll_position, 0, VK_UINT, 214, 4, 222, 0, 0}, /* 553 */
    {FACT_menu_scroll_reset, 0, VK_RIP_TARGET, 223, 4, 227, 0, 0}, /* 554 */
    {FACT_menu_scroll_row, 0, VK_RIP_TARGET, 91, 4, 95, 0, 0}, /* 555 */
    {FACT_menu_scroll_thumb, 0, VK_RIP_TARGET, 115, 4, 119, 0, 0}, /* 556 */
    {FACT_menu_scroll_view, 0, VK_RIP_TARGET, 63, 4, 67, 0, 0}, /* 557 */
    {FACT_menu_first_panel, 0, VK_UINT, 5, 4, 9, 0, 0}, /* 558 */
    {8, 1, VK_UINT, 22, 8, 30, 0, 0}, /* 559 */
    {FACT_menu_group_gap, 0, VK_RIP_TARGET, 7, 4, 11, 0, 0}, /* 560 */
    {FACT_menu_hint_set, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 561 */
    {FACT_menu_hint_set, 0, VK_RIP_TARGET, 23, 4, 27, 0, 0}, /* 562 */
    {FACT_menu_hints, 0, VK_UINT, 3, 4, 7, 0, 0}, /* 563 */
    {FACT_menu_input_state, 0, VK_RIP_TARGET, 73, 4, 77, 0, 0}, /* 564 */
    {FACT_menu_reset_hint, 0, VK_UINT, 12, 4, 16, 0, 0}, /* 565 */
    {FACT_menu_inert_setting, 0, VK_UINT, 11, 4, 15, 0, 0}, /* 566 */
    {FACT_menu_action_shift, 0, VK_UINT, 21, 1, 22, 0, 0}, /* 567 */
    {FACT_menu_action_states, 0, VK_UINT, 26, 4, 31, 0, 0}, /* 568 */
    {18, 1, VK_UINT, 2, 8, 10, 0, 0}, /* 569 */
    {FACT_menu_apply_sound, 0, VK_UINT, 51, 4, 55, 0, 0}, /* 570 */
    {FACT_menu_key_decode, 0, VK_RIP_TARGET, 11, 4, 15, 0, 0}, /* 571 */
    {FACT_menu_play_sound, 0, VK_RIP_TARGET, 56, 4, 60, 0, 0}, /* 572 */
    {FACT_menu_reset_enabled, 0, VK_UINT, 97, 4, 102, 0, 0}, /* 573 */
    {FACT_menu_reset_mode, 0, VK_UINT, 112, 4, 116, 0, 0}, /* 574 */
    {FACT_menu_unapplied, 0, VK_UINT, 136, 4, 141, 0, 0}, /* 575 */
    {FACT_menu_dialog, 0, VK_UINT, 19, 4, 23, 0, 0}, /* 576 */
    {FACT_menu_dialog_confirmed, 0, VK_UINT, 34, 1, 35, 0, 0}, /* 577 */
    {FACT_menu_dialog_decision, 0, VK_RIP_TARGET, 24, 4, 28, 0, 0}, /* 578 */
    {FACT_menu_dialog_mode, 0, VK_UINT, 43, 4, 47, 0, 0}, /* 579 */
    {FACT_menu_dialog_open, 0, VK_UINT, 6, 1, 7, 0, 0}, /* 580 */
    {FACT_menu_dialog_state, 0, VK_UINT, 2, 4, 7, 0, 0}, /* 581 */
    {FACT_menu_key_decode, 0, VK_MATCH_RVA, 0, 0, 3, 0, 0}, /* 582 */
    {FACT_menu_label_arg_count, 0, VK_UINT, 9, 4, 13, 0, 0}, /* 583 */
    {FACT_menu_label_args, 0, VK_UINT, 12, 4, 16, 0, 0}, /* 584 */
    {FACT_menu_label_args_set, 0, VK_RIP_TARGET, 17, 4, 21, 0, 0}, /* 585 */
    {FACT_menu_large_count, 0, VK_UINT, 2, 4, 10, 0, 0}, /* 586 */
    {FACT_menu_large_gap, 0, VK_UINT, 137, 4, 141, 0, 0}, /* 587 */
    {FACT_menu_large_settings, 0, VK_UINT, 177, 4, 181, 0, 0}, /* 588 */
    {FACT_menu_large_x, 0, VK_UINT, 13, 4, 17, 0, 0}, /* 589 */
    {FACT_menu_display_panel, 0, VK_UINT, 3, 4, 7, 0, 0}, /* 590 */
    {FACT_menu_graphics_panel, 0, VK_UINT, 56, 4, 60, 0, 0}, /* 591 */
    {FACT_menu_large_scrolls, 0, VK_UINT, 7, 4, 12, 0, 0}, /* 592 */
    {FACT_menu_large_selected, 0, VK_UINT, 17, 4, 21, 0, 0}, /* 593 */
    {FACT_menu_options_tab, 0, VK_UINT, 9, 4, 13, 0, 0}, /* 594 */
    {FACT_menu_options_visual, 0, VK_MATCH_RVA, 0, 0, 3, 0, 0}, /* 595 */
    {FACT_menu_options_content, 0, VK_UINT, 3, 4, 7, 0, 0}, /* 596 */
    {FACT_menu_options_visual, 0, VK_RIP_TARGET, 11, 4, 15, 0, 0}, /* 597 */
    {FACT_menu_finish_simple, 0, VK_RIP_TARGET, 353, 4, 357, 0, 0}, /* 598 */
    {FACT_menu_panel_container, 0, VK_UINT, 199, 4, 203, 0, 0}, /* 599 */
    {FACT_menu_panel_count, 0, VK_UINT, 23, 4, 27, 0, 0}, /* 600 */
    {FACT_menu_panel_gap, 0, VK_UINT, 4, 4, 8, 0, 0}, /* 601 */
    {FACT_menu_panel_rows, 0, VK_UINT, 51, 4, 55, 0, 0}, /* 602 */
    {FACT_menu_panel_settings, 0, VK_UINT, 44, 4, 48, 0, 0}, /* 603 */
    {FACT_menu_pivot_x, 0, VK_UINT, 79, 4, 83, 0, 0}, /* 604 */
    {FACT_menu_pivot_y, 0, VK_UINT, 95, 4, 99, 0, 0}, /* 605 */
    {FACT_menu_row_init, 0, VK_RIP_TARGET, 185, 4, 189, 0, 0}, /* 606 */
    {FACT_menu_row_init_flag, 0, VK_UINT, 59, 1, 60, 0, 0}, /* 607 */
    {FACT_menu_row_stride, 0, VK_UINT, 30, 4, 34, 0, 0}, /* 608 */
    {FACT_menu_play_sound, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 609 */
    {FACT_menu_release_rows, 0, VK_RIP_TARGET, 49, 4, 53, 0, 0}, /* 610 */
    {FACT_menu_last_row, 0, VK_UINT, 9, 4, 13, 0, 0}, /* 611 */
    {FACT_menu_descriptor_choice_count, 0, VK_UINT, 194, 1, 195, 0, 0}, /* 612 */
    {FACT_menu_descriptor_choices, 0, VK_UINT, 187, 1, 188, 0, 0}, /* 613 */
    {FACT_menu_descriptor_label, 0, VK_UINT, 2, 1, 3, 0, 0}, /* 614 */
    {FACT_menu_row_setting, 0, VK_UINT, 5, 4, 9, 0, 0}, /* 615 */
    {FACT_menu_title_kind, 0, VK_UINT, 46, 4, 50, 0, 0}, /* 616 */
    {FACT_menu_row_grey, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 617 */
    {FACT_menu_row_grey, 0, VK_RIP_TARGET, 15, 4, 19, 0, 0}, /* 618 */
    {FACT_menu_row_selector, 0, VK_UINT, 11, 4, 15, 0, 0}, /* 619 */
    {FACT_menu_row_title, 0, VK_UINT, 26, 4, 30, 0, 0}, /* 620 */
    {FACT_menu_scroll_extent, 0, VK_MATCH_RVA, 0, 0, 8, 0, 0}, /* 621 */
    {FACT_menu_scroll_reset, 0, VK_MATCH_RVA, 0, 0, 7, 0, 0}, /* 622 */
    {FACT_menu_scroll_thumb, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 623 */
    {FACT_menu_no_setting, 0, VK_UINT, 37, 4, 41, 0, 0}, /* 624 */
    {FACT_menu_panel_selected, 0, VK_UINT, 3, 4, 7, 0, 0}, /* 625 */
    {FACT_menu_selector_kind, 0, VK_UINT, 12, 4, 16, 0, 0}, /* 626 */
    {FACT_menu_selector_index, 0, VK_UINT, 51, 4, 55, 0, 0}, /* 627 */
    {FACT_menu_selector_set, 0, VK_MATCH_RVA, 0, 0, 7, 0, 0}, /* 628 */
    {FACT_menu_descriptor_slider_max, 0, VK_UINT, 24, 1, 25, 0, 0}, /* 629 */
    {FACT_menu_descriptor_slider_min, 0, VK_UINT, 35, 1, 36, 0, 0}, /* 630 */
    {FACT_menu_descriptor_slider_step, 0, VK_UINT, 6, 1, 7, 0, 0}, /* 631 */
    {FACT_menu_row_slider, 0, VK_UINT, 12, 4, 16, 0, 0}, /* 632 */
    {FACT_menu_slider_set, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 633 */
    {FACT_menu_slider_value, 0, VK_UINT, 91, 4, 95, 0, 0}, /* 634 */
    {FACT_menu_label_string_set, 0, VK_RIP_TARGET, 9, 4, 13, 0, 0}, /* 635 */
    {FACT_menu_tab_select, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 636 */
    {FACT_menu_tab_switch, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 637 */
    {FACT_menu_max_tabs, 0, VK_UINT, 39, 4, 43, 0, 0}, /* 638 */
    {FACT_menu_tab_count, 0, VK_UINT, 56, 4, 60, 0, 0}, /* 639 */
    {FACT_menu_tab_labels, 0, VK_UINT, 76, 4, 80, 0, 0}, /* 640 */
    {FACT_menu_tabs_set, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 641 */
    {FACT_menu_text_template, 0, VK_UINT, 2, 4, 6, 0, 0}, /* 642 */
    {FACT_menu_toggle_off, 0, VK_UINT, 1, 4, 5, 0, 0}, /* 643 */
    {FACT_menu_toggle_on, 0, VK_UINT, 155, 4, 159, 0, 0}, /* 644 */
    {FACT_menu_descriptor_value_type, 0, VK_UINT, 6, 1, 7, 0, 0}, /* 645 */
    {FACT_mesh_instance_refresh, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 646 */
    {FACT_mesh_material_count, 0, VK_UINT, 6, 1, 7, 0, 0}, /* 647 */
    {FACT_mesh_material_slots, 0, VK_UINT, 3, 1, 4, 0, 0}, /* 648 */
    {FACT_mesh_materials, 0, VK_UINT, 255, 1, 256, 0, 0}, /* 649 */
    {10, 1, VK_INT, 5, 8, 13, 0, 0}, /* 650 */
    {11, 1, VK_INT, 2, 8, 10, 0, 0}, /* 651 */
    {FACT_minigame_manager, 0, VK_RIP_TARGET, 37, 4, 41, 0, 0}, /* 652 */
    {FACT_minigame_countdown_case_at, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 653 */
    {FACT_minigame_entities_at, 0, VK_UINT, 3, 1, 4, 0, 0}, /* 654 */
    {FACT_minigame_entity_stride, 0, VK_SIB_SCALE, 7, 1, 8, 0, 0}, /* 655 */
    {FACT_minigame_settings, 0, VK_RIP_TARGET, 12, 4, 16, 0, 0}, /* 656 */
    {FACT_minigame_entry_stride, 0, VK_UINT, 14, 4, 18, 0, 0}, /* 657 */
    {FACT_minigame_countdown_left, 0, VK_UINT, 153, 1, 154, 0, 0}, /* 658 */
    {FACT_minigame_map, 0, VK_UINT, 3, 1, 4, 0, 0}, /* 659 */
    {FACT_minigame_rows_at, 0, VK_UINT, 60, 1, 61, 0, 0}, /* 660 */
    {FACT_minigame_rows_stride, 0, VK_TERMS, 0, 0, 0, 8, 2}, /* 661 */
    {FACT_minigame_kind_bias, 0, VK_INT, 2, 1, 3, 0, 0}, /* 662 */
    {FACT_minigame_kind_last, 0, VK_UINT, 5, 1, 6, 0, 0}, /* 663 */
    {FACT_minigame_kind_table, 0, VK_UINT, 25, 4, 29, 0, 0}, /* 664 */
    {FACT_minigame_step, 0, VK_UINT, 14, 1, 15, 0, 0}, /* 665 */
    {FACT_mission_hud_map_view_at, 0, VK_UINT, 9, 4, 13, 0, 0}, /* 666 */
    {FACT_network_physics_manager, 0, VK_RIP_TARGET, 11, 4, 15, 0, 0}, /* 667 */
    {FACT_network_physics_map, 0, VK_UINT, 42, 1, 43, 0, 0}, /* 668 */
    {FACT_network_physics_live_array, 0, VK_UINT, 3, 1, 4, 0, 0}, /* 669 */
    {FACT_network_physics_live_stride, 0, VK_SHIFT_POW2, 27, 1, 28, 0, 0}, /* 670 */
    {FACT_network_physics_x, 0, VK_UINT, 5, 0, 5, 0, 0}, /* 671 */
    {FACT_number_arg_set, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 672 */
    {FACT_invalid_id, 0, VK_RIP_TARGET, 2, 4, 6, 0, 0}, /* 673 */
    {FACT_open_map_find, 0, VK_RIP_TARGET, 25, 4, 29, 0, 0}, /* 674 */
    {FACT_map_capacity, 0, VK_UINT, 13, 1, 14, 0, 0}, /* 675 */
    {FACT_option_cell_create, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 676 */
    {FACT_option_cell_create, 0, VK_RIP_TARGET, 12, 4, 16, 0, 0}, /* 677 */
    {FACT_option_cell_fill_fuse, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 678 */
    {FACT_option_cell_marker, 0, VK_UINT, 7, 4, 11, 0, 0}, /* 679 */
    {FACT_option_cell_picture, 0, VK_UINT, 3, 4, 7, 0, 0}, /* 680 */
    {FACT_shadow_color_key, 0, VK_UINT, 170, 4, 174, 0, 0}, /* 681 */
    {FACT_option_cell_text, 0, VK_UINT, 3, 4, 7, 0, 0}, /* 682 */
    {FACT_owner_faction_mask, 0, VK_UINT, 11, 4, 15, 0, 0}, /* 683 */
    {FACT_deposit_open, 0, VK_RIP_TARGET, 1, 4, 5, 0, 0}, /* 684 */
    {FACT_drone_of_deposit, 0, VK_RIP_TARGET, 28, 4, 32, 0, 0}, /* 685 */
    {FACT_shield_manager, 0, VK_RIP_TARGET, 8, 4, 12, 0, 0}, /* 686 */
    {FACT_entity_of_goid, 0, VK_RIP_TARGET, 217, 4, 221, 0, 0}, /* 687 */
    {FACT_shield_broken, 0, VK_UINT, 341, 1, 343, 0, 0}, /* 688 */
    {FACT_shield_link_goids, 0, VK_UINT, 206, 1, 207, 0, 0}, /* 689 */
    {FACT_shield_link_manager, 0, VK_RIP_TARGET, 3, 4, 7, 0, 0}, /* 690 */
    {FACT_shield_link_map, 0, VK_UINT, 137, 1, 138, 0, 0}, /* 691 */
    {FACT_shield_map, 0, VK_UINT, 38, 1, 39, 0, 0}, /* 692 */
    {FACT_shield_open, 0, VK_RIP_TARGET, 372, 4, 376, 0, 0}, /* 693 */
    {FACT_shield_records, 0, VK_UINT, 366, 1, 367, 0, 0}, /* 694 */
    {FACT_shield_records_stride, 0, VK_SIB_SCALE, 370, 1, 371, 0, 0}, /* 695 */
    {FACT_shield_rows_at, 0, VK_UINT, 331, 1, 332, 0, 0}, /* 696 */
    {FACT_shield_rows_stride, 0, VK_TERMS, 0, 0, 0, 10, 2}, /* 697 */
    {FACT_panel_magazine_outline, 0, VK_UINT, 11, 4, 15, 0, 0}, /* 698 */
    {FACT_physics_actor_count, 0, VK_UINT, 3, 1, 4, 0, 0}, /* 699 */
    {FACT_physics_actor_entries, 0, VK_UINT, 16, 1, 17, 0, 0}, /* 700 */
    {FACT_physics_actor_name, 0, VK_UINT, 24, 0, 24, 0, 0}, /* 701 */
    {FACT_physics_actor_time, 0, VK_UINT, 27, 1, 28, 0, 0}, /* 702 */
    {FACT_physics_next_actor, 0, VK_UINT, 3, 1, 4, 0, 0}, /* 703 */
    {FACT_physics_motion_damping, 0, VK_UINT, 5, 1, 6, 0, 0}, /* 704 */
    {FACT_physics_motion_gravity, 0, VK_UINT, 9, 1, 10, 0, 0}, /* 705 */
    {FACT_physics_motion_library, 0, VK_RIP_TARGET, 34, 4, 38, 0, 0}, /* 706 */
    {FACT_physics_motion_rows, 0, VK_UINT, 3, 1, 4, 0, 0}, /* 707 */
    {FACT_physics_motion_stride, 0, VK_UINT, 10, 1, 11, 0, 0}, /* 708 */
    {FACT_physics_motion_speed, 0, VK_UINT, 5, 1, 6, 0, 0}, /* 709 */
    {FACT_physics_query_world, 0, VK_RIP_TARGET, 7, 4, 11, 0, 0}, /* 710 */
    {FACT_physics_resource_by_name, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 711 */
    {FACT_physics_actor_block, 0, VK_UINT, 31, 1, 32, 0, 0}, /* 712 */
    {FACT_physics_resource_by_name, 0, VK_RIP_TARGET, 3, 4, 7, 0, 0}, /* 713 */
    {FACT_physics_resource_kind, 0, VK_UINT, 0, 0, 2, 0, 0}, /* 714 */
    {FACT_physics_gravity_at, 0, VK_UINT, 3, 4, 7, 0, 0}, /* 715 */
    {FACT_physics_steps_at, 0, VK_UINT, 42, 4, 46, 0, 0}, /* 716 */
    {FACT_physics_actor_template, 0, VK_UINT, 9, 1, 10, 0, 0}, /* 717 */
    {FACT_physics_template_of, 0, VK_RIP_TARGET, 11, 4, 15, 0, 0}, /* 718 */
    {FACT_physics_template_motion, 0, VK_UINT, 7, 1, 8, 0, 0}, /* 719 */
    {FACT_physics_template_of, 0, VK_MATCH_RVA, 0, 0, 7, 0, 0}, /* 720 */
    {FACT_physics_world_index, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 721 */
    {FACT_physics_world_stride, 0, VK_UINT, 3, 4, 7, 0, 0}, /* 722 */
    {FACT_physics_worlds, 0, VK_RIP_TARGET, 10, 4, 14, 0, 0}, /* 723 */
    {FACT_picture_init, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 724 */
    {FACT_picture_last, 0, VK_UINT, 80, 4, 84, 0, 0}, /* 725 */
    {20, 1, VK_INT, 25, 8, 33, 0, 0}, /* 726 */
    {26, 1, VK_UINT, 35, 8, 43, 0, 0}, /* 727 */
    {FACT_picture_set, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 728 */
    {FACT_ping_bracket_a, 0, VK_UINT, 3, 4, 7, 0, 0}, /* 729 */
    {FACT_ping_bracket_b, 0, VK_UINT, 53, 4, 57, 0, 0}, /* 730 */
    {FACT_ping_bracket_c, 0, VK_UINT, 101, 4, 105, 0, 0}, /* 731 */
    {FACT_ping_bracket_d, 0, VK_UINT, 149, 4, 153, 0, 0}, /* 732 */
    {FACT_ping_distance_count_arg, 0, VK_UINT, 4, 4, 8, 0, 0}, /* 733 */
    {FACT_ping_distance_font, 0, VK_TERMS, 0, 0, 0, 12, 2}, /* 734 */
    {FACT_ping_distance_layer, 0, VK_UINT, 1, 4, 5, 0, 0}, /* 735 */
    {FACT_ping_distance_template, 0, VK_UINT, 48, 4, 52, 0, 0}, /* 736 */
    {FACT_ping_pool, 0, VK_UINT, 9, 4, 13, 0, 0}, /* 737 */
    {FACT_ping_pool_stride, 0, VK_UINT, 16, 4, 20, 0, 0}, /* 738 */
    {FACT_avatar_of_player, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 739 */
    {FACT_player_history_limit, 0, VK_UINT, 4, 4, 8, 0, 0}, /* 740 */
    {FACT_posed_frame_init, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 741 */
    {FACT_posed_frame_set, 0, VK_MATCH_RVA, 0, 0, 7, 0, 0}, /* 742 */
    {FACT_posed_frame_size, 0, VK_TERMS, 0, 0, 0, 14, 2}, /* 743 */
    {FACT_projectile_arming, 0, VK_UINT, 2, 4, 6, 0, 0}, /* 744 */
    {FACT_projectile_explode_angle, 0, VK_UINT, 25, 4, 29, 0, 0}, /* 745 */
    {FACT_projectile_blob_fixed_direction, 0, VK_UINT, 50, 4, 55, 0, 0}, /* 746 */
    {FACT_projectile_slot_fixed_direction, 0, VK_UINT, 2, 1, 4, 0, 0}, /* 747 */
    {FACT_projectile_blob_entity, 0, VK_UINT, 27, 1, 28, 0, 0}, /* 748 */
    {FACT_projectile_blob_programmed_entity, 0, VK_UINT, 54, 4, 58, 0, 0}, /* 749 */
    {FACT_projectile_blob_programmed_type, 0, VK_UINT, 41, 4, 45, 0, 0}, /* 750 */
    {FACT_weapon_function_programmable, 0, VK_UINT, 1, 4, 5, 0, 0}, /* 751 */
    {FACT_projectile_flight_step, 0, VK_MATCH_RVA, 0, 0, 3, 0, 0}, /* 752 */
    {FACT_projectile_live_unit, 0, VK_UINT, 3, 1, 4, 0, 0}, /* 753 */
    {FACT_projectile_filter_base, 0, VK_UINT, 34, 1, 35, 0, 0}, /* 754 */
    {FACT_projectile_filter_default, 0, VK_UINT, 18, 4, 22, 0, 0}, /* 755 */
    {FACT_projectile_filter_table, 0, VK_UINT, 13, 1, 14, 0, 0}, /* 756 */
    {FACT_projectile_info_filter, 0, VK_UINT, 27, 4, 31, 0, 0}, /* 757 */
    {FACT_projectile_path_filter_bit, 0, VK_UINT, 4, 1, 5, 0, 0}, /* 758 */
    {FACT_projectile_path_hits, 0, VK_UINT, 105, 4, 109, 0, 0}, /* 759 */
    {FACT_projectile_pool_capacity, 0, VK_UINT, 5, 4, 9, 0, 0}, /* 760 */
    {FACT_projectile_pool_cursor, 0, VK_UINT, 11, 1, 12, 0, 0}, /* 761 */
    {FACT_projectile_pool_impact, 0, VK_UINT, 6, 1, 8, 0, 0}, /* 762 */
    {FACT_projectile_pool_count, 0, VK_UINT, 2, 1, 3, 0, 0}, /* 763 */
    {FACT_projectile_pool_meta, 0, VK_UINT, 6, 4, 10, 0, 0}, /* 764 */
    {FACT_projectile_pool_meta_stride, 0, VK_UINT, 13, 4, 17, 0, 0}, /* 765 */
    {FACT_projectile_pool_origin, 0, VK_UINT, 9, 1, 10, 0, 0}, /* 766 */
    {FACT_projectile_pool_shooter, 0, VK_UINT, 9, 4, 13, 0, 0}, /* 767 */
    {FACT_projectile_pool_shooter_bit, 0, VK_UINT, 2, 1, 3, 0, 0}, /* 768 */
    {FACT_projectile_pool_source, 0, VK_UINT, 12, 4, 16, 0, 0}, /* 769 */
    {FACT_projectile_pool_source_stride, 0, VK_TERMS, 0, 0, 0, 16, 2}, /* 770 */
    {FACT_projectile_pool_active, 0, VK_UINT, 16, 1, 17, 0, 0}, /* 771 */
    {FACT_projectile_pool_motion, 0, VK_UINT, 30, 4, 34, 0, 0}, /* 772 */
    {FACT_projectile_pool_motion_stride, 0, VK_UINT, 26, 1, 27, 0, 0}, /* 773 */
    {FACT_projectile_pool_state_stride, 0, VK_SIB_SCALE, 11, 1, 17, 0, 0}, /* 774 */
    {FACT_projectile_pool_states, 0, VK_UINT, 12, 4, 17, 0, 0}, /* 775 */
    {FACT_projectile_pool_type, 0, VK_UINT, 11, 4, 15, 0, 0}, /* 776 */
    {FACT_projectile_pool_type_stride, 0, VK_SIB_SCALE, 10, 1, 15, 0, 0}, /* 777 */
    {FACT_projectile_ricochet_angle, 0, VK_UINT, 24, 4, 28, 0, 0}, /* 778 */
    {FACT_projectile_ricochet_speed, 0, VK_UINT, 40, 4, 44, 0, 0}, /* 779 */
    {FACT_projectile_ricochets, 0, VK_UINT, 2, 4, 6, 0, 0}, /* 780 */
    {FACT_projectile_explosion_expire, 0, VK_UINT, 57, 4, 61, 0, 0}, /* 781 */
    {FACT_projectile_explosion_impact, 0, VK_UINT, 44, 4, 48, 0, 0}, /* 782 */
    {FACT_projectile_pool_expire, 0, VK_UINT, 63, 4, 67, 0, 0}, /* 783 */
    {FACT_projectile_caliber, 0, VK_UINT, 17, 1, 18, 0, 0}, /* 784 */
    {FACT_projectile_caliber_scale, 0, VK_RIP_TARGET, 91, 4, 95, 0, 0}, /* 785 */
    {FACT_projectile_drag, 0, VK_UINT, 119, 1, 120, 0, 0}, /* 786 */
    {FACT_projectile_drag_air, 0, VK_RIP_TARGET, 111, 4, 115, 0, 0}, /* 787 */
    {FACT_projectile_drag_area, 0, VK_RIP_TARGET, 103, 4, 107, 0, 0}, /* 788 */
    {FACT_projectile_gravity_scale, 0, VK_UINT, 2, 1, 3, 0, 0}, /* 789 */
    {FACT_projectile_lifetime, 0, VK_UINT, 196, 1, 197, 0, 0}, /* 790 */
    {FACT_projectile_mass, 0, VK_UINT, 34, 1, 35, 0, 0}, /* 791 */
    {FACT_projectile_mass_scale, 0, VK_RIP_TARGET, 39, 4, 43, 0, 0}, /* 792 */
    {FACT_projectile_substeps, 0, VK_UINT, 59, 1, 60, 0, 0}, /* 793 */
    {FACT_projectile_inherit_mask, 0, VK_UINT, 6, 1, 7, 0, 0}, /* 794 */
    {FACT_shooter_velocity_of, 0, VK_RIP_TARGET, 143, 4, 147, 0, 0}, /* 795 */
    {FACT_projectile_blob_muzzle_speed, 0, VK_UINT, 154, 4, 158, 0, 0}, /* 796 */
    {FACT_projectile_speed, 0, VK_UINT, 4, 1, 5, 0, 0}, /* 797 */
    {FACT_projectile_weapon_map, 0, VK_UINT, 208, 1, 209, 0, 0}, /* 798 */
    {FACT_projectile_weapon_row_stride, 0, VK_UINT, 264, 4, 268, 0, 0}, /* 799 */
    {FACT_projectile_weapon_rows, 0, VK_UINT, 260, 1, 261, 0, 0}, /* 800 */
    {FACT_projectile_weapon_speed_scale, 0, VK_UINT, 273, 1, 274, 0, 0}, /* 801 */
    {FACT_weapon_function_muzzle_speed, 0, VK_UINT, 119, 4, 123, 0, 0}, /* 802 */
    {FACT_weapon_function_of, 0, VK_RIP_TARGET, 124, 4, 128, 0, 0}, /* 803 */
    {FACT_weapon_function_on, 0, VK_UINT, 130, 1, 131, 0, 0}, /* 804 */
    {FACT_projectile_info_flags, 0, VK_UINT, 9, 4, 13, 0, 0}, /* 805 */
    {FACT_projectile_system, 0, VK_RIP_TARGET, 9, 4, 13, 0, 0}, /* 806 */
    {FACT_projectile_distance_limit, 0, VK_RIP_TARGET, 27, 4, 31, 0, 0}, /* 807 */
    {FACT_projectile_speed_floor, 0, VK_RIP_TARGET, 45, 4, 49, 0, 0}, /* 808 */
    {FACT_projectile_flight_step, 0, VK_RIP_TARGET, 68, 4, 72, 0, 0}, /* 809 */
    {FACT_projectile_live_drag, 0, VK_UINT, 11, 1, 12, 0, 0}, /* 810 */
    {FACT_projectile_live_gravity, 0, VK_UINT, 54, 1, 55, 0, 0}, /* 811 */
    {FACT_projectile_live_mass, 0, VK_UINT, 32, 1, 33, 0, 0}, /* 812 */
    {FACT_projectile_live_substeps, 0, VK_UINT, 2, 1, 3, 0, 0}, /* 813 */
    {FACT_projectile_record_velocity, 0, VK_UINT, 6, 1, 7, 0, 0}, /* 814 */
    {FACT_projectile_weapon_default_of, 0, VK_RIP_TARGET, 13, 4, 17, 0, 0}, /* 815 */
    {FACT_projectile_weapon_manager, 0, VK_RIP_TARGET, 15, 4, 19, 0, 0}, /* 816 */
    {FACT_projectile_registry_table, 0, VK_UINT, 3, 4, 7, 0, 0}, /* 817 */
    {FACT_projectile_info_stride, 0, VK_SIB_SCALE, 42, 1, 43, 0, 0}, /* 818 */
    {FACT_projectile_info_table, 0, VK_RIP_TARGET, 29, 4, 33, 0, 0}, /* 819 */
    {FACT_projectile_type, 0, VK_UINT, 7, 0, 7, 0, 0}, /* 820 */
    {FACT_projectile_weapon_open, 0, VK_RIP_TARGET, 1, 4, 5, 0, 0}, /* 821 */
    {FACT_raycast_hit_stride, 0, VK_UINT, 7, 1, 8, 0, 0}, /* 822 */
    {FACT_reinforce_call_alt, 0, VK_RIP_TARGET, 1, 4, 5, 0, 0}, /* 823 */
    {FACT_reinforce_call, 0, VK_RIP_TARGET, 20, 4, 24, 0, 0}, /* 824 */
    {FACT_reinforce_request, 0, VK_RIP_TARGET, 5, 4, 9, 0, 0}, /* 825 */
    {FACT_reinforce_stratagem, 0, VK_UINT, 10, 1, 11, 0, 0}, /* 826 */
    {FACT_reload_find, 0, VK_RIP_TARGET, 36, 4, 40, 0, 0}, /* 827 */
    {FACT_reload_open, 0, VK_RIP_TARGET, 7, 4, 11, 0, 0}, /* 828 */
    {FACT_weapon_reload_instance_reload_from_pack, 0, VK_UINT, 13, 1, 15, 0, 0}, /* 829 */
    {FACT_roots_entity_owner_rva, 0, VK_RIP_TARGET, 8, 4, 12, 0, 0}, /* 830 */
    {FACT_reload_script_length, 0, VK_RIP_TARGET, 5, 4, 9, 0, 0}, /* 831 */
    {FACT_weapon_reload_reload_stage, 0, VK_UINT, 20, 0, 20, 0, 0}, /* 832 */
    {FACT_weapon_reload_rows_at, 0, VK_UINT, 14, 1, 15, 0, 0}, /* 833 */
    {FACT_weapon_reload_rows_stride, 0, VK_SIB_SCALE, 19, 1, 20, 0, 0}, /* 834 */
    {FACT_resource_open, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 835 */
    {FACT_reward_count, 0, VK_UINT, 13, 1, 14, 0, 0}, /* 836 */
    {FACT_reward_list, 0, VK_UINT, 52, 4, 56, 0, 0}, /* 837 */
    {FACT_reward_manager, 0, VK_RIP_TARGET, 3, 4, 7, 0, 0}, /* 838 */
    {FACT_reward_peak, 0, VK_UINT, 129, 1, 130, 0, 0}, /* 839 */
    {FACT_reward_slots, 0, VK_UINT, 20, 1, 21, 0, 0}, /* 840 */
    {FACT_reward_kind_name_stride, 0, VK_SIB_SCALE, 53, 1, 54, 0, 0}, /* 841 */
    {FACT_reward_kind_names, 0, VK_RIP_TARGET, 41, 4, 45, 0, 0}, /* 842 */
    {FACT_reward_record_find, 0, VK_RIP_TARGET, 1, 4, 5, 0, 0}, /* 843 */
    {FACT_reward_record_kind, 0, VK_UINT, 7, 1, 8, 0, 0}, /* 844 */
    {FACT_medal_colour, 0, VK_RIP_TARGET, 219, 4, 223, 0, 0}, /* 845 */
    {17, 1, VK_INT, 225, 8, 233, 0, 0}, /* 846 */
    {FACT_sample_grade_colours, 0, VK_RIP_TARGET, 3, 4, 7, 0, 0}, /* 847 */
    {FACT_super_credit_colour, 0, VK_RIP_TARGET, 177, 4, 181, 0, 0}, /* 848 */
    {31, 1, VK_INT, 183, 8, 191, 0, 0}, /* 849 */
    {FACT_reward_record_find, 0, VK_MATCH_RVA, 0, 0, 3, 0, 0}, /* 850 */
    {FACT_root_build, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 851 */
    {FACT_root_last, 0, VK_UINT, 15, 4, 19, 0, 0}, /* 852 */
    {FACT_root_push, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 853 */
    {FACT_root_tick, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 854 */
    {FACT_roots_avatar_manager_controller_base, 0, VK_UINT, 3, 4, 7, 0, 0}, /* 855 */
    {FACT_roots_avatar_manager_controller_stride, 0, VK_UINT, 10, 4, 14, 0, 0}, /* 856 */
    {FACT_roots_avatar_manager_map, 0, VK_UINT, 8, 4, 12, 0, 0}, /* 857 */
    {FACT_roots_avatar_manager_rva, 0, VK_RIP_TARGET, 13, 4, 17, 0, 0}, /* 858 */
    {FACT_roots_entity_owner_entity_layout_id_at, 0, VK_UINT, 8, 1, 9, 0, 0}, /* 859 */
    {FACT_roots_entity_owner_rva, 0, VK_RIP_TARGET, 14, 4, 18, 0, 0}, /* 860 */
    {FACT_roots_hud_manager_rva, 0, VK_RIP_TARGET, 13, 4, 17, 0, 0}, /* 861 */
    {FACT_roots_player_manager_rva, 0, VK_RIP_TARGET, 8, 4, 12, 0, 0}, /* 862 */
    {FACT_roster_id, 0, VK_UINT, 22, 1, 23, 0, 0}, /* 863 */
    {FACT_roster_local_count, 0, VK_UINT, 7, 4, 12, 0, 0}, /* 864 */
    {FACT_roster_pointers, 0, VK_UINT, 19, 4, 23, 0, 0}, /* 865 */
    {FACT_roster_rows_stride, 0, VK_SHIFT_POW2, 5, 1, 6, 0, 0}, /* 866 */
    {FACT_roster_rows_at, 0, VK_UINT, 4, 4, 8, 0, 0}, /* 867 */
    {FACT_roster_rows_global, 0, VK_RIP_TARGET, 9, 4, 13, 0, 0}, /* 868 */
    {FACT_roster_rows_map, 0, VK_UINT, 41, 4, 45, 0, 0}, /* 869 */
    {FACT_rounds_open, 0, VK_RIP_TARGET, 88, 4, 92, 0, 0}, /* 870 */
    {FACT_weapon_rounds_instance_capacity_0, 0, VK_UINT, 129, 1, 130, 0, 0}, /* 871 */
    {FACT_weapon_rounds_instance_capacity_1, 0, VK_UINT, 121, 1, 122, 0, 0}, /* 872 */
    {FACT_weapon_rounds_instance_chambered, 0, VK_UINT, 157, 1, 159, 0, 0}, /* 873 */
    {FACT_weapon_rounds_instance_kind_0, 0, VK_UINT, 204, 1, 205, 0, 0}, /* 874 */
    {FACT_weapon_rounds_instance_kind_1, 0, VK_UINT, 181, 1, 182, 0, 0}, /* 875 */
    {FACT_rounds_find, 0, VK_RIP_TARGET, 7, 4, 11, 0, 0}, /* 876 */
    {FACT_roots_entity_owner_rva, 0, VK_RIP_TARGET, 8, 4, 12, 0, 0}, /* 877 */
    {FACT_weapon_rounds_reserve, 0, VK_UINT, 3, 0, 3, 0, 0}, /* 878 */
    {FACT_sample_book_find, 0, VK_MATCH_RVA, 0, 0, 3, 0, 0}, /* 879 */
    {FACT_sample_book_find, 0, VK_RIP_TARGET, 1, 4, 5, 0, 0}, /* 880 */
    {FACT_sample_book_type, 0, VK_UINT, 23, 1, 24, 0, 0}, /* 881 */
    {FACT_sample_grade_pictures, 0, VK_UINT, 63, 4, 67, 0, 0}, /* 882 */
    {FACT_sample_grade_stride, 0, VK_SHIFT_POW2, 58, 1, 59, 0, 0}, /* 883 */
    {FACT_sample_type_grade, 0, VK_UINT, 45, 4, 49, 0, 0}, /* 884 */
    {FACT_sample_type_grade_stride, 0, VK_TERMS, 0, 0, 0, 18, 2}, /* 885 */
    {FACT_screen_edge_margin_at, 0, VK_RIP_TARGET, 5, 4, 9, 0, 0}, /* 886 */
    {FACT_screen_resolution, 0, VK_MATCH_RVA, 0, 0, 4, 0, 0}, /* 887 */
    {FACT_seat_role_driver, 0, VK_UINT, 11, 1, 12, 0, 0}, /* 888 */
    {FACT_seat_role_at, 0, VK_UINT, 8, 1, 9, 0, 0}, /* 889 */
    {FACT_self_health_widget, 0, VK_UINT, 3, 4, 7, 0, 0}, /* 890 */
    {FACT_self_layout_request_on, 0, VK_UINT, 11, 1, 12, 0, 0}, /* 891 */
    {FACT_self_weapon_layout_request, 0, VK_UINT, 12, 4, 17, 0, 0}, /* 892 */
    {FACT_aim_action_bit, 0, VK_UINT, 6, 4, 10, 0, 0}, /* 893 */
    {FACT_first_person_action_bit, 0, VK_UINT, 22, 4, 26, 0, 0}, /* 894 */
    {FACT_ammo_gauge, 0, VK_UINT, 9, 4, 13, 0, 0}, /* 895 */
    {FACT_self_panel_bright, 0, VK_UINT, 9, 4, 14, 0, 0}, /* 896 */
    {FACT_charge_full_at, 0, VK_UINT, 4, 1, 5, 0, 0}, /* 897 */
    {FACT_charge_limit, 0, VK_UINT, 9, 1, 10, 0, 0}, /* 898 */
    {19, 1, VK_UINT, 74, 8, 82, 0, 0}, /* 899 */
    {FACT_self_panel_gauge_shown, 0, VK_UINT, 5, 4, 9, 0, 0}, /* 900 */
    {FACT_self_panel_health_bar, 0, VK_UINT, 3, 4, 7, 0, 0}, /* 901 */
    {FACT_self_panel_health_danger, 0, VK_UINT, 21, 4, 25, 0, 0}, /* 902 */
    {FACT_self_health_widget, 0, VK_UINT, 16, 4, 20, 0, 0}, /* 903 */
    {FACT_self_panel_magazine_low, 0, VK_UINT, 6, 4, 10, 0, 0}, /* 904 */
    {FACT_self_panel_normal_colour_at, 0, VK_RIP_TARGET, 9, 4, 13, 0, 0}, /* 905 */
    {FACT_self_panel_pack_cell, 0, VK_UINT, 6, 4, 10, 0, 0}, /* 906 */
    {FACT_self_panel_pack_low, 0, VK_UINT, 3, 4, 8, 0, 0}, /* 907 */
    {FACT_self_panel_weapon_picture, 0, VK_UINT, 5, 4, 9, 0, 0}, /* 908 */
    {FACT_self_panel_reserve_low, 0, VK_UINT, 8, 4, 13, 0, 0}, /* 909 */
    {FACT_hud_weapon_reserve_shown, 0, VK_UINT, 6, 4, 10, 0, 0}, /* 910 */
    {FACT_hud_text_font, 0, VK_UINT, 35, 4, 39, 0, 0}, /* 911 */
    {FACT_hud_text_layer, 0, VK_UINT, 163, 4, 167, 0, 0}, /* 912 */
    {FACT_hud_text_variant, 0, VK_UINT, 16, 4, 20, 0, 0}, /* 913 */
    {FACT_text_font_set, 0, VK_RIP_TARGET, 43, 4, 47, 0, 0}, /* 914 */
    {FACT_widget_anchor_set, 0, VK_RIP_TARGET, 69, 4, 73, 0, 0}, /* 915 */
    {FACT_widget_attach, 0, VK_RIP_TARGET, 192, 4, 196, 0, 0}, /* 916 */
    {FACT_widget_color_set, 0, VK_RIP_TARGET, 158, 4, 162, 0, 0}, /* 917 */
    {FACT_widget_layer_set, 0, VK_RIP_TARGET, 171, 4, 175, 0, 0}, /* 918 */
    {FACT_widget_opacity_set, 0, VK_RIP_TARGET, 113, 4, 117, 0, 0}, /* 919 */
    {FACT_widget_pivot_set, 0, VK_RIP_TARGET, 95, 4, 99, 0, 0}, /* 920 */
    {FACT_widget_shown_set, 0, VK_RIP_TARGET, 181, 4, 185, 0, 0}, /* 921 */
    {FACT_spare_widget, 0, VK_UINT, 12, 4, 16, 0, 0}, /* 922 */
    {FACT_self_panel_stims, 0, VK_UINT, 3, 4, 7, 0, 0}, /* 923 */
    {FACT_self_panel_throwable_icon, 0, VK_UINT, 8, 4, 12, 0, 0}, /* 924 */
    {FACT_self_throwable_text, 0, VK_UINT, 10, 4, 14, 0, 0}, /* 925 */
    {FACT_string_text_make, 0, VK_RIP_TARGET, 19, 4, 23, 0, 0}, /* 926 */
    {FACT_text_string_set, 0, VK_RIP_TARGET, 34, 4, 38, 0, 0}, /* 927 */
    {FACT_hud_map_open_at, 0, VK_UINT, 4, 4, 8, 0, 0}, /* 928 */
    {FACT_hud_weapon_wheel_closed, 0, VK_UINT, 99, 4, 104, 0, 0}, /* 929 */
    {FACT_container_kind, 0, VK_UINT, 8, 4, 12, 0, 0}, /* 930 */
    {FACT_self_weapon_widget, 0, VK_UINT, 3, 4, 7, 0, 0}, /* 931 */
    {FACT_widget_init, 0, VK_RIP_TARGET, 16, 4, 20, 0, 0}, /* 932 */
    {FACT_widget_position_set, 0, VK_RIP_TARGET, 48, 4, 52, 0, 0}, /* 933 */
    {FACT_widget_size_set, 0, VK_RIP_TARGET, 74, 4, 78, 0, 0}, /* 934 */
    {FACT_self_reserve_text, 0, VK_UINT, 3, 4, 7, 0, 0}, /* 935 */
    {FACT_self_stim_icon_height, 0, VK_F32, 43, 4, 47, 0, 0}, /* 936 */
    {FACT_self_stim_icon_width, 0, VK_F32, 33, 4, 37, 0, 0}, /* 937 */
    {25, 1, VK_UINT, 11, 8, 19, 0, 0}, /* 938 */
    {FACT_self_stims_text, 0, VK_UINT, 7, 4, 11, 0, 0}, /* 939 */
    {FACT_self_panel_throwable_picture, 0, VK_UINT, 13, 4, 17, 0, 0}, /* 940 */
    {FACT_self_weapon_block, 0, VK_UINT, 3, 4, 7, 0, 0}, /* 941 */
    {FACT_shield_blocks, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 942 */
    {FACT_shield_wait_total, 0, VK_UINT, 8, 1, 9, 0, 0}, /* 943 */
    {FACT_shield_link_goid_at, 0, VK_UINT, 9, 1, 10, 0, 0}, /* 944 */
    {FACT_shield_link_goid_stride, 0, VK_SIB_SCALE, 8, 1, 10, 0, 0}, /* 945 */
    {FACT_shield_wait_left, 0, VK_UINT, 1246, 1, 1247, 0, 0}, /* 946 */
    {FACT_shield_wait_stride, 0, VK_UINT, 22, 4, 26, 0, 0}, /* 947 */
    {FACT_shield_waits_at, 0, VK_UINT, 3, 1, 4, 0, 0}, /* 948 */
    {FACT_shooter_velocity_of, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 949 */
    {FACT_weapon_magazine_chamber_round, 0, VK_UINT, 6, 1, 8, 0, 0}, /* 950 */
    {FACT_weapon_rounds_chamber_round, 0, VK_UINT, 13, 1, 15, 0, 0}, /* 951 */
    {FACT_weapon_rounds_r1_stride, 0, VK_TERMS, 0, 0, 0, 20, 2}, /* 952 */
    {FACT_shoulder_node_name, 0, VK_UINT, 18, 4, 22, 0, 0}, /* 953 */
    {FACT_sos_stratagem, 0, VK_UINT, 4, 4, 8, 0, 0}, /* 954 */
    {FACT_spawn_throw_reach_at, 0, VK_RIP_TARGET, 10, 4, 14, 0, 0}, /* 955 */
    {FACT_speedtree_pass_count, 0, VK_UINT, 27, 1, 28, 0, 0}, /* 956 */
    {FACT_speedtree_pass_high, 0, VK_UINT, 58, 1, 59, 0, 0}, /* 957 */
    {FACT_speedtree_pass_keep, 0, VK_UINT, 46, 1, 47, 0, 0}, /* 958 */
    {FACT_speedtree_pass_low, 0, VK_UINT, 52, 1, 53, 0, 0}, /* 959 */
    {FACT_speedtree_pass_stride, 0, VK_UINT, 24, 1, 25, 0, 0}, /* 960 */
    {FACT_speedtree_pass_table, 0, VK_RIP_TARGET, 3, 4, 7, 0, 0}, /* 961 */
    {FACT_speedtree_pass_value, 0, VK_UINT, 42, 1, 43, 0, 0}, /* 962 */
    {FACT_speedtree_type, 0, VK_MATCH_RVA, 0, 0, 7, 0, 0}, /* 963 */
    {FACT_speedtree_valid, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 964 */
    {FACT_spottable_find, 0, VK_RIP_TARGET, 4, 4, 8, 0, 0}, /* 965 */
    {FACT_roots_entity_owner_rva, 0, VK_RIP_TARGET, 8, 4, 12, 0, 0}, /* 966 */
    {FACT_squad_bracket_vector_at, 0, VK_RIP_TARGET, 22, 4, 26, 0, 0}, /* 967 */
    {FACT_squad_cell_blur_layer, 0, VK_UINT, 1, 4, 5, 0, 0}, /* 968 */
    {FACT_squad_cell_share, 0, VK_UINT, 8, 4, 12, 0, 0}, /* 969 */
    {FACT_squad_cell_unset, 0, VK_UINT, 9, 4, 13, 0, 0}, /* 970 */
    {FACT_avatar_head_node, 0, VK_UINT, 33, 4, 37, 0, 0}, /* 971 */
    {23, 1, VK_INT, 23, 8, 31, 0, 0}, /* 972 */
    {24, 1, VK_INT, 2, 8, 10, 0, 0}, /* 973 */
    {FACT_avatar_head_node, 0, VK_UINT, 13, 4, 17, 0, 0}, /* 974 */
    {FACT_picture_bend_data, 0, VK_RIP_TARGET, 5, 4, 9, 0, 0}, /* 975 */
    {FACT_picture_bend_key, 0, VK_UINT, 10, 4, 14, 0, 0}, /* 976 */
    {FACT_picture_face_data, 0, VK_RIP_TARGET, 22, 4, 26, 0, 0}, /* 977 */
    {FACT_picture_face_key, 0, VK_UINT, 27, 4, 31, 0, 0}, /* 978 */
    {FACT_squad_picture_layer, 0, VK_UINT, 24, 4, 28, 0, 0}, /* 979 */
    {FACT_dead_label, 0, VK_UINT, 7, 4, 11, 0, 0}, /* 980 */
    {FACT_hud_squad_player, 0, VK_UINT, 12, 4, 16, 0, 0}, /* 981 */
    {22, 1, VK_INT, 7, 8, 15, 0, 0}, /* 982 */
    {FACT_squad_slot_base, 0, VK_UINT, 14, 4, 18, 0, 0}, /* 983 */
    {FACT_squad_slot_stride, 0, VK_UINT, 21, 4, 25, 0, 0}, /* 984 */
    {FACT_squad_weapon_object, 0, VK_UINT, 15, 4, 19, 0, 0}, /* 985 */
    {FACT_squad_stim_cell, 0, VK_UINT, 5, 4, 9, 0, 0}, /* 986 */
    {FACT_stamina_panel_share, 0, VK_UINT, 4, 4, 8, 0, 0}, /* 987 */
    {FACT_static_position_stride, 0, VK_TERMS, 0, 0, 0, 22, 2}, /* 988 */
    {FACT_static_position_manager, 0, VK_RIP_TARGET, 14, 4, 18, 0, 0}, /* 989 */
    {FACT_static_position_map, 0, VK_UINT, 42, 1, 43, 0, 0}, /* 990 */
    {FACT_mask_c0, 0, VK_UINT, 1, 4, 5, 0, 0}, /* 991 */
    {FACT_mask_c1, 0, VK_UINT, 31, 4, 35, 0, 0}, /* 992 */
    {FACT_mask_c2, 0, VK_UINT, 65, 4, 69, 0, 0}, /* 993 */
    {FACT_mask_white, 0, VK_RIP_TARGET, 26, 4, 30, 0, 0}, /* 994 */
    {21, 1, VK_UINT, 78, 8, 86, 0, 0}, /* 995 */
    {15, 1, VK_INT, 29, 8, 37, 0, 0}, /* 996 */
    {FACT_stratagem_card_mask_0, 0, VK_UINT, 15, 4, 19, 0, 0}, /* 997 */
    {FACT_stratagem_action_index, 0, VK_MATCH_RVA, 0, 0, 3, 0, 0}, /* 998 */
    {FACT_stratagem_arrow_press, 0, VK_RIP_TARGET, 4, 4, 8, 0, 0}, /* 999 */
    {FACT_stratagem_arrow_press, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 1000 */
    {FACT_stratagem_action_index, 0, VK_RIP_TARGET, 21, 4, 25, 0, 0}, /* 1001 */
    {FACT_stratagem_press_base, 0, VK_UINT, 66, 4, 70, 0, 0}, /* 1002 */
    {27, 1, VK_UINT, 9, 8, 17, 0, 0}, /* 1003 */
    {28, 1, VK_UINT, 44, 8, 52, 0, 0}, /* 1004 */
    {29, 1, VK_UINT, 54, 8, 62, 0, 0}, /* 1005 */
    {30, 1, VK_UINT, 30, 8, 38, 0, 0}, /* 1006 */
    {FACT_stratagem_press_stride, 0, VK_UINT, 3, 4, 7, 0, 0}, /* 1007 */
    {FACT_stratagem_arrow_shadow_color_at, 0, VK_RIP_TARGET, 16, 4, 20, 0, 0}, /* 1008 */
    {FACT_stratagem_input_arrows, 0, VK_UINT, 13, 1, 14, 0, 0}, /* 1009 */
    {FACT_stratagem_input_capacity, 0, VK_UINT, 2, 1, 3, 0, 0}, /* 1010 */
    {FACT_avatar_absent, 0, VK_RIP_TARGET, 9, 4, 13, 0, 0}, /* 1011 */
    {FACT_stratagem_input_avatar, 0, VK_UINT, 6, 1, 7, 0, 0}, /* 1012 */
    {FACT_stratagem_ball_slot, 0, VK_UINT, 11, 1, 12, 0, 0}, /* 1013 */
    {FACT_stratagem_card_badge_back, 0, VK_UINT, 3, 4, 7, 0, 0}, /* 1014 */
    {FACT_stratagem_card_badge_fill, 0, VK_UINT, 108, 4, 112, 0, 0}, /* 1015 */
    {FACT_stratagem_card_count_text, 0, VK_UINT, 11, 4, 15, 0, 0}, /* 1016 */
    {FACT_stratagem_card_dim_at, 0, VK_RIP_TARGET, 12, 4, 16, 0, 0}, /* 1017 */
    {FACT_stratagem_card_fill_0, 0, VK_UINT, 11, 4, 15, 0, 0}, /* 1018 */
    {FACT_stratagem_card_fill_name, 0, VK_UINT, 27, 4, 31, 0, 0}, /* 1019 */
    {FACT_stratagem_card_mask_1, 0, VK_UINT, 31, 4, 35, 0, 0}, /* 1020 */
    {FACT_stratagem_card_mask_2, 0, VK_UINT, 42, 4, 46, 0, 0}, /* 1021 */
    {FACT_stratagem_card_mask_3, 0, VK_UINT, 46, 4, 50, 0, 0}, /* 1022 */
    {FACT_stratagem_card_noise, 0, VK_UINT, 8, 4, 12, 0, 0}, /* 1023 */
    {FACT_stratagem_card_restore_at, 0, VK_RIP_TARGET, 19, 4, 23, 0, 0}, /* 1024 */
    {FACT_stratagem_card_text_style, 0, VK_UINT, 28, 0, 31, 0, 0}, /* 1025 */
    {FACT_stratagem_card_uses_font, 0, VK_UINT, 48, 1, 49, 0, 0}, /* 1026 */
    {FACT_stratagem_card_uses_text, 0, VK_UINT, 3, 4, 7, 0, 0}, /* 1027 */
    {FACT_stratagem_code_of, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 1028 */
    {FACT_stratagem_code_context, 0, VK_RIP_TARGET, 3, 4, 7, 0, 0}, /* 1029 */
    {FACT_stratagem_code_of, 0, VK_RIP_TARGET, 50, 4, 54, 0, 0}, /* 1030 */
    {FACT_stratagem_delivery_array, 0, VK_UINT, 17, 4, 21, 0, 0}, /* 1031 */
    {FACT_stratagem_delivery_count, 0, VK_UINT, 4, 4, 8, 0, 0}, /* 1032 */
    {FACT_stratagem_info_stride, 0, VK_SIB_SCALE, 10, 1, 11, 0, 0}, /* 1033 */
    {FACT_stratagem_info_table, 0, VK_RIP_TARGET, 3, 4, 7, 0, 0}, /* 1034 */
    {FACT_stratagem_input_number, 0, VK_UINT, 6, 1, 7, 0, 0}, /* 1035 */
    {FACT_stratagem_input_row, 0, VK_UINT, 10, 1, 11, 0, 0}, /* 1036 */
    {FACT_stratagem_input, 0, VK_UINT, 10, 4, 14, 0, 0}, /* 1037 */
    {FACT_stratagem_invalid_avatar, 0, VK_RIP_TARGET, 14, 4, 18, 0, 0}, /* 1038 */
    {FACT_stratagem_kind_end, 0, VK_UINT, 12, 4, 16, 0, 0}, /* 1039 */
    {FACT_stratagem_list_input, 0, VK_MATCH_RVA, 0, 0, 3, 0, 0}, /* 1040 */
    {FACT_stratagem_list_input, 0, VK_RIP_TARGET, 5, 4, 9, 0, 0}, /* 1041 */
    {FACT_stratagem_list_opacity_at, 0, VK_RIP_TARGET, 9, 4, 13, 0, 0}, /* 1042 */
    {FACT_stratagem_list_first_row, 0, VK_UINT, 3, 4, 7, 0, 0}, /* 1043 */
    {FACT_stratagem_list_row_size, 0, VK_UINT, 67, 4, 71, 0, 0}, /* 1044 */
    {FACT_stratagem_list_rows, 0, VK_UINT, 9, 4, 13, 0, 0}, /* 1045 */
    {FACT_stratagem_list_slots, 0, VK_UINT, 17, 4, 21, 0, 0}, /* 1046 */
    {FACT_stratagem_list_tick, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 1047 */
    {FACT_stratagem_list, 0, VK_UINT, 3, 4, 7, 0, 0}, /* 1048 */
    {FACT_stratagem_list_tick, 0, VK_RIP_TARGET, 15, 4, 19, 0, 0}, /* 1049 */
    {FACT_stratagem_open_full_at, 0, VK_RIP_TARGET, 12, 4, 16, 0, 0}, /* 1050 */
    {FACT_stratagem_panel_bracket, 0, VK_UINT, 11, 4, 15, 0, 0}, /* 1051 */
    {FACT_stratagem_panel_create, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 1052 */
    {FACT_stratagem_panel_create, 0, VK_RIP_TARGET, 10, 4, 14, 0, 0}, /* 1053 */
    {FACT_stratagem_panel_group, 0, VK_UINT, 16, 4, 20, 0, 0}, /* 1054 */
    {FACT_stratagem_panel_input, 0, VK_UINT, 19, 4, 23, 0, 0}, /* 1055 */
    {FACT_stratagem_panel_root, 0, VK_UINT, 15, 4, 19, 0, 0}, /* 1056 */
    {FACT_stratagem_press_shift, 0, VK_SHIFT_POW2, 3, 1, 4, 0, 0}, /* 1057 */
    {FACT_game_random, 0, VK_RIP_TARGET, 9, 4, 13, 0, 0}, /* 1058 */
    {FACT_stratagem_record, 0, VK_RIP_TARGET, 8, 4, 12, 0, 0}, /* 1059 */
    {FACT_stratagem_record_name, 0, VK_UINT, 12, 1, 13, 0, 0}, /* 1060 */
    {FACT_stratagem_record_rows, 0, VK_UINT, 5, 4, 9, 0, 0}, /* 1061 */
    {FACT_stratagem_record_stride, 0, VK_SIB_SCALE, 10, 1, 11, 0, 0}, /* 1062 */
    {FACT_stratagem_records, 0, VK_RIP_TARGET, 3, 4, 7, 0, 0}, /* 1063 */
    {FACT_stratagem_row_arrow, 0, VK_UINT, 11, 4, 15, 0, 0}, /* 1064 */
    {FACT_stratagem_row_arrow_size, 0, VK_UINT, 7, 4, 11, 0, 0}, /* 1065 */
    {FACT_stratagem_row_arrows, 0, VK_UINT, 14, 1, 15, 0, 0}, /* 1066 */
    {FACT_stratagem_row_blur, 0, VK_UINT, 32, 4, 36, 0, 0}, /* 1067 */
    {FACT_stratagem_row_cap, 0, VK_UINT, 2, 1, 3, 0, 0}, /* 1068 */
    {FACT_stratagem_row_card, 0, VK_UINT, 12, 4, 16, 0, 0}, /* 1069 */
    {FACT_stratagem_row_mission, 0, VK_UINT, 4, 4, 8, 0, 0}, /* 1070 */
    {FACT_stratagem_row_number, 0, VK_UINT, 19, 4, 23, 0, 0}, /* 1071 */
    {FACT_stratagem_row_raised, 0, VK_UINT, 5, 4, 9, 0, 0}, /* 1072 */
    {FACT_stratagem_row_record, 0, VK_UINT, 17, 4, 21, 0, 0}, /* 1073 */
    {FACT_stratagem_row_name, 0, VK_UINT, 3, 4, 7, 0, 0}, /* 1074 */
    {FACT_stratagem_row_name_font, 0, VK_UINT, 36, 4, 40, 0, 0}, /* 1075 */
    {FACT_stratagem_row_state, 0, VK_UINT, 374, 4, 378, 0, 0}, /* 1076 */
    {FACT_stratagem_row_state_font, 0, VK_UINT, 420, 4, 424, 0, 0}, /* 1077 */
    {FACT_stratagem_row_text_style, 0, VK_UINT, 17, 4, 21, 0, 0}, /* 1078 */
    {FACT_component_card_unavailable, 0, VK_UINT, 9, 4, 13, 0, 0}, /* 1079 */
    {FACT_stratagem_row_visible, 0, VK_UINT, 10, 4, 14, 0, 0}, /* 1080 */
    {FACT_stratagem_row_stride, 0, VK_UINT, 3, 1, 4, 0, 0}, /* 1081 */
    {FACT_component_card_zone0, 0, VK_UINT, 10, 4, 14, 0, 0}, /* 1082 */
    {FACT_component_card_zone1, 0, VK_UINT, 23, 4, 27, 0, 0}, /* 1083 */
    {FACT_component_card_calling, 0, VK_UINT, 26, 1, 27, 0, 0}, /* 1084 */
    {FACT_stratagem_uses_widget, 0, VK_UINT, 3, 4, 7, 0, 0}, /* 1085 */
    {FACT_stratagem_slots_clock_global, 0, VK_RIP_TARGET, 30, 4, 34, 0, 0}, /* 1086 */
    {FACT_stratagem_slots_global, 0, VK_RIP_TARGET, 5, 4, 9, 0, 0}, /* 1087 */
    {FACT_stratagem_slots_key_from_at, 0, VK_UINT, 16, 4, 20, 0, 0}, /* 1088 */
    {FACT_stratagem_start_hold, 0, VK_UINT, 21, 1, 22, 0, 0}, /* 1089 */
    {FACT_stratagem_start_trigger_row, 0, VK_UINT, 3, 4, 7, 0, 0}, /* 1090 */
    {FACT_stratagem_tag_of, 0, VK_MATCH_RVA, 0, 0, 3, 0, 0}, /* 1091 */
    {FACT_stratagem_tag_db, 0, VK_RIP_TARGET, 3, 4, 7, 0, 0}, /* 1092 */
    {FACT_stratagem_tag_of, 0, VK_RIP_TARGET, 28, 4, 32, 0, 0}, /* 1093 */
    {FACT_tag_count_at, 0, VK_UINT, 67, 4, 71, 0, 0}, /* 1094 */
    {FACT_tag_hashes_at, 0, VK_UINT, 96, 4, 104, 0, 0}, /* 1095 */
    {FACT_tag_row_stride, 0, VK_UINT, 50, 4, 54, 0, 0}, /* 1096 */
    {FACT_string_text_curved, 0, VK_UINT, 23, 4, 27, 0, 0}, /* 1097 */
    {FACT_string_text_make, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 1098 */
    {FACT_string_text_last, 0, VK_UINT, 16, 4, 20, 0, 0}, /* 1099 */
    {FACT_strings_add, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 1100 */
    {FACT_strings_add, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 1101 */
    {FACT_strings_find, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 1102 */
    {FACT_strings_find, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 1103 */
    {FACT_targeting_arc_aim, 0, VK_UINT, 9, 4, 14, 0, 0}, /* 1104 */
    {FACT_targeting_manager, 0, VK_RIP_TARGET, 3, 4, 7, 0, 0}, /* 1105 */
    {FACT_targeting_map, 0, VK_UINT, 63, 4, 67, 0, 0}, /* 1106 */
    {FACT_targeting_row_stride, 0, VK_UINT, 148, 4, 152, 0, 0}, /* 1107 */
    {FACT_targeting_rows, 0, VK_UINT, 159, 4, 163, 0, 0}, /* 1108 */
    {FACT_text_font_set, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 1109 */
    {FACT_text_size_set, 0, VK_MATCH_RVA, 0, 0, 4, 0, 0}, /* 1110 */
    {FACT_text_string_set, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 1111 */
    {FACT_throw_action_bit, 0, VK_UINT, 4, 1, 5, 0, 0}, /* 1112 */
    {FACT_avatar_settings_open, 0, VK_RIP_TARGET, 9, 4, 13, 0, 0}, /* 1113 */
    {FACT_avatar_settings_slot_stride, 0, VK_SIB_SCALE, 3, 1, 8, 0, 0}, /* 1114 */
    {FACT_avatar_settings_slots_at, 0, VK_UINT, 4, 4, 8, 0, 0}, /* 1115 */
    {FACT_camera_forward_at, 0, VK_UINT, 114, 1, 115, 0, 0}, /* 1116 */
    {FACT_throw_degree_at, 0, VK_RIP_TARGET, 106, 4, 110, 0, 0}, /* 1117 */
    {FACT_throw_long_angle_at, 0, VK_UINT, 30, 4, 34, 0, 0}, /* 1118 */
    {FACT_throw_long_power_at, 0, VK_UINT, 22, 4, 26, 0, 0}, /* 1119 */
    {FACT_throw_short_angle_at, 0, VK_UINT, 87, 4, 91, 0, 0}, /* 1120 */
    {FACT_throw_short_power_at, 0, VK_UINT, 73, 4, 77, 0, 0}, /* 1121 */
    {FACT_throw_holding_bit, 0, VK_UINT, 20, 1, 21, 0, 0}, /* 1122 */
    {FACT_throw_holding_word, 0, VK_UINT, 13, 4, 17, 0, 0}, /* 1123 */
    {FACT_throw_energy_max_at, 0, VK_UINT, 614, 1, 615, 0, 0}, /* 1124 */
    {FACT_throw_energy_min_at, 0, VK_UINT, 622, 1, 623, 0, 0}, /* 1125 */
    {FACT_throw_energy_scale_at, 0, VK_RIP_TARGET, 641, 4, 645, 0, 0}, /* 1126 */
    {FACT_throw_fixed_speed_at, 0, VK_UINT, 318, 4, 322, 0, 0}, /* 1127 */
    {FACT_throw_launch_filter_at, 0, VK_UINT, 2, 4, 6, 0, 0}, /* 1128 */
    {FACT_throw_move_add_at, 0, VK_UINT, 578, 1, 579, 0, 0}, /* 1129 */
    {FACT_throw_move_floor_at, 0, VK_UINT, 463, 1, 464, 0, 0}, /* 1130 */
    {FACT_throw_move_sub_at, 0, VK_UINT, 591, 1, 592, 0, 0}, /* 1131 */
    {FACT_throw_nudge_scale_at, 0, VK_RIP_TARGET, 130, 4, 134, 0, 0}, /* 1132 */
    {FACT_avatar_flag_of, 0, VK_RIP_TARGET, 30, 4, 34, 0, 0}, /* 1133 */
    {FACT_throw_short_bit, 0, VK_UINT, 2, 4, 6, 0, 0}, /* 1134 */
    {FACT_throw_states_manager, 0, VK_RIP_TARGET, 9, 4, 13, 0, 0}, /* 1135 */
    {FACT_throw_mover_manager_at, 0, VK_RIP_TARGET, 3, 4, 7, 0, 0}, /* 1136 */
    {FACT_throw_mover_map, 0, VK_UINT, 40, 4, 44, 0, 0}, /* 1137 */
    {FACT_throw_mover_rows, 0, VK_UINT, 154, 4, 158, 0, 0}, /* 1138 */
    {FACT_throw_mover_stride, 0, VK_UINT, 147, 4, 151, 0, 0}, /* 1139 */
    {FACT_throw_mover_velocity, 0, VK_UINT, 163, 1, 164, 0, 0}, /* 1140 */
    {FACT_throw_reach_at, 0, VK_RIP_TARGET, 10, 4, 14, 0, 0}, /* 1141 */
    {FACT_throw_long_anim_at, 0, VK_UINT, 3, 1, 4, 0, 0}, /* 1142 */
    {FACT_throw_release_delay_bits, 0, VK_UINT, 107, 4, 111, 0, 0}, /* 1143 */
    {FACT_throw_short_anim_at, 0, VK_UINT, 116, 1, 117, 0, 0}, /* 1144 */
    {FACT_throwable_fuse_copies, 0, VK_UINT, 9, 1, 10, 0, 0}, /* 1145 */
    {FACT_throwable_fuse_copy_stride, 0, VK_SIB_SCALE, 8, 1, 10, 0, 0}, /* 1146 */
    {FACT_throwable_find, 0, VK_RIP_TARGET, 4, 4, 8, 0, 0}, /* 1147 */
    {FACT_roots_entity_owner_rva, 0, VK_RIP_TARGET, 8, 4, 12, 0, 0}, /* 1148 */
    {FACT_throwable_manager, 0, VK_RIP_TARGET, 3, 4, 7, 0, 0}, /* 1149 */
    {FACT_throwable_map, 0, VK_UINT, 45, 1, 46, 0, 0}, /* 1150 */
    {FACT_turret_capacity, 0, VK_UINT, 33, 1, 34, 0, 0}, /* 1151 */
    {FACT_turret_manager, 0, VK_RIP_TARGET, 18, 4, 22, 0, 0}, /* 1152 */
    {FACT_turret_entity_id, 0, VK_UINT, 86, 1, 87, 0, 0}, /* 1153 */
    {FACT_turret_rows, 0, VK_UINT, 68, 1, 69, 0, 0}, /* 1154 */
    {FACT_turret_used, 0, VK_UINT, 33, 1, 34, 0, 0}, /* 1155 */
    {FACT_ui_camera_at, 0, VK_UINT, 10, 4, 14, 0, 0}, /* 1156 */
    {FACT_ui_context_pop, 0, VK_MATCH_RVA, 0, 0, 7, 0, 0}, /* 1157 */
    {FACT_ui_context_push, 0, VK_MATCH_RVA, 0, 0, 7, 0, 0}, /* 1158 */
    {FACT_ui_language_manager, 0, VK_RIP_TARGET, 3, 4, 7, 0, 0}, /* 1159 */
    {FACT_ui_language_switch, 0, VK_UINT, 20, 4, 25, 0, 0}, /* 1160 */
    {FACT_ui_context_gui, 0, VK_UINT, 170, 1, 171, 0, 0}, /* 1161 */
    {FACT_ui_context_live, 0, VK_UINT, 220, 1, 221, 0, 0}, /* 1162 */
    {FACT_ui_context_world, 0, VK_UINT, 3, 1, 4, 0, 0}, /* 1163 */
    {FACT_ui_context_world_kind, 0, VK_UINT, 18, 1, 19, 0, 0}, /* 1164 */
    {FACT_ui_world_context_build, 0, VK_MATCH_RVA, 0, 0, 3, 0, 0}, /* 1165 */
    {FACT_ui_context_empty, 0, VK_UINT, 44, 1, 45, 0, 0}, /* 1166 */
    {FACT_ui_world_at, 0, VK_UINT, 10, 4, 14, 0, 0}, /* 1167 */
    {FACT_unit_alive, 0, VK_MATCH_RVA, 0, 0, 4, 0, 0}, /* 1168 */
    {FACT_unit_component_by_key, 0, VK_RIP_TARGET, 1, 4, 5, 0, 0}, /* 1169 */
    {FACT_unit_component_name, 0, VK_UINT, 12, 1, 13, 0, 0}, /* 1170 */
    {FACT_unit_local_position_set, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 1171 */
    {FACT_unit_local_rotation_set, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 1172 */
    {FACT_unit_local_scale_set, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 1173 */
    {FACT_unit_lod_static, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 1174 */
    {FACT_unit_material_set, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 1175 */
    {FACT_unit_mesh_count, 0, VK_MATCH_RVA, 0, 0, 4, 0, 0}, /* 1176 */
    {FACT_unit_mesh, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 1177 */
    {FACT_unit_node, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 1178 */
    {FACT_unit_none, 0, VK_UINT, 5, 4, 9, 0, 0}, /* 1179 */
    {FACT_unit_visibility_set, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 1180 */
    {FACT_unit_world_pose, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 1181 */
    {FACT_unit_world_position, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 1182 */
    {FACT_upgrade_value_of, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 1183 */
    {FACT_upgrade_manager, 0, VK_RIP_TARGET, 3, 4, 7, 0, 0}, /* 1184 */
    {FACT_upgrade_value_of, 0, VK_RIP_TARGET, 47, 4, 51, 0, 0}, /* 1185 */
    {FACT_warn_rgb_at, 0, VK_RIP_TARGET, 14, 4, 18, 0, 0}, /* 1186 */
    {FACT_warn_colour_fn, 0, VK_RIP_TARGET, 3, 4, 7, 0, 0}, /* 1187 */
    {FACT_weapon_aim_corrected_point, 0, VK_UINT, 16, 1, 17, 0, 0}, /* 1188 */
    {FACT_weapon_aim_record_corrected, 0, VK_UINT, 7, 1, 9, 0, 0}, /* 1189 */
    {FACT_weapon_aim_record_find, 0, VK_RIP_TARGET, 1, 4, 5, 0, 0}, /* 1190 */
    {FACT_weapon_aim_point, 0, VK_UINT, 8, 0, 8, 0, 0}, /* 1191 */
    {FACT_widget_fade_alpha_at, 0, VK_RIP_TARGET, 5, 4, 9, 0, 0}, /* 1192 */
    {FACT_widget_fade_seconds_at, 0, VK_RIP_TARGET, 140, 4, 144, 0, 0}, /* 1193 */
    {FACT_can_fire, 0, VK_RIP_TARGET, 8, 4, 12, 0, 0}, /* 1194 */
    {FACT_weapon_charge_rows_stride, 0, VK_TERMS, 0, 0, 0, 24, 2}, /* 1195 */
    {FACT_weapon_charge_manager, 0, VK_RIP_TARGET, 3, 4, 7, 0, 0}, /* 1196 */
    {FACT_weapon_charge_map, 0, VK_UINT, 83, 1, 84, 0, 0}, /* 1197 */
    {FACT_customization_manager, 0, VK_RIP_TARGET, 3, 4, 7, 0, 0}, /* 1198 */
    {FACT_customization_map, 0, VK_UINT, 78, 4, 82, 0, 0}, /* 1199 */
    {FACT_customization_row_stride, 0, VK_SHIFT_POW2, 34, 1, 35, 0, 0}, /* 1200 */
    {FACT_customization_rows, 0, VK_UINT, 23, 4, 27, 0, 0}, /* 1201 */
    {FACT_weapon_data_fire_count, 0, VK_UINT, 11, 4, 15, 0, 0}, /* 1202 */
    {FACT_weapon_data_fire_node, 0, VK_UINT, 4, 1, 5, 0, 0}, /* 1203 */
    {FACT_self_magazine_fill, 0, VK_UINT, 11, 4, 15, 0, 0}, /* 1204 */
    {FACT_weapon_data_instance_ammo_icon, 0, VK_UINT, 4, 4, 8, 0, 0}, /* 1205 */
    {FACT_weapon_data_instance_ammo_icon_empty, 0, VK_UINT, 27, 4, 31, 0, 0}, /* 1206 */
    {FACT_weapon_data_raw_mode, 0, VK_UINT, 4, 0, 4, 0, 0}, /* 1207 */
    {FACT_weapon_data_r1_axis_1, 0, VK_UINT, 6, 4, 10, 0, 0}, /* 1208 */
    {FACT_weapon_data_at, 0, VK_UINT, 172, 1, 173, 0, 0}, /* 1209 */
    {FACT_weapon_data_r1_stride, 0, VK_UINT, 108, 4, 112, 0, 0}, /* 1210 */
    {FACT_weapon_data_stride, 0, VK_TERMS, 0, 0, 0, 26, 2}, /* 1211 */
    {FACT_weapon_data_record_stride, 0, VK_SIB_SCALE, 9, 1, 10, 0, 0}, /* 1212 */
    {FACT_weapon_data_records, 0, VK_UINT, 5, 1, 6, 0, 0}, /* 1213 */
    {FACT_weapon_data_find, 0, VK_RIP_TARGET, 11, 4, 15, 0, 0}, /* 1214 */
    {FACT_roots_entity_owner_rva, 0, VK_RIP_TARGET, 8, 4, 12, 0, 0}, /* 1215 */
    {FACT_weapon_data_registry_table, 0, VK_UINT, 18, 4, 22, 0, 0}, /* 1216 */
    {FACT_registry_slot_stride, 0, VK_SHIFT_POW2, 3, 1, 4, 0, 0}, /* 1217 */
    {FACT_weapon_data_registry_last, 0, VK_UINT, 34, 4, 38, 0, 0}, /* 1218 */
    {FACT_registry_slot_row, 0, VK_UINT, 7, 1, 8, 0, 0}, /* 1219 */
    {FACT_weapon_data_registry_head, 0, VK_UINT, 17, 4, 21, 0, 0}, /* 1220 */
    {FACT_weapon_data_registry_size, 0, VK_UINT, 11, 4, 15, 0, 0}, /* 1221 */
    {FACT_weapon_data_manager, 0, VK_RIP_TARGET, 3, 4, 7, 0, 0}, /* 1222 */
    {FACT_weapon_data_map, 0, VK_UINT, 29, 1, 30, 0, 0}, /* 1223 */
    {FACT_root_flag, 0, VK_UINT, 9, 1, 10, 0, 0}, /* 1224 */
    {FACT_fire_speed_unit, 0, VK_RIP_TARGET, 4, 4, 8, 0, 0}, /* 1225 */
    {FACT_weapon_function_detonator, 0, VK_UINT, 6, 1, 7, 0, 0}, /* 1226 */
    {FACT_weapon_function_left, 0, VK_UINT, 2, 4, 7, 0, 0}, /* 1227 */
    {FACT_weapon_function_right, 0, VK_UINT, 16, 4, 21, 0, 0}, /* 1228 */
    {FACT_weapon_function_of, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 1229 */
    {FACT_weapon_heat_manager, 0, VK_RIP_TARGET, 24, 4, 28, 0, 0}, /* 1230 */
    {FACT_weapon_heat_map, 0, VK_UINT, 56, 1, 57, 0, 0}, /* 1231 */
    {FACT_weapon_magazine_r1_at, 0, VK_UINT, 31, 1, 32, 0, 0}, /* 1232 */
    {FACT_weapon_magazine_r1_stride, 0, VK_SHIFT_POW2, 27, 1, 28, 0, 0}, /* 1233 */
    {FACT_weapon_magazine_manager, 0, VK_RIP_TARGET, 13, 4, 17, 0, 0}, /* 1234 */
    {FACT_weapon_magazine_map, 0, VK_UINT, 84, 1, 85, 0, 0}, /* 1235 */
    {FACT_muzzle_node_of, 0, VK_RIP_TARGET, 6, 4, 10, 0, 0}, /* 1236 */
    {FACT_weapon_reload_instance_reload_ability, 0, VK_UINT, 6, 1, 7, 0, 0}, /* 1237 */
    {FACT_weapon_reload_map, 0, VK_UINT, 38, 1, 39, 0, 0}, /* 1238 */
    {FACT_reload_manager, 0, VK_RIP_TARGET, 5, 4, 9, 0, 0}, /* 1239 */
    {FACT_reloading, 0, VK_RIP_TARGET, 12, 4, 16, 0, 0}, /* 1240 */
    {FACT_weapon_rounds_instance_reload_amount, 0, VK_UINT, 10, 1, 11, 0, 0}, /* 1241 */
    {FACT_weapon_rounds_instance_threshold_0, 0, VK_UINT, 5, 1, 6, 0, 0}, /* 1242 */
    {FACT_weapon_rounds_instance_threshold_1, 0, VK_UINT, 11, 1, 12, 0, 0}, /* 1243 */
    {FACT_weapon_rounds_r1_at, 0, VK_UINT, 28, 1, 29, 0, 0}, /* 1244 */
    {FACT_weapon_rounds_at, 0, VK_UINT, 7, 1, 8, 0, 0}, /* 1245 */
    {FACT_weapon_rounds_raw_selected, 0, VK_UINT, 12, 1, 13, 0, 0}, /* 1246 */
    {FACT_weapon_rounds_rounds_0, 0, VK_UINT, 44, 1, 45, 0, 0}, /* 1247 */
    {FACT_weapon_rounds_rounds_1, 0, VK_UINT, 27, 1, 28, 0, 0}, /* 1248 */
    {FACT_weapon_rounds_stride, 0, VK_TERMS, 0, 0, 0, 28, 2}, /* 1249 */
    {FACT_weapon_rounds_manager, 0, VK_RIP_TARGET, 13, 4, 17, 0, 0}, /* 1250 */
    {FACT_weapon_rounds_map, 0, VK_UINT, 84, 1, 85, 0, 0}, /* 1251 */
    {FACT_weapon_manager, 0, VK_RIP_TARGET, 13, 4, 17, 0, 0}, /* 1252 */
    {FACT_record_engine_unit, 0, VK_UINT, 5, 1, 6, 0, 0}, /* 1253 */
    {FACT_weapon_wielder_manager, 0, VK_RIP_TARGET, 13, 4, 17, 0, 0}, /* 1254 */
    {FACT_throwable_fuse_mode, 0, VK_UINT, 15, 1, 16, 0, 0}, /* 1255 */
    {FACT_throwable_fuse_mode_pick, 0, VK_UINT, 19, 1, 20, 0, 0}, /* 1256 */
    {FACT_throwable_fuse_pick, 0, VK_UINT, 58, 1, 59, 0, 0}, /* 1257 */
    {FACT_throwable_fuse_row_stride, 0, VK_TERMS, 0, 0, 0, 30, 2}, /* 1258 */
    {FACT_throwable_fuse_rows, 0, VK_UINT, 3, 1, 4, 0, 0}, /* 1259 */
    {FACT_throwable_fuse_state_stride, 0, VK_UINT, 53, 1, 54, 0, 0}, /* 1260 */
    {FACT_throwable_fuse_states, 0, VK_UINT, 49, 1, 50, 0, 0}, /* 1261 */
    {FACT_option_cell_fill_fuse, 0, VK_RIP_TARGET, 144, 4, 148, 0, 0}, /* 1262 */
    {FACT_widget_anchor_set, 0, VK_MATCH_RVA, 0, 0, 4, 0, 0}, /* 1263 */
    {FACT_widget_attach, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 1264 */
    {FACT_widget_color_set, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 1265 */
    {FACT_gui_context_stack, 0, VK_UINT, 20, 4, 24, 0, 0}, /* 1266 */
    {FACT_gui_context_stride, 0, VK_UINT, 50, 4, 54, 0, 0}, /* 1267 */
    {FACT_gui_context_top, 0, VK_UINT, 3, 4, 7, 0, 0}, /* 1268 */
    {FACT_widget_gui_context, 0, VK_UINT, 60, 4, 64, 0, 0}, /* 1269 */
    {FACT_widget_last, 0, VK_UINT, 40, 4, 44, 0, 0}, /* 1270 */
    {FACT_widget_destroy, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 1271 */
    {FACT_widget_destroy, 0, VK_RIP_TARGET, 16, 4, 20, 0, 0}, /* 1272 */
    {FACT_widget_detach, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 1273 */
    {FACT_gui_contexts, 0, VK_RIP_TARGET, 16, 4, 20, 0, 0}, /* 1274 */
    {FACT_widget_opacity_default_at, 0, VK_RIP_TARGET, 7, 4, 11, 0, 0}, /* 1275 */
    {FACT_widget_layer_set, 0, VK_MATCH_RVA, 0, 0, 4, 0, 0}, /* 1276 */
    {FACT_widget_local_colour, 0, VK_UINT, 11, 1, 12, 0, 0}, /* 1277 */
    {FACT_widget_local_opacity, 0, VK_UINT, 5, 1, 6, 0, 0}, /* 1278 */
    {FACT_widget_local_position, 0, VK_UINT, 48, 1, 49, 0, 0}, /* 1279 */
    {FACT_widget_parent, 0, VK_UINT, 3, 4, 7, 0, 0}, /* 1280 */
    {FACT_widget_local_size, 0, VK_UINT, 6, 1, 7, 0, 0}, /* 1281 */
    {FACT_widget_material_get, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 1282 */
    {FACT_widget_material_set, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 1283 */
    {FACT_widget_opacity_set, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 1284 */
    {FACT_widget_pivot_set, 0, VK_MATCH_RVA, 0, 0, 4, 0, 0}, /* 1285 */
    {FACT_widget_position_set, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 1286 */
    {FACT_widget_refresh, 0, VK_MATCH_RVA, 0, 0, 4, 0, 0}, /* 1287 */
    {FACT_widget_rotation_set, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 1288 */
    {FACT_widget_rotation_set, 0, VK_MATCH_RVA, 0, 0, 2, 0, 0}, /* 1289 */
    {FACT_widget_scale_set, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 1290 */
    {FACT_widget_scale_slide, 0, VK_MATCH_RVA, 0, 0, 3, 0, 0}, /* 1291 */
    {FACT_shadow_offset_at, 0, VK_RIP_TARGET, 30, 4, 34, 0, 0}, /* 1292 */
    {FACT_shadow_offset_key, 0, VK_UINT, 35, 4, 39, 0, 0}, /* 1293 */
    {FACT_widget_shown_bit, 0, VK_UINT, 5, 1, 6, 0, 0}, /* 1294 */
    {FACT_widget_shown_set, 0, VK_MATCH_RVA, 0, 0, 4, 0, 0}, /* 1295 */
    {FACT_widget_size_factor, 0, VK_UINT, 27, 1, 28, 0, 0}, /* 1296 */
    {FACT_widget_size_set, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 1297 */
    {FACT_hud_widgets_size_x, 0, VK_UINT, 4, 1, 5, 0, 0}, /* 1298 */
    {FACT_widget_uv_set, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 1299 */
    {FACT_widget_uv_set, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 1300 */
    {FACT_wield_flag_fire, 0, VK_UINT, 7, 1, 8, 0, 0}, /* 1301 */
    {FACT_wield_flag_plain, 0, VK_UINT, 7, 1, 8, 0, 0}, /* 1302 */
    {FACT_wield_slot_zero, 0, VK_UINT, 0, 0, 3, 0, 0}, /* 1303 */
    {FACT_wielder_get, 0, VK_RIP_TARGET, 19, 4, 23, 0, 0}, /* 1304 */
    {FACT_world_destroy_unit, 0, VK_MATCH_RVA, 0, 0, 5, 0, 0}, /* 1305 */
    {FACT_world_raycast, 0, VK_MATCH_RVA, 0, 0, 3, 0, 0}, /* 1306 */
    {33, 1, VK_INT, 14, 8, 22, 0, 0}, /* 1307 */
    {FACT_world_resource_manager, 0, VK_UINT, 3, 4, 7, 0, 0}, /* 1308 */
    {FACT_world_spawn_unit, 0, VK_MATCH_RVA, 0, 0, 4, 0, 0}, /* 1309 */
    {FACT_world_text_flat, 0, VK_UINT, 11, 0, 14, 0, 0}, /* 1310 */
    {FACT_world_text_font, 0, VK_UINT, 12, 1, 13, 0, 0}, /* 1311 */
    {FACT_outer_outline_distance_key, 0, VK_UINT, 24, 4, 28, 0, 0}, /* 1312 */
    {FACT_world_text_style, 0, VK_UINT, 7, 1, 8, 0, 0}, /* 1313 */
    {FACT_worn_pack, 0, VK_RIP_TARGET, 9, 4, 13, 0, 0}, /* 1314 */
};

/* terms of the combined rules: 32 records of 0x10 bytes */
static const RuleTerm rule_terms[32] = {
    {VK_LEA_FACTOR, 81, 1, 82},
    {VK_SIB_SCALE, 603, 1, 605},
    {VK_LEA_FACTOR, 13, 1, 14},
    {VK_SIB_SCALE, 16, 1, 18},
    {VK_UINT, 10, 1, 11},
    {VK_UINT, 15, 1, 16},
    {VK_LEA_FACTOR, 11, 1, 12},
    {VK_SIB_SCALE, 49, 1, 51},
    {VK_LEA_FACTOR, 82, 1, 83},
    {VK_SHIFT_POW2, 86, 1, 87},
    {VK_LEA_FACTOR, 337, 1, 338},
    {VK_SIB_SCALE, 340, 1, 343},
    {VK_UINT, 62, 4, 66},
    {VK_UINT, 86, 1, 87},
    {VK_UINT, 128, 4, 132},
    {VK_UINT, 95, 1, 96},
    {VK_LEA_FACTOR, 7, 1, 8},
    {VK_SIB_SCALE, 11, 1, 16},
    {VK_LEA_FACTOR, 27, 1, 28},
    {VK_SIB_SCALE, 31, 1, 36},
    {VK_LEA_FACTOR, 5, 1, 6},
    {VK_SIB_SCALE, 12, 1, 15},
    {VK_LEA_FACTOR, 33, 1, 34},
    {VK_SIB_SCALE, 37, 1, 38},
    {VK_LEA_FACTOR, 7, 1, 8},
    {VK_SIB_SCALE, 10, 1, 13},
    {VK_LEA_FACTOR, 176, 1, 177},
    {VK_SIB_SCALE, 180, 1, 181},
    {VK_LEA_FACTOR, 3, 1, 4},
    {VK_SIB_SCALE, 11, 1, 13},
    {VK_LEA_FACTOR, 10, 1, 11},
    {VK_SIB_SCALE, 14, 1, 16},
};

/* 64-bit values the game's code holds (resource ids), recorded: 0x110 bytes */
static const uint64_t fact_u64_recorded[FACT_U64_COUNT] = {
    0x0000000800000002ull, /* 0 */
    0x9b75217d8312dd67ull, /* 1 */
    0x677262d652023d08ull, /* 2 */
    0x84c0542299fb4884ull, /* 3 */
    0x917efd49156f676bull, /* 4 */
    0xfad9c776c98dcc7dull, /* 5 */
    0x69df23ffca2cbb8dull, /* 6 */
    0xadd2ecc40dee7c3eull, /* 7 */
    0x358512d85e35b47dull, /* 8 */
    0x2391483abbda5a58ull, /* 9 */
    0xe819a58401ff619full, /* 10 */
    0xc0f3797849262087ull, /* 11 */
    0x57fcf14ad069020bull, /* 12 */
    0x9448536c2d6ae780ull, /* 13 */
    0xd08fc1346df3d6fcull, /* 14 */
    0xaf73e09d6d725398ull, /* 15 */
    0xeac0b497876adedfull, /* 16 */
    0x980cf7bb9ce23913ull, /* 17 */
    0x0000000c00000000ull, /* 18 */
    0xa38d2f23d203d764ull, /* 19 */
    0x9448536c2d6ae780ull, /* 20 */
    0x358512d85e35b47dull, /* 21 */
    0xc99891cc3dd4e438ull, /* 22 */
    0xd08fc1346df3d6fcull, /* 23 */
    0xe7a9b7f542b9e40bull, /* 24 */
    0x93b43ada76587340ull, /* 25 */
    0x4c627120420e1b95ull, /* 26 */
    0x0000000300000005ull, /* 27 */
    0x0000000200000005ull, /* 28 */
    0x0000000400000005ull, /* 29 */
    0x0000000100000005ull, /* 30 */
    0x9414ab4f02745820ull, /* 31 */
    0xcd4238c6a0c69e32ull, /* 32 */
    0xe0a48d0be9a7453full, /* 33 */
};

/* float arrays copied out of game.dll: 22 records {dst fact, count, src fact (the array's rva)} */
static const FloatArrayFact float_array_facts[22] = {
    {FACT_action_consume_seconds_0, 1, FACT_action_consume_seconds_at},
    {FACT_choice_arrow_uv_width_0, 1, FACT_choice_arrow_uv_width_at},
    {FACT_hud_design_width_0, 1, FACT_hud_design_width_at},
    {FACT_hud_design_height_0, 1, FACT_hud_design_height_at},
    {FACT_ping_edge_width_div_0, 1, FACT_ping_edge_width_div_at},
    {FACT_ping_edge_height_div_0, 1, FACT_ping_edge_height_div_at},
    {FACT_comms_label_red_0, 4, FACT_comms_label_red_at},
    {FACT_eagle_degrees_0, 1, FACT_eagle_degrees_at},
    {FACT_hud_cyan_argb_0, 4, FACT_hud_cyan_at},
    {FACT_screen_edge_margin_0, 1, FACT_screen_edge_margin_at},
    {FACT_self_panel_normal_colour_0, 4, FACT_self_panel_normal_colour_at},
    {FACT_squad_bracket_vector_0, 4, FACT_squad_bracket_vector_at},
    {FACT_stratagem_arrow_shadow_color_0, 4, FACT_stratagem_arrow_shadow_color_at},
    {FACT_stratagem_card_dim_0, 1, FACT_stratagem_card_dim_at},
    {FACT_stratagem_card_restore_0, 1, FACT_stratagem_card_restore_at},
    {FACT_stratagem_list_opacity_0, 1, FACT_stratagem_list_opacity_at},
    {FACT_stratagem_open_full_0, 1, FACT_stratagem_open_full_at},
    {FACT_warn_rgb_0, 3, FACT_warn_rgb_at},
    {FACT_widget_fade_seconds_0, 1, FACT_widget_fade_seconds_at},
    {FACT_widget_fade_alpha_0, 1, FACT_widget_fade_alpha_at},
    {FACT_widget_opacity_default_0, 1, FACT_widget_opacity_default_at},
    {FACT_shadow_offset_0, 2, FACT_shadow_offset_at},
};

/* the term groups starting at these rule_terms[] indices multiply their terms, the others add them
   (the groups at 4, 12 and 14 add) */
static int terms_multiply(int start)
{
    return start >= 0 && start < 32 && ((0xffff0fcfu >> start) & 1u) != 0;
}

/* ---- guarded memory reads ------------------------------------------------------------------------- */

/* One VirtualQuery region with what it allows: bit 0 read, bit 1 write. Valid for one frame. */
typedef struct PageRange {
    uintptr_t lo, hi;
    int32_t gen;
    uint32_t access;
} PageRange;

static int32_t s_range_gen = 1;          /* bumped by rd_frame_begin: older entries are stale */
static PageRange* s_range_last;          /* the entry the last check used */
static PageRange s_range_hash[1024];     /* by page number */
static PageRange s_range_recent[16];     /* the last 16 VirtualQuery results */
static uint32_t s_range_recent_next;

void rd_frame_begin(void)
{
    s_range_gen++;
    s_range_last = NULL;
}

static int range_has(const PageRange* r, uintptr_t a)
{
    return r->gen == s_range_gen && r->lo <= a && a < r->hi;
}

int rd_ok(const void* p, size_t n, int write)
{
    uintptr_t start = (uintptr_t)p, cur = start;
    if (n - 1 >= 0x100000u || start - 0x10000u >= 0x7fffffff0000ull) /* 1..1 MiB at 0x10000..0x7fffffffffff */
        return 0;
    do {
        uint32_t access;
        if (s_range_last != NULL && range_has(s_range_last, cur)) {
            access = s_range_last->access;
        } else {
            PageRange* e = &s_range_hash[(((uint32_t)(cur >> 12) & 0xfffffu) * 0x1b1u) & 0x3ffu];
            if (!range_has(e, cur)) {
                int i, hit = 0;
                for (i = 0; i < 16; i++) {
                    if (range_has(&s_range_recent[i], cur)) {
                        *e = s_range_recent[i];
                        hit = 1;
                        break;
                    }
                }
                if (!hit) {
                    MEMORY_BASIC_INFORMATION mbi;
                    if (VirtualQuery((LPCVOID)cur, &mbi, sizeof mbi) == 0)
                        return 0;
                    access = 0;
                    if (mbi.State == MEM_COMMIT && (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) == 0) {
                        uint32_t readable = (mbi.Protect & 0xee) != 0;      /* any readable protection */
                        access = (mbi.Protect & 0xcc) != 0 ? readable + 2 : readable; /* writable */
                    }
                    e->lo = (uintptr_t)mbi.BaseAddress;
                    e->hi = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
                    e->access = access;
                    e->gen = s_range_gen;
                    s_range_recent[s_range_recent_next++ & 15] = *e;
                }
            }
            access = e->access;
            s_range_last = e;
        }
        if ((access & (write ? 2u : 1u)) == 0)
            return 0;
        if (s_range_last == NULL || s_range_last->hi <= cur)
            cur = (cur & ~(uintptr_t)0xfff) + 0x1000;
        else
            cur = s_range_last->hi;
    } while (cur < start + n);
    return 1;
}

bool rd_mem(const void* src, void* dst, size_t n)
{
    if (!rd_ok(src, n, 0))
        return false;
    memcpy(dst, src, n);
    return true;
}

bool wr_mem(void* dst, const void* src, size_t n)
{
    if (!rd_ok(dst, n, 1))
        return false;
    memcpy(dst, src, n);
    return true;
}

uintptr_t rd_ptr(const void* p)
{
    uintptr_t v;
    if (!rd_ok(p, 8, 0))
        return 0;
    v = *(const uintptr_t*)p;
    return ((v - 0x10000u) >> 16) < 0x7fffffffu ? v : 0; /* 0x10000 .. 0x7fffffff0000 */
}

bool rd_u8(const void* p, uint8_t* out)
{
    if (!rd_ok(p, 1, 0)) return false;
    *out = *(const uint8_t*)p;
    return true;
}

bool rd_u16(const void* p, uint16_t* out)
{
    if (!rd_ok(p, 2, 0)) return false;
    *out = *(const uint16_t*)p;
    return true;
}

bool rd_u32(const void* p, uint32_t* out)
{
    if (!rd_ok(p, 4, 0)) return false;
    *out = *(const uint32_t*)p;
    return true;
}

bool rd_i32(const void* p, int32_t* out)
{
    if (!rd_ok(p, 4, 0)) return false;
    *out = *(const int32_t*)p;
    return true;
}

bool rd_u64(const void* p, uint64_t* out)
{
    if (!rd_ok(p, 8, 0)) return false;
    *out = *(const uint64_t*)p;
    return true;
}

bool rd_f32(const void* p, float* out)
{
    float v;
    if (!rd_ok(p, 4, 0)) return false;
    v = *(const float*)p;
    *out = v; /* stored even when NaN/inf */
    return isfinite(v);
}

/* ---- modules -------------------------------------------------------------------------------------- */

uintptr_t game_rva(uintptr_t rva) { return rva + (uintptr_t)s_game_module; }
uintptr_t exe_rva(uintptr_t rva) { return rva + (uintptr_t)s_exe_module; }

void* facts_fn(int slot)
{
    if ((unsigned)slot < GFN_COUNT)
        return (void*)s_game_fn[slot];
    return NULL;
}

static uint64_t fact_as_u64(double v) { return (uint64_t)v; }

/* Reads a module's PE headers: image size and its readable executable sections (at most 16). */
static bool module_read(const uint8_t* base, ModuleInfo* mi)
{
    const uint8_t* nt;
    const uint8_t* sh;
    uint8_t opt[0xf0];
    unsigned opt_size, nsect, i, count;

    memset(mi, 0, sizeof *mi);
    mi->base = (uintptr_t)base;
    if (!rd_ok(base, 0x40, 0) || base[0] != 'M' || base[1] != 'Z')
        return false;
    nt = base + *(const uint32_t*)(base + 0x3c);
    if (!rd_ok(nt, 0x18, 0) || *(const uint32_t*)nt != 0x4550)
        return false;
    opt_size = *(const uint16_t*)(nt + 0x14);
    if (opt_size > 0xf0)
        return false;
    nsect = *(const uint16_t*)(nt + 6);
    if (!rd_ok(nt + 0x18, opt_size, 0))
        return false;
    memset(opt, 0, sizeof opt); /* start from a zeroed buffer */
    memcpy(opt, nt + 0x18, opt_size);
    if (*(const uint16_t*)opt != 0x20b) /* PE32+ */
        return false;
    mi->image_size = *(const uint32_t*)(opt + 0x38);
    if (nsect != 0) {
        count = (nsect - 1 < 0x5f ? nsect - 1 : 0x5f) + 1;
        sh = nt + 0x18 + opt_size;
        for (i = 0; i < count; i++, sh += 0x28) {
            uint64_t vsize, va;
            uint32_t ch;
            if (!rd_ok(sh, 0x28, 0))
                return false;
            vsize = *(const uint32_t*)(sh + 8);
            va = *(const uint32_t*)(sh + 0xc);
            ch = *(const uint32_t*)(sh + 0x24);
            if (mi->image_size < va + vsize)
                return false;
            if ((ch & IMAGE_SCN_MEM_READ) && vsize != 0 && (ch & IMAGE_SCN_MEM_EXECUTE) && mi->nsec < 16) {
                mi->sec[mi->nsec].rva = va;
                mi->sec[mi->nsec].size = vsize;
                mi->nsec++;
            }
        }
    }
    return mi->nsec > 0;
}

/* every page of [p, p+n) committed and not no-access/guard */
static bool region_committed(const uint8_t* p, uint64_t n)
{
    const uint8_t* end = p + n;
    MEMORY_BASIC_INFORMATION mbi;
    while (p < end) {
        if (VirtualQuery(p, &mbi, sizeof mbi) == 0 || mbi.State != MEM_COMMIT ||
            ((uint16_t)mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0)
            return false;
        p = (const uint8_t*)mbi.BaseAddress + mbi.RegionSize;
    }
    return true;
}

/* these two are found by a byte-by-byte scan instead of the anchor hash */
static bool sig_scanned_bytewise(int idx) { return idx == 0x108 || idx == 0x178; }

static void sig_found_at(ParsedSig* ps, uint64_t rva)
{
    if (ps->found && ps->rva != rva)
        ps->ambiguous = 1;
    ps->found = 1;
    ps->rva = rva;
}

/* only fully masked bytes (ff) are compared */
static bool sig_matches(const ParsedSig* ps, const uint8_t* at)
{
    int i;
    for (i = 0; i < ps->len; i++)
        if (ps->mask[i] == 0xff && at[i] != ps->bytes[i])
            return false;
    return true;
}

/* Finds the module's whole-module signatures in its executable sections. */
static void scan_module(const ModuleInfo* mi, int module)
{
    int idx, s;

    memset(s_sig_heads, 0xff, sizeof s_sig_heads);
    for (idx = 0; idx < FACT_SIG_COUNT; idx++) {
        const FactSignature* fs = &fact_signatures[idx];
        if ((int)fs->kind == module && fs->c == -1 && s_parsed[idx].len > 0 && !sig_scanned_bytewise(idx)) {
            uint32_t h = (s_parsed[idx].key * 0x9e3779b1u) >> 20;
            s_sig_next[idx] = s_sig_heads[h];
            s_sig_heads[h] = idx;
        }
    }

    for (s = 0; s < mi->nsec; s++) {
        const uint8_t* start = (const uint8_t*)(mi->base + mi->sec[s].rva);
        uint64_t size = mi->sec[s].size, pos;
        if (!region_committed(start, size) || size < 4)
            continue;
        for (pos = 0; pos <= size - 4; pos++) {
            uint32_t key = *(const uint32_t*)(start + pos);
            int32_t j;
            for (j = s_sig_heads[(key * 0x9e3779b1u) >> 20]; j >= 0; j = s_sig_next[j]) {
                ParsedSig* ps = &s_parsed[j];
                uint64_t a = (uint64_t)(int64_t)(int32_t)fact_signatures[j].a;
                if (ps->key != key || a > pos || (pos - a) + (uint64_t)(int64_t)ps->len > size)
                    continue;
                if (sig_matches(ps, start + pos - a))
                    sig_found_at(ps, pos - a + mi->sec[s].rva);
            }
        }
    }

    for (idx = 0; idx < FACT_SIG_COUNT; idx++) {
        const FactSignature* fs = &fact_signatures[idx];
        ParsedSig* ps = &s_parsed[idx];
        if ((int)fs->kind != module || fs->c != -1 || ps->len <= 0 || !sig_scanned_bytewise(idx))
            continue;
        for (s = 0; s < mi->nsec; s++) {
            const uint8_t* start = (const uint8_t*)(mi->base + mi->sec[s].rva);
            uint64_t size = mi->sec[s].size, off = 0;
            int32_t a = (int32_t)fs->a;
            if (!region_committed(start, size) || (uint64_t)(int64_t)ps->len > size)
                continue;
            do {
                if (start[off + a] == ps->bytes[a] && sig_matches(ps, start + off))
                    sig_found_at(ps, mi->sec[s].rva + off);
                off++;
            } while (off + (uint64_t)ps->len <= size);
        }
    }
}

/* Reads one value out of a match. *ok = 0 when the match is too short (or a shift count too big). */
static double rule_value(const uint8_t* match, int32_t len, uint64_t rva, int32_t kind, int32_t off,
                         int32_t width, int32_t addend, int* ok)
{
    uint8_t c;
    *ok = 0;
    if ((kind < 5 ? width : 1) + off > len)
        return 0.0;
    *ok = 1;
    c = match[off];
    switch (kind) {
    case VK_MATCH_RVA: return (double)(rva + (uint64_t)(int64_t)off);
    case VK_F32: return (double)*(const float*)(match + off);
    case VK_SIB_SCALE: return (double)(1 << (c >> 6));
    case VK_LEA_FACTOR: return (double)((1 << (c >> 6)) + 1);
    case VK_SHIFT_POW2:
        if (c > 0x1f) {
            *ok = 0;
            return 0.0;
        }
        return (double)(uint32_t)(1u << c);
    default: {
        uint64_t u = 0;
        double v;
        int32_t i;
        for (i = 0; i < width; i++)
            u |= (uint64_t)match[off + i] << ((unsigned)(i * 8) & 63); /* as the x86 shift does */
        v = (double)u;
        if ((unsigned)(kind - 1) < 2 && (unsigned)(width - 1) < 7 && ((u >> (width * 8 - 1)) & 1))
            v -= (double)(int64_t)(1ull << (width * 8)); /* sign-extend */
        if (kind == VK_RIP_TARGET)
            return ((double)addend + (double)rva) + v;
        return v;
    }
    }
}

/* Stores a value read from the game: a second, different read is a conflict and puts the recorded
   value back for good. */
static void fact_set_found(int id, double v)
{
    if (s_fact_status[id] == FACT_CONFLICT)
        return;
    if (s_fact_status[id] == FACT_FOUND && !(g_facts[id] == v)) {
        s_fact_status[id] = FACT_CONFLICT;
        g_facts[id] = fact_recorded[id];
        return;
    }
    s_fact_status[id] = FACT_FOUND;
    g_facts[id] = v;
}

/* Reads every value rule of a found signature. */
static void apply_rules(int idx, uintptr_t module_base)
{
    const FactSignature* fs = &fact_signatures[idx];
    const ParsedSig* ps = &s_parsed[idx];
    const uint8_t* match;
    int64_t k, end;

    if ((int32_t)fs->f <= 0)
        return;
    match = (const uint8_t*)(module_base + ps->rva);
    end = (int64_t)(int32_t)fs->e + (int32_t)fs->f;
    for (k = (int32_t)fs->e; k < end; k++) {
        const ValueRule* r = &value_rules[k];
        int ok = 1;
        if (r->is_u64 == 0) {
            double v;
            if (r->term_count == 0) {
                v = rule_value(match, ps->len, ps->rva, r->kind, r->off, r->width, r->addend, &ok);
                if (!ok)
                    continue;
            } else {
                int mul = terms_multiply(r->term_start);
                int64_t t = r->term_start;
                v = mul ? 1.0 : 0.0;
                if (r->term_count > 0) {
                    do {
                        const RuleTerm* tm = &rule_terms[t++];
                        double x = rule_value(match, ps->len, ps->rva, tm->kind, tm->off, tm->width, tm->addend, &ok);
                        v = mul ? v * x : v + x;
                    } while (t < (int64_t)r->term_start + r->term_count && ok);
                    if (!ok)
                        continue;
                }
            }
            fact_set_found(r->fact, v);
        } else if (r->off + 8 <= ps->len) {
            int id = r->fact;
            uint64_t v;
            if (s_fact_u64_status[id] == FACT_CONFLICT)
                continue;
            v = *(const uint64_t*)(match + r->off);
            if (s_fact_u64_status[id] == FACT_FOUND && g_fact_u64[id] != v) {
                s_fact_u64_status[id] = FACT_CONFLICT;
                v = fact_u64_recorded[id];
            } else {
                s_fact_u64_status[id] = FACT_FOUND;
            }
            g_fact_u64[id] = v;
        }
    }
}

/* hex digit, -1 if none */
static int hex_digit(char c)
{
    if ((uint8_t)(c - '0') < 10) return c - '0';
    if ((uint8_t)(c - 'a') < 6) return c - 'a' + 10;
    if ((uint8_t)(c - 'A') < 6) return c - 'A' + 10;
    return -1;
}

/* Decodes a hex string into out (at most 0x500 bytes): its byte count, or -1 when too long. */
static int32_t hex_decode(const char* hex, uint8_t* out)
{
    int n = (int)strlen(hex), i;
    if (n >= 0xa02)
        return -1;
    for (i = 0; i < n / 2; i++)
        out[i] = (uint8_t)(hex_digit(hex[2 * i]) * 16 + hex_digit(hex[2 * i + 1]));
    return n / 2;
}

/* Re-finds the numeric facts in the running game; 0 when the game's modules cannot be read. */
static int facts_check(void)
{
    ModuleInfo mods[2]; /* 0 game.dll, 1 helldivers2.exe (FactSignature.kind) */
    int32_t done[FACT_SIG_COUNT];
    char text[0x400];
    int idx, k, found = 0, missing = 0, differ = 0, kept = 0, conflicting = 0, progress;
    size_t len;

    memcpy(g_facts, fact_recorded, sizeof g_facts);
    memcpy(g_fact_u64, fact_u64_recorded, sizeof g_fact_u64);
    memset(s_fact_status, 0, sizeof s_fact_status);
    memset(s_fact_u64_status, 0, sizeof s_fact_u64_status);

    if (!module_read((const uint8_t*)s_game_module, &mods[0]) ||
        !module_read((const uint8_t*)s_exe_module, &mods[1])) {
        bh_log("game: the game's modules could not be read");
        return 0;
    }
    s_parsed = calloc(FACT_SIG_COUNT, sizeof(ParsedSig));
    s_sig_next = calloc(FACT_SIG_COUNT, sizeof(int32_t));
    if (s_sig_next == NULL || s_parsed == NULL)
        return 0;

    for (idx = 0; idx < FACT_SIG_COUNT; idx++) {
        ParsedSig* ps = &s_parsed[idx];
        int32_t mask_len;
        ps->len = hex_decode(fact_signatures[idx].sig, ps->bytes);
        mask_len = hex_decode(fact_signatures[idx].mask, ps->mask);
        if (mask_len != ps->len)
            ps->len = -1;
        else if (ps->len > 0 && !sig_scanned_bytewise(idx))
            ps->key = *(const uint32_t*)(ps->bytes + (int32_t)fact_signatures[idx].a);
    }
    scan_module(&mods[0], 0);
    scan_module(&mods[1], 1);

    /* whole-module signatures count when found exactly once */
    for (idx = 0; idx < FACT_SIG_COUNT; idx++) {
        const FactSignature* fs = &fact_signatures[idx];
        if (fs->c == -1 && s_parsed[idx].found && !s_parsed[idx].ambiguous) {
            apply_rules(idx, mods[(int)fs->kind].base);
            found++;
        } else {
            missing += fs->c == -1;
        }
    }

    /* dependent signatures are checked where a found fact points, until a pass resolves nothing */
    memset(done, 0, sizeof done);
    do {
        progress = 0;
        for (idx = 0; idx < FACT_SIG_COUNT; idx++) {
            const FactSignature* fs = &fact_signatures[idx];
            ParsedSig* ps = &s_parsed[idx];
            const ModuleInfo* mi = &mods[(int)fs->kind];
            int s, ok = 0;
            if (fs->c < 0 || done[idx] != 0 || s_fact_status[fs->c] != FACT_FOUND)
                continue;
            done[idx] = 1;
            progress = 1;
            if (ps->len > 0 && mi->nsec > 0) {
                uint64_t rva = (uint64_t)(int64_t)(int32_t)fs->d + fact_as_u64(g_facts[fs->c]);
                for (s = 0; s < mi->nsec; s++) {
                    if (mi->sec[s].rva <= rva && rva + (uint64_t)ps->len <= mi->sec[s].rva + mi->sec[s].size) {
                        if (sig_matches(ps, (const uint8_t*)(mi->base + rva))) {
                            ps->found = 1;
                            ps->rva = rva;
                            apply_rules(idx, mi->base);
                            found++;
                            ok = 1;
                        }
                        break; /* only the first section holding it */
                    }
                }
            }
            if (!ok)
                missing++;
        }
    } while (progress);

    /* float arrays in game.dll's data whose rva a found fact holds */
    for (k = 0; k < 22; k++) {
        const FloatArrayFact* fa = &float_array_facts[k];
        double at = g_facts[fa->src];
        if (s_fact_status[fa->src] == FACT_FOUND && at > 0.0 &&
            (double)(fa->count * 4) + at <= (double)mods[0].image_size) {
            const void* p = (const void*)((uintptr_t)s_game_module + fact_as_u64(at));
            if (rd_ok(p, (size_t)(int64_t)fa->count * 4, 0)) {
                float vals[0x100];
                int i, n = fa->count < 2 ? 1 : fa->count;
                memcpy(vals, p, (size_t)(int64_t)fa->count * 4);
                for (i = 0; i < n; i++)
                    fact_set_found(fa->dst + i, (double)vals[i]);
            }
        }
    }

    for (idx = 0; idx < FACT_COUNT; idx++) {
        if (s_fact_status[idx] == FACT_FOUND)
            differ += !(g_facts[idx] == fact_recorded[idx]);
        kept += s_fact_status[idx] == FACT_KEPT;
        conflicting += s_fact_status[idx] == FACT_CONFLICT;
    }
    for (k = 0; k < FACT_U64_COUNT; k++)
        if (s_fact_u64_status[k] == FACT_FOUND)
            differ += g_fact_u64[k] != fact_u64_recorded[k];
    bh_log("game: %d of %d signatures found, %d not; %d numbers differ from the recorded build, %d keep their recorded value, %d conflicting",
           found, FACT_SIG_COUNT, missing, differ, kept, conflicting);

    len = 0;
    idx = 0;
    do {
        if (s_fact_status[idx] != FACT_FOUND)
            len += (size_t)(int64_t)snprintf(text + len, 0x400 - len, "%s%s%s", len != 0 ? ", " : "", fact_names[idx],
                                             s_fact_status[idx] == FACT_CONFLICT ? " (conflict)" : "");
        if (idx > FACT_COUNT - 2)
            break;
        idx++;
    } while (len < 0x3b0);
    if (len != 0)
        bh_log("game: kept as recorded: %s%s", text, len >= 0x3b0 ? ", ..." : "");

    free(s_parsed);
    free(s_sig_next);
    s_sig_next = NULL;
    s_parsed = NULL;
    return 1;
}

/* Unreferenced: the fact check alone. */
int facts_rescan(void) { return facts_check(); }

/* the bytes look like a hook another mod placed: jmp rel32/rel8, jmp [rip+x], mov rax/r11, imm64 */
static int looks_hooked(const uint8_t* p)
{
    return (p[0] & 0xfd) == 0xe9 || (p[0] == 0xff && p[1] == 0x25) || (p[0] == 0x48 && p[1] == 0xb8) ||
           (p[0] == 0x49 && p[1] == 0xbb);
}

int facts_init(int build_ok)
{
    int slot, failed = 0, hooked = 0;

    s_exe_module = GetModuleHandleA(NULL);
    s_game_module = GetModuleHandleA("game.dll");
    if (!(s_game_module != NULL && s_exe_module != NULL) || facts_check() == 0)
        return 0;

    for (slot = 0; slot < GFN_COUNT; slot++) {
        const GameFunctionFact* gf = &game_function_facts[slot];
        uintptr_t base = gf->flags != 0 ? (uintptr_t)s_exe_module : (uintptr_t)s_game_module;
        uintptr_t fn = fact_as_u64(g_facts[gf->id]) + base;
        const uint8_t* at;
        size_t hex_len, n;
        uint8_t b[8] = {0};

        s_game_fn[slot] = fn;
        hex_len = strlen(gf->sig);
        n = hex_len >> 1;
        if (n == 0)
            continue;
        at = (const uint8_t*)(fn + (intptr_t)(int32_t)gf->extra);
        if (hex_len < 0x1002 && rd_ok(at, n, 0)) {
            uint8_t code[0x800];
            size_t mask_len, i;
            uint32_t diff = 0;
            memcpy(code, at, n);
            mask_len = strlen(gf->mask);
            for (i = 1; i <= n; i++) {
                uint32_t want = (uint32_t)(hex_digit(gf->sig[2 * i - 1]) + hex_digit(gf->sig[2 * i - 2]) * 16);
                uint32_t mask = 0xff;
                if (2 * i <= mask_len)
                    mask = (uint32_t)(hex_digit(gf->mask[2 * i - 2]) * 16 + hex_digit(gf->mask[2 * i - 1]));
                diff = (code[i - 1] ^ want) & mask;
                if (diff != 0)
                    break;
            }
            if (diff == 0)
                continue;
        }
        if ((rd_ok((const void*)fn, 3, 0) && looks_hooked((const uint8_t*)fn)) || (rd_ok(at, 3, 0) && looks_hooked(at))) {
            hooked++;
            continue;
        }
        if (rd_ok(at, 8, 0))
            memcpy(b, at, 8);
        if (failed < 12)
            bh_log("game: %s (+%llx) does not start as expected (%02x %02x %02x %02x %02x %02x %02x %02x)%s", gf->name,
                   (unsigned long long)fact_as_u64(g_facts[gf->id]), b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
                   s_fact_status[gf->id] == FACT_FOUND ? "" : " (not found by its signature)");
        failed++;
    }
    if (hooked != 0)
        bh_log("game: %d game functions are hooked by other mods (fine)", hooked);
    if (failed != 0) {
        bh_log("game: %d of %d game functions could not be confirmed; the mod stays off rather than call the wrong code",
               failed, GFN_COUNT);
        return 0;
    }
    bh_log("game: all %d game functions confirmed", GFN_COUNT);
    s_functions_confirmed = 1;
    return 1;
}
