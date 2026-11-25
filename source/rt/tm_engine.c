/* The game's Lua engine for translated mods (tm_engine.h).
 *
 * SAFETY RULES (each is there because breaking it crashes the game):
 *   - No tm error (longjmp) ever crosses a Lua C frame, and no Lua error crosses a tm frame. Every entry from the game's
 *     Lua into tm code (the update/shutdown wrappers) runs the tm work inside tm_pcallc with the runtime's handler chain
 *     emptied for the call (a tm error can only stop at a handler inside it), and raises a Lua error only after it.
 *     Every Lua call the bridge makes from tm code is protected (lua_pcall), raw accesses where a metamethod could raise.
 *   - A failure of the mod's chain never fails the game's update: it is logged and the game's own update still runs.
 *     Only an error of the game's own update is raised again, as it would have been without the mod.
 *   - Only the game's main Lua state is used (the first one seen with a global update; its registry identifies it).
 *   - A wrapper the game (or another wrapper) calls again from inside the game's update passes straight through to the
 *     function it wrapped: no recursion. Our wrappers are kept referenced, so their identities stay unique. */
#include "tm_engine.h"
#include "tm_internal.h"
#include "tm_mod.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <unistd.h>
#include <pthread.h>
#endif

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#define LUA_REGISTRYINDEX (-10000)
#define LUA_GLOBALSINDEX (-10002)
#define UPVALUE1 (LUA_GLOBALSINDEX - 1)
#define LUA_MULTRET (-1)
enum { LT_NIL = 0, LT_BOOLEAN, LT_LIGHTUSERDATA, LT_NUMBER, LT_STRING, LT_TABLE, LT_FUNCTION, LT_USERDATA, LT_THREAD };

static tm_lua_api api;
static int attached, disabled;
static char lastError[256];
static tm_engine_frame hostUpdate, hostShutdown;

/* ---- this DLL's side ------------------------------------------------------------------------------------------- */
static const tm_engine_hub* hub;   /* the process's hub (this DLL's own, or another DLL's) */
static tm_hub_client me;           /* this DLL's registration */
static int joined, stingrayDone;
static char myName[48];
static lua_State* curL;            /* the game's state while this DLL's frame runs */
static int gameRan, gameFailed;    /* this frame: this DLL's chain reached its bottom / the game's own function raised */
static tv gameError;
static unsigned long frames, fullCount;

/* ---- the hub's side (used only when this DLL created the hub: only the hub's functions touch it) ---------------- */
static tm_engine_hub hubOwn;
static tm_hub_client* hubClients[TM_ENGINE_HUB_MAXCLIENTS];
static int hubCount;
static unsigned char hubDown[TM_ENGINE_HUB_MAXCLIENTS]; /* this frame: the client's bottom was called */
static lua_State* hubL;            /* the game's state while the hub's frame runs */
static int hubInGame, hubGameFailed, hubInstalled;
static const void* mainRegistry;   /* the main state's registry (every coroutine of it shares it) */
static int hubShutdownRan;         /* the game's script shutdown ran through the hub (its state is going away) */
/* every function the hub wrapped, by generation (a wrapper's upvalue is its generation): the newest is the bottom */
#define MAXGEN 32
static int refUpdate[MAXGEN], refShutdown[MAXGEN];
static int genUpdate = -1, genShutdown = -1;
static const void* wrappers[2 * MAXGEN]; /* the hub's wrapper closures (kept referenced: unique pointers) */
static int nwrappers;

/* tm values that must live as long as the bridge (static data is a collector root) */
static tv handles;                 /* pointer -> handle (light userdata) */
static tv fullHandles;             /* pointer -> handle (full userdata, cdata, functions, threads: registry refs) */
static tv proxies;                 /* pointer -> proxy table (engine tables reached through a namespace) */
static tv fns, fnHandles;          /* handle -> tm function calling it, and back */
static tv callKey, handleKey;      /* keys no Lua code can produce: a proxy's __call and its engine table */
static tv baseUpdate, baseShutdown;

typedef struct Handle
{
    uint32_t magic;
    uint32_t kind;     /* LT_LIGHTUSERDATA: p is the value; else ref is a registry reference */
    void* p;
    int ref;
} Handle;
#define HANDLE_MAGIC 0x45474E48u /* "HNGE" */

const char* tm_engine_last_error(void) { return lastError; }
int tm_engine_in_frame(void) { return curL != NULL; }
unsigned long tm_engine_frames(void) { return frames; }
void tm_engine_disable(void)
{
    disabled = 1;
    me.flags |= TM_HUB_CLIENT_OFF;
}

int tm_engine_attach(const tm_lua_api* a)
{
    const void* const* f = (const void* const*)a;
    for (size_t i = 0; i < sizeof *a / sizeof(void*); i++)
        if (!f[i]) { snprintf(lastError, sizeof lastError, "the game's Lua is missing function %u of the API", (unsigned)i); return 0; }
    api = *a;
    attached = 1;
    return 1;
}

void tm_engine_set_host(tm_engine_frame update, tm_engine_frame shutdown) { hostUpdate = update, hostShutdown = shutdown; }

static lua_State* luaCallL;        /* the state calling a published function right now (tm_engine_lua_publish) */
static lua_State* Need(void)
{
    if (curL) return curL;
    if (luaCallL) return luaCallL;
    /* (another DLL's frame: a DLL sharing this DLL's tm runtime may hold this DLL's engine values) */
    lua_State* L = hub && hub->size >= offsetof(tm_engine_hub, reserved) ? hub->frame_state() : NULL;
    if (!L) tm_error("the game engine is only reachable during the game's update");
    return L;
}

static void Room(lua_State* L, int n)
{
    if (!api.checkstack(L, n)) tm_error("the game's Lua stack is full");
}

/* ---- values: Lua -> tm ------------------------------------------------------------------------------------------- */
static tv Proxy(lua_State* L, int idx);
static tv FromLua(lua_State* L, int idx, int depth);

static tv HandleFor(lua_State* L, int idx, int kind)
{
    if (handles.t != TV_TAB) handles = tm_tab(), fullHandles = tm_tab();
    const void* p = kind == LT_LIGHTUSERDATA ? api.touserdata(L, idx) : api.topointer(L, idx);
    tv key = N((double)(uintptr_t)p);
    tv cache = kind == LT_LIGHTUSERDATA ? handles : fullHandles;
    tv h = tm_rawget(cache, key);
    if (h.t == TV_RAW) return h;
    Handle* b = (Handle*)tm_raw_new(sizeof(Handle));
    b->magic = HANDLE_MAGIC, b->kind = (uint32_t)kind, b->p = (void*)p, b->ref = -1;
    if (kind != LT_LIGHTUSERDATA)
    {
        api.pushvalue(L, idx);
        b->ref = api.ref(L, LUA_REGISTRYINDEX); /* kept for the session: the engine object stays alive */
        if (++fullCount == 200000) tm_log("engine bridge: 200000 engine objects kept (one per distinct object the mod has seen)");
    }
    h = tm_rawv(b);
    tm_set(cache, key, h);
    return h;
}

