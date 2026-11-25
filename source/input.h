/* Beelzebub's Better Hud: mouse and keyboard through the game's own Lua input objects (input.c).
 *
 * The game's stingray.Mouse / stingray.Keyboard are called through the engine bridge (tm_engine.h), so these work only
 * inside the game's Lua update (the frame); outside it they read nothing (0 / false). */
#ifndef BHUD_INPUT_H
#define BHUD_INPUT_H

/* 1 when the game's mouse wheel axis and left button were found (looked up once; logged when not) */
int input_mouse_ready(void);
/* the mouse wheel's movement this frame (Mouse.axis(wheel).y), 0 */
float input_wheel(void);
/* the left mouse button was released this frame */
int input_left_released(void);
/* any keyboard key was pressed this frame */
int input_any_key(void);

#endif
