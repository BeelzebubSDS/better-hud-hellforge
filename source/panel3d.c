/* Beelzebub's Better Hud: the floating 3D HUD plane.
 *
 * The plane is a root widget in the game's world-UI GUI context, moved every frame so it sits one unit in front
 * of the UI camera, scaled so one plane pixel is `distance` screen heights. Its frames (posed frames) are
 * placed on it either at a fixed spot or following a unit node (the diver), with smoothing, a slide when their
 * placement changes, a clamp to the screen and a tilt that follows the diver's facing. */
#include <math.h>
#include <string.h>

#include "parts.h"

/* ---- plane setup -------------------------------------------------------------------------------------- */

void hud3d_panel_init(hud3d_panel* p, float width, float height)
{
    memset(p, 0, sizeof *p);
    p->width = width;
    p->height = height;
}

void hud3d_panel_add_frame(hud3d_panel* p, plane_frame* f, float width, float height)
{
    if (p->frame_count < 16) {
        memset(f, 0, sizeof *f);
        f->width = width;
        f->height = height;
        p->frames[p->frame_count++] = f;
    }
}

/* forgets the camera and hides the plane */
void hud3d_panel_hide(hud3d_panel* p)
{
    p->live = 0;
    p->fov = 0.0f;
    p->camera = 0;
    p->posed_camera = 0;
    if (ui_alive(&p->root)) ui_opacity(&p->root, 0.0f);
}

/* ui_in_context callback: the root and its frames */
static void hud3d_panel_build(void* arg)
{
    hud3d_panel* p = (hud3d_panel*)arg;
    if (!ui_make_root(&p->root, (int)FI(world_ui_slot))) return;
    ui_size(&p->root, p->width, p->height);
    ui_opacity(&p->root, 0.0f);
    for (int i = 0; i < p->frame_count; i++) {
        plane_frame* f = p->frames[i];
        if (!ui_make_posed_frame(&f->w)) continue;
        ui_size(&f->w, f->width, f->height);
        ui_opacity(&f->w, 0.0f);
        ui_attach(&p->root, &f->w);
        f->shown = 0;
        f->smooth_on = 0;
        f->placed = 0;
        f->sliding = 0;
    }
    GFN(widget_refresh)(p->root.obj);
}

/* Finds the world-UI context (asking the game to build it when the slot is empty) and makes the plane in it.
 * 1: the plane is live. */
int hud3d_panel_connect(hud3d_panel* p, int on)
{
    p->live = 0;
    p->ctx = 0;
    p->gui = 0;
    if (on) {
        uintptr_t contexts = rd_ptr((const void*)game_rva((uintptr_t)FI(gui_contexts)));
        uintptr_t scene = rd_ptr((const void*)game_rva((uintptr_t)FI(hud_scene_manager)));
        uintptr_t world;
        if (contexts != 0 && scene != 0 && (world = rd_ptr((const void*)(scene + (uintptr_t)FI(ui_world_at)))) != 0) {
            uintptr_t ctx = contexts + (uintptr_t)(FI(gui_context_stride) * FI(world_ui_slot));
            uint8_t state;
            if (rd_u8((const void*)ctx, &state)) {
                if ((int64_t)state == FI(ui_context_live) &&
                    rd_ptr((const void*)(ctx + (uintptr_t)FI(ui_context_world))) == world) {
                    p->ctx = ctx;
                    p->scene = scene;
                    p->gui = rd_ptr((const void*)(ctx + (uintptr_t)FI(ui_context_gui)));
                    if (p->gui == 0) {
                        hud3d_panel_hide(p);
                        return 0;
                    }
                    if (!ui_alive(&p->root)) {
                        hud3d_panel_hide(p);
                        if (!ui_in_context(0, ctx, hud3d_panel_build, p)) return 0;
                    }
                    return ui_alive(&p->root);
                }
                hud3d_panel_hide(p);
                if ((int64_t)state == FI(ui_context_empty))
                    GFN(ui_world_context_build)(0, (uint8_t)FI(world_ui_slot), world, 0,
                                                (uint32_t)(int)FI(ui_context_world_kind));
                return 0;
            }
        }
    }
    hud3d_panel_hide(p);
    return 0;
}

