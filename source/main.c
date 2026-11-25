/* Beelzebub's Better Hud: the HellForge entry point and the game-thread frame.
 *
 * START. hellforge_mod_init (SDK 7 or newer) finds the .ini (%LOCALAPPDATA%\Beelzebub\BetterHud, copied there from the
 * mods folder's beelzebubs-better-hud.ini the first time), reads the settings and waits for game.dll
 * (HF_EVENT_GAME_LOADED); then it joins the shared game-thread tick (tm_tick.h).
 *
 * WHERE IT RUNS. The engine bridge (tm_engine.h) wraps the game's Lua `update`, and the HUD's
 * frame runs inside it, before the game's update (reads, the 3D HUD, the markers) and after it. It stays off when
 * a conflicting HUD mod runs in the same game (both draw over the same HUD), when the game build's facts do not check out, or when
 * the game's Lua update never comes. A part that fails stops the HUD for the session (the game's HUD is put back). */
#include <ctype.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "bhud.h"
#include "frame.h"
#include "game.h"
#include "markers_world.h"
#include "settings.h"
#include "hellforge_mod.h"
#include "tm.h"
#include "tm_engine.h"
#include "tm_host.h"
#include "tm_tick.h"

static const HfApi* hf;
static HfMod* hmod;
static int g_buildOk;            /* HellForge's game build is the one this mod was made for */

static void HostLog(const char* line) { hf->log(hmod, "%s", line); }

/* (the runtime's hook for a host that sets it up; nothing to do here) */
void tm_init_runtime(void) {}

/* ---- the frame ------------------------------------------------------------------------------------------------------ */
enum { WAITING, RUNNING, OFF };
static int g_state = WAITING;
static char g_stopped;           /* a part failed: the HUD is off for the session */
static DWORD g_gameThread;
static double g_waited;          /* seconds without the game's Lua update */

/* the game's update arguments, for the parts */
typedef struct FrameArgs
{
    int argc;
    const tv* argv;
    tv* rets;
    int32_t first, second;       /* (0, 1: unused by the parts) */
    tv err;
} FrameArgs;

/* runs one part of the frame protected; the first failure stops the HUD (logged) */
static void Guarded(void (*part)(void* user), void* user, const char* what)
{
    tv err;
    if (g_stopped) return;
    if (tm_pcallc(part, user, &err)) return;
    tv text = tm_tostring(err);
    bh_log("stopped: %s failed: %s. The game's HUD is left as it is now; restart the game to try again.", what,
           tm_cstror(text, "?"));
    g_stopped = 1;
    tm_pcallc(bh_shutdown, NULL, &err);
}

/* before the game's update: the frame with the game's dt (its update's first argument, 1/60 when there is none) */
static void FrameBefore(void* user)
{
    const FrameArgs* a = user;
    double dt = 0.016666666666666666;
    if (a->argc > 0 && a->argv[0].t == TV_NUM) dt = a->argv[0].n;
    float f = 1.0 > dt ? (float)dt : 0.016666668f;
    if (!(dt > 0.0)) f = 0.016666668f;
    bh_frame(f);
}

static void FrameAfter(void* user)
{
    (void)user;
    bh_frame_nothing();
}

static int RunFrame(int argc, const tv* argv, tv* rets, tv* err)
{
    FrameArgs a = {argc, argv, rets, 0, 1, NIL};
    int n;
    tm_gc_step();
    rd_frame_begin();
    Guarded(FrameBefore, &a, "the frame before the game's update");
    int ok = tm_pcall(tm_engine_game_update(), argc, argv, rets, &n);
    Guarded(FrameAfter, &a, "the frame after the game's update");
    if (!ok)
    {
        *err = rets[0];
        return -1;
    }
    return n;
}

static int PassThrough(tv f, int argc, const tv* argv, tv* rets, tv* err)
{
    int n;
    if (!tm_pcall(f, argc, argv, rets, &n))
    {
        *err = rets[0];
        return -1;
    }
    return n;
}

/* The engine bridge's update host: the first frame checks for a conflicting HUD mod and the game build, then the
 * HUD runs every frame. */
