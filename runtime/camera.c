/* Controller layout and the free camera.
 *
 * The d-pad is the C-stick: pressing it gives the game a full C-stick push in that direction
 * (and no d-pad press; platform_ps4.c and the PC's controller code do that).  The PC keyboard's
 * arrows stay the d-pad and the stick, and I/J/K/L stay the C-stick.
 *
 * The right stick is either the C-stick too (the default) or, with the free camera on ("freecam=1" in psorecomp.cfg, or the settings menu), turns the camera:
 * left/right swings it round the player, up/down raises and lowers it.
 *
 * PADRead passes each pad sample through rt_camera_pad; the follow camera
 * (TCameraFollow::calc_follow_position, which puts the eye at the player plus eye_offset turned
 * by yaw) picks the right stick up from there.  The game still swings the camera back behind
 * the player while running, as it always does; standing still, it stays where it was put. */
#include "runtime.h"
#include "ppc.h"

#include <math.h>
#include <stdlib.h>

int g_rt_freecam;
int g_rt_aim = 1; /* R1 is the over-the-shoulder aim ("aim=0" in psorecomp.cfg, or the settings menu: Z) */
static int g_loaded;
static int g_cam_x, g_cam_y; /* right stick, -100..100, while the free camera is on */
static float g_pitch;        /* added to eye_offset.y */

static void load(void) {
    const char *v;
    if (g_loaded) return;
    g_loaded = 1;
    if ((v = rt_config("freecam")) != NULL) g_rt_freecam = atoi(v) != 0;
    if ((v = rt_config("aim")) != NULL) g_rt_aim = atoi(v) != 0;
}

/* ---- over-the-shoulder aim ----------------------------------------------------------------
 * Holding the aim button (R1) stops the player and brings the camera in tight over the right
 * shoulder, as in a modern third-person shooter, with a crosshair in the middle of the screen.
 * Either stick turns the player (left/right) and tilts the view (up/down); the player does not
 * walk.  Aim assist:
 *   - pressing aim snaps onto the enemy nearest the facing direction (within 40 degrees);
 *   - while locked on, the player turns to follow the enemy and the camera keeps it under the
 *     crosshair, at its height;
 *   - turning across an enemy slows the turn, and letting go of the stick with an enemy within
 *     11 degrees locks onto it; pushing the stick away from a locked enemy breaks the lock;
 *   - d-pad left/right (J / L on the PC's keyboard) jumps to the next enemy that side;
 *   - while locked on, the game's own lock-on only sees that enemy, so attacks go at it (the
 *     crosshair turns orange when the weapon does not reach it).
 * The game's own lock-on (a cone in front of the player) then picks the enemy the player faces,
 * so the attack buttons attack it as usual.  Letting go eases the camera back behind the player.
 * Enemies are collected from submit_cursor_candidate, which every targetable object calls each
 * frame. */
static int g_aim;              /* the button is held */
static int g_aim_x, g_aim_y;   /* sticks while aiming, -100..100 */
static int g_aim_dpad, g_aim_dpad_prev; /* d-pad left/right while aiming: -1, 0, 1 */
static int g_aiming;           /* the camera has taken the aim over */
static float g_aim_pitch;      /* look-at height offset */
static float g_aim_blend;      /* 0 = the game's camera, 1 = over the shoulder */
static u32 g_lock;             /* entity id of the enemy locked on, 0 for none */
static u32 g_aim_player;       /* the player doing the aiming */
static int g_lock_reach[2];    /* the game's lock-on took the locked enemy (in reach of the weapon) */
static float g_lock_blend;     /* how far the camera has turned onto it */
static float g_saved_at_rate = -1; /* the game's look-at easing rate, while aiming changes it */
/* and its smoothing flags (0x1C), which aiming clears.  The game sets them only when the camera is
 * reset, so they must be put back: without FLAG_SMOOTH_POSE the eye's wall check
 * (TCameraCtrl::resolve_anchor_obstruction, a ray from the last eye to the new one) is a ray of
 * length zero, and the camera went through walls and trees, filling the view with them */