static int CallRef(tv env, int argc, const tv* argv, tv* rets);

static tv FunctionFor(lua_State* L, int idx)
{
    tv h = HandleFor(L, idx, LT_FUNCTION);
    if (fns.t != TV_TAB) fns = tm_tab(), fnHandles = tm_tab();
    tv f = tm_rawget(fns, h);
    if (f.t == TV_FN) return f;
    f = tm_fn(CallRef, h);
    tm_set(fns, h, f);
    tm_set(fnHandles, f, h);
    return f;
}

static tv FromLua(lua_State* L, int idx, int depth)
{
    if (idx < 0 && idx > LUA_REGISTRYINDEX) idx = api.gettop(L) + idx + 1;
    switch (api.type(L, idx))
    {
    case LT_NIL: return NIL;
    case LT_BOOLEAN: return B(api.toboolean(L, idx));
    case LT_NUMBER: return N(api.tonumber(L, idx));
    case LT_STRING:
    {
        size_t n = 0;
        const char* s = api.tolstring(L, idx, &n);
        return SL(s, n);
    }
    case LT_TABLE:
    {
        if (depth >= 4) return NIL;
        Room(L, 4);
        tv t = tm_tab();
        api.pushnil(L);
        while (api.next(L, idx))
        {
            tv k = FromLua(L, -2, depth + 1), v = FromLua(L, -1, depth + 1);
            if (!tm_isnil(k) && !(k.t == TV_NUM && k.n != k.n)) tm_set(t, k, v);
            api.settop(L, -2); /* pop the value, keep the key */
        }
        return t;
    }
    case LT_FUNCTION: return FunctionFor(L, idx);
    case LT_LIGHTUSERDATA: return HandleFor(L, idx, LT_LIGHTUSERDATA);
    default: return HandleFor(L, idx, LT_USERDATA); /* full userdata, threads, LuaJIT cdata */
    }
}

/* ---- values: tm -> Lua ------------------------------------------------------------------------------------------- */
static int Pushable(tv k) { return k.t == TV_BOOL || (k.t == TV_NUM && k.n == k.n) || k.t == TV_STR || (k.t == TV_RAW && k.raw && ((Handle*)k.raw)->magic == HANDLE_MAGIC); }

static void Push(lua_State* L, tv v, int depth)
{
    switch (v.t)
    {
    case TV_NIL: api.pushnil(L); return;
    case TV_BOOL: api.pushboolean(L, v.b); return;
    case TV_NUM: api.pushnumber(L, v.n); return;
    case TV_STR: api.pushlstring(L, tm_cstr(v), tm_slen(v)); return;
    case TV_RAW:
    {
        Handle* h = (Handle*)v.raw;
        if (h && h->magic == HANDLE_MAGIC)
        {
            if (h->kind == LT_LIGHTUSERDATA) api.pushlightuserdata(L, h->p);
            else api.rawgeti(L, LUA_REGISTRYINDEX, h->ref);
            return;
        }
        api.pushnil(L);
        return;
    }
    case TV_FN:
    {
        tv h = fnHandles.t == TV_TAB ? tm_rawget(fnHandles, v) : NIL; /* an engine function handed back */
        if (h.t == TV_RAW) { Push(L, h, depth); return; }
        api.pushnil(L); /* the mod's own functions have no Lua counterpart */
        return;
    }
    case TV_TAB:
    {
        if (handleKey.t == TV_RAW)
        {
            tv real = tm_rawget(v, handleKey);
            if (real.t == TV_RAW) { Push(L, real, depth); return; } /* a proxy: the engine's own table */
        }
        if (depth >= 4 || !api.checkstack(L, 4)) { api.pushnil(L); return; }
        api.createtable(L, 0, 0);
        int t = api.gettop(L);
        TM_PAIRS(v, k, x)
        {
            if (!Pushable(k) || (k.t == TV_RAW && (k.raw == callKey.raw || k.raw == handleKey.raw))) continue;
            Push(L, k, depth + 1);
            Push(L, x, depth + 1);
            api.rawset(L, t);
        }
        return;
    }
    default: api.pushnil(L); return;
    }
}

/* ---- calls ------------------------------------------------------------------------------------------------------- */
/* Calls the Lua value the caller pushed at base + 1 with argv; results into rets (the stack back at base). */
static tv ErrorAtTop(lua_State* L)
{
    size_t n = 0;
    const char* m = api.type(L, -1) == LT_STRING || api.type(L, -1) == LT_NUMBER ? api.tolstring(L, -1, &n) : NULL;
    return m ? SL(m, n) : S("(error object is not a string)");
}

static int CallTop(lua_State* L, int base, int argc, const tv* argv, tv* rets)
{
    for (int i = 0; i < argc; i++) Push(L, argv[i], 0);
    int status = api.pcall(L, argc, LUA_MULTRET, 0);
    if (status)
    {
        tv msg = ErrorAtTop(L);
        api.settop(L, base);
        tm_throw(msg);
    }
    int nres = api.gettop(L) - base;
    int out = nres < TM_MAXRET ? nres : TM_MAXRET;
    if (!api.checkstack(L, 20)) { api.settop(L, base); tm_error("the game's Lua stack is full"); }
    for (int i = 0; i < out; i++) rets[i] = FromLua(L, base + 1 + i, 0);
    api.settop(L, base);
    return out;
}

/* a Lua function value (or a callable table) kept as a handle */
static int CallRef(tv env, int argc, const tv* argv, tv* rets)
{
    lua_State* L = Need();
    Handle* h = (Handle*)tm_rawp(env);
    int base = api.gettop(L);
    Room(L, argc + 24);
    api.rawgeti(L, LUA_REGISTRYINDEX, h->ref);
    return CallTop(L, base, argc, argv, rets);
}

/* ---- proxies of engine tables (stingray, stingray.Unit, ...) ----------------------------------------------------- */
static int ProxyIndex(tv env, int argc, const tv* argv, tv* rets)
{
    lua_State* L = Need();
    tv self = ARG(0), key = ARG(1);
    if (key.t != TV_STR && key.t != TV_NUM) RET1(NIL);
    Handle* h = (Handle*)tm_rawp(env);
    int base = api.gettop(L);
    Room(L, 24);
    api.rawgeti(L, LUA_REGISTRYINDEX, h->ref);
    Push(L, key, 0);
    api.rawget(L, -2); /* (raw: a metamethod could raise through our frames) */
    tv v;
    if (api.type(L, -1) == LT_TABLE) v = Proxy(L, -1);
    else v = FromLua(L, -1, 0);
    api.settop(L, base);
    if (!tm_isnil(v)) tm_set(self, key, v); /* the engine's namespaces don't change: read once */
    RET1(v);
}