static int HostUpdate(int argc, const tv* argv, tv* rets, tv* err)
{
    if (g_state == RUNNING) return RunFrame(argc, argv, rets, err);
    if (g_state == WAITING)
    {
        const char* other = NULL;
        if (GetModuleHandleA("hd2_hud_plus.dll"))
            other = "the HellForge port of HD2 HUD+";
        else
        {
            lua_State* L = tm_engine_frame_state();
            if (L)
            {
                const char* const keys[3] = {"package", "loaded", "mods/hd2_hud/hd2_hud_plus"};
                if (tm_truthy(tm_engine_lua_path(L, 3, keys))) other = "HD2 HUD+ (Lua)";
            }
            if (!other)
            {
                if (facts_init(g_buildOk))
                {
                    bh_log_started();
                    g_state = RUNNING;
                    return RunFrame(argc, argv, rets, err);
                }
                bh_log("this game build is not the one Beelzebub's Better Hud was made for; it stays off");
            }
        }
        if (other)
            bh_log("%s is running in this game too; Beelzebub's Better Hud stays off. Turn one of them off.", other);
        g_state = OFF;
    }
    return PassThrough(tm_engine_game_update(), argc, argv, rets, err);
}

/* the game's shutdown: the HUD puts back what it changed first */
static int HostShutdown(int argc, const tv* argv, tv* rets, tv* err)
{
    tv e;
    if (g_state == RUNNING)
    {
        g_state = OFF;
        if (!g_stopped) tm_pcallc(bh_shutdown, NULL, &e);
        g_stopped = 1;
    }
    return PassThrough(tm_engine_game_shutdown(), argc, argv, rets, err);
}

/* the same without the state (unused) */
int bh_host_shutdown_stopped(int argc, const tv* argv, tv* rets, tv* err)
{
    tv e;
    if (!g_stopped) tm_pcallc(bh_shutdown, NULL, &e);
    g_stopped = 1;
    return PassThrough(tm_engine_game_shutdown(), argc, argv, rets, err);
}

static int HookAdapter(void* user, void* target, void* detour, void** original)
{
    (void)user;
    return hf->hook(hmod, (uintptr_t)target, detour, original) == 0;
}

/* HellForge's game-thread tick: starts the engine bridge, then waits up to 60 s for the game's Lua update */
static void Frame(HfMod* mod, float dt, void* user)
{
    (void)mod, (void)user;
    if (!g_gameThread)
    {
        g_gameThread = GetCurrentThreadId();
        tm_engine_set_host(HostUpdate, HostShutdown);
        if (!tm_engine_start_win(HookAdapter, NULL, g_gameThread))
        {
            bh_log("engine bridge: %s; Beelzebub's Better Hud needs the game's Lua update and stays off",
                   tm_engine_last_error());
            g_state = OFF;
            tm_tick_leave(Frame, NULL);
            return;
        }
        bh_log("engine bridge: waiting for the game's Lua update");
    }
    tm_engine_tick();
    if (g_state == WAITING && !tm_engine_frames())
    {
        g_waited += dt > 0 && dt < 1 ? dt : 0.016666666666666666;
        if (g_waited > 60.0)
        {
            bh_log("engine bridge: the game's Lua update %s within 60 s; Beelzebub's Better Hud stays off",
                   tm_engine_installed() ? "was wrapped but never ran" : "was not found");
            g_state = OFF;
            tm_engine_disable();
        }
    }
}

static void GameLoaded(HfMod* mod, HfEvent event, void* user)
{
    (void)event, (void)user;
    if (!tm_tick_join(hf, mod, Frame, NULL, "Beelzebub's Better Hud"))
        hf->log(mod, "no game-thread tick yet; the HUD starts when the shared tick gets HellForge's slot");
}

/* ---- HellForge's progression block (unused) ------------------------------------------------------------------------
 * HellForge moves the game's catalogue (the progression block, vanilla at +0x1CE0 with 4096 items) to a larger copy;
 * this maps a vanilla offset into it. */
static int s_catState;           /* 0 not read, 1 vanilla, 2 moved, -1 neither */
static uint32_t s_catBlock, s_catItems;