static s32 g_saved_cam_flags = -1;

static int clamp100(int v) { return v > 100 ? 100 : v < -100 ? -100 : v; }

static int g_lock_in_reach;    /* last frame's g_lock_reach */

/* For the crosshair (menu.c, on the render thread): 0 hidden, 1 free, 2 locked on, 3 locked on
 * but out of the weapon's reach. */
int rt_aim_crosshair(void) { return g_aim_blend < 0.7f ? 0 : !g_lock ? 1 : g_lock_in_reach ? 2 : 3; }

/* The platform layer has already made the d-pad the C-stick (sub_x/sub_y) and put the right
 * stick in cam_x/cam_y. */
void rt_camera_pad(RtPad *pad) {
    load();
    if (!g_rt_aim && (pad->buttons & RT_PAD_AIM)) pad->buttons |= 0x10; /* aim off: R1 is Z, as before */
    g_aim = g_rt_aim && (pad->buttons & RT_PAD_AIM);
    pad->buttons &= ~RT_PAD_AIM;
    if (g_aim) { /* the sticks aim; the player stands */
        g_aim_x = clamp100(pad->stick_x + pad->cam_x);
        g_aim_y = clamp100(pad->stick_y + pad->cam_y);
        /* the C-stick input switches targets instead: the controller's d-pad (J / L on the PC's
         * keyboard, whose arrows are the stick) */
        g_aim_dpad = pad->sub_x > 50 ? 1 : pad->sub_x < -50 ? -1 : 0;
        pad->buttons &= ~0xFu;
        pad->stick_x = pad->stick_y = 0;
        pad->cam_x = pad->cam_y = 0;
        pad->sub_x = pad->sub_y = 0;
    } else {
        g_aim_x = g_aim_y = 0;
        g_aim_dpad = 0;
    }
    if (g_rt_freecam) {
        g_cam_x = pad->cam_x;
        g_cam_y = pad->cam_y;
    } else {
        g_cam_x = g_cam_y = 0;
        if (!pad->sub_x && !pad->sub_y) {
            pad->sub_x = pad->cam_x;
            pad->sub_y = pad->cam_y;
        }
    }
}

/* TCameraFollow (TCameraController is 0x6C bytes, TObject 0x1C) */
enum { CAM_ACTOR = 0x1C, CAM_STATE = 0x24, CAM_YAW = 0x30, CAM_POS = 0x3C, CAM_AT = 0x48, CAM_FOV = 0x54,
       CAM_FLAGS = 0x38, CAM_AT_RATE = 0x5C,
       CAM_EYE_Y = 0xDC + 4, CAM_IDLE = 0xF4, CAM_TARGET_YAW = 0x10C };
/* TObjBase / TObjPlayer */
enum { OB_ID = 0x1C, OB_FLAGS = 0x30, OB_POS = 0x38, OB_ROT_Y = 0x60, OB_CENTER = 0x74, PL_FACING = 0x404 };

#define AIM_BACK 15.0f  /* eye behind the player */
#define AIM_RIGHT 8.0f  /* and to the right: over the right shoulder */
#define AIM_UP 17.0f    /* above the feet: shoulder height */
#define AIM_AHEAD 40.0f /* look-at point ahead of the eye: near, as the game moves it at most 12 a frame */
#define AIM_AT_UP 16.0f /* look-at height before tilting */
#define AIM_FOV 0x2C00  /* a turn is 0x10000: about 62 degrees, the game's own is 77 */
#define AIM_RANGE 450.0f /* enemies further away are not assisted onto */
#define ANG(deg) ((s32)((deg) * 65536.0 / 360.0))

static float lerpf(float a, float b, float t) { return a + (b - a) * t; }
static s32 wrap16(s32 a) { return (s32)(s16)(u16)a; } /* an angle difference, -0x8000..0x7FFF */
static s32 iabs(s32 v) { return v < 0 ? -v : v; }

