/* ARRANGE MODE: bullet cancel (destroyed enemy, living enemy and chain rules) and the medal magnet.
 *
 * Freestanding code, built by patcher/build_cancel.sh into a flat binary that make_patch.py (and the web
 * patcher page) place at VA 0x5C8400 inside the new .gwg section. The entry point is the first function.
 *
 * Hook A (0x4B6AB0, the item spawner every enemy kill goes through) queues the position of each item drop
 * while the mode byte is 1. Hook B (0x4BF5E0, the stage update) calls arrange_cancel() once per frame:
 * every bullet within the "enemy" radius of a queued drop, and every bullet within the "chain" radius of an
 * already chosen bullet, is moved onto a private list, and the game's own clear (0x4B9AC0) is then run on
 * that private list. The game's clear is what turns a bullet into gold (BONUS_SS), unlinks it and frees it.
 *
 * The living-enemy rule walks the stage's scene tree (node +0x10 = first child, +4 = next sibling, circular)
 * and collects the enemies: nodes whose vtable is in the class table at 0x5C8E00 (classes whose death handler
 * drops items, found by patcher analysis), that belong to this stage (+0x578), are spawned (+0x20 ==
 * 0x01010101) and are not dead (the float at +0x57C is cleared to 0 when the enemy is destroyed). Every
 * bullet within the "body" radius of such an enemy, measured on the ground plane (x and z of the world
 * matrix translation at +0x194 / +0x1B4), turns into gold too.
 *
 * The medal magnet (magnet_pull, run first every frame in ARRANGE MODE) pulls the gold medals toward the
 * player's pickup circle. Medals are plain records in a circular singly linked list (sentinel
 * [stage+0x334], record: +4 next, +0xC/+0x10/+0x14 position in the scroll node's local space, +0x18/+0x1C/
 * +0x20 velocity). The game itself moves them (position += velocity) and collects one when its projected
 * screen position falls inside a pickup circle (stage +0x3C4 count, +0x3C8 pointer array; record +4 x, +8 y,
 * +0x10 radius, in screen pixels). A medal inside the magnet radius of the nearest circle is pushed toward
 * the circle centre: its screen displacement is turned into a position change with a numeric Jacobian taken
 * through the game's own transform (0x509980) and projection (0x499d10), so no axis layout is assumed, and
 * its velocity is cleared so the pull is not fought by the fall. The game's normal pickup then collects it.
 *
 * Radii are squared world units stored by the patcher at 0x5C8200 / 0x5C8204 / 0x5C8208 (they are
 * constants of the patch, not ini keys).
 */
typedef unsigned int u32;
typedef float f32;
#define MODE     (*(volatile unsigned char *)0x5C8010)
#define QN       (*(volatile u32 *)0x5C80F0)
#define QPOS     ((volatile f32 *)0x5C8100)
#define R_ENEMY2 (*(volatile f32 *)0x5C8200)
#define R_CHAIN2 (*(volatile f32 *)0x5C8204)
#define R_BODY2  (*(volatile f32 *)0x5C8208)
#define MAG_R    (*(volatile f32 *)0x5C820C)              /* magnet radius, screen px */
#define MAG_MIN  (*(volatile f32 *)0x5C8210)              /* smallest pull per frame, px */
#define MAG_GAIN (*(volatile f32 *)0x5C8214)              /* extra px of pull per px the medal is inside the radius */
#define MAG_H    (*(volatile f32 *)0x5C8218)              /* probe step for the Jacobian, local units */
#define MAG_DET  (*(volatile f32 *)0x5C821C)              /* smallest usable Jacobian determinant */
#define NCLS     (*(volatile u32 *)0x5C9DFC)              /* enemy class table: count, then the vtables */
#define CLS      ((volatile u32 *)0x5C9E00)
#define PRIV     0x5C8300u
#define MAXB     2048
/* scratch tables live in the .gwg section's zero-filled tail (the game's stack is not probed for 17 KB) */
#define NODES    ((volatile u32 *)0x5CF000)
#define PXYZ     ((volatile f32 *)0x5D1000)               /* 3 floats per bullet */
#define HIT      ((volatile unsigned char *)0x5D7000)
#define STK      ((volatile u32 *)0x5CE000)               /* scene tree walk stack, 512 entries */
#define EPOS     ((volatile f32 *)0x5CE800)               /* living enemies: x, z; 256 entries */
#define MAXE     256
#define EPY      ((volatile f32 *)0x5D7800)               /* living enemies: height (world y), same index as EPOS */
#define ENODE    ((volatile u32 *)0x5D7C00)               /* living enemies: the node, same index as EPOS */
#define NENEM    (*(volatile u32 *)0x5C8328)              /* how many entries the last scan left in EPOS / EPY / ENODE */
#define ECHO_R2  (*(volatile f32 *)0x5C832C)              /* a shot belongs to an enemy at most this far away (world units squared) */
#define ITEMS    ((volatile u32 *)0x5CD800)               /* item scene nodes found by the scan, 128 entries */
#define NITEM    (*(volatile u32 *)0x5C8024)
#define W(a)     (*(volatile u32 *)(a))
typedef unsigned long long u64;
#define EXT_STEP (*(volatile u64 *)0x5C8340)              /* extra life every this many points */
#define EXT_CAP  (*(volatile u32 *)0x5C8348)              /* most the game's ship counter may reach (ships in play + stock) */
#define EXT_NEXT ((volatile u64 *)0x5C8350)               /* per player: the score of the next extra life, 0 = not set yet */