/* a game pose (4x4 floats, rows of 16 bytes) as 4 rows of 3: rows 0-2 normalised, row 3 (position) as is */
static int pose_read(const float* m, float out[12])
{
    float x, y, z;
    if (m == NULL || !rd_f32(&m[0], &x)) return 0;
    for (int r = 0;; r++) {
        if (!rd_f32(&m[1], &y) || !rd_f32(&m[2], &z)) return 0;
        if (r == 3) {
            out[9] = x;
            out[10] = y;
            out[11] = z;
            return 1;
        }
        float len = sqrtf(z * z + x * x + y * y);
        if (len <= 1e-06f) return 0;
        out[r * 3 + 0] = x / len;
        out[r * 3 + 1] = y / len;
        out[r * 3 + 2] = z / len;
        m += 4;
        if (!rd_f32(&m[0], &x)) return 0;
    }
}

static const float* unit_pose(uint32_t unit, int node)
{
    if (node >= 0 && unit != 0 && GFN(unit_alive)(unit)) return (const float*)GFN(unit_world_pose)(unit, node);
    return NULL;
}

/* Puts the plane in front of the UI camera for this frame (cfg: the plane's placement; unit: the diver,
 * whose pose frames following him use). 1: the plane is up. */
int hud3d_panel_update(hud3d_panel* p, const hud3d_place* cfg, uint32_t unit)
{
    if (p->ctx != 0) {
        uintptr_t camman = rd_ptr((const void*)game_rva((uintptr_t)FI(camera_manager)));
        uintptr_t uicam = rd_ptr((const void*)(p->scene + (uintptr_t)FI(ui_camera_at)));
        uintptr_t cam;
        if (camman != 0 && (cam = rd_ptr((const void*)camman), uicam != 0) && cam != 0) {
            float fov = GFN(camera_fov)(cam);
            if (0.0f < fov && fov < 3.1415927f) {
                float t = tanf(fov * 0.5f);
                if (p->fov != fov || p->camera != uicam) {
                    GFN(camera_fov_set)(uicam, fov, (uint32_t)FI(camera_fov_view));
                    p->fov = fov;
                    p->camera = uicam;
                }
                if (p->posed_camera != uicam) {
                    if (!pose_read((const float*)GFN(camera_world_pose)(uicam), p->view)) goto off;
                    p->posed_camera = uicam;
                }
                uint64_t res = GFN(screen_resolution)();
                float rx, ry;
                uint32_t lo = (uint32_t)res, hi = (uint32_t)(res >> 32);
                memcpy(&rx, &lo, 4);
                memcpy(&ry, &hi, 4);
                if (0.0f < rx && 0.0f < ry &&
                    pose_read((const float*)(camman + (uintptr_t)FI(camera_pose_at)), p->cam)) {
                    if (cfg->mode == 0 && !pose_read(unit_pose(unit, 0), p->unit)) {
                        hud3d_panel_hide(p);
                        return 0;
                    }
                    float k = (cfg->distance + cfg->distance) * t / p->height;
                    p->k = k;
                    p->px = t * 2.0f / ry;
                    p->tan_half = t;
                    p->tan_half_x = rx * t / ry;
                    p->tilt = cfg->tilt;
                    p->tilt_max = cfg->tilt_max_deg * 3.1415927f / 180.0f;
                    /* the camera's axes scaled by k, placed one unit along its forward axis */
                    float m[16] = {
                        p->view[0] * k, p->view[1] * k, p->view[2] * k, 0.0f,
                        p->view[3] * k, p->view[4] * k, p->view[5] * k, 0.0f,
                        p->view[6] * k, p->view[7] * k, p->view[8] * k, 0.0f,
                        p->view[9] + p->view[3], p->view[10] + p->view[4], p->view[11] + p->view[5], 1.0f,
                    };
                    GFN(gui_move)(p->gui, m);
                    ui_opacity(&p->root, 1.0f);
                    p->live = 1;
                    return 1;
                }
            }
        }
    }
off:
    hud3d_panel_hide(p);
    return 0;
}