/* Enemies seen this frame and last: id, aim point (mid-body) */
typedef struct { u32 id; float x, y, z; } AimCand;
#define NCAND 64
static AimCand g_cand[2][NCAND];
static int g_ncand[2], g_cand_fill;

HLE_WRAP(submit_cursor_candidate) {
    u32 o = ARG(0);
    CALL_ORIG(submit_cursor_candidate);
    if (o && (g_aim || g_aim_blend > 0)) {
        u32 id = RD16(o + OB_ID);
        int n = g_ncand[g_cand_fill], i;
        u32 fl = RD32(o + OB_FLAGS);
        /* live enemies only: not a dying one still lying where its loot dropped
         * (TObjBase::is_alive), nor anything else */
        if (id < 0x1000 || id >= 0x4000 || n >= NCAND) return;
        if ((fl & 0x70000000u) != 0x20000000u || (fl & 0x02040800u)) return;
        for (i = 0; i < n; i++)
            if (g_cand[g_cand_fill][i].id == id) return;
        {
            AimCand *c = &g_cand[g_cand_fill][n];
            float py = RDF32(o + OB_POS + 4), cy = RDF32(o + OB_CENTER + 4);
            float dx = RDF32(o + OB_CENTER) - RDF32(o + OB_POS), dz = RDF32(o + OB_CENTER + 8) - RDF32(o + OB_POS + 8);
            c->id = id;
            c->x = RDF32(o + OB_POS);
            c->z = RDF32(o + OB_POS + 8);
            /* the centre point when it is set and near, else a guess at mid-body */
            c->y = cy > py && cy - py < 80 && dx * dx + dz * dz < 900 ? cy : py + 10.0f;
            g_ncand[g_cand_fill] = n + 1;
        }
    }
}

/* The game's lock-on, per action slot and candidate (TMainCursor::try_add_target_candidate:
 * range, cone, then onto the slot's target list).  While aiming locked on, only the locked enemy
 * is let through, so the attack goes at it and no other; whether it got onto a list says whether
 * the weapon reaches it. */
HLE_WRAP(try_add_target_candidate__11TMainCursorFP16LockOnActionSlotPvP10TObjPlayerP19LockOnNearestTarget) {
    u32 cand = ARG(1), owner = ARG(2), id;
    if (!g_lock || !g_aim || !cand || owner != g_aim_player) {
        CALL_ORIG(try_add_target_candidate__11TMainCursorFP16LockOnActionSlotPvP10TObjPlayerP19LockOnNearestTarget);
        return;
    }
    id = RD16(cand + OB_ID);
    if (id != g_lock) {
        RET(0);
        return;
    }
    CALL_ORIG(try_add_target_candidate__11TMainCursorFP16LockOnActionSlotPvP10TObjPlayerP19LockOnNearestTarget);
    if (s->r[3]) g_lock_reach[g_cand_fill] = 1;
}

/* Direction (0x10000 a turn, as rotation_y) and distance from (px, pz) to an enemy. */
static s32 cand_angle(const AimCand *c, float px, float pz, float *dist) {
    float dx = c->x - px, dz = c->z - pz;
    *dist = sqrtf(dx * dx + dz * dz);
    return (s32)(atan2f(dx, dz) * (65536.0f / 6.2831853f)) & 0xFFFF;
}

/* The enemy best to aim at within cone of rot: the smallest angle, nearer ones a little
 * preferred.  side: 0 either way, else only enemies that side (1 right, -1 left) beyond skip. */
static const AimCand *pick(const AimCand *list, int n, float px, float pz, s32 rot, s32 cone, int side, u32 skip) {
    const AimCand *best = NULL;
    float best_score = 1e30f;
    int i;
    for (i = 0; i < n; i++) {
        float dist, score;
        s32 d = wrap16(cand_angle(&list[i], px, pz, &dist) - rot);
        if (dist > AIM_RANGE || dist < 1.0f || list[i].id == skip) continue;
        if (side ? (side > 0 ? -d : d) <= 0 : 0) continue; /* turning right lowers rot */
        if (iabs(d) > cone) continue;
        score = (float)iabs(d) + dist * 4.0f;
        if (score < best_score) {
            best_score = score;
            best = &list[i];
        }
    }
    return best;
}

