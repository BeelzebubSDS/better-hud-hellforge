/* Beelzebub's Better Hud: the start-up line and the per-frame driver that runs every part in order. */
#include "frame.h"
#include "hud3d.h"
#include "markers_world.h"

static uint8_t s_frame_active; /* the parts ran last frame (so they are hidden once when it stops) */

void bh_log_started(void)
{
    bh_log("Beelzebub's Better Hud %s started", BHUD_VERSION);
}

void bh_frame(float dt)
{
    bool wanted;
    BhSelfPanel snap;
    int wheel_open;
    bool wheel_only;

    settings_frame();
    wanted = true;
    if (!hud3d_any_enabled())
        wanted = parts_frame_wanted();
    game_read_hud(wanted);

    if (!wanted || g_game.hud.in_mission != 1) {
        if (s_frame_active == 1) {
            hud3d_hide();
            parts_reset_all();
        }
        s_frame_active = 0;
        return;
    }
    s_frame_active = 1;
    if (g_game.hud.self_shown == 0) {
        hud3d_hide();
        parts_reset_all();
        return;
    }
    game_read_local_player();
    game_read_seat();
    game_read_diver(1, 1);
    game_read_diver_actions();
    game_read_wielded();
    game_weapon_reset();
    game_read_weapon();
    game_read_weapon_axes(1);
    game_read_charge();
    game_read_grenade(1);
    game_read_reload();
    game_read_self_panel(&snap);
    game_read_arc(snap.no_ammo, g_game.weapon.fire_count);
    parts_squad_frame(&snap);
    wheel_open = parts_list_state();
    wheel_only = parts_list_shown();
    hud3d_frame(&snap, wheel_open, wheel_only);
    parts_world_frame(&snap);
}

void bh_frame_nothing(void)
{
}

void bh_shutdown(void* user)
{
    (void)user;
    hud3d_hide();
    parts_reset_all();
    parts_release_all();
}