/* Enemy shots twice as often: every call of the game's bullet spawner (0x4B5820) is recorded by hook C (arrange_echo) and
 * played again ECHO_DELAY frames later by echo_replay, which runs once per frame from arrange_cancel. */
#define ECHO_HEAD  (*(volatile u32 *)0x5C8310)           /* next free queue slot (counts up forever) */
#define ECHO_TAIL  (*(volatile u32 *)0x5C8314)           /* oldest recorded shot */
#define ECHO_FRAME (*(volatile u32 *)0x5C8318)           /* frames seen while in ARRANGE MODE */
#define ECHO_STAGE (*(volatile u32 *)0x5C831C)           /* the stage object the queue belongs to */
#define ECHO_BUSY  (*(volatile u32 *)0x5C8320)           /* 1 while the replay itself is calling the spawner */
#define ECHO_DELAY (*(volatile u32 *)0x5C8324)           /* frames between a shot and its repeat */
#define ECHO_MAX   2048                                    /* queue slots, a power of two */
#define ECHO       ((volatile u32 *)0x5D8000)              /* 12 dwords per slot: pos[3], dir[3], arg3, arg4, due frame */
typedef u32 (__attribute__((thiscall)) *SpawnFn)(void *stage, f32 *pos, f32 *dir, u32 a3, u32 a4);

typedef f32 *(__attribute__((thiscall)) *WorldFn)(void *node, f32 *out);
typedef void (__attribute__((thiscall)) *ClearFn)(void *stage);

/* The entry point: the patch places this blob at 0x5C8400 and hook B calls that address, so this function must
 * be the first one in the blob (build_cancel.sh compiles with -fno-toplevel-reorder and checks it). */
static void arrange_cancel_inner(u32 stage);
void arrange_cancel(u32 stage) { arrange_cancel_inner(stage); }

/* Second entry of the blob (hook C calls it, build_cancel.sh checks it sits at offset 5): record one spawner call.
 * a points at the spawner's stack arguments: pos*, dir*, arg3, arg4. */
void arrange_echo(u32 stage, volatile u32 *a)
{
    u32 head = ECHO_HEAD;
    if (ECHO_BUSY || ECHO_STAGE != stage || !a[0] || !a[1]) return;
    if (head - ECHO_TAIL >= ECHO_MAX) return;        /* queue full: this shot is not repeated */
    volatile u32 *e = ECHO + (head & (ECHO_MAX - 1)) * 12;
    volatile u32 *p = (volatile u32 *)a[0], *d = (volatile u32 *)a[1];
    volatile f32 *pf = (volatile f32 *)p;
    /* the shot belongs to the living enemy nearest to where it starts (on the ground plane); none close enough = not repeated */
    u32 n = NENEM;
    int best = -1, k;
    f32 bd = ECHO_R2;
    for (k = 0; k < (int)n; k++) {
        f32 dx = pf[0] - EPOS[k * 2], dz = pf[2] - EPOS[k * 2 + 1], dd = dx * dx + dz * dz;
        if (dd < bd) { bd = dd; best = k; }
    }
    if (best < 0) return;
    ((volatile f32 *)e)[0] = pf[0] - EPOS[best * 2];  /* where the shot starts, relative to its enemy */
    ((volatile f32 *)e)[1] = pf[1] - EPY[best];
    ((volatile f32 *)e)[2] = pf[2] - EPOS[best * 2 + 1];
    e[3] = d[0]; e[4] = d[1]; e[5] = d[2];
    e[6] = a[2]; e[7] = a[3];
    e[8] = ECHO_FRAME + ECHO_DELAY;
    e[9] = ENODE[best];
    ECHO_HEAD = head + 1;
}