static const AimCand *find(const AimCand *list, int n, u32 id) {
    int i;
    for (i = 0; i < n; i++)
        if (list[i].id == id) return &list[i];
    return NULL;
}

static void set_facing(u32 pl, s32 rot) {
    float r = (float)rot * (6.2831853f / 65536.0f);
    WR32(pl + OB_ROT_Y, (u32)(rot & 0xFFFF));
    WRF32(pl + PL_FACING, sinf(r));
    WRF32(pl + PL_FACING + 8, cosf(r));
}

static void aim_restore(u32 cam) {
    if (g_saved_at_rate >= 0) {
        WRF32(cam + CAM_AT_RATE, g_saved_at_rate);
        g_saved_at_rate = -1;
    }
    if (g_saved_cam_flags >= 0) {
        WR32(cam + CAM_FLAGS, RD32(cam + CAM_FLAGS) | ((u32)g_saved_cam_flags & 0x1Cu));
        g_saved_cam_flags = -1;
    }
}

/* After the game has placed its camera: while aiming, turn the player (sticks, aim assist) and
 * move the eye and the look-at point toward the over-the-shoulder ones (blended in and out over
 * a few frames; the game eases the view on top of that). */
static void aim_update(u32 cam) {
    u32 pl = RD32(cam + CAM_ACTOR);
    const AimCand *list, *lock = NULL;
    float t, r, fx, fz, px, py, pz, ex, ey, ez, ax, ay, az, dist = 0;
    s32 rot;
    int i, n;
    /* this frame's enemies: those collected since the last camera update */
    list = g_cand[g_cand_fill];
    n = g_ncand[g_cand_fill];
    g_lock_in_reach = g_lock_reach[g_cand_fill];
    g_cand_fill ^= 1;
    g_ncand[g_cand_fill] = 0;
    g_lock_reach[g_cand_fill] = 0;
    g_aim_player = pl;
    if (!pl || RD32(cam + CAM_STATE) != 1) {
        aim_restore(cam);
        g_aiming = 0;
        g_aim_blend = 0;
        g_lock = 0;
        return;
    }
    rot = (s32)RD32(pl + OB_ROT_Y) & 0xFFFF;
    px = RDF32(pl + OB_POS);
    py = RDF32(pl + OB_POS + 4);
    pz = RDF32(pl + OB_POS + 8);
    if (g_aim) {
        int x = g_aim_x, y = g_aim_y, turning = x > 12 || x < -12;
        s32 d = 0;
        if (!g_aiming) { /* just pressed: snap onto the enemy nearest the facing direction */
            const AimCand *c = pick(list, n, px, pz, rot, ANG(40), 0, 0);
            g_aiming = 1;
            g_aim_pitch = 0;
            g_lock = c ? c->id : 0;
            g_lock_blend = 0;
        }
        if (g_aim_dpad && g_aim_dpad != g_aim_dpad_prev) { /* next enemy that side */
            const AimCand *c = pick(list, n, px, pz, rot, ANG(120), g_aim_dpad, g_lock);
            if (c) { /* face it at once, no turn */
                g_lock = c->id;
                rot = cand_angle(c, px, pz, &dist) & 0xFFFF;
                g_lock_blend = 1;
            }
        }
        g_aim_dpad_prev = g_aim_dpad;
        if (g_lock && !(lock = find(list, n, g_lock))) g_lock = 0; /* gone: killed, or out of sight */
        if (lock) {
            d = wrap16(cand_angle(lock, px, pz, &dist) - rot);
            if (turning && (x > 0 ? -d : d) < -ANG(8)) { /* pushed away from it: let go */
                g_lock = 0;
                lock = NULL;
            }
        }
        if (turning) { /* finer near the centre, about 130 degrees a second at full push */
            s32 step = x * (x < 0 ? -x : x) * 8 / 100;
            if (!lock) { /* sticky: slower across an enemy */
                const AimCand *c = pick(list, n, px, pz, rot, ANG(6), 0, 0);
                if (c) step = step * 2 / 5;
            }
            rot = (rot - step) & 0xFFFF;
        } else if (lock) { /* follow the enemy */
            rot = (rot + d / 2) & 0xFFFF;
        } else { /* let go near an enemy: lock on */
            const AimCand *c = pick(list, n, px, pz, rot, ANG(11), 0, 0);
            if (c) g_lock = c->id;
        }
        set_facing(pl, rot);
        if (y > 12 || y < -12) {
            g_aim_pitch += (float)y * (y < 0 ? -y : y) * 0.00002f * AIM_AHEAD; /* push up: look up */
            if (g_aim_pitch < -0.4f * AIM_AHEAD) g_aim_pitch = -0.4f * AIM_AHEAD;
            if (g_aim_pitch > 0.6f * AIM_AHEAD) g_aim_pitch = 0.6f * AIM_AHEAD;
        }
        /* keep the game's camera behind the player, so letting go eases back from there */
        WR32(cam + CAM_YAW, (u32)((rot + 0x8000) & 0xFFFF));
        WR32(cam + CAM_TARGET_YAW, (u32)((rot + 0x8000) & 0xFFFF));
        WR32(cam + CAM_IDLE, 0);
        g_aim_blend += 0.25f;
        if (g_aim_blend > 1) g_aim_blend = 1;
    } else {
        g_aiming = 0;
        g_lock = 0;
        g_aim_blend -= 0.2f;
        if (g_aim_blend <= 0) {
            g_aim_blend = 0;
            aim_restore(cam); /* the game sets these once, not every frame: put them back */
            return;
        }
    }
    g_lock_blend = lock ? (g_lock_blend + 0.5f > 1 ? 1 : g_lock_blend + 0.5f) : 0;
    t = g_aim_blend * g_aim_blend * (3 - 2 * g_aim_blend); /* smoothstep */
    r = (float)rot * (6.2831853f / 65536.0f);
    fx = sinf(r);
    fz = cosf(r);
    /* right of a player facing (fx, fz) is (-fz, fx) */
    ex = px - fx * AIM_BACK - fz * AIM_RIGHT;
    ey = py + AIM_UP;
    ez = pz - fz * AIM_BACK + fx * AIM_RIGHT;
    ax = px + fx * AIM_AHEAD - fz * AIM_RIGHT;
    ay = py + AIM_AT_UP + g_aim_pitch;
    az = pz + fz * AIM_AHEAD + fx * AIM_RIGHT;
    if (lock) { /* look toward the enemy itself, so it sits under the crosshair */
        float dx = lock->x - ex, dy = lock->y - ey, dz = lock->z - ez, l = sqrtf(dx * dx + dy * dy + dz * dz);
        float k = g_lock_blend;
        if (l > 1.0f) {
            l = (AIM_AHEAD + AIM_BACK) / l;
            ax = lerpf(ax, ex + dx * l, k);
            ay = lerpf(ay, ey + dy * l, k);
            az = lerpf(az, ez + dz * l, k);
        }
        /* and keep the tilt there, so letting go of it does not jump */
        if (dist > 1.0f) g_aim_pitch = (lock->y - (py + AIM_AT_UP)) * AIM_AHEAD / dist;
    }
    {
        const float want[6] = { ex, ey, ez, ax, ay, az };
        for (i = 0; i < 6; i++) {
            u32 a = (i < 3 ? cam + CAM_POS : cam + CAM_AT) + (u32)(i % 3) * 4;
            WRF32(a, lerpf(RDF32(a), want[i], t));
        }
    }
    WR32(cam + CAM_FOV, (u32)(s32)lerpf((float)(s32)RD32(cam + CAM_FOV), (float)AIM_FOV, t));
    /* The game eases the view toward this pose, a tenth of the way a frame and at most 12 units,
     * which made aiming floaty and lag behind every turn.  While aiming the eye goes straight
     * there (no FLAG_SMOOTH_POSE / FLAG_SMOOTH_TARGET: TCameraCtrl::update_position), and the
     * look-at point, which that still eases, nearly so (0.16 x rate of the way a frame). */
    if (g_saved_cam_flags < 0) g_saved_cam_flags = (s32)(RD32(cam + CAM_FLAGS) & 0x1Cu);
    WR32(cam + CAM_FLAGS, RD32(cam + CAM_FLAGS) & ~0x1Cu);
    if (g_saved_at_rate < 0) g_saved_at_rate = RDF32(cam + CAM_AT_RATE);
    WRF32(cam + CAM_AT_RATE, 6.0f);
}

