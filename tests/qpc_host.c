/* qpc_host.c - host tests of the user-mode timer's arithmetic (qpc_math.h), with a simulated 3.9 GHz CPU clock.
   gcc -O2 -Wall -I. -o tools/wowbench/build/qpc_host tests/qpc_host.c */
#include <stdio.h>
#include <stdlib.h>
#include "qpc_math.h"

static int pass, fail;
#define CHECK(name, cond) do { if (cond) pass++; else { fail++; printf("FAIL %s (line %d): %s\n", name, __LINE__, #cond); } } while (0)

typedef unsigned __int128 u128;
#define CPU_HZ 3900000000ull
static const uint64_t RATE = (uint64_t)(((u128)10000000 << 64) / 3900000000ull);   /* 100 ns ticks per CPU tick, 0.64 */

static struct nk_qpc block(uint64_t tsc, uint64_t qpc)
{
    struct nk_qpc p = { NKQ_MAGIC, 2, tsc, qpc, 0x4000000000000000ull, RATE, (uint64_t)(((u128)1000000 << 64) / RATE), qpc, qpc };
    return p;
}
static int64_t absd(int64_t v) { return v < 0 ? -v : v; }

int main(void)
{
    const uint64_t T = 1000 * CPU_HZ, Q = 5000000000ull, dt = CPU_HZ / 250;   /* 4 ms */
    struct nk_qpc o = block(T, Q), n;
    uint64_t f, g, v;

    /* continuity */
    v = nkq_value(&o, T + dt, &f);
    nkq_next(&n, &o, 1, T + dt, v, f, RATE);
    CHECK("continuity", nkq_value(&n, T + dt, &g) == v && f == g);

    /* first_on */
    struct nk_qpc off = o; off.floor = Q + 100000;
    nkq_next(&n, &off, 0, T + dt, Q + 50000, 0, RATE);
    CHECK("first_on", n.base_qpc == off.floor && n.base_tsc == T + dt);
    off.floor = Q;
    nkq_next(&n, &off, 0, T + dt, Q + 50000, 0, RATE);
    CHECK("first_on", n.base_qpc == Q + 50000);

    /* step_forward */
    v = nkq_value(&o, T + dt, NULL);
    nkq_next(&n, &o, 1, T + dt, v + 10001, 0, RATE);
    CHECK("step_forward", n.base_qpc == v + 10001);
    nkq_next(&n, &o, 1, T + dt, v + 9999, 0, RATE);
    CHECK("step_forward", n.base_qpc == v);

    /* never_back_when_ahead */
    v = nkq_value(&o, T + dt, NULL);
    nkq_next(&n, &o, 1, T + dt, v - 50000000, 0, RATE);
    CHECK("never_back_when_ahead", n.base_qpc >= v);
    CHECK("never_back_when_ahead", n.scale >= RATE - RATE / 1000);

    /* slew_clamp */
    nkq_next(&n, &o, 1, T + dt, v + 9999, 0, RATE);
    CHECK("slew_clamp", n.scale <= RATE + RATE / 1000 && n.scale > RATE);
    nkq_next(&n, &o, 1, T + dt, v - 50000, 0, RATE);
    CHECK("slew_clamp", n.scale >= RATE - RATE / 1000 && n.scale < RATE);
    nkq_value(&o, T + dt, &f);
    nkq_next(&n, &o, 1, T + dt, v + 100, f, RATE);
    CHECK("slew_clamp", absd((int64_t)(n.scale - (RATE + (uint64_t)((u128)RATE * 100 / 1000000)))) <= 1);

    /* stale_after_stall */
    uint64_t late = T + CPU_HZ, mono = Q + 10000000;
    CHECK("stale_after_stall", !nkq_fresh(&o, late));
    nkq_next(&n, &o, 1, late, mono, 0, RATE);
    CHECK("stale_after_stall", n.base_qpc == mono && n.base_qpc >= nkq_cap(&o));

    /* stale_after_sleep */
    nkq_next(&n, &o, 1, T + 3600 * CPU_HZ, Q + 500000, 0, RATE);
    CHECK("stale_after_sleep", n.base_qpc == Q + 500000 + 500000 / 500 + 20);

    /* two_after_sleep: two processes whose last updates were 4 ms apart, resumed after an hour in which the CPU clock kept counting and the Linux
       clock stood still. Neither may come out far ahead of the Linux clock, or far from the other. */
    {
        struct nk_qpc a = block(T, Q), b = block(T + CPU_HZ / 250, Q + 40000), na, nb;
        uint64_t wake = T + 3600 * CPU_HZ, woke = Q + 80000;   /* the Linux clock ran 8 ms past a's update, 4 ms past b's */
        nkq_next(&na, &a, 1, wake, woke, 0, RATE);
        nkq_next(&nb, &b, 1, wake, woke, 0, RATE);
        printf("two_after_sleep: leads %lld and %lld ticks\n", (long long)(na.base_qpc - woke), (long long)(nb.base_qpc - woke));
        CHECK("two_after_sleep", na.base_qpc >= woke && na.base_qpc - woke < 200);
        CHECK("two_after_sleep", nb.base_qpc >= woke && nb.base_qpc - woke < 200);
    }
    /* bound: nothing a reader computed while the machine was awake exceeds what a stale block is followed by, even running 0.1% fast */
    {
        struct nk_qpc fast = block(T, Q); fast.scale = RATE + RATE / 1000;
        int below = 0;
        for (int us = 0; us <= 100000; us += 100) {
            uint64_t tsc = T + (uint64_t)us * (CPU_HZ / 1000000), awake = Q + (uint64_t)us * 10;
            nkq_next(&n, &fast, 1, T + 3600 * CPU_HZ, awake, 0, RATE);
            if (n.base_qpc < nkq_value(&fast, tsc, NULL)) below++;
        }
        CHECK("bound", below == 0);
    }

    /* tsc_reset */
    CHECK("tsc_reset", !nkq_fresh(&o, T - 1));
    nkq_next(&n, &o, 1, 12345, Q + 40000, 0, RATE);
    CHECK("tsc_reset", n.base_qpc == Q + 40000 + 40000 / 500 + 20 && n.base_tsc == 12345);
    nkq_next(&n, &o, 1, 12345, Q + 90000000, 0, RATE);
    CHECK("tsc_reset", n.base_qpc == Q + 90000000);

    /* max_age */
    nkq_next(&n, &o, 1, T + dt, v, 0, RATE);
    struct nk_qpc span = n; span.base_qpc = 0; span.base_frac = 0; span.scale = RATE;
    CHECK("max_age", absd((int64_t)nkq_value(&span, span.base_tsc + span.max_age, NULL) - 1000000) <= 1);

    /* off_floor */
    CHECK("off_floor", nkq_off_floor(&o, T + dt, Q + 40000) > nkq_value(&o, T + dt, NULL));
    CHECK("off_floor", nkq_off_floor(&o, T + CPU_HZ, Q + 10000000) == nkq_cap(&o) + 1);

    /* converges: the Linux clock runs 200 ppm fast against the first rate; updates every 4 ms, a reader every 100 us */
    {
        const uint64_t step = CPU_HZ / 10000;   /* 100 us in CPU ticks */
        u128 linux_fp = (u128)Q << 64;          /* the Linux clock, 64.64 */
        const uint64_t true_rate = RATE + RATE / 5000;
        uint64_t tsc = T, rate = RATE, prev = 0, mark_tsc = T; u128 mark_linux = linux_fp;
        struct nk_qpc cur, nx; struct nk_qpc zero = { 0 };
        nkq_next(&cur, &zero, 0, tsc, (uint64_t)(linux_fp >> 64), (uint64_t)linux_fp, rate);
        int backwards = 0, stale = 0; int64_t worst = 0;
        for (int i = 1; i <= 200000; i++) {   /* 20 s */
            tsc += step; linux_fp += (u128)true_rate * step;
            if (i % 10000 == 0) { rate = (uint64_t)((linux_fp - mark_linux) / (tsc - mark_tsc)); mark_linux = linux_fp; mark_tsc = tsc; }
            if (!nkq_fresh(&cur, tsc)) stale++;
            uint64_t r = nkq_value(&cur, tsc, NULL);
            if (r < prev) backwards++;
            prev = r;
            if (i % 40 == 0) {
                nkq_next(&nx, &cur, 1, tsc, (uint64_t)(linux_fp >> 64), (uint64_t)linux_fp, rate); cur = nx;
                uint64_t after = nkq_value(&cur, tsc, NULL);
                if (after < r) backwards++;
                if (i > 20000) { int64_t e = absd((int64_t)(after - (uint64_t)(linux_fp >> 64))); if (e > worst) worst = e; }
            }
        }
        printf("converges: worst %lld ticks after 2 s\n", (long long)worst);
        CHECK("converges", backwards == 0);
        CHECK("converges", stale == 0);
        CHECK("converges", worst < 20);
    }

    printf("SUMMARY pass=%d fail=%d\n", pass, fail);
    return fail != 0;
}
