/* qpc_math.h - the user-mode performance counter: the block nekoNT publishes in KUSER_SHARED_DATA, and its arithmetic. No I/O.
   The reader in LiberNT's amd64 ntdll (third_party/libernt-patches/0006) repeats the layout and nkq_value: keep them the same.
   counter (100 ns ticks) = base_qpc + (((tsc - base_tsc) * scale + base_frac) >> 64), valid while tsc - base_tsc <= max_age. */
#include <stdint.h>

#define NKQ_MAGIC 0x31515055u
#define NKQ_OFFSET 0xe00

struct nk_qpc {
    uint32_t magic, seq;                    /* seq is odd while the block is being written */
    uint64_t base_tsc, base_qpc, base_frac;
    uint64_t scale;                         /* ticks per CPU tick, 0.64 fixed point */
    uint64_t max_age;                       /* CPU ticks: older than this, nobody computes from the block */
    uint64_t floor;                         /* while the route is off, the counter is never below this */
    uint64_t base_mono;                     /* host only, after the reader's fields: the Linux clock at base_tsc, in ticks */
};

static inline uint64_t nkq_value(const struct nk_qpc *p, uint64_t tsc, uint64_t *frac)
{
    unsigned __int128 t = (unsigned __int128)(tsc - p->base_tsc) * p->scale + p->base_frac;
    if (frac) *frac = (uint64_t)t;
    return p->base_qpc + (uint64_t)(t >> 64);
}
static inline int nkq_fresh(const struct nk_qpc *p, uint64_t tsc) { return tsc - p->base_tsc <= p->max_age; }   /* unsigned: an earlier tsc is not fresh */
static inline uint64_t nkq_cap(const struct nk_qpc *p) { return nkq_value(p, p->base_tsc + p->max_age, 0); }      /* the most any reader of p can compute */
/* What follows a block that is too old, at Linux time mono: at or above anything a reader can have computed from it. Readers only used it
   while the machine was awake, when the CPU clock and the Linux clock advance together, and its scale is at most 0.1% above the rate; so
   they got no further than the Linux clock has moved (plus 0.2% and 2 us), and never past nkq_cap. The Linux clock stops during sleep while
   the CPU clock may not: after a resume this stays next to the Linux clock instead of jumping to the cap. */
static inline uint64_t nkq_least(const struct nk_qpc *o, uint64_t mono)
{
    uint64_t d = mono > o->base_mono ? mono - o->base_mono : 0, ran = o->base_qpc + d + d / 500 + 20, cap = nkq_cap(o);
    return ran < cap ? ran : cap;
}
static inline uint64_t nkq_off_floor(const struct nk_qpc *o, uint64_t tsc, uint64_t mono) { return (nkq_fresh(o, tsc) ? nkq_value(o, tsc, 0) : nkq_least(o, mono)) + 1; }

/* The block that follows o at CPU time tsc. was_on: o was published with the route on. mono, mono_frac: the Linux clock at tsc in ticks
   (and a 0.64 fraction). rate: the measured ticks per CPU tick. Fills every field but magic and seq. The counter never goes backwards:
   the new base is at or above everything a reader of o can have computed before tsc. A lead over the Linux clock is removed by running up
   to 0.1% slow; a lag of more than 1 ms is stepped over. */
static void nkq_next(struct nk_qpc *n, const struct nk_qpc *o, int was_on, uint64_t tsc, uint64_t mono, uint64_t mono_frac, uint64_t rate)
{
    uint64_t base, frac = 0;
    if (!was_on || !nkq_fresh(o, tsc)) {
        uint64_t least = was_on ? nkq_least(o, mono) : o->floor;
        if (mono >= least) { base = mono; frac = mono_frac; } else base = least;
    } else {
        base = nkq_value(o, tsc, &frac);
        if ((int64_t)(mono - base) > 10000) { base = mono; frac = mono_frac; }
    }
    int64_t err = (int64_t)(mono - base);                    /* to be removed over 100 ms (1000000 ticks) */
    __int128 adj = (__int128)rate * err / 1000000, lim = rate / 1000;
    if (adj > lim) adj = lim;
    if (adj < -lim) adj = -lim;
    uint64_t lowest = o->floor;
    n->base_tsc = tsc; n->base_qpc = base; n->base_frac = frac; n->base_mono = mono;
    n->scale = (uint64_t)((__int128)rate + adj);
    n->max_age = (uint64_t)(((unsigned __int128)1000000 << 64) / rate);
    n->floor = lowest > base ? lowest : base;
}
