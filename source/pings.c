/* Beelzebub's Better Hud: the game's comms ring (pings and stratagem calls) and squadmates' ping colours.
 *
 * comms_scan() lists the live messages once a frame for the squad panel (recent pings, called stratagems).
 * pings_frame() follows new stratagem-call messages until the game settles them, then tints their marker
 * brackets in the caller's squad colour (Caller Colours); pings_reset() puts the brackets back. */
#include <string.h>

#include "parts.h"

#define COMMS_MAX 0x80

typedef struct comms_msg {
    uint32_t owner;        /* avatar that sent it */
    uint32_t kind;
    uintptr_t entry;       /* its slot in the ring */
} comms_msg;

static int32_t s_comms_count;
static comms_msg s_comms[COMMS_MAX];

/* the caller colours' bookkeeping (cleared as one block) */
static struct {
    uintptr_t comms;                     /* ring the rest refers to */
    uint32_t seen_last;                  /* ring position read up to */
    uint32_t seen_valid;
    uint32_t pending[COMMS_MAX];         /* call messages not settled yet (ring positions) */
    int32_t pending_count;
    uintptr_t tinted[COMMS_MAX];         /* entries whose brackets we tinted */
    int32_t tinted_count;
} s_calls;                               /* 0x620 */

int comms_ring(uintptr_t* comms, uint32_t* first, uint32_t* last)
{
    *comms = rd_global((uintptr_t)FI(comms_global));
    if (*comms == 0) return 0;
    if (!rd_u32((const void*)(*comms + (uintptr_t)FI(comms_first)), first)) return 0;
    return rd_u32((const void*)(*comms + (uintptr_t)FI(comms_last)), last);
}

void comms_scan(int on)
{
    uintptr_t comms;
    uint32_t first, last;
    s_comms_count = 0;
    if (!on || (comms = rd_global((uintptr_t)FI(comms_global))) == 0 ||
        !rd_u32((const void*)((uintptr_t)FI(comms_first) + comms), &first) ||
        !rd_u32((const void*)((uintptr_t)FI(comms_last) + comms), &last))
        return;
    uint32_t n = (last - first) % ((uint32_t)(int)FI(comms_ring_mask) + 1u);
    uint32_t cap = n < COMMS_MAX ? n : COMMS_MAX;
    for (uint32_t i = 0; i < cap; i++) {
        uintptr_t e = (uintptr_t)FI(comms_stride) * ((uint64_t)(first + i) % (uint64_t)(int64_t)((int)FI(comms_ring_mask) + 1)) +
                      (uintptr_t)FI(comms_at) + comms;
        uint32_t owner, kind;
        float elapsed, lifetime;
        if (!rd_u32((const void*)((uintptr_t)FI(comms_owner) + e), &owner)) return;
        if (!rd_u32((const void*)((uintptr_t)FI(comms_kind) + e), &kind)) return;
        if (!rd_f32((const void*)((uintptr_t)FI(comms_elapsed) + e), &elapsed)) return;
        if (!rd_f32((const void*)((uintptr_t)FI(comms_lifetime) + e), &lifetime)) return;
        if (elapsed < lifetime) {
            s_comms[s_comms_count].owner = owner;
            s_comms[s_comms_count].kind = kind;
            s_comms[s_comms_count].entry = e;
            s_comms_count++;
        }
    }
}

/* the newest live message (not a stratagem call) the avatar sent, or 0 */
uint64_t comms_latest_from(int owner)
{
    uint64_t found = 0;
    int call = (int)FI(comms_call_kind);
    for (int i = 0; i < s_comms_count; i++)
        if ((int)s_comms[i].owner == owner && (int)s_comms[i].kind != call) found = s_comms[i].entry;
    return found;
}

/* the avatar's live stratagem calls, up to max; returns how many */
int comms_calls_from(int owner, uint64_t* out, int max)
{
    int n = 0;
    if (0 < max && 0 < s_comms_count) {
        int call = (int)FI(comms_call_kind);
        uint64_t i = 1;
        const comms_msg* m = s_comms;
        do {
            if ((int)m->owner == owner && (int)m->kind == call) out[n++] = m->entry;
            if ((uint64_t)(int64_t)s_comms_count <= i) return n;
            m++;
            i++;
        } while (n < max);
    }
    return n;
}

/* shows/hides (shown -1: leave) and colours (rgb NULL: leave) the four marker brackets of a message */
void ping_tint(uintptr_t comms, uintptr_t entry, int shown, const float* rgb)
{
    uintptr_t a = (uintptr_t)FI(ping_bracket_a), b = (uintptr_t)FI(ping_bracket_b);
    uintptr_t c = (uintptr_t)FI(ping_bracket_c), d = (uintptr_t)FI(ping_bracket_d);
    uint64_t index = (uint64_t)(entry - ((uintptr_t)FI(comms_at) + comms)) / (uint64_t)F(comms_stride);
    uintptr_t pool = (uintptr_t)FI(ping_pool) + comms + (uintptr_t)FI(ping_pool_stride) * index;
    uintptr_t brackets[4] = {a + pool, b + pool, c + pool, pool + d};
    for (int i = 0; i < 4; i++) {
        if (-1 < shown) GFN(widget_shown_set)(brackets[i], (uint8_t)shown);
        if (rgb != NULL) {
            float rgba[4] = {rgb[0], rgb[1], rgb[2], 1.0f};
            GFN(widget_color_set)(brackets[i], rgba);
        }
    }
}