/* Keep the eye on the player's side of walls.  The game checks walls with a ray from the last
 * eye to the new one (TCameraCtrl::resolve_anchor_obstruction), which suits its own camera, always
 * trailing behind the player.  The free camera and the aim swing the eye sideways around the
 * player: once a frame left the eye on a wall's surface, the next ray started there, missed, and
 * the eye went through, filling the view with the back of the cliff.  So, with either on, the
 * eye this controller asks for is also checked with a ray from the player's shoulders, the same
 * collision query (csnVector, mask 2305) and the same placement on a hit (the hit point plus the
 * push-out it gives, as TCameraCtrl::clamp_to_target_obstruction). */
#define CSN_VECTOR 0x8007A5D8u
/* the camera's own checks use 2305 (walls); 10400 is the game's line-of-sight test
 * (is_target_obstructed), which also takes the props that block the view, like trees */
#define CSN_CAMERA (2305u | 10400u)
static void wall_check(PPCState *s, u32 cam) {
    u32 pl = RD32(cam + CAM_ACTOR), sp = s->r[1], lr = s->lr, frame, a, b, hit, rec, mask = CSN_CAMERA;
    float ex, ey, ez;
    if (!pl || RD32(cam + CAM_STATE) != 1) return;
    frame = (sp - 96) & ~15u;
    WR32(frame, sp);
    a = frame + 32;
    b = frame + 48;
    WRF32(a, RDF32(pl + OB_POS));
    WRF32(a + 4, RDF32(pl + OB_POS + 4) + AIM_UP);
    WRF32(a + 8, RDF32(pl + OB_POS + 8));
    ex = RDF32(cam + CAM_POS);
    ey = RDF32(cam + CAM_POS + 4);
    ez = RDF32(cam + CAM_POS + 8);
    WRF32(b, ex);
    WRF32(b + 4, ey);
    WRF32(b + 8, ez);
    s->r[1] = frame;
    s->r[3] = a;
    s->r[4] = b;
    s->r[5] = mask;
    ppc_call(s, CSN_VECTOR);
    hit = s->r[3];
    s->r[1] = sp;
    s->lr = lr;
    if (!hit || !(rec = RD32(hit + 4))) return;
    WRF32(cam + CAM_POS, RDF32(rec) + RDF32(rec + 12));
    WRF32(cam + CAM_POS + 4, RDF32(rec + 4) + RDF32(rec + 16));
    WRF32(cam + CAM_POS + 8, RDF32(rec + 8) + RDF32(rec + 20));
}

