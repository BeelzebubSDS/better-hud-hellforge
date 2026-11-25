/* Beelzebub's Better Hud: world markers, part 1 (markers.c).
 *
 * The markers frame: the throw arc of a held grenade / beacon, the EXO launcher arc and the weapon arc (flight
 * path, landing ring or corners, blast area), the throw range text, the strike zones of held / called beacons,
 * barrage shells and eagle strikes. Its helpers (arc simulation, rays, zone sizing and drawing, the death marker
 * and the enemy reinforcement markers) are in markers_world.c, whose header holds the shared types and globals.
 */
#ifndef MARKERS_H
#define MARKERS_H

#include "bhud.h"
#include "markers_world.h"

/* Once per frame after the 3D HUD part. `panel` (the self panel) is not used. */
void markers_frame(const BhSelfPanel* panel);

#endif
