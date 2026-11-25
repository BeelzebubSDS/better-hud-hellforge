/* The game's own Lua engine for translated mods: the `stingray` global (Unit, World, Gui, Vector3, ...) through the
 * game's LuaJIT (lua51.dll), and the game's Lua `update` / `shutdown` as the bottom of the mod's update chain.
 *
 * WHY. The Bingus Lua addons ran inside the game's Lua state: they wrapped the global `update` the engine calls every
 * frame, and called the engine's script API (stingray.Unit.set_local_rotation, World.create_screen_gui, ...) for what
 * game memory alone can't do. HellForge runs no Lua, but the game itself still does: its scripts run in lua51.dll.
 * This bridge finds that Lua state, wraps its global `update` and `shutdown` with C functions (as Bingus Shared Loader
 * wrapped them in Lua), and gives the translated code a `stingray` table whose functions call the real engine. So the
 * translated update chain runs where the original's ran (inside the game's Lua update, before and after the game's
 * own), and every engine call is made from inside that Lua C function, on the thread and at the moment the engine
 * expects script calls.
 *
 * VALUES. Engine values cross as tm values: nil, booleans, numbers and strings as themselves; tables the engine
 * returns (World.units(world)) as tm tables (copied); everything else (units, worlds, guis, vectors, quaternions:
 * light or full userdata, LuaJIT cdata) as "userdata" (TV_RAW handles; the same engine object is always the same
 * handle, so == and table keys work as in Lua). A namespace table (stingray.Unit) is a tm table whose fields read
 * the engine's on first use. Calling a table as the original did (Vector3(x, y, z), Color(...)) is
 * tm_call(tm_engine_callable(t), ...). An engine error raises a tm error with the engine's message, so the original's
 * pcall(U.node, u, name) works unchanged.
 *
 * WHEN. Engine values and calls are only valid while the game's Lua update (or shutdown) is running, i.e. inside
 * the host's update/shutdown callbacks below and everything they call. Anywhere else an engine call raises
 * "the game engine is only reachable during the game's update".
 *
 * SEVERAL DLLs. Every mod DLL of the process built with this bridge (any build, any load order) shares ONE hub: the
 * first DLL to start the bridge creates it and publishes it in the process environment variable TM_ENGINE_HUB_ENV
 * ("<pid>:<address>", checked against the process id, as HD2_MOD_OPTIONS_v1); the others find it and register with
 * it. Only the hub hooks lua51.dll (lua_pcall, or its loaders: see "starting the bridge") and only it wraps the game's `update` / `shutdown` (one wrapper each; a new
 * function the game sets is wrapped again; the hub never wraps one of its own wrappers). Each frame the hub's wrapper
 * runs the registered DLLs nested, in registration order (HellForge's load order, i.e. the order of the DLLs' first
 * game-thread frames): DLL 1's host callback runs its chain; the bottom of that chain (tm_engine_game_update(), the
 * original's `previous_update(...)`) runs DLL 2's host callback with the arguments it was given, ..., and the bottom
 * of the last DLL's chain is the game's own update. So every DLL's "before" parts run before the game's update and its
 * "after" parts after it, as when the Bingus addons wrapped one Lua `update` in turn (the first DLL is the outermost
 * wrapper). The game's own update runs exactly once per frame:
 *   - a DLL whose chain fails (logged in that DLL's log) before its bottom: the hub runs the rest (the following
 *     DLLs, then the game) itself, with the arguments that DLL was given (a chain that returns normally without
 *     calling its bottom skips the rest, as a Lua wrapper that does not call previous_update; nothing else does);
 *   - a bottom called a second time in the same frame runs nothing and returns no results (harmless);
 *   - a DLL whose tm_engine_disable() fired, or that has no host, is skipped (the next one runs in its place);
 *   - an error of the game's own update reaches each DLL's chain as the error of its `previous_update(...)` call (as
 *     in Lua) and, unless a chain caught it, is raised again in the game's Lua, as without the mods.
 * A DLL's tm runtime errors never cross into another DLL (each host runs inside its own tm_pcallc; the hub's ABI is
 * plain C over the Lua stack). The hub's code lives in the DLL that created it (HellForge never unloads a mod that
 * stayed loaded). A DLL built before the hub (its own lua_pcall hook and update wrapper) does not take part: rebuild
 * every engine mod with this runtime. */
#ifndef TM_ENGINE_H
#define TM_ENGINE_H
#include <stddef.h>
#include "tm.h"

typedef struct lua_State lua_State;
typedef int (*tm_lua_cfunction)(lua_State*);

