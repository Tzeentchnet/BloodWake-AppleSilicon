/* Blood Wake: the title's vertex program run on many vertices at once.
 *
 * nv2a_vsh_run() takes one vertex through the whole program before it starts
 * the next, and picks every instruction's operation, sources and masks again
 * for each of them. On a back end without draw_vsh (Metal) that was about 60%
 * of the NV2A thread's time in a busy fight, and the thread, not the GPU, set
 * the frame rate there. Here one instruction runs over BW_VSH_LANES vertices
 * before the next is looked at, each component of a register being one vector
 * of that many floats.
 *
 * The arithmetic is written as the same C expressions as run_mac and run_ilu,
 * so the compiler contracts and rounds them the same way: the results are
 * those of nv2a_vsh_run bit for bit, apart from which NaN a NaN is.
 * tests/vertex_programs holds it to that, and RECOMP_VSH_CHECK=1 checks every
 * vertex of a running game. BW_VSH_BATCH=0 goes back to one at a time, as does
 * a compiler without vector types (BW_VSH_LANES is then 0). */
#ifndef BW_VSH_BATCH_H
#define BW_VSH_BATCH_H

#include "nv2a_vsh_interp.h"

#if defined(__clang__)
#define BW_VSH_LANES 16

/* One component of a register for BW_VSH_LANES vertices, indexed like an
 * array; and a whole register, x to w. */
typedef float BwVshLane __attribute__((vector_size(4 * BW_VSH_LANES)));
typedef BwVshLane BwVshReg[4];

/* Get the loaded program ready. Returns 0 if it has to run one vertex at a
 * time: it may write its own constants (CXT_WRITE), has no FINAL instruction,
 * or RECOMP_VSH_DECODED=0 or RECOMP_VSH_DUMP asked for the field() loop.
 * Otherwise returns 1, and *inputs has bit i set for every v<i> the program
 * reads. Call it again after any program or constant write. */
int bw_vsh_batch_begin(uint32_t *inputs);

/* Run it on n (1..BW_VSH_LANES) vertices. in[i] is read only for the inputs
 * bw_vsh_batch_begin named; vertex k's result goes to out[slot[k]]. */
void bw_vsh_batch_run(const BwVshReg in[NV2A_VSH_INPUTS], uint32_t n,
                      Nv2aVshOutput *out, const uint32_t *slot);
#else
#define BW_VSH_LANES 0
#endif

#endif
