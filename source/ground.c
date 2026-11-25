/* Ground markers drawn with the game's own decal unit. Each marker is a decal
 * unit spawned into the world once and reused: placed, scaled and turned when its values change, faded in and
 * out through its material. */
#include <math.h>
#include <string.h>

#include "reticle.h"

#define DECAL_UNIT 0x1b798f4f99a0b8c8ull      /* the game's decal unit */
#define DECAL_MATERIAL 0x927f068f06c591feull  /* its material */
#define DECAL_SLOT 0x130f2a92u                /* the mesh material slot replaced */
#define DECAL_TEXTURE_KEY 0xe1d19c8fu
#define DECAL_FADE_KEY 0x6d8e223bu
#define DECAL_ZERO_KEY_1 0xc572595bu
#define DECAL_ZERO_KEY_2 0x322fc2f6u

typedef struct GroundMarker /* 0x50 bytes */
{
    uint32_t unit;      /* 0x00 */
    int32_t id;         /* 0x04 */
    uintptr_t mesh;     /* 0x08 */
    uintptr_t material; /* 0x10 */
    uint64_t texture;   /* 0x18 */
    float pos[3];       /* 0x20 */
    float scale[3];     /* 0x2c */
    float yaw;          /* 0x38 */
    float fade;         /* 0x3c: 0..1 */
    int32_t active;     /* 0x40: holds an id */
    int32_t on;         /* 0x44: wanted this frame */
    int32_t placed;     /* 0x48 */
    uint32_t pad;
} GroundMarker;
_Static_assert(sizeof(GroundMarker) == 0x50, "GroundMarker is 0x50 bytes");

static uintptr_t groundWorld;
static uintptr_t groundFailedWorld;    /* told the log for this world */
static int groundCount;
static GroundMarker groundMarkers[128];
static float groundLast;

/* spawn pose: a 4x4 matrix turning the decal flat */
static const uint32_t kDecalPose[16] = {
    0x3f800000, 0, 0, 0, 0, 0x3309705f, 0xbf7fffff, 0, 0, 0x3f7fffff, 0x3309705f, 0, 0, 0, 0, 0x3f800000,
};

/* Once per frame: a new world drops the markers (their units died with it); every marker starts unwanted. */
void ground_begin(uintptr_t world)
{
    if (world != groundWorld)
    {
        groundWorld = world;
        groundFailedWorld = 0;
        groundCount = 0;
        return;
    }
    if (groundCount < 1)
    {
        if (groundCount == 0) return;
    }
    else
        for (int i = 0; i < groundCount; i++) groundMarkers[i].on = 0;
    if (!GFN(unit_alive)(groundMarkers[0].unit)) groundCount = 0;
}

/* Spawns one more decal unit; 1 when it is ready (groundCount grew). */
static int ground_spawn(void)
{
    float pose[16];
    memcpy(pose, kDecalPose, sizeof pose);
    uint32_t unit = GFN(world_spawn_unit)(groundWorld, DECAL_UNIT, pose);
    if (unit == 0) return 0;
    GroundMarker* m = &groundMarkers[groundCount];
    memset(m, 0, sizeof *m);
    m->unit = unit;
    GFN(unit_visibility_set)(unit, 0, 1);
    GFN(unit_material_set)(unit, DECAL_SLOT, DECAL_MATERIAL);
    if (GFN(unit_mesh_count)(unit) == 1)
    {
        uintptr_t mesh = GFN(unit_mesh)(unit, 0);
        m->mesh = mesh;
        if (mesh)
        {
            uintptr_t slots = rd_ptr(AT(mesh, mesh_material_slots));
            uintptr_t materials = rd_ptr(AT(mesh, mesh_materials));
            uint32_t count;
            if (materials != 0 && slots != 0 && rd_u32(AT(mesh, mesh_material_count), &count) && count - 0x41u > 0xffffffbfu)
            {
                int found = -1;
                for (uint32_t i = 0; i < count; i++)
                {
                    uint32_t key;
                    if (rd_u32((const void*)(slots + 4 * (uint64_t)i), &key) && key == DECAL_SLOT)
                    {
                        if (found >= 0) goto no_material; /* not unique */
                        found = (int)i;
                    }
                }
                if (found >= 0)
                {
                    m->material = rd_ptr((const void*)(materials + (uint64_t)(uint32_t)found * 8));
                    if (m->material)
                    {
                        GFN(material_float_set)(m->material, DECAL_ZERO_KEY_1, 0.0f);
                        GFN(material_float_set)(m->material, DECAL_ZERO_KEY_2, 0.0f);
                        GFN(unit_lod_static)(unit, 1);
                        groundCount++;
                        return 1;
                    }
                    goto destroy;
                }
            }
        no_material:
            m->material = 0;
        }
    }
destroy:
    GFN(world_destroy_unit)(groundWorld, unit);
    return 0;
}