/* The Lua 5.1 / LuaJIT C API functions the bridge uses (from lua51.dll, or linked in tests). */
typedef struct tm_lua_api
{
    int (*gettop)(lua_State*);
    void (*settop)(lua_State*, int);
    void (*pushvalue)(lua_State*, int);
    int (*type)(lua_State*, int);
    int (*toboolean)(lua_State*, int);
    double (*tonumber)(lua_State*, int);
    const char* (*tolstring)(lua_State*, int, size_t*);
    void* (*touserdata)(lua_State*, int);
    const void* (*topointer)(lua_State*, int);
    void (*pushnil)(lua_State*);
    void (*pushboolean)(lua_State*, int);
    void (*pushnumber)(lua_State*, double);
    void (*pushlstring)(lua_State*, const char*, size_t);
    void (*pushlightuserdata)(lua_State*, void*);
    void (*pushcclosure)(lua_State*, tm_lua_cfunction, int);
    void (*getfield)(lua_State*, int, const char*);
    void (*setfield)(lua_State*, int, const char*);
    void (*gettable)(lua_State*, int);
    void (*rawgeti)(lua_State*, int, int);
    void (*createtable)(lua_State*, int, int);
    void (*rawset)(lua_State*, int);
    int (*next)(lua_State*, int);
    int (*pcall)(lua_State*, int, int, int);
    int (*error)(lua_State*);
    int (*ref)(lua_State*, int);
    int (*checkstack)(lua_State*, int);
    void (*rawget)(lua_State*, int);
} tm_lua_api;

/* The host's frame callbacks: run the mod's update (or shutdown) chain with the game's arguments. They are called
 * from inside the game's Lua update/shutdown and must not raise (catch with tm_pcall); return the number of results
 * written to rets, or -1 with the error value in *err (it is raised in the game's Lua, as an error from the original
 * chain would have been). */
typedef int (*tm_engine_frame)(int argc, const tv* argv, tv* rets, tv* err);

/* 1 when the Lua API is complete. Call once, before tm_engine_install. */
int tm_engine_attach(const tm_lua_api* api);
void tm_engine_set_host(tm_engine_frame update, tm_engine_frame shutdown);
/* Wraps the global update/shutdown of L's Lua state and publishes `stingray` in the tm globals. L must be a state
 * the caller may use right now (a C function's own state, or one about to be called by the engine). Returns 1 when
 * the global update was there and is now wrapped (again, if the game replaced it), 0 when there is no update yet. */
int tm_engine_install(lua_State* L);
int tm_engine_installed(void);                /* the game's update is wrapped (by the hub) and this DLL takes part */
int tm_engine_check(lua_State* L);            /* 1 when installed (re-wraps a new global update the game set) */
int tm_engine_in_frame(void);                 /* inside the game's update/shutdown right now (this DLL's frame) */
void tm_engine_disable(void);                 /* this DLL runs without the engine: never installs, the hub skips it */
unsigned long tm_engine_frames(void);         /* how many times this DLL's update host ran */
/* The bottom of the mod's update chain (the original's `previous_update(...)`), called with the arguments given: the
 * rest of the hub's chain, i.e. the next DLL's host and in the end the game's own Lua update (and shutdown; a no-op
 * when the game has none). Its results are the game's (passed back up through the DLLs below). A second call in one
 * frame runs nothing and returns nothing. */
tv tm_engine_game_update(void);
tv tm_engine_game_shutdown(void);
/* The function a table value is called with (Vector3(x, y, z)): a function value as itself, an engine table's
 * __call; raises "attempt to call a <type> value" otherwise. */
tv tm_engine_callable(tv v);
int tm_engine_is_handle(tv v);                /* an engine object (userdata) */
const char* tm_engine_last_error(void);       /* why tm_engine_attach/install failed, for the log */

/* ---- Lua-facing tables: the game's Lua calling tm code (Universal Mod Menu's ModOptionsMenu for Lua mods) --------
 * tm_engine_lua_publish(L, name, table) sets the global `name` of L's Lua (raw) to a new plain Lua table: every field of
 * `table` whose key is a string, its value copied (tables deep, as engine values cross), and every function field a C
 * closure that calls the tm function. A call converts its Lua arguments (nil, booleans, numbers, strings, tables deep
 * to 4 levels, a Lua function as a tm function that calls it with the game's lua_pcall), runs the tm function inside
 * tm_pcallc and returns its results to Lua; a tm error is raised as a Lua error (a string) only after the tm side has
 * unwound. A Lua function handed over this way can be called from tm code while a call from that Lua is running, while
 * this DLL's frame runs (the game's update) or inside another DLL's frame; anywhere else the call raises "the game
 * engine is only reachable during the game's update" in tm code (where the caller's pcall sees it), never in the
 * game. The Lua table is an ordinary table: Lua code may replace its fields (a wrapper around register_option).
 * Returns 1 when published. Call it only where L may be used now (the hub's lua_pcall detour, a frame, a call from L).
 * tm_engine_lua_global(L, name): 0 absent (nil), 1 a table this DLL published, 2 another table, 3 another value.
 * tm_engine_lua_caller(): while a call from Lua into a published function runs, the Lua frames that called it as
 * debug.getinfo(level, 'S') reports them through the game's own debug library, nearest first ({source, what} per
 * level, from the caller of the published function up to 39 levels), or nil (no such call, no debug library). */
