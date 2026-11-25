/* Beelzebub's Better Hud: what the shared runtime (rt/) expects from the Lua compiler's runtime (rt/lr.c), which this
 * mod does not link: it runs no compiled Lua, so tm_error never has a Lua source position to report. */
int lr_line;
const char* lr_chunk = "?";
