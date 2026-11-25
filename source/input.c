/* Beelzebub's Better Hud: mouse and keyboard.
 *
 * The mouse wheel pick (scrolling through the stratagem list) needs the game's mouse: the wheel's axis and the left
 * button, which the game's Lua reads through stingray.Mouse. These calls go through the engine bridge, protected: an
 * engine error (or a call outside the game's update) reads as nil. */
#include "input.h"

#include "bhud.h"
#include "tm.h"
#include "tm_engine.h"

/* one engine call: stingray[ns][fn](args...) -> result (nil when it failed) */
typedef struct EngineCall
{
    const char* ns;
    const char* fn;
    uint64_t argc;
    tv args[2];
    tv result;
} EngineCall;

static double s_wheelAxis = -1.0;   /* Mouse.axis_id("wheel") */
static double s_leftButton = -1.0;  /* Mouse.button_id("left") */
static char s_probed;

static void CallBody(void* user)
{
    EngineCall* c = user;
    tv ns, fn, rets[TM_MAXRET];
    tv stingray = tm_gets(tm_G(), "stingray");
    if (stingray.t != TV_TAB) return;
    ns = tm_gets(stingray, c->ns);
    if (ns.t != TV_TAB) return;
    fn = tm_gets(ns, c->fn);
    if (fn.t == TV_NIL) return;
    tm_call(tm_engine_callable(fn), (int)c->argc, c->args, rets);
    c->result = rets[0];
}

/* the call's result, nil outside the game's update or when the call failed */
static tv Call(EngineCall* c)
{
    tv err;
    if (tm_engine_in_frame() && tm_pcallc(CallBody, c, &err)) return c->result;
    return NIL;
}

int input_mouse_ready(void)
{
    if (!s_probed)
    {
        s_probed = 1;
        EngineCall wheel = {"Mouse", "axis_id", 1, {S("wheel"), NIL}, NIL};
        tv w = Call(&wheel);
        EngineCall left = {"Mouse", "button_id", 1, {S("left"), NIL}, NIL};
        tv l = Call(&left);
        if (w.t == TV_NUM) s_wheelAxis = w.n;
        if (l.t == TV_NUM) s_leftButton = l.n;
        if (s_wheelAxis < 0.0 || s_leftButton < 0.0)
            bh_log("input: the game's mouse is not readable; the mouse wheel pick is off");
    }
    return 0.0 <= s_wheelAxis && 0.0 <= s_leftButton;
}

float input_wheel(void)
{
    if (!input_mouse_ready()) return 0.0f;
    EngineCall axis = {"Mouse", "axis", 1, {N(s_wheelAxis), NIL}, NIL};
    tv v = Call(&axis);
    if (v.t == TV_NIL) return 0.0f;
    EngineCall y = {"Vector3", "y", 1, {v, NIL}, NIL};
    tv r = Call(&y);
    if (r.t == TV_NUM) return (float)r.n;
    return 0.0f;
}

int input_left_released(void)
{
    if (!input_mouse_ready()) return 0;
    EngineCall released = {"Mouse", "released", 1, {N(s_leftButton), NIL}, NIL};
    tv v = Call(&released);
    if (v.t == TV_BOOL) return v.b;
    return v.t != TV_NIL;
}

int input_any_key(void)
{
    EngineCall any = {"Keyboard", "any_pressed", 0, {NIL, NIL}, NIL};
    return tm_truthy(Call(&any));
}