int tm_engine_lua_publish(lua_State* L, const char* name, tv table);
int tm_engine_lua_global(lua_State* L, const char* name);
tv tm_engine_lua_caller(void);
/* rawget(_G, keys[0])[keys[1]]...: the value at the end of the path in L's Lua (converted as engine values cross), or
 * nil when a step is not a table. Raw reads, protected. */
tv tm_engine_lua_path(lua_State* L, int n, const char* const* keys);
/* The hub's lua_pcall detour (only in the DLL that created the hub) calls fn(L) on the game thread before each
 * lua_pcall it sees, ahead of the bridge's own install (on the loader route: before each loader call on the game's
 * state, and at each HellForge game-thread tick): a mod that must put something into the game's Lua before the
 * game's scripts run (UMM's ModOptionsMenu, before Bingus Shared Loader starts its addons) does it there. fn must be
 * cheap (it runs on every pcall), restore L's stack top and never raise. */
typedef void (*tm_engine_state_fn)(lua_State* L);
void tm_engine_on_lua_state(tm_engine_state_fn fn);
/* the Lua state a published function is being called from right now, else NULL */
lua_State* tm_engine_lua_calling(void);
/* the game's Lua state while this DLL's frame runs (the game's update), else NULL */
lua_State* tm_engine_frame_state(void);

/* ---- the hub's ABI (version 1; append-only: a later version only adds fields at the end, `size` says which) -------- */
#define TM_ENGINE_HUB_ENV "HD2_TM_ENGINE_HUB_v1"
#define TM_ENGINE_HUB_MAGIC 0x4255484dU /* "MHUB" */
#define TM_ENGINE_HUB_VERSION 1
#define TM_ENGINE_HUB_MAXCLIENTS 32
enum { TM_HUB_CLIENT_OFF = 1 };        /* tm_hub_client.flags: skip this DLL (its tm_engine_disable fired) */
enum { TM_HUB_Q_INSTALLED = 1, TM_HUB_Q_IN_FRAME, TM_HUB_Q_IN_GAME, TM_HUB_Q_CLIENTS, TM_HUB_Q_GAME_FAILED };

typedef struct tm_hub_client tm_hub_client;
/* One per DLL, in that DLL's static data (it stays valid for the session). */
struct tm_hub_client
{
    uint32_t size;          /* sizeof(tm_hub_client) as the registering DLL knows it */
    uint32_t flags;         /* TM_HUB_CLIENT_*, written by the DLL at any time */
    const char* name;       /* for the hub's log lines */
    /* Runs the DLL's frame (update, or shutdown when `shutdown`) inside the game's Lua function. The arguments are
     * L[base+1 .. top]; the DLL must not change the stack below base. Returns the number of results, which are the
     * top values of the stack; or -1 with the game's own error message at the top when the game's own function
     * raised and the DLL's chain did not catch it; or -2 when the DLL's chain failed (the DLL logged it): if it had
     * not called its bottom yet, the hub runs the rest of the chain itself. Its chain's bottom calls
     * hub->down(self, ...). Must never raise (no Lua error, no longjmp out). */
    int (*frame)(tm_hub_client* self, lua_State* L, int shutdown, int base);
    void* user;
    int32_t index;          /* written by the hub: the DLL's position (0-based registration order) */
    uint32_t reserved;
};