static tv Proxy(lua_State* L, int idx)
{
    if (idx < 0) idx = api.gettop(L) + idx + 1;
    if (proxies.t != TV_TAB) proxies = tm_tab();
    if (callKey.t != TV_RAW) callKey = tm_rawv(tm_raw_new(8)), handleKey = tm_rawv(tm_raw_new(8));
    tv key = N((double)(uintptr_t)api.topointer(L, idx));
    tv p = tm_rawget(proxies, key);
    if (p.t == TV_TAB) return p;
    tv h = HandleFor(L, idx, LT_TABLE);
    p = tm_tab();
    tm_tab_setindex(p, tm_fn(ProxyIndex, h));
    tm_set(p, callKey, tm_fn(CallRef, h)); /* Vector3(x, y, z): the table's __call */
    tm_set(p, handleKey, h);
    tm_set(proxies, key, p);
    return p;
}

tv tm_engine_callable(tv v)
{
    if (v.t == TV_FN) return v;
    if (v.t == TV_TAB && callKey.t == TV_RAW)
    {
        tv f = tm_rawget(v, callKey);
        if (f.t == TV_FN) return f;
    }
    tm_error("attempt to call a %s value", tm_typename(v));
}

int tm_engine_is_handle(tv v) { return v.t == TV_RAW && v.raw && ((Handle*)v.raw)->magic == HANDLE_MAGIC; }


/* ======================================================================================================================
 * Lua-facing tables (tm_engine.h): the game's Lua calling tm functions
 * ==================================================================================================================== */
static tm_engine_state_fn stateHook;
static const void* published[16];  /* the Lua tables this DLL published (identity for tm_engine_lua_global) */
static int npublished;
void tm_engine_on_lua_state(tm_engine_state_fn fn) { stateHook = fn; }
lua_State* tm_engine_lua_calling(void) { return luaCallL; }
lua_State* tm_engine_frame_state(void) { return curL; }

typedef struct LuaCall { tv fn; int argc; int nret; tv rets[TM_MAXRET]; lua_State* L; } LuaCall;
static void LuaCallBody(void* user)
{
    LuaCall* c = (LuaCall*)user;
    tv argv[16];
    for (int i = 0; i < c->argc; i++) argv[i] = FromLua(c->L, i + 1, 0);
    for (int i = 0; i < TM_MAXRET; i++) c->rets[i] = NIL;
    c->nret = tm_call(c->fn, c->argc, argv, c->rets);
}
/* the C closure of a published function: upvalue 1 is the tm function's pin */
static int LuaCallC(lua_State* L)
{
    tv fn = tm_pinned((uint32_t)api.tonumber(L, UPVALUE1));
    LuaCall c;
    memset(&c, 0, sizeof c);
    c.fn = fn, c.L = L, c.argc = api.gettop(L);
    if (c.argc > 16) c.argc = 16;
    api.checkstack(L, 40);
    tmi_try* outerTry = tmi_S ? tmi_cur_try : NULL;
    if (tmi_S) tmi_cur_try = NULL; /* a tm error stops inside this call, never above the Lua frames */
    lua_State* outerL = luaCallL;
    luaCallL = L;
    tv err = NIL;
    int ok = fn.t == TV_FN && tm_pcallc(LuaCallBody, &c, &err);
    luaCallL = outerL;
    if (tmi_S) tmi_cur_try = outerTry;
    int base = api.gettop(L);
    if (!ok)
    {
        tv m = err.t == TV_STR ? err : S(fn.t == TV_FN ? "error in a tm function" : "the function is gone");
        api.pushlstring(L, tm_cstr(m), tm_slen(m));
        return api.error(L);
    }
    int n = c.nret < 0 ? 0 : c.nret > TM_MAXRET ? TM_MAXRET : c.nret;
    api.checkstack(L, n + 24);
    for (int i = 0; i < n; i++) Push(L, c.rets[i], 0);
    return api.gettop(L) - base;
}

typedef struct PublishJob { const char* name; tv table; int done; } PublishJob;
static PublishJob* publishJob;
static int PublishC(lua_State* L)
{
    PublishJob* j = publishJob;
    api.checkstack(L, 24);
    api.createtable(L, 0, 0);
    int t = api.gettop(L);
    TM_PAIRS(j->table, k, v)
    {
        if (k.t != TV_STR) continue;
        api.pushlstring(L, tm_cstr(k), tm_slen(k));
        if (v.t == TV_FN)
        {
            api.pushnumber(L, (double)tm_pin(v));
            api.pushcclosure(L, LuaCallC, 1);
        }
        else
            Push(L, v, 0);
        api.rawset(L, t);
    }
    if (npublished < 16) published[npublished++] = api.topointer(L, t);
    api.pushlstring(L, j->name, strlen(j->name));
    api.pushvalue(L, t);
    api.rawset(L, LUA_GLOBALSINDEX);
    j->done = 1;
    return 0;
}
static void PublishBody2(void* user)
{
    lua_State* L = (lua_State*)user;
    int top = api.gettop(L);
    api.pushcclosure(L, PublishC, 0);
    if (api.pcall(L, 0, 0, 0)) snprintf(lastError, sizeof lastError, "publishing: %s", api.type(L, -1) == LT_STRING ? api.tolstring(L, -1, NULL) : "error");
    api.settop(L, top);
}
int tm_engine_lua_publish(lua_State* L, const char* name, tv table)
{
    if (!attached || !L || !name || table.t != TV_TAB || !api.checkstack(L, 8)) return 0;
    PublishJob j = {name, table, 0};
    PublishJob* outer = publishJob;
    publishJob = &j;
    tmi_try* outerTry = tmi_S ? tmi_cur_try : NULL;
    if (tmi_S) tmi_cur_try = NULL;
    tv e;
    if (!tm_pcallc(PublishBody2, L, &e)) snprintf(lastError, sizeof lastError, "publishing %s: %s", name, tm_cstror(e.t == TV_STR ? e : NIL, "error"));
    if (tmi_S) tmi_cur_try = outerTry;
    publishJob = outer;
    return j.done;
}
int tm_engine_lua_global(lua_State* L, const char* name)
{
    if (!attached || !L || !api.checkstack(L, 4)) return 0;
    int top = api.gettop(L);
    api.pushlstring(L, name, strlen(name));
    api.rawget(L, LUA_GLOBALSINDEX);
    int type = api.type(L, -1), r = 3;
    if (type == LT_NIL) r = 0;
    else if (type == LT_TABLE)
    {
        const void* p = api.topointer(L, -1);
        r = 2;
        for (int i = 0; i < npublished; i++) if (published[i] == p) r = 1;
    }
    api.settop(L, top);
    return r;
}
/* debug.getinfo(level, 'S') for each level above the published function (2: its caller) */
static int CallerC(lua_State* L)
{
    tv* out = (tv*)api.touserdata(L, 1);
    api.checkstack(L, 24);
    api.pushlstring(L, "debug", 5);
    api.rawget(L, LUA_GLOBALSINDEX);
    if (api.type(L, -1) != LT_TABLE) return 0;
    api.getfield(L, -1, "getinfo");
    if (api.type(L, -1) != LT_FUNCTION) return 0;
    int getinfo = api.gettop(L);
    *out = tm_tab();
    /* levels: 0 getinfo, 1 this function, 2 LuaCallC, 3 the caller of the published function */
    for (int level = 3; level <= 41; level++)
    {
        api.pushvalue(L, getinfo);
        api.pushnumber(L, level);
        api.pushlstring(L, "S", 1);
        api.pcall(L, 2, 1, 0);
        if (api.type(L, -1) != LT_TABLE) { api.settop(L, getinfo); break; }
        api.getfield(L, -1, "source");
        api.getfield(L, -2, "what");
        size_t n1 = 0, n2 = 0;
        const char* s1 = api.type(L, -2) == LT_STRING ? api.tolstring(L, -2, &n1) : NULL;
        const char* s2 = api.type(L, -1) == LT_STRING ? api.tolstring(L, -1, &n2) : NULL;
        tm_push(*out, T("source", s1 ? SL(s1, n1) : NIL, "what", s2 ? SL(s2, n2) : NIL, NULL));
        api.settop(L, getinfo);
    }
    return 0;
}
typedef struct PathJob { int n; const char* const* keys; tv out; } PathJob;
static PathJob* pathJob;
static int PathC(lua_State* L)
{
    PathJob* j = pathJob;
    api.checkstack(L, 8);
    api.pushvalue(L, LUA_GLOBALSINDEX);
    for (int i = 0; i < j->n; i++)
    {
        if (api.type(L, -1) != LT_TABLE) return 0;
        api.pushlstring(L, j->keys[i], strlen(j->keys[i]));
        api.rawget(L, -2);
    }
    j->out = FromLua(L, -1, 0);
    return 0;
}
static void PathBody(void* user)
{
    lua_State* L = (lua_State*)user;
    int top = api.gettop(L);
    api.pushcclosure(L, PathC, 0);
    api.pcall(L, 0, 0, 0);
    api.settop(L, top);
}
tv tm_engine_lua_path(lua_State* L, int n, const char* const* keys)
{
    if (!attached || !L || !api.checkstack(L, 8)) return NIL;
    PathJob j = {n, keys, NIL};
    PathJob* outer = pathJob;
    pathJob = &j;
    tmi_try* outerTry = tmi_S ? tmi_cur_try : NULL;
    if (tmi_S) tmi_cur_try = NULL;
    tv e;
    if (!tm_pcallc(PathBody, L, &e)) j.out = NIL;
    if (tmi_S) tmi_cur_try = outerTry;
    pathJob = outer;
    return j.out;
}
tv tm_engine_lua_caller(void)
{
    lua_State* L = luaCallL;
    if (!L || !api.checkstack(L, 8)) return NIL;
    tv frames = NIL;
    int top = api.gettop(L);
    api.pushcclosure(L, CallerC, 0);
    api.pushlightuserdata(L, &frames);
    if (api.pcall(L, 1, 0, 0)) frames = NIL;
    api.settop(L, top);
    return frames;
}