HLE_WRAP(run_task__13TCameraFollowFv) {
    u32 cam = ARG(0);
    CALL_ORIG(run_task__13TCameraFollowFv);
    aim_update(cam);
    if (g_rt_freecam || g_aim_blend > 0) wall_check(s, cam);
}

static int axis(int v) { return v > 25 || v < -25 ? v : 0; } /* dead zone */

HLE_WRAP(calc_follow_position__13TCameraFollowFv) {
    u32 cam = ARG(0);
    int x = axis(g_cam_x), y = axis(g_cam_y);
    float eye_y;
    if (!g_rt_freecam) {
        CALL_ORIG(calc_follow_position__13TCameraFollowFv);
        return;
    }
    if (x) {
        /* 65536 per turn; full push is about 150 degrees a second at 30 frames a second */
        s32 step = -x * 9; /* push right: the view turns right */
        WR32(cam + CAM_YAW, (u32)(u16)(RD32(cam + CAM_YAW) + (u32)step));
        WR32(cam + CAM_TARGET_YAW, (u32)(u16)(RD32(cam + CAM_TARGET_YAW) + (u32)step));
        WR32(cam + CAM_IDLE, 0); /* or it recenters behind the player after a few seconds */
    }
    if (y) {
        g_pitch -= (float)y * 0.015f; /* push up: the eye drops, the view tilts up */
        if (g_pitch < -14.0f) g_pitch = -14.0f;
        if (g_pitch > 30.0f) g_pitch = 30.0f;
        WR32(cam + CAM_IDLE, 0);
    }
    eye_y = RDF32(cam + CAM_EYE_Y);
    WRF32(cam + CAM_EYE_Y, eye_y + g_pitch);
    CALL_ORIG(calc_follow_position__13TCameraFollowFv);
    WRF32(cam + CAM_EYE_Y, eye_y);
}