static void echo_replay(u32 stage)
{
    if (ECHO_STAGE != stage) { ECHO_STAGE = stage; ECHO_HEAD = ECHO_TAIL = 0; }
    ECHO_FRAME++;
    u32 tail = ECHO_TAIL, head = ECHO_HEAD;
    int budget = 512;                                /* most repeats per frame; the rest wait for the next one */
    while (tail != head && budget-- > 0) {
        volatile u32 *e = ECHO + (tail & (ECHO_MAX - 1)) * 12;
        if ((int)(e[8] - ECHO_FRAME) > 0) break;
        f32 pos[3], dir[3];
        u32 node = e[9], a3 = e[6], a4 = e[7];
        int k, at = -1;
        for (k = 0; k < (int)NENEM; k++) if (ENODE[k] == node) { at = k; break; }
        ((volatile u32 *)dir)[0] = e[3]; ((volatile u32 *)dir)[1] = e[4]; ((volatile u32 *)dir)[2] = e[5];
        tail++;
        ECHO_TAIL = tail;
        if (at < 0) continue;                        /* the enemy is gone (destroyed or left): no repeat */
        pos[0] = EPOS[at * 2] + ((volatile f32 *)e)[0];
        pos[1] = EPY[at] + ((volatile f32 *)e)[1];
        pos[2] = EPOS[at * 2 + 1] + ((volatile f32 *)e)[2];
        ECHO_BUSY = 1;
        ((SpawnFn)0x4B5820)((void *)stage, pos, dir, a3, a4);
        ECHO_BUSY = 0;
    }
}

typedef void (__attribute__((thiscall)) *SetPosFn)(void *node, f32 *pos);
typedef void (__attribute__((thiscall)) *ProjFn)(void *stage, f32 *out, f32 *world);

/* One scan of the scene tree per frame. Living enemies (position on the ground plane) go to EPOS; the pickup
 * items that are scene nodes (vtables 0x598B10, 0x598BC8, 0x598C90: the classes whose pickup check tests the
 * stage's pickup circles, with +0x558 = the stage) go to ITEMS. Returns the number of enemies. */
static int scan_tree(u32 stage)
{
    int ne = 0, ni = 0, visits = 0, sp = 0, ok = 1, j;
    volatile u32 *stk = STK;
    volatile f32 *epos = EPOS;
    u32 first = W(stage + 0x10), ncls = NCLS;
    if (ncls > 128) ncls = 0;
    if (first) stk[sp++] = first;
    while (sp > 0 && ok) {
        u32 head = stk[--sp], nd = head;
        do {
            if (++visits > 6000 || (nd & 3) || nd < 0x10000 || nd > 0x7FF00000) { ok = 0; break; }
            u32 vt = W(nd);
            if (vt == 0x598B10u || vt == 0x598BC8u || vt == 0x598C90u) {
                if (W(nd + 0x558) == stage && ni < 128) ITEMS[ni++] = nd;
            } else {
                int isenemy = 0;
                for (j = 0; j < (int)ncls; j++) if (CLS[j] == vt) { isenemy = 1; break; }
                if (isenemy && W(nd + 0x20) == 0x01010101u && W(nd + 0x578) == stage && (W(nd + 0x57C) << 1) != 0 && ne < MAXE) {
                    epos[ne * 2] = *(volatile f32 *)(nd + 0x194);
                    epos[ne * 2 + 1] = *(volatile f32 *)(nd + 0x1B4);
                    EPY[ne] = *(volatile f32 *)(nd + 0x1A4);
                    ENODE[ne] = nd;
                    ne++;
                }
            }
            u32 c = W(nd + 0x10);
            if (c && c != nd) {
                if (sp >= 500) { ok = 0; break; }
                stk[sp++] = c;
            }
            nd = W(nd + 4);
        } while (nd && nd != head);
    }
    NITEM = ok ? ni : 0;
    NENEM = ok ? ne : 0;
    return ok ? ne : 0;                               /* odd tree: skip the enemy rule and the item pull this frame */
}

/* kind 0 = a medal record (position at +0xC, world position by 0x509980); kind 1 = an item scene node
 * (position at +0xC4 set through the game's own setter 0x417A90, world position by 0x44EE30) */
static void obj_get(u32 o, int kind, f32 *p)
{
    u32 b = o + (kind ? 0xC4u : 0xCu);
    int k;
    for (k = 0; k < 3; k++) p[k] = *(volatile f32 *)(b + 4 * k);
}