/* ======================================================================================================================
 * The hub (tm_engine.h, SEVERAL DLLs). These functions run only in the DLL that created the hub; other DLLs call them
 * through the tm_engine_hub table. They use the creating DLL's Lua API and touch no tm value.
 * ==================================================================================================================== */
static void RawGlobal(lua_State* L, const char* name)
{
    api.pushlstring(L, name, strlen(name));
    api.rawget(L, LUA_GLOBALSINDEX);
}

static int HubAnyEnabled(void)
{
    for (int i = 0; i < hubCount; i++)
        if (hubClients[i]->frame && !(hubClients[i]->flags & TM_HUB_CLIENT_OFF)) return 1;
    return 0;
}

/* calls the function at registry ref with the arguments L[base+1 .. top]; its results are the top values. 0+ the
 * count, or -1 with its error message at the top */
static int HubCallRef(lua_State* L, int ref, int base)
{
    if (ref < 0) return 0;
    int nargs = api.gettop(L) - base;
    if (!api.checkstack(L, nargs + 8)) return 0;
    int top = api.gettop(L);
    api.rawgeti(L, LUA_REGISTRYINDEX, ref);
    for (int i = 1; i <= nargs; i++) api.pushvalue(L, base + i);
    if (api.pcall(L, nargs, LUA_MULTRET, 0)) return -1;
    return api.gettop(L) - top;
}

/* clients[from ..] then the game's own function, with the arguments L[base+1 .. top]: results are the top values */
static int HubRun(int from, lua_State* L, int shutdown, int base)
{
    for (int i = from; i < hubCount; i++)
    {
        tm_hub_client* c = hubClients[i];
        if (!c->frame || (c->flags & TM_HUB_CLIENT_OFF)) continue;
        int nargs = api.gettop(L) - base;
        if (!api.checkstack(L, nargs + 16)) break;
        int cb = api.gettop(L);
        for (int k = 1; k <= nargs; k++) api.pushvalue(L, base + k); /* (the client's own copy of the arguments) */
        hubDown[i] = 0;
        int r = c->frame(c, L, shutdown, cb);
        if (hubDown[i]) return r < -1 ? 0 : r; /* it ran the rest (its bottom): its results, or the game's error */
        if (r >= 0) return r; /* returned without calling its bottom: as a Lua wrapper that skips previous_update */
        /* its chain failed before its bottom: the rest still runs, with the arguments the client was given */
        api.settop(L, cb);
        return HubRun(i + 1, L, shutdown, base);
    }
    int g = shutdown ? genShutdown : genUpdate; /* (the chain's bottom: the newest function wrapped) */
    int* refs = shutdown ? refShutdown : refUpdate;
    hubInGame++;
    int r = HubCallRef(L, g >= 0 ? refs[g] : -1, base);
    hubInGame--;
    if (r < 0) hubGameFailed = 1;
    return r;
}

static int HubDown(tm_hub_client* self, lua_State* L, int shutdown, int base)
{
    if (!hubL || !self || self->index < 0 || self->index >= hubCount || hubClients[self->index] != self) return 0;
    if (hubDown[self->index]) { api.settop(L, base); return 0; } /* (a second call: harmless) */
    hubDown[self->index] = 1;
    return HubRun(self->index + 1, L, shutdown, base);
}

/* the wrapper's own arguments to the function at registry ref, as a plain Lua call (its errors are the game's) */
static int PassThrough(lua_State* L, int ref, int argc)
{
    if (ref < 0) return 0;
    api.checkstack(L, argc + 4);
    int top = api.gettop(L);
    api.rawgeti(L, LUA_REGISTRYINDEX, ref);
    for (int i = 1; i <= argc; i++) api.pushvalue(L, i);
    if (api.pcall(L, argc, LUA_MULTRET, 0)) return api.error(L); /* (no tm frame here: the game's own error) */
    return api.gettop(L) - top;
}