/* Shows marker id this frame at pos (width x length, turned by yaw) with texture. */
void ground_place(int id, const float pos[3], float width, float length, float yaw, uint64_t texture)
{
    if (groundWorld == 0 || !(length > 0.0f) || !(width > 0.0f) || groundFailedWorld == groundWorld) return;

    GroundMarker* m = NULL;
    for (int i = 0; i < groundCount && !m; i++)
        if (groundMarkers[i].active && groundMarkers[i].id == id) m = &groundMarkers[i];
    if (!m)
        for (int i = 0; i < groundCount; i++)
            if (!groundMarkers[i].active && groundMarkers[i].fade == 0.0f)
            {
                m = &groundMarkers[i];
                break;
            }
    if (!m)
    {
        if (groundCount == 0)
        {
            /* the decal unit and its material must be loaded in this world */
            uintptr_t manager = rd_ptr(AT(groundWorld, world_resource_manager));
            uintptr_t global = rd_ptr((const void*)exe_rva((uintptr_t)FI(resource_global)));
            uintptr_t owner = global ? rd_ptr(AT(global, resource_owner)) : 0;
            int loaded = 0;
            if (manager)
            {
                uint64_t type = RES_TYPE_UNIT, name = DECAL_UNIT, out = 0;
                if (GFN(resource_open)(manager, &type, &name, &out) && owner)
                {
                    type = RES_TYPE_TEXTURE;
                    name = DECAL_MATERIAL;
                    out = 0;
                    loaded = GFN(resource_open)(owner, &type, &name, &out) != 0;
                }
            }
            if (!loaded)
            {
                groundFailedWorld = groundWorld;
                bh_log("ground markers: the game's decal is not loaded here");
                return;
            }
        }
        if (groundCount > 0x7f) return;
        int before = groundCount;
        if (!ground_spawn())
        {
            if (groundCount != 0) return;
            groundFailedWorld = groundWorld;
            bh_log("ground markers: the decal could not be made");
            return;
        }
        m = &groundMarkers[before];
    }

    if (!m->active) m->placed = 0;
    m->active = 1;
    m->on = 1;
    m->id = id;
    if (m->texture != texture)
    {
        GFN(material_texture_set)(m->material, DECAL_TEXTURE_KEY, texture);
        GFN(mesh_instance_refresh)(m->mesh);
        m->texture = texture;
    }
    float narrow = width < length ? width : length;
    int moved = !m->placed || m->pos[0] != pos[0] || m->pos[1] != pos[1] || m->pos[2] != pos[2];
    if (moved)
    {
        GFN(unit_local_position_set)(m->unit, 0, pos);
        m->pos[0] = pos[0];
        m->pos[1] = pos[1];
        m->pos[2] = pos[2];
    }
    if (!m->placed || m->scale[0] != width || m->scale[1] != narrow || m->scale[2] != length)
    {
        float scale[3] = {width, narrow, length};
        GFN(unit_local_scale_set)(m->unit, 0, scale);
        m->scale[0] = scale[0];
        m->scale[1] = scale[1];
        m->scale[2] = scale[2];
    }
    if (!m->placed || m->yaw != yaw)
    {
        /* yaw about the up axis, after the decal's own -90 degree turn */
        float s = sinf(yaw * 0.5f), c = cosf(yaw * 0.5f);
        float q[4] = {
            c * -0.70710677f + s * -0.0f,
            c * 0.0f + s * -0.70710677f,
            c * 0.0f + s * 0.70710677f,
            c * 0.70710677f + s * -0.0f,
        };
        GFN(unit_local_rotation_set)(m->unit, 0, q);
        m->yaw = yaw;
    }
    m->placed = 1;
}

/* Once per frame after placing: fades each marker toward wanted (0.12 s), hiding it at 0 and freeing it. */
void ground_fade(float now)
{
    float dt = 0.016666668f;
    if (isfinite(now) && isfinite(groundLast) && groundLast < now && now - groundLast < 0.25f) dt = now - groundLast;
    groundLast = now;
    for (int i = 0; i < groundCount; i++)
    {
        GroundMarker* m = &groundMarkers[i];
        float step = m->on ? dt : -dt;
        float v = step / 0.12f + m->fade;
        float c = 1.0f;
        if (v <= 1.0f) c = v;
        if (v < 0.0f) c = 0.0f;
        if (c != m->fade)
        {
            if (c > 0.0f)
            {
                GFN(material_float_set)(m->material, DECAL_FADE_KEY, c);
                if (m->fade == 0.0f) GFN(unit_visibility_set)(m->unit, 1, 1);
            }
            else if (c == 0.0f)
                GFN(unit_visibility_set)(m->unit, 0, 1);
            m->fade = c;
        }
        if (c == 0.0f && !m->on) m->active = 0;
    }
}

/* Destroys the markers' units (the world is going). */
void ground_clear(void)
{
    if (groundWorld != 0)
        for (int i = 0; i < groundCount; i++)
            if (GFN(unit_alive)(groundMarkers[i].unit)) GFN(world_destroy_unit)(groundWorld, groundMarkers[i].unit);
    groundCount = 0;
    groundWorld = 0;
}