uint32_t bh_catalogue_offset(uint32_t off)
{
    uintptr_t game = game_rva(0);
    if (game && s_catState != 2)
    {
        uint32_t disp = *(const uint32_t*)(game + 0x62c4b8);   /* the count's disp32 */
        uint32_t items = *(const uint32_t*)(game + 0x107ea51); /* the item cap's imm32 */
        s_catState = 1;
        if (items != 0x1000 || disp != 0x1ce0)
        {
            s_catState = -1;
            if (disp > 0x1ce0 && !(disp & 0xf) && items - 0x1001 < 0xff000 && !(items & 0xf))
            {
                s_catState = 2;
                s_catBlock = disp;
                s_catItems = items;
            }
        }
    }
    if (off < 0x1ce0 || s_catState != 2) return off;
    uint32_t rel = off - 0x1ce0;
    if (rel >= 0xd4070) return off;
    uint32_t base;
    int32_t back;
    if (rel < 4) base = s_catBlock, back = 0;
    else if (rel < 0xb8004) base = s_catBlock + 4, back = -4;
    else if (rel < 0xd0004) base = s_catBlock + s_catItems * 0xb8 + 4, back = -0xb8004;
    else if (rel < 0xd0064) base = s_catBlock + s_catItems * 0xd0 + 4, back = -0xd0004;
    else if (rel < 0xd0068) base = s_catBlock + s_catItems * 0xd0 + 0x64, back = -0xd0064;
    else if (rel < 0xd4068) base = s_catBlock + s_catItems * 0xd0 + 0x68, back = -0xd0068;
    else if (rel < 0xd406c) base = s_catItems * 0xd4 + s_catBlock + 0x68, back = -0xd4068;
    else base = s_catItems * 0xd4 + s_catBlock + 0x6c, back = -0xd406c;
    return rel + (uint32_t)back + base;
}

/* ---- the entry point ------------------------------------------------------------------------------------------------ */
HF_MOD_EXPORT int hellforge_mod_init(const HfApi* api, HfMod* mod)
{
    char mods[0x30c], folder[0x30c], path8[0x34c], ini[0x34c];
    wchar_t dir[0x144], wini[0x164], appdata[0x104], wold[0x34c];

    hf = api, hmod = mod;
    if (api->version < 7 || api->size < offsetof(HfApi, game_state) + sizeof(void*)) /* (0x180) */
    {
        api->log(mod, "Beelzebub's Better Hud needs HellForge's mod SDK 7 or newer (this loader has %u)", api->version);
        return 1;
    }
    tm_host.log = HostLog;
    bh_set_log(HostLog);
    tm_rt_attach(BHUD_ID);

    /* the mods folder: the mod's folder up to "\mods", else its parent */
    snprintf(folder, sizeof folder, "%s", api->mod_folder(mod));
    for (char* q = folder; *q; q++)
        if (*q == '/') *q = '\\';
    snprintf(path8, sizeof folder, "%s", folder);
    for (char* q = path8; *q; q++) *q = (char)tolower((unsigned char)*q);
    char* at = strstr(path8, "\\mods\\");
    if (at) folder[at - path8 + 5] = 0;
    else
    {
        char* slash = strrchr(folder, '\\');
        if (slash) *slash = 0;
    }
    snprintf(mods, sizeof mods, "%s", folder);
    snprintf(path8, sizeof path8, "%s\\beelzebubs-better-hud.ini", mods);

    /* the .ini lives in %LOCALAPPDATA%\Beelzebub\BetterHud (the mods folder's one is copied there once) */
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", appdata, 0x104);
    if (n == 0 || n >= 0x104)
        snprintf(ini, sizeof ini, "%s", path8);
    else
    {
        swprintf(dir, 0x144, L"%ls\\Beelzebub", appdata);
        CreateDirectoryW(dir, NULL);
        swprintf(dir, 0x144, L"%ls\\Beelzebub\\BetterHud", appdata);
        CreateDirectoryW(dir, NULL);
        swprintf(wini, 0x164, L"%ls\\beelzebubs-better-hud.ini", dir);
        MultiByteToWideChar(CP_UTF8, 0, path8, -1, wold, 0x34c);
        if (GetFileAttributesW(wini) == INVALID_FILE_ATTRIBUTES && GetFileAttributesW(wold) != INVALID_FILE_ATTRIBUTES)
            CopyFileW(wold, wini, TRUE);
        WideCharToMultiByte(CP_UTF8, 0, wini, -1, ini, 0x34c, NULL, NULL);
    }
    settings_load(ini);
    calls_file_set_path(ini);

    const char* build = api->build_id ? api->build_id() : NULL;
    const char* note;
    if (build)
    {
        g_buildOk = strcmp(build, "25480438") == 0;
        note = g_buildOk ? "" : " (not the build this mod was made for)";
    }
    else
    {
        g_buildOk = 0;
        note = " (not the build this mod was made for)";
        build = "?";
    }
    api->log(mod, "Beelzebub's Better Hud %s; HellForge build %s%s", BHUD_VERSION, build, note);
    return api->on(mod, HF_EVENT_GAME_LOADED, GameLoaded, NULL);
}