static int HubFrame(lua_State* L, int shutdown)
{
    int gen = (int)api.tonumber(L, UPVALUE1);
    int* refs = shutdown ? refShutdown : refUpdate;
    int argc = api.gettop(L);
    if (gen < 0 || gen >= MAXGEN) return 0;
    /* called again from inside the game's update (a wrapper that kept ours), or with no DLL to run: straight through */
    if (hubL || !HubAnyEnabled()) return PassThrough(L, refs[gen], argc);
    if (shutdown) hubShutdownRan = 1;
    hubL = L, hubGameFailed = 0;
    memset(hubDown, 0, sizeof hubDown);
    int r = HubRun(0, L, shutdown, 0);
    hubL = NULL;
    if (r < 0) return api.error(L); /* the game's own error (at the top), raised again as without the mods */
    return r;
}
static int UpdateC(lua_State* L) { return HubFrame(L, 0); }
static int ShutdownC(lua_State* L) { return HubFrame(L, 1); }

static int Ours(const void* p)
{
    for (int i = 0; i < nwrappers; i++) if (wrappers[i] == p) return 1;
    return 0;
}

/* wraps the global `name` when it is a function that is not one of ours; 1 when it did */
static int Wrap(lua_State* L, const char* name, tm_lua_cfunction wrapper, int* refs, int* gen)
{
    RawGlobal(L, name);
    if (api.type(L, -1) != LT_FUNCTION || Ours(api.topointer(L, -1)) || *gen + 1 >= MAXGEN || nwrappers + 1 >= 2 * MAXGEN)
    {
        api.settop(L, -2);
        return 0;
    }
    int g = *gen + 1;
    refs[g] = api.ref(L, LUA_REGISTRYINDEX); /* (pops it) */
    api.pushlstring(L, name, strlen(name));
    api.pushnumber(L, g);
    api.pushcclosure(L, wrapper, 1);
    wrappers[nwrappers++] = api.topointer(L, -1);
    api.pushvalue(L, -1);
    api.ref(L, LUA_REGISTRYINDEX); /* (kept: its identity stays unique) */
    api.rawset(L, LUA_GLOBALSINDEX);
    *gen = g;
    return 1;
}

static void Registry(lua_State* L, const void** out)
{
    api.pushvalue(L, LUA_REGISTRYINDEX);
    *out = api.topointer(L, -1);
    api.settop(L, -2);
}

/* the install, as a Lua C function run under lua_pcall (any Lua error stays inside it) */
static int InstallC(lua_State* L)
{
    api.checkstack(L, 24);
    RawGlobal(L, "update");
    int has = api.type(L, -1) == LT_FUNCTION;
    int ours = has && Ours(api.topointer(L, -1));
    api.settop(L, -2);
    if (!has) { snprintf(lastError, sizeof lastError, "the game's Lua has no global update yet"); return 0; }
    if (!mainRegistry) Registry(L, &mainRegistry);
    if (!ours) Wrap(L, "update", UpdateC, refUpdate, &genUpdate);
    Wrap(L, "shutdown", ShutdownC, refShutdown, &genShutdown); /* (again at each install: it may come later) */
    hubInstalled = 1;
    return 0;
}

static void ProtectedLua(lua_State* L, tm_lua_cfunction fn)
{
    if (!api.checkstack(L, 8)) return;
    int top = api.gettop(L);
    tmi_try* outerTry = tmi_S ? tmi_cur_try : NULL;
    if (tmi_S) tmi_cur_try = NULL;
    api.pushcclosure(L, fn, 0);
    if (api.pcall(L, 0, 0, 0)) snprintf(lastError, sizeof lastError, "installing: %s", api.type(L, -1) == LT_STRING ? api.tolstring(L, -1, NULL) : "error");
    api.settop(L, top);
    if (tmi_S) tmi_cur_try = outerTry;
}

static int HubInstall(lua_State* L)
{
    if (!L || hubL) return hubInstalled;
    ProtectedLua(L, InstallC);
    return hubInstalled;
}

static lua_State* HubState(void) { return hubL; }

static int HubAdd(tm_hub_client* c)
{
    for (int i = 0; i < hubCount; i++) if (hubClients[i] == c) return i;
    if (!c || hubCount >= TM_ENGINE_HUB_MAXCLIENTS) return -1;
    c->index = hubCount;
    hubClients[hubCount] = c;
    return hubCount++;
}

static long long HubQuery(int what)
{
    switch (what)
    {
    case TM_HUB_Q_INSTALLED: return hubInstalled;
    case TM_HUB_Q_IN_FRAME: return hubL != NULL;
    case TM_HUB_Q_IN_GAME: return hubInGame > 0;
    case TM_HUB_Q_CLIENTS: return hubCount;
    case TM_HUB_Q_GAME_FAILED: return hubGameFailed;
    default: return 0;
    }
}

/* ---- finding / creating the hub (the process environment, as tm_rt.c's state) ---------------------------------- */
static unsigned Pid(void)
{
#ifdef _WIN32
    return (unsigned)GetCurrentProcessId();
#else
    return (unsigned)getpid();
#endif
}

static const tm_engine_hub* FindHub(void)
{
    char v[96];
#ifdef _WIN32
    DWORD n = GetEnvironmentVariableA(TM_ENGINE_HUB_ENV, v, (DWORD)sizeof v);
    if (!n || n >= sizeof v) return NULL;
#else
    const char* e = getenv(TM_ENGINE_HUB_ENV);
    if (!e || strlen(e) >= sizeof v) return NULL;
    strcpy(v, e);
#endif
    unsigned pid = 0;
    unsigned long long at = 0;
    if (sscanf(v, "%u:%llx", &pid, &at) != 2 || pid != Pid() || !at) return NULL;
    const tm_engine_hub* h = (const tm_engine_hub*)(uintptr_t)at;
#ifdef _WIN32
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery(h, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) return NULL;
#endif
    if (h->magic != TM_ENGINE_HUB_MAGIC || h->pid != Pid() || h->version < 1 || h->size < offsetof(tm_engine_hub, reserved)) return NULL;
    return h;
}

static void PublishHub(void)
{
    char v[96];
    snprintf(v, sizeof v, "%u:%llx", Pid(), (unsigned long long)(uintptr_t)&hubOwn);
#ifdef _WIN32
    SetEnvironmentVariableA(TM_ENGINE_HUB_ENV, v);
#else
    setenv(TM_ENGINE_HUB_ENV, v, 1);
#endif
}

static void MakeHub(int (*realPcall)(lua_State*, int, int, int), unsigned long thread)
{
    for (int i = 0; i < MAXGEN; i++) refUpdate[i] = refShutdown[i] = -1;
    hubOwn.magic = TM_ENGINE_HUB_MAGIC, hubOwn.version = TM_ENGINE_HUB_VERSION, hubOwn.size = sizeof hubOwn, hubOwn.pid = Pid();
    hubOwn.add = HubAdd, hubOwn.down = HubDown, hubOwn.install = HubInstall, hubOwn.query = HubQuery;
    hubOwn.real_pcall = realPcall, hubOwn.game_thread = thread, hubOwn.frame_state = HubState;
}

const tm_engine_hub* tm_engine_hub_get(void)
{
    if (hub || !attached) return hub;
    hub = FindHub();
    if (!hub)
    {
        MakeHub(NULL, 0);
        PublishHub();
        hub = &hubOwn;
    }
    return hub;
}