static void obj_set(u32 o, int kind, f32 *p)
{
    int k;
    if (kind) { ((SetPosFn)0x417A90)((void *)o, p); return; }
    for (k = 0; k < 3; k++) *(volatile f32 *)(o + 0xC + 4 * k) = p[k];
}

/* screen position (px) through the game's own transform and projection */
static void obj_screen(u32 stage, u32 o, int kind, f32 *s)
{
    f32 w[3], t[4];
    w[0] = w[1] = w[2] = 0.0f;
    f32 *wp = ((WorldFn)(kind ? 0x44EE30u : 0x509980u))((void *)o, w);
    ((ProjFn)0x499D10)((void *)stage, t, wp);
    s[0] = t[0];
    s[1] = t[1];
}

static void pull_one(u32 stage, u32 o, int kind, int nc, f32 *cx, f32 *cy)
{
    f32 s0[2], s1[2], p0[3], p1[3], jx[3], jy[3], h = MAG_H;
    int i, k;
    obj_screen(stage, o, kind, s0);
    f32 bd = MAG_R * MAG_R, dx = 0.0f, dy = 0.0f;     /* nearest pickup circle inside the radius */
    for (i = 0; i < nc; i++) {
        f32 ex = cx[i] - s0[0], ey = cy[i] - s0[1], dd = ex * ex + ey * ey;
        if (dd < bd) { bd = dd; dx = ex; dy = ey; }
    }
    f32 dist = __builtin_sqrtf(bd);
    if (!(dist < MAG_R) || dist <= 1.0f) return;
    f32 step = MAG_MIN + (MAG_R - dist) * MAG_GAIN;
    if (step > dist) step = dist;
    f32 wx = dx / dist * step, wy = dy / dist * step; /* wanted screen move, px */
    obj_get(o, kind, p0);
    for (k = 0; k < 3; k++) {                         /* numeric Jacobian of the screen position */
        for (i = 0; i < 3; i++) p1[i] = p0[i];
        p1[k] += h;
        obj_set(o, kind, p1);
        obj_screen(stage, o, kind, s1);
        jx[k] = (s1[0] - s0[0]) / h;
        jy[k] = (s1[1] - s0[1]) / h;
    }
    obj_set(o, kind, p0);
    int ba = 0, bb = 1;                               /* the two axes that move the picture the most */
    f32 bdet = 0.0f;
    for (i = 0; i < 3; i++) {
        int a = i, b = (i + 1) % 3;
        f32 det = jx[a] * jy[b] - jy[a] * jx[b];
        f32 ad = det < 0.0f ? -det : det;
        if (ad > bdet) { bdet = ad; ba = a; bb = b; }
    }
    if (bdet > MAG_DET) {
        f32 det = jx[ba] * jy[bb] - jy[ba] * jx[bb];
        p1[0] = p0[0]; p1[1] = p0[1]; p1[2] = p0[2];
        p1[ba] += (wx * jy[bb] - wy * jx[bb]) / det;
        p1[bb] += (jx[ba] * wy - jy[ba] * wx) / det;
        obj_set(o, kind, p1);
        if (!kind) { W(o + 0x18) = 0; W(o + 0x1C) = 0; W(o + 0x20) = 0; }   /* a medal record stops falling */
    }
}

static void magnet_pull(u32 stage)
{
    u32 nc = W(stage + 0x3C4), arr = W(stage + 0x3C8), sent = W(stage + 0x334);
    if (!nc || nc > 8 || !arr || MAG_R <= 0.0f) return;
    f32 cx[8], cy[8];
    int i;
    for (i = 0; i < (int)nc; i++) {
        u32 c = W(arr + 4 * i);
        if (!c || (c & 3)) return;
        cx[i] = *(volatile f32 *)(c + 4);
        cy[i] = *(volatile f32 *)(c + 8);
    }
    if (sent) {
        u32 rec = W(sent + 4);
        int guard = 0;
        while (rec != sent) {
            if (++guard > 600 || !rec || (rec & 3) || rec < 0x10000 || rec > 0x7FF00000) break;
            u32 nxt = W(rec + 4);
            pull_one(stage, rec, 0, (int)nc, cx, cy);
            rec = nxt;
        }
    }
    u32 ni = NITEM;
    if (ni > 128) ni = 128;
    for (i = 0; i < (int)ni; i++) pull_one(stage, ITEMS[i], 1, (int)nc, cx, cy);
}

/* Extra life every EXT_STEP points, never past EXT_CAP. Player records live at [stage+0x7C] + 0xE50 + 0x50 * player:
 * +0 the 64-bit score, +0x10 the ship counter (the HUD shows it minus one). A life that would go past the cap is lost. */