/* ---- draw distance --------------------------------------------------------------------------
 * The map is drawn in sections, and three functions decide each frame which ones are on:
 * TScene::cull_sections (the usual one), update_room_visibility_from_camera and
 * update_records_in_range (other area kinds).  All three drop a section farther from the camera
 * than the area's radius (scene_material_root->radius, about 800 in the Forest), and
 * cull_sections also drops props more than 680 in front of the camera (600 plus 80).  That is
 * the pop-in.  "drawdist=<n>" in psorecomp.cfg multiplies both for the length of those calls
 * (default 2; 1 is the original game).  The camera's own far plane is well beyond either, and
 * fog still covers the distance the way it did. */
#define SCENE_ROOT_R13 (-17972)  /* scene_material_root */
#define CULL_NEAR_R2 (-14084)    /* the 600.0f constant cull_sections reads */
#define ROOT_RADIUS 12

static float draw_dist(void) {
    static float k = -1.0f;
    const char *v;
    if (k < 0.0f) {
        k = 2.0f;
        if ((v = rt_config("drawdist")) != NULL) k = (float)atof(v);
        if (k < 1.0f) k = 1.0f;
        if (k > 8.0f) k = 8.0f;
    }
    return k;
}

/* run the game's function with the area radius (and, if near is set, the prop distance) scaled */
static void with_far(PPCState *s, void (*orig)(PPCState *), int near) {
    u32 root = RD32(s->r[13] + (u32)SCENE_ROOT_R13), c = s->r[2] + (u32)CULL_NEAR_R2;
    float k = draw_dist(), r, n = 0;
    if (k <= 1.0f || !root) { orig(s); return; }
    r = RDF32(root + ROOT_RADIUS);
    WRF32(root + ROOT_RADIUS, r * k);
    if (near) { n = RDF32(c); WRF32(c, n * k); }
    orig(s);
    WRF32(root + ROOT_RADIUS, r);
    if (near) WRF32(c, n);
}
static void orig_cull(PPCState *s) { CALL_ORIG(cull_sections__6TSceneFv); }
static void orig_rooms(PPCState *s) { CALL_ORIG(update_room_visibility_from_camera__6TSceneFv); }
static void orig_records(PPCState *s) { CALL_ORIG(update_records_in_range__6TSceneFv); }
HLE_WRAP(cull_sections__6TSceneFv) { with_far(s, orig_cull, 1); }
HLE_WRAP(update_room_visibility_from_camera__6TSceneFv) { with_far(s, orig_rooms, 0); }
HLE_WRAP(update_records_in_range__6TSceneFv) { with_far(s, orig_records, 0); }