/* ======================================================================================================================
 * This DLL in the hub's chain
 * ==================================================================================================================== */
/* stingray in this DLL's tm globals (once; inside a tm_pcallc, the Lua side raw) */
static void PublishStingray(lua_State* L)
{
    if (stingrayDone || disabled) return;
    api.checkstack(L, 8);
    int top = api.gettop(L);
    RawGlobal(L, "stingray");
    if (api.type(L, -1) == LT_TABLE) tm_sets(tm_G(), "stingray", Proxy(L, -1)), stingrayDone = 1;
    api.settop(L, top);
}
static void PublishBody(void* user) { PublishStingray((lua_State*)user); }
static void PublishProtected(lua_State* L)
{
    if (stingrayDone || disabled || !L) return;
    tmi_try* outerTry = tmi_S ? tmi_cur_try : NULL;
    if (tmi_S) tmi_cur_try = NULL;
    tv e;
    int top = api.gettop(L);
    if (!tm_pcallc(PublishBody, L, &e)) snprintf(lastError, sizeof lastError, "publishing stingray: %s", tm_cstror(e.t == TV_STR ? e : NIL, "error"));
    api.settop(L, top);
    if (tmi_S) tmi_cur_try = outerTry;
}

/* the bottom of this DLL's chain: the rest of the hub's chain (the next DLLs, then the game's own function) */
static int BaseCall(int shutdown, int argc, const tv* argv, tv* rets)
{
    lua_State* L = Need();
    if (!hub) return 0;
    int base = api.gettop(L);
    Room(L, argc + 24);
    for (int i = 0; i < argc; i++) Push(L, argv[i], 0);
    gameRan = 1;
    int r = hub->down(&me, L, shutdown, base);
    if (r < 0)
    {
        tv msg = ErrorAtTop(L);
        api.settop(L, base);
        gameFailed = 1, gameError = msg;
        tm_throw(msg);
    }
    int top = api.gettop(L), out = r < TM_MAXRET ? r : TM_MAXRET;
    if (!api.checkstack(L, 20)) { api.settop(L, base); tm_error("the game's Lua stack is full"); }
    for (int i = 0; i < out; i++) rets[i] = FromLua(L, top - r + 1 + i, 0);
    api.settop(L, base);
    return out;
}
static int BaseUpdate(tv env, int argc, const tv* argv, tv* rets) { return BaseCall(0, argc, argv, rets); }
static int BaseShutdown(tv env, int argc, const tv* argv, tv* rets) { return BaseCall(1, argc, argv, rets); }
tv tm_engine_game_update(void)
{
    if (baseUpdate.t != TV_FN) baseUpdate = tm_fn(BaseUpdate, NIL);
    return baseUpdate;
}
tv tm_engine_game_shutdown(void)
{
    if (baseShutdown.t != TV_FN) baseShutdown = tm_fn(BaseShutdown, NIL);
    return baseShutdown;
}

/* the tm side of one frame, all inside tm_pcallc */
typedef struct FrameCall
{
    lua_State* L;
    tm_engine_frame host;
    int base, argc, n;
    tv argv[16], rets[TM_MAXRET], err;
} FrameCall;
static void FrameBody(void* user)
{
    FrameCall* c = (FrameCall*)user;
    PublishStingray(c->L);
    for (int i = 0; i < c->argc; i++) c->argv[i] = FromLua(c->L, c->base + 1 + i, 0);
    for (int i = 0; i < TM_MAXRET; i++) c->rets[i] = NIL;
    c->err = NIL;
    c->n = c->host(c->argc, c->argv, c->rets, &c->err);
    if (c->n < 0 && c->err.t != TV_STR) c->err = tm_tostring(c->err);
}

/* tm_hub_client.frame: this DLL's host with the arguments L[base+1 .. top] */
static int ClientFrame(tm_hub_client* self, lua_State* L, int shutdown, int base)
{
    tm_engine_frame host = shutdown ? hostShutdown : hostUpdate;
    if (!host || disabled || curL) return hub->down(self, L, shutdown, base);
    int argc = api.gettop(L) - base;
    if (argc > 16) argc = 16;
    if (!shutdown) frames++;
    api.checkstack(L, 40);
    tmi_try* outerTry = tmi_S ? tmi_cur_try : NULL;
    if (tmi_S) tmi_cur_try = NULL; /* a tm error stops at a handler inside this call, never above the Lua frames */
    curL = L, gameRan = 0, gameFailed = 0, gameError = NIL;
    FrameCall c;
    memset(&c, 0, sizeof c);
    c.L = L, c.host = host, c.base = base, c.argc = argc;
    tv bridgeErr = NIL;
    int ok = tm_pcallc(FrameBody, &c, &bridgeErr);
    curL = NULL;
    if (tmi_S) tmi_cur_try = outerTry;
    api.settop(L, base); /* (the arguments, and whatever an error left on the stack) */
    if (ok && c.n >= 0)
    {
        int n = c.n > TM_MAXRET ? TM_MAXRET : c.n;
        api.checkstack(L, n + 24);
        for (int i = 0; i < n; i++) Push(L, c.rets[i], 0);
        return n;
    }
    tv err = ok ? c.err : bridgeErr;
    if (gameFailed)
    {
        /* the game's own function raised (and the chain did not catch it): up to the game, as without the mod */
        tv m = gameError.t == TV_STR ? gameError : S("(error object is not a string)");
        api.pushlstring(L, tm_cstr(m), tm_slen(m));
        return -1;
    }
    tm_log("%s chain error (the game's own %s %s): %s", shutdown ? "shutdown" : "update", shutdown ? "shutdown" : "update",
           gameRan ? "ran" : "runs now", tm_cstror(err.t == TV_STR ? err : tm_tostring(err), "?"));
    return -2; /* (the hub runs the rest of the chain when this one stopped before its bottom) */
}

static int Join(void)
{
    if (joined) return 1;
    if (!tm_engine_hub_get()) return 0;
    if (!myName[0])
    {
        char names[TMI_MAXMODS][48];
        int n = tm_rt_mods(names, TMI_MAXMODS);
        snprintf(myName, sizeof myName, "%s", n > 0 ? names[n - 1] : "mod");
    }
    me.size = sizeof me, me.name = myName, me.frame = ClientFrame, me.user = NULL, me.index = -1;
    if (disabled) me.flags |= TM_HUB_CLIENT_OFF;
    if (hub->add(&me) < 0) { snprintf(lastError, sizeof lastError, "the engine hub is full"); return 0; }
    joined = 1;
    return 1;
}

int tm_engine_installed(void) { return joined && hub && hub->query(TM_HUB_Q_INSTALLED) != 0; }

int tm_engine_install(lua_State* L)
{
    if (!attached || !L || disabled || !Join()) return 0;
    if (hub->query(TM_HUB_Q_IN_FRAME)) return tm_engine_installed();
    hub->install(L);
    if (tm_engine_installed()) PublishProtected(L);
    return tm_engine_installed();
}