/* Places one frame on the plane. unit/node: what a following frame follows; dt: the frame time (0: no
 * smoothing). 1: shown. */
int hud3d_frame_place(hud3d_panel* p, plane_frame* f, const hud3d_place* c, uint32_t unit, int node, float dt)
{
    if (!p->live || !ui_alive(&f->w)) return 0;
    float hs = f->height * p->k; /* the frame's height in plane units */
    int mode = c->mode, changed;
    if (f->placed == 0) changed = 0;
    else if (f->last_mode == mode && f->last_x == c->x && f->last_y == c->y) changed = 0;
    else {
        f->smooth_on = 0;
        changed = 1;
    }
    f->last_mode = mode;
    f->last_x = c->x;
    f->last_y = c->y;

    float sx, sy;
    if (mode == 0) {
        /* following: the node's position in the diver's frame, smoothed, back to camera space */
        float pos[3];
        const float* pose;
        if (node < 0 || unit == 0 || !GFN(unit_alive)(unit)) goto hide;
        pose = (const float*)GFN(unit_world_pose)(unit, node);
        if (pose == NULL || !rd_f32(&pose[12], &pos[0]) || !rd_f32(&pose[13], &pos[1]) || !rd_f32(&pose[14], &pos[2]))
            goto hide;
        const float* u = p->unit;
        float dx = pos[0] - u[9], dy = pos[1] - u[10], dz = pos[2] - u[11];
        float lx = dx * u[0] + dy * u[1] + dz * u[2];
        float ly = dx * u[3] + dy * u[4] + dz * u[5];
        float lz = dx * u[6] + dy * u[7] + dz * u[8];
        if (dt <= 0.0f || c->smooth <= 0.0f) {
            f->smooth_on = 0;
        } else if (f->smooth_on == 0) {
            f->smooth_pos[0] = lx;
            f->smooth_pos[1] = ly;
            f->smooth_pos[2] = lz;
            f->smooth_on = 1;
        } else {
            float a = 1.0f - expf(-dt / c->smooth);
            float s2 = (lz - f->smooth_pos[2]) * a + f->smooth_pos[2];
            f->smooth_pos[2] = s2;
            float s0 = a * (lx - f->smooth_pos[0]) + f->smooth_pos[0];
            float s1 = a * (ly - f->smooth_pos[1]) + f->smooth_pos[1];
            f->smooth_pos[0] = s0;
            f->smooth_pos[1] = s1;
            float ex = lx - s0, ey = ly - s1, ez = lz - s2;
            float d2 = ez * ez + ex * ex + ey * ey;
            float d = sqrtf(d2);
            if (c->lag_max < d && 0.0f < d2) { /* no further behind than lag_max */
                float q = c->lag_max / d;
                lz = ez * q + s2;
                lx = ex * q + s0;
                ly = ey * q + s1;
            }
        }
        const float* cm = p->cam;
        float wx = (u[6] * lz + u[3] * ly + u[0] * lx + u[9]) - cm[9];
        float wy = (u[7] * lz + u[4] * ly + u[1] * lx + u[10]) - cm[10];
        float wz = (lz * u[8] + ly * u[5] + u[2] * lx + u[11]) - cm[11];
        float cx = wz * cm[2] + wx * cm[0] + cm[1] * wy;
        float depth = wz * cm[5] + wx * cm[3] + cm[4] * wy;
        float cz = wz * cm[8] + wx * cm[6] + wy * cm[7];
        if (depth <= 1e-06f) goto hide;
        sx = c->x * hs + cx / depth;
        float y0 = c->y * hs + cz / depth;
        sy = y0;
        if (c->clamp_low != 0) {
            sy = hs * -0.5f - c->drop * hs;
            if (y0 <= sy) sy = y0;
        }
    } else {
        sx = c->x * hs;
        f->smooth_on = 0;
        sy = c->y * hs;
    }

    /* slide from the old spot when the placement changed */
    if (changed) {
        f->slide[0] = f->last_pos[0] - sx;
        f->slide[1] = f->last_pos[1] - sy;
        f->sliding = 1;
    } else if (f->sliding == 0) {
        goto clamp;
    }
    {
        float decay = 0.0f;
        if (0.0f < dt && 0.0f < c->smooth) decay = expf(-dt / c->smooth);
        f->slide[0] = decay * f->slide[0];
        f->slide[1] = decay * f->slide[1];
        if (p->px <= fabsf(f->slide[0]) || p->px <= fabsf(f->slide[1])) {
            sx = sx + f->slide[0];
            sy = sy + f->slide[1];
        } else {
            f->sliding = 0;
        }
    }

clamp: {
    /* keep it on screen */
    float w = f->width;
    float e = 1.0f - (FF(screen_edge_margin_0) + FF(screen_edge_margin_0));
    float lim_x = p->tan_half_x * e + p->k * w * -0.5f;
    float lim_y = e * p->tan_half + hs * -0.5f;
    float px = 0.0f, py = 0.0f;
    if (0.0f <= lim_x) {
        px = (sx <= lim_x) ? sx : lim_x;
        if (sx < -lim_x) px = -lim_x;
    }
    if (0.0f <= lim_y) {
        py = (sy <= lim_y) ? sy : lim_y;
        if (sy < -lim_y) py = -lim_y;
    }
    f->last_pos[0] = px;
    f->last_pos[1] = py;
    f->placed = 1;

    /* tilt toward where the diver faces (following only) */
    float ux = 0.0f, uy = 0.0f, s = 0.0f, co = 1.0f;
    if (c->mode == 0) {
        const float* u = p->unit;
        const float* cm = p->cam;
        float fx = u[3], fy = u[4], fz = u[5];
        float a = cm[2] * fz + cm[0] * fx + cm[1] * fy;
        float b = cm[8] * fz + cm[6] * fx + cm[7] * fy;
        float len = sqrtf(a * a + b * b);
        if (1e-06f < len) {
            float ang = atan2f(len, fz * cm[5] + fx * cm[3] + fy * cm[4]) * p->tilt;
            ang = (ang <= p->tilt_max) ? ang : p->tilt_max;
            co = cosf(ang);
            s = sinf(ang);
            ux = -a / len;
            uy = b / len;
        }
    }
    float hh = f->height * 0.5f;
    float t = uy * (1.0f - co);
    float m00 = t * uy + co;
    float* m = f->m;
    m[0] = m00;
    m[1] = ux * s;
    m[3] = 0.0f;
    m[4] = ux * -s;
    m[5] = co;
    m[6] = uy * s;
    m[7] = 0.0f;
    float tx = t * ux;
    float m9 = -s * uy;
    m[2] = tx;
    m[8] = tx;
    m[9] = m9;
    float m10 = (1.0f - co) * ux * ux + co;
    m[10] = m10;
    m[11] = 0.0f;
    float hw = w * -0.5f;
    m[12] = tx * -hh + m00 * hw + px / p->k;
    m[13] = ux * s * hw + -m9 * hh;
    m[14] = (py / p->k + hw * tx) - m10 * hh;
    m[15] = 1.0f;
    GFN(posed_frame_set)(f->w.obj, m);
    ui_opacity(&f->w, 1.0f);
    f->shown = 1;
    return 1;
}

hide:
    ui_opacity(&f->w, 0.0f);
    return 0;
}

/* the plane's root widget ticks (layout, pushes) */
void hud3d_panel_tick(hud3d_panel* p, float dt)
{
    if (p->ctx == 0 || p->gui == 0) return;
    ui_root_tick(&p->root, dt);
}

void hud3d_panel_release(hud3d_panel* p)
{
    hud3d_panel_hide(p);
    if (p->ctx != 0 && p->gui != 0) ui_root_tick(&p->root, 0.0f);
    ui_destroy(&p->root);
    for (int i = 0; i < p->frame_count; i++) ui_destroy(&p->frames[i]->w);
    p->ctx = 0;
    p->gui = 0;
}