typedef struct tm_engine_hub
{
    uint32_t magic;         /* TM_ENGINE_HUB_MAGIC */
    uint32_t version;       /* TM_ENGINE_HUB_VERSION of the creating DLL's build */
    uint32_t size;          /* sizeof(tm_engine_hub) of the creating DLL's build */
    uint32_t pid;
    /* registers a client (once; again returns its index); -1 when full */
    int (*add)(tm_hub_client* client);
    /* The rest of the chain below `self`: the next enabled DLL's frame, or after the last one the game's own function.
     * Arguments L[base+1 .. top]; results as for tm_hub_client.frame (count: the top values; or -1 with the game's
     * error message at the top). A second call for the same client in one frame runs nothing and returns 0. */
    int (*down)(tm_hub_client* self, lua_State* L, int shutdown, int base);
    /* Wraps L's global update/shutdown when they are functions that are not the hub's wrappers (protected: any Lua
     * error stays inside). L must be usable right now. Returns 1 when the game's update is wrapped. */
    int (*install)(lua_State* L);
    long long (*query)(int what); /* TM_HUB_Q_*: installed / in a frame / in the game's function / clients / ... */
    /* the unhooked lua_pcall (every DLL's own Lua calls use it, so they skip the hub's detour); NULL off Windows */
    int (*real_pcall)(lua_State*, int, int, int);
    unsigned long game_thread;
    /* the game's Lua state while the hub's frame runs (any DLL's engine values work then), else NULL */
    lua_State* (*frame_state)(void);
    uint32_t reserved;
    /* (size >= offsetof(tick) + sizeof tick) HellForge's game-thread tick, from any DLL (tm_engine_tick): the loader
     * route's install and re-checks run there; a no-op on the lua_pcall route. NULL in a hub without it. */
    void (*tick)(void);
} tm_engine_hub;
/* The process's hub (finds it, or creates it with this DLL's code); NULL before tm_engine_attach. */
const tm_engine_hub* tm_engine_hub_get(void);

/* ---- starting the bridge ----------------------------------------------------------------------------------------
 * The DLL that creates the hub hooks lua51.dll to see the game's main Lua state on the game thread (a later DLL hooks
 * nothing: the hub serves every DLL). Two routes, logged in the creating DLL's log:
 *   lua_pcall  (the usual one) lua_pcall's detour sees every call: the state, the early publish (tm_engine_on_lua_state)
 *              and the install and its re-checks, all from there.
 *   loaders    when lua_pcall can't be hooked (another mod, e.g. Pick your Bots, hooked it first: HellForge's hook
 *              refuses a second hook of one function): lua51.dll's loaders (luaL_loadbuffer, luaL_loadbufferx,
 *              lua_load, lua_loadx: whichever it exports and HellForge can hook; the engine loads every script, Bingus
 *              Shared Loader's patch and its addons included, through one of them). The first loader call on the main
 *              thread of a state with a global `stingray` table names the game's state and its Lua thread; each loader
 *              call on that state (outermost, on that thread, outside the bridge's own calls) runs the early publish and,
 *              once there is a global update, the install. The install and its re-checks then run from HellForge's
 *              game-thread tick (tm_engine_tick, through the hub from any DLL), only when the tick runs on the game's
 *              Lua thread, outside the hub's frame and the bridge's own calls.
 * hook is HellForge's hook(mod, target, detour, &original), 1 when hooked. Returns 1 when the bridge is set up. */
typedef int (*tm_engine_hookfn)(void* user, void* target, void* detour, void** original);
typedef struct tm_engine_entries
{
    void* pcall;                               /* lua_pcall */
    void* loadbuffer;                          /* luaL_loadbuffer (NULL: not exported); the same for the rest */
    void* loadbufferx;                         /* luaL_loadbufferx */
    void* load;                                /* lua_load */
    void* loadx;                               /* lua_loadx */
    int (*pushthread)(lua_State*);             /* lua_pushthread (the loader route's main-thread check) */
} tm_engine_entries;
/* game_thread_id 0: early (HellForge's HF_EVENT_GAME_LOADED, before the game's scripts start; the first thread seen
 * with the game's state is the game thread until a later start names it) */
int tm_engine_start(const tm_lua_api* api, const tm_engine_entries* entries, tm_engine_hookfn hook, void* user,
                    unsigned long game_thread_id);
/* HellForge's game-thread tick (call it from an on_game_thread callback, every frame): the loader route's install and
 * re-checks. Cheap; a no-op on the lua_pcall route. */
void tm_engine_tick(void);
/* how this DLL reaches the game's Lua: "lua_pcall", "loaders", "another DLL's hub", or "" (not started) */
const char* tm_engine_route(void);

#ifdef _WIN32
/* tm_engine_start with the game's lua51.dll (its exports resolved here). */
int tm_engine_start_win(tm_engine_hookfn hook, void* user, unsigned long game_thread_id);
/* As tm_engine_start_win, but early (HellForge's HF_EVENT_GAME_LOADED, before the game's scripts start), when the game
 * thread is not known yet: the hub takes the first thread it sees with the game's state as the game thread, until a
 * later tm_engine_start_win names it. Returns 1 when lua_pcall or a loader is hooked (or another DLL's hub serves). */
int tm_engine_start_early_win(tm_engine_hookfn hook, void* user);
#endif
#endif