static void extra_lives(u32 stage)
{
    u32 data = W(stage + 0x7C);
    if (!data) return;
    int p;
    for (p = 0; p < 2; p++) {
        u32 rec = data + 0xE50 + p * 0x50;
        u64 s = *(volatile u64 *)rec;
        u64 step = EXT_STEP, t = EXT_NEXT[p];
        int g = 0;
        if (!step) return;
        if (t == 0 || s + step < t) {                /* first look, a new game or a lower score: start from here */
            t = step;
            while (t <= s && g++ < 64) t += step;
            EXT_NEXT[p] = t;
            continue;
        }
        while (s >= t && g++ < 8) {
            u32 ships = W(rec + 0x10);
            if (ships >= 1 && ships < EXT_CAP) W(rec + 0x10) = ships + 1;
            t += step;
        }
        EXT_NEXT[p] = t;
    }
}

static void arrange_cancel_inner(u32 stage)
{
    u32 n = QN;
    if (MODE != 1) return;
    int ne = scan_tree(stage);                        /* first: the replay and the shot recorder use its enemy list */
    echo_replay(stage);
    extra_lives(stage);
    magnet_pull(stage);
    QN = 0;
    if (n > 16) n = 16;
    u32 sent = W(stage + 0x304);
    if (!sent) return;

    volatile u32 *nodes = NODES;
    volatile f32 *p3 = PXYZ;
    volatile unsigned char *hit = HIT;
    int m = 0, i, j, q;
    u32 node = W(sent + 4);
    while (node != sent) {
        if (m >= MAXB || !node) return;              /* unexpected list: touch nothing */
        f32 tmp[3];
        tmp[0] = tmp[1] = tmp[2] = 0.0f;
        f32 *w = ((WorldFn)0x509850)((void *)node, tmp);
        nodes[m] = node;
        p3[m * 3] = w[0]; p3[m * 3 + 1] = w[1]; p3[m * 3 + 2] = w[2];
        hit[m] = 0;
        m++;
        node = W(node + 4);
    }

    if (!m) return;

    volatile f32 *epos = EPOS;
    if (!n && !ne) return;

    for (i = 0; i < m; i++)                           /* rule: over a living enemy (ground plane) */
        for (q = 0; q < ne; q++) {
            f32 dx = p3[i * 3] - epos[q * 2], dz = p3[i * 3 + 2] - epos[q * 2 + 1];
            if (dx * dx + dz * dz <= R_BODY2) { hit[i] = 1; break; }
        }
    for (i = 0; i < m; i++)                           /* rule: near a destroyed enemy */
        for (q = 0; q < (int)n; q++) {
            f32 dx = p3[i * 3] - QPOS[q * 4], dy = p3[i * 3 + 1] - QPOS[q * 4 + 1], dz = p3[i * 3 + 2] - QPOS[q * 4 + 2];
            if (dx * dx + dy * dy + dz * dz <= R_ENEMY2) { hit[i] = 1; break; }
        }
    int changed = 1;                                  /* rule: near a bullet that was cancelled (chain) */
    while (changed) {
        changed = 0;
        for (i = 0; i < m; i++) {
            if (hit[i]) continue;
            for (j = 0; j < m; j++) {
                if (!hit[j]) continue;
                f32 dx = p3[i * 3] - p3[j * 3], dy = p3[i * 3 + 1] - p3[j * 3 + 1], dz = p3[i * 3 + 2] - p3[j * 3 + 2];
                if (dx * dx + dy * dy + dz * dz <= R_CHAIN2) { hit[i] = 1; changed = 1; break; }
            }
        }
    }

    u32 prev = sent, tail = PRIV;
    int k = 0;
    for (i = 0; i < m; i++) {                         /* move the chosen bullets onto the private list */
        u32 nd = nodes[i], nx = W(nd + 4);
        if (hit[i]) { W(prev + 4) = nx; W(tail + 4) = nd; tail = nd; k++; }
        else prev = nd;
    }
    if (!k) return;
    W(tail + 4) = PRIV;

    u32 oldcount = W(stage + 0x350), pend = W(stage + 0x3D4);
    W(stage + 0x304) = PRIV;                          /* the game's clear walks [stage+0x304] ... */
    W(stage + 0x3D4) = 0;                             /* ... and frees the pending spawns: keep them */
    ((ClearFn)0x4B9AC0)((void *)stage);
    W(stage + 0x304) = sent;
    W(stage + 0x350) = oldcount - k;
    W(stage + 0x3D4) = pend;
}