int tm_engine_check(lua_State* L)
{
    if (!joined || !L || disabled || !tm_engine_installed()) return 0;
    if (!hub->query(TM_HUB_Q_IN_FRAME)) hub->install(L); /* (wraps a new update the game set, never one of ours) */
    PublishProtected(L);
    return 1;
}


/* ======================================================================================================================
 * Starting the bridge: the hub's hooks in lua51.dll (tm_engine.h, "starting the bridge")
 * ==================================================================================================================== */
#if defined(_MSC_VER)
#define TM_TLS __declspec(thread)
#else
#define TM_TLS _Thread_local
#endif
typedef int (*PcallFn)(lua_State*, int, int, int);
typedef const char* (*ReaderFn)(lua_State*, void*, size_t*);
typedef int (*LoadBufferFn)(lua_State*, const char*, size_t, const char*);
typedef int (*LoadBufferXFn)(lua_State*, const char*, size_t, const char*, const char*);
typedef int (*LoadFn)(lua_State*, ReaderFn, void*, const char*);
typedef int (*LoadXFn)(lua_State*, ReaderFn, void*, const char*, const char*);
enum { ROUTE_NONE = 0, ROUTE_PCALL, ROUTE_LOADERS, ROUTE_OTHER };
static int route;
static PcallFn realPcall;
static unsigned long pcalls;
static tm_engine_entries ents;
static LoadBufferFn realLoadBuffer;
static LoadBufferXFn realLoadBufferX;
static LoadFn realLoad;
static LoadXFn realLoadX;
static const char* const kLoaderNames[4] = {"luaL_loadbuffer", "luaL_loadbufferx", "lua_load", "lua_loadx"};
static lua_State* gameL;           /* the loader route: the game's main state (its main thread) */
static volatile long gameClaim;
static unsigned long luaThread;    /* the loader route: the thread the game's Lua runs on */
static unsigned long ticks, tickInstalls;
static int tickOffThread, loaderInstallLogged;
static TM_TLS int loaderDepth;     /* inside a loader detour on this thread (nested loaders and our own loads skip) */

static unsigned long ThreadId(void)
{
#ifdef _WIN32
    return (unsigned long)GetCurrentThreadId();
#else
    return (unsigned long)(uintptr_t)pthread_self();
#endif
}
static int Claim(void)
{
#ifdef _WIN32
    return InterlockedCompareExchange(&gameClaim, 1, 0) == 0;
#else
    return __sync_bool_compare_and_swap(&gameClaim, 0, 1);
#endif
}

const char* tm_engine_route(void)
{
    switch (route)
    {
    case ROUTE_PCALL: return "lua_pcall";
    case ROUTE_LOADERS: return "loaders";
    case ROUTE_OTHER: return "another DLL's hub";
    default: return "";
    }
}

static int MainState(lua_State* L)
{
    if (!mainRegistry) return 1;
    const void* r;
    Registry(L, &r);
    return r == mainRegistry;
}

/* ---- the lua_pcall route (the hub's detour: only the DLL that created the hub hooks it) ------------------------- */
static int PcallDetour(lua_State* L, int nargs, int nresults, int errfunc)
{
    if (L && !hubOwn.game_thread) hubOwn.game_thread = ThreadId(); /* (an early start: the first Lua thread) */
    if (L && stateHook && !hubL && !hubInGame && !luaCallL && ThreadId() == hubOwn.game_thread) stateHook(L);
    if (L && !hubL && !hubInGame && ThreadId() == hubOwn.game_thread && HubAnyEnabled())
    {
        pcalls++;
        if (!hubInstalled) { if (pcalls % 60 == 1) HubInstall(L); }
        else if (pcalls % 2000 == 0 && MainState(L)) HubInstall(L);
    }
    return realPcall(L, nargs, nresults, errfunc);
}

/* ---- the loader route --------------------------------------------------------------------------------------------- */
/* L is the main thread of a state whose globals have the engine's `stingray` table (the game's own state) */
static int GameState(lua_State* L)
{
    if (!ents.pushthread || !api.checkstack(L, 4)) return 0;
    int top = api.gettop(L);
    int isMain = ents.pushthread(L) == 1;
    api.settop(L, top);
    if (!isMain) return 0;
    RawGlobal(L, "stingray");
    int game = api.type(L, -1) == LT_TABLE;
    api.settop(L, top);
    return game;
}

/* a loader call (outermost, before the loader runs): the game's state is at an API boundary on its own thread here */
static void LoaderSeen(lua_State* L, int which)
{
    if (!L || hubShutdownRan) return;
    unsigned long t = ThreadId();
    if (!gameL)
    {
        if (!GameState(L) || !Claim()) return;
        luaThread = t;
        if (!mainRegistry) Registry(L, &mainRegistry);
        gameL = L;
        if (!hubOwn.game_thread) hubOwn.game_thread = t;
        tm_log("engine bridge (loader route): the game's main Lua state found in %s (Lua thread %lu)", kLoaderNames[which], t);
    }
    if (L != gameL || t != luaThread || hubL || hubInGame || luaCallL) return;
    if (stateHook) stateHook(L);
    if (!hubInstalled && HubAnyEnabled() && HubInstall(L) && !loaderInstallLogged)
    {
        loaderInstallLogged = 1;
        tm_log("engine bridge (loader route): the game's update wrapped (in a %s call)", kLoaderNames[which]);
    }
}

static int LoadBufferDetour(lua_State* L, const char* b, size_t n, const char* name)
{
    if (loaderDepth++ == 0) LoaderSeen(L, 0);
    int r = realLoadBuffer(L, b, n, name);
    loaderDepth--;
    return r;
}
static int LoadBufferXDetour(lua_State* L, const char* b, size_t n, const char* name, const char* mode)
{
    if (loaderDepth++ == 0) LoaderSeen(L, 1);
    int r = realLoadBufferX(L, b, n, name, mode);
    loaderDepth--;
    return r;
}
static int LoadDetour(lua_State* L, ReaderFn reader, void* data, const char* name)
{
    if (loaderDepth++ == 0) LoaderSeen(L, 2);
    int r = realLoad(L, reader, data, name);
    loaderDepth--;
    return r;
}
static int LoadXDetour(lua_State* L, ReaderFn reader, void* data, const char* name, const char* mode)
{
    if (loaderDepth++ == 0) LoaderSeen(L, 3);
    int r = realLoadX(L, reader, data, name, mode);
    loaderDepth--;
    return r;
}