/* hides the brackets we tinted (their call is settled) and forgets everything */
void pings_reset(void)
{
    for (int i = 0; i < s_calls.tinted_count; i++) {
        uintptr_t e = s_calls.tinted[i];
        uint32_t kind;
        if (rd_u32((const void*)((uintptr_t)FI(comms_kind) + e), &kind) && (int)kind == (int)FI(comms_call_kind) &&
            rd_bit((uintptr_t)FI(comms_flags) + e, (int)(uint32_t)FI(comms_fresh_bit)) == 0) {
            uintptr_t a = (uintptr_t)FI(ping_bracket_a), b = (uintptr_t)FI(ping_bracket_b);
            uintptr_t c = (uintptr_t)FI(ping_bracket_c), d = (uintptr_t)FI(ping_bracket_d);
            uint64_t index = (uint64_t)(e - ((uintptr_t)FI(comms_at) + s_calls.comms)) / (uint64_t)F(comms_stride);
            uintptr_t pool = (uintptr_t)FI(ping_pool_stride) * index + s_calls.comms + (uintptr_t)FI(ping_pool);
            GFN(widget_shown_set)(a + pool, 0);
            GFN(widget_shown_set)(b + pool, 0);
            GFN(widget_shown_set)(c + pool, 0);
            GFN(widget_shown_set)(pool + d, 0);
        }
    }
    memset(&s_calls, 0, sizeof s_calls);
}

void pings_frame(int on)
{
    if (g_game.hud.self_shown == 0) {
        memset(&s_calls, 0, sizeof s_calls);
        return;
    }
    if (on == 0) {
        if ((s_calls.seen_valid | (uint32_t)s_calls.tinted_count) != 0) pings_reset();
        return;
    }
    uintptr_t comms = rd_global((uintptr_t)FI(comms_global));
    uint32_t first, last, pos;
    if (comms == 0 || !rd_u32((const void*)((uintptr_t)FI(comms_first) + comms), &first) ||
        !rd_u32((const void*)((uintptr_t)FI(comms_last) + comms), &last))
        return;
    if (comms == s_calls.comms) {
        pos = s_calls.seen_valid ? s_calls.seen_last : first;
    } else {
        memset((uint8_t*)&s_calls + 8, 0, sizeof s_calls - 8);
        pos = first;
        s_calls.comms = comms;
    }

    /* new messages: a slot being written again is no longer ours to tint */
    if (pos != last) {
        uintptr_t at = (uintptr_t)FI(comms_at), stride = (uintptr_t)FI(comms_stride);
        uint32_t mod = (uint32_t)(int)FI(comms_ring_mask) + 1u;
        do {
            uintptr_t e = (uintptr_t)((uint64_t)pos % (uint64_t)mod) * stride + at + comms;
            for (int i = 0; i < s_calls.tinted_count; i++) {
                if (s_calls.tinted[i] == e) {
                    s_calls.tinted[i] = s_calls.tinted[s_calls.tinted_count - 1];
                    s_calls.tinted_count--;
                    i--;
                }
            }
            if (s_calls.pending_count < COMMS_MAX) s_calls.pending[s_calls.pending_count++] = pos;
            pos = (pos + 1) % mod;
        } while (pos != last);
    }
    s_calls.seen_last = last;
    s_calls.seen_valid = 1;

    /* pending calls: keep the fresh ones, tint the settled ones once */
    int kept = 0;
    for (int j = 0; j < s_calls.pending_count; j++) {
        uint32_t mod = (uint32_t)(int)FI(comms_ring_mask) + 1u;
        if ((s_calls.pending[j] - first) % mod >= (last - first) % mod) continue; /* left the ring */
        uintptr_t e = (uintptr_t)FI(comms_stride) * ((uint64_t)s_calls.pending[j] % (uint64_t)mod) +
                      (uintptr_t)FI(comms_at) + comms;
        uint32_t kind;
        if (!rd_u32((const void*)((uintptr_t)FI(comms_kind) + e), &kind) || (int)kind != (int)FI(comms_call_kind))
            continue;
        int fresh = rd_bit((uintptr_t)FI(comms_flags) + e, (int)(uint32_t)FI(comms_fresh_bit));
        if (fresh < 0) continue;
        if (fresh != 0) {
            s_calls.pending[kept++] = s_calls.pending[j];
            continue;
        }
        float elapsed, lifetime;
        uint32_t owner;
        if (!rd_f32((const void*)((uintptr_t)FI(comms_elapsed) + e), &elapsed) ||
            !rd_f32((const void*)((uintptr_t)FI(comms_lifetime) + e), &lifetime) || !(elapsed < lifetime) ||
            !rd_u32((const void*)((uintptr_t)FI(comms_owner) + e), &owner))
            continue;
        uintptr_t players = rd_global((uintptr_t)FI(roots_player_manager_rva));
        uint32_t player = 0xffffffffu;
        if (players == 0) continue;
        GFN(player_of_avatar)(players, &player, owner);
        if (player == 0xffffffffu || player == g_game.hud.local_invalid) continue;
        uint64_t id = rd_u64_or0((const void*)GFN(player_record)(0, player));
        if (id == 0 || id == game_local_stratagem_key()) continue;
        float rgba[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        if (GFN(player_colour)(0, rgba, id) == 0) continue;
        ping_tint(comms, e, 1, rgba);
        if (s_calls.tinted_count < COMMS_MAX) s_calls.tinted[s_calls.tinted_count++] = e;
    }
    s_calls.pending_count = kept;
}
