/* ARRANGE MODE: bullet cancel (destroyed enemy, living enemy and chain rules).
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
#define NCLS     (*(volatile u32 *)0x5C8DFC)              /* enemy class table: count, then the vtables */
#define CLS      ((volatile u32 *)0x5C8E00)
#define PRIV     0x5C8300u
#define MAXB     1024
/* scratch tables live in the .gwg section's zero-filled tail (the game's stack is not probed for 17 KB) */
#define NODES    ((volatile u32 *)0x5C9000)
#define PXYZ     ((volatile f32 *)0x5CA000)               /* 3 floats per bullet */
#define HIT      ((volatile unsigned char *)0x5CD000)
#define STK      ((volatile u32 *)0x5CE000)               /* scene tree walk stack, 512 entries */
#define EPOS     ((volatile f32 *)0x5CE800)               /* living enemies: x, z; 256 entries */
#define MAXE     256
#define W(a)     (*(volatile u32 *)(a))

typedef f32 *(__attribute__((thiscall)) *WorldFn)(void *node, f32 *out);
typedef void (__attribute__((thiscall)) *ClearFn)(void *stage);

void arrange_cancel(u32 stage)
{
    u32 n = QN;
    if (MODE != 1) return;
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

    /* collect the living enemies from the scene tree */
    int ne = 0, visits = 0, sp = 0, ok = 1;
    volatile u32 *stk = STK;
    volatile f32 *epos = EPOS;
    u32 first = W(stage + 0x10), ncls = NCLS;
    if (ncls > 128) ncls = 0;
    if (first && ncls) stk[sp++] = first;
    while (sp > 0 && ok) {
        u32 head = stk[--sp], nd = head;
        do {
            if (++visits > 6000 || (nd & 3) || nd < 0x10000 || nd > 0x7FF00000) { ok = 0; break; }
            u32 vt = W(nd);
            int isenemy = 0;
            for (j = 0; j < (int)ncls; j++) if (CLS[j] == vt) { isenemy = 1; break; }
            if (isenemy && W(nd + 0x20) == 0x01010101u && W(nd + 0x578) == stage && (W(nd + 0x57C) << 1) != 0 && ne < MAXE) {
                epos[ne * 2] = *(volatile f32 *)(nd + 0x194);
                epos[ne * 2 + 1] = *(volatile f32 *)(nd + 0x1B4);
                ne++;
            }
            u32 c = W(nd + 0x10);
            if (c && c != nd) {
                if (sp >= 500) { ok = 0; break; }
                stk[sp++] = c;
            }
            nd = W(nd + 4);
        } while (nd && nd != head);
    }
    if (!ok) ne = 0;                                  /* odd tree: skip the living-enemy rule this frame */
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