/* hub->tick: HellForge's game-thread tick (any DLL's tm_engine_tick) */
static void HubTick(void)
{
    if (route != ROUTE_LOADERS || !gameL || hubShutdownRan) return;
    unsigned long t = ThreadId();
    if (t != luaThread)
    {
        if (!tickOffThread++)
            tm_log("engine bridge (loader route): HellForge's game-thread tick runs on thread %lu, not on the game's Lua thread "
                   "%lu: the bridge installs only from the loaders", t, luaThread);
        return;
    }
    if (hubL || hubInGame || luaCallL || loaderDepth) return; /* (inside the hub's frame or one of the bridge's calls) */
    ticks++;
    loaderDepth++; /* (a load the hook or the install makes, e.g. a mod's own luaL_loadbuffer, is not seen again) */
    if (stateHook) stateHook(gameL);
    if (HubAnyEnabled())
    {
        if (!hubInstalled)
        {
            if (ticks % 30 == 1 && HubInstall(gameL) && !tickInstalls++)
                tm_log("engine bridge (loader route): the game's update wrapped from HellForge's game-thread tick");
        }
        else if (ticks % 120 == 0) HubInstall(gameL); /* (re-check: wraps a new update the game or a Lua mod set) */
    }
    loaderDepth--;
}

void tm_engine_tick(void)
{
    const tm_engine_hub* h = hub;
    if (h && h->size >= offsetof(tm_engine_hub, tick) + sizeof h->tick && h->tick) h->tick();
}

static int HookLoaders(tm_engine_hookfn hook, void* user, char* names, size_t cap)
{
    void* targets[4] = {ents.loadbuffer, ents.loadbufferx, ents.load, ents.loadx};
    void* detours[4] = {(void*)LoadBufferDetour, (void*)LoadBufferXDetour, (void*)LoadDetour, (void*)LoadXDetour};
    void** reals[4] = {(void**)&realLoadBuffer, (void**)&realLoadBufferX, (void**)&realLoad, (void**)&realLoadX};
    int n = 0;
    names[0] = 0;
    for (int i = 0; i < 4; i++)
    {
        if (!targets[i]) continue;
        int dup = 0;
        for (int k = 0; k < i; k++) if (targets[k] == targets[i]) dup = 1;
        if (dup) continue;
        void* orig = NULL;
        if (!hook(user, targets[i], detours[i], &orig) || !orig) continue;
        *reals[i] = orig;
        size_t used = strlen(names);
        snprintf(names + used, cap - used, "%s%s", n ? ", " : "", kLoaderNames[i]);
        n++;
    }
    return n;
}

int tm_engine_start(const tm_lua_api* a, const tm_engine_entries* e, tm_engine_hookfn hook, void* user,
                    unsigned long game_thread_id)
{
    if (!tm_engine_attach(a)) return 0;
    if (hub == &hubOwn && route)
    {
        /* started early: the hooks are in; HellForge now names the game thread */
        if (game_thread_id && hubOwn.game_thread != game_thread_id)
        {
            tm_log("engine bridge: the game thread is %lu (the early start took %lu)", game_thread_id, hubOwn.game_thread);
            hubOwn.game_thread = game_thread_id;
        }
        if (route == ROUTE_LOADERS && luaThread && game_thread_id && luaThread != game_thread_id)
            tm_log("engine bridge (loader route): the game's Lua runs on thread %lu, HellForge's game thread is %lu", luaThread, game_thread_id);
        api.pcall = hubOwn.real_pcall;
        return Join();
    }
    if (!hub) hub = FindHub();
    if (hub)
    {
        /* another DLL's hub: its hooks serve this DLL too; this DLL's own Lua calls skip the detour */
        if (hub->real_pcall) api.pcall = hub->real_pcall;
        if (hub != &hubOwn) route = ROUTE_OTHER;
        return Join();
    }
    ents = *e;
    MakeHub(NULL, game_thread_id);
    hubOwn.tick = HubTick;
    realPcall = NULL; /* (the hook fills it before the detour goes live) */
    if (e->pcall && hook(user, e->pcall, (void*)PcallDetour, (void**)&realPcall) && realPcall)
    {
        route = ROUTE_PCALL;
        api.pcall = realPcall; /* our own calls skip the detour */
        hubOwn.real_pcall = realPcall;
        tm_log("engine bridge: route lua_pcall (lua_pcall hooked: the game's Lua state, the install and its re-checks come from its calls)");
    }
    else
    {
        /* lua_pcall is someone else's (HellForge refuses a second hook): the loaders, and HellForge's game-thread tick */
        realPcall = NULL;
        char names[96];
        if (!HookLoaders(hook, user, names, sizeof names))
        {
            snprintf(lastError, sizeof lastError, "neither lua_pcall nor lua51.dll's loaders could be hooked");
            return 0;
        }
        route = ROUTE_LOADERS;
        hubOwn.real_pcall = api.pcall; /* (the exported lua_pcall: through the other mod's detour, as the game's own calls) */
        tm_log("engine bridge: route loaders (lua_pcall could not be hooked: another mod hooked it first): the game's main Lua "
               "state from %s, the update wrapper installed and re-checked from HellForge's game-thread tick", names);
    }
    PublishHub();
    hub = &hubOwn;
    return Join();
}

/* ---- Windows: the game's lua51.dll ------------------------------------------------------------------------------- */
#ifdef _WIN32
int tm_engine_start_win(tm_engine_hookfn hook, void* user, unsigned long game_thread_id)
{
    HMODULE lua = GetModuleHandleA("lua51.dll");
    if (!lua) { snprintf(lastError, sizeof lastError, "lua51.dll is not loaded"); return 0; }
    tm_lua_api a;
#define R(field, name) a.field = (void*)GetProcAddress(lua, name)
    R(gettop, "lua_gettop"); R(settop, "lua_settop"); R(pushvalue, "lua_pushvalue"); R(type, "lua_type");
    R(toboolean, "lua_toboolean"); R(tonumber, "lua_tonumber"); R(tolstring, "lua_tolstring");
    R(touserdata, "lua_touserdata"); R(topointer, "lua_topointer"); R(pushnil, "lua_pushnil");
    R(pushboolean, "lua_pushboolean"); R(pushnumber, "lua_pushnumber"); R(pushlstring, "lua_pushlstring");
    R(pushlightuserdata, "lua_pushlightuserdata"); R(pushcclosure, "lua_pushcclosure"); R(getfield, "lua_getfield");
    R(setfield, "lua_setfield"); R(gettable, "lua_gettable"); R(rawgeti, "lua_rawgeti"); R(createtable, "lua_createtable");
    R(rawset, "lua_rawset"); R(next, "lua_next"); R(pcall, "lua_pcall"); R(error, "lua_error"); R(ref, "luaL_ref");
    R(checkstack, "lua_checkstack"); R(rawget, "lua_rawget");
#undef R
    tm_engine_entries e;
    e.pcall = (void*)a.pcall;
    e.loadbuffer = (void*)GetProcAddress(lua, "luaL_loadbuffer");
    e.loadbufferx = (void*)GetProcAddress(lua, "luaL_loadbufferx");
    e.load = (void*)GetProcAddress(lua, "lua_load");
    e.loadx = (void*)GetProcAddress(lua, "lua_loadx");
    e.pushthread = (int (*)(lua_State*))(void*)GetProcAddress(lua, "lua_pushthread");
    return tm_engine_start(&a, &e, hook, user, game_thread_id);
}
int tm_engine_start_early_win(tm_engine_hookfn hook, void* user) { return tm_engine_start_win(hook, user, 0); }
#endif
