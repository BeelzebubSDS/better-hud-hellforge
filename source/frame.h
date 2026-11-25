/* Beelzebub's Better Hud: the per-frame driver (frame.c). */
#ifndef BH_FRAME_H
#define BH_FRAME_H

#include "bhud.h"

void bh_log_started(void);     /* "Beelzebub's Better Hud <version> started" */
void bh_frame(float dt);       /* once per game frame, before the game's update (dt: unused) */
void bh_frame_nothing(void);   /* after the game's update: nothing */
void bh_shutdown(void* user);  /* tm_pcallc callback: tears the HUD down */

#endif
