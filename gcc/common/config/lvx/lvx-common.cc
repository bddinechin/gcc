/*

   Copyright (C) 2009-2014 Kalray SA.

This file is part of GCC.

GCC is free software; you can redistribute it and/or modify it
under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 3, or (at your option)
any later version.

GCC is distributed in the hope that it will be useful, but WITHOUT
ANY WARRANTY; without even the implied warranty of MERCHANTABILITY
or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public
License for more details.

You should have received a copy of the GNU General Public License
along with GCC; see the file COPYING3.  If not see
<http://www.gnu.org/licenses/>.  */

#include "config.h"
#include "system.h"
#include "coretypes.h"
#include "tm.h"
#include "common/common-target.h"
#include "common/common-target-def.h"
#include "opts.h"
#include "flags.h"
#include "hard-reg-set.h"
#include "rtl.h"

/* Set default optimization options.  */
static const struct default_options lvx_option_optimization_table[] =
  {
    {OPT_LEVELS_ALL, OPT_ftls_model_, "local-exec", 1},
    {OPT_LEVELS_ALL, OPT_fsched_pressure, NULL, 1},
    {OPT_LEVELS_ALL, OPT_fomit_frame_pointer, NULL, 1},

    {OPT_LEVELS_ALL, OPT__param_prefetch_latency_, NULL, 12 },
    {OPT_LEVELS_ALL, OPT__param_simultaneous_prefetches_, NULL, 10},
    {OPT_LEVELS_ALL, OPT__param_l1_cache_size_, NULL, 16},
    {OPT_LEVELS_ALL, OPT__param_l1_cache_line_size_, NULL, 64},
    {OPT_LEVELS_ALL, OPT__param_l2_cache_size_, NULL, 1024},
    {OPT_LEVELS_ALL, OPT__param_ipa_cp_eval_threshold_, NULL, 400},
    {OPT_LEVELS_ALL, OPT__param_max_inline_insns_auto_, NULL, 40}, /* Default value */
    {OPT_LEVELS_ALL, OPT__param_max_completely_peeled_insns_, NULL, 400},
    {OPT_LEVELS_ALL, OPT__param_max_peeled_insns_, NULL, 400},


    {OPT_LEVELS_2_PLUS, OPT_fsched2_use_superblocks, NULL, 1},
    /* -ftree-loop-if-convert is gone as a switch -- upstream's "Remove
       -ftree-loop-if-convert, tie tree-if-conv.cc to vectorization only" --
       so this -O2 default cannot be expressed and is dropped.  The OPTION is
       still in common.opt, as `Common Ignore' with "Does nothing.  Preserved
       for backward compatibility.", so finding it there says nothing about
       whether it works: it is accepted and discarded.

       What the pass now keys on is pass_if_conversion::gate,
       `flag_tree_loop_vectorize || fun->has_force_vectorize_loops'.  Since
       -ftree-loop-vectorize is on at -O2, tree if-conversion still RUNS at
       plain -O2; what -O2 lost is only the ability to ask for it
       independently, and -fno-tree-vectorize now removes it as well.  */

    /* `cheap' rather than the generic -O2 default of `very-cheap'.
       very-cheap refuses a loop whose static profitability threshold exceeds
       the vectorization factor, which at 64-bit lanes means 2 -- and with a
       scalar epilogue to pay for, almost nothing clears it.  That is why
       PolyBench vectorized 40 of 73 inner loops at f32 and only 37 at f64 on
       this target: fifteen of the f64 misses were the cost model alone, and
       syrk, syr2k and durbin vectorize at f32 and not at f64 for no reason
       but this threshold.  With `cheap' both widths reach 44 of 73 and the
       asymmetry disappears.  Measured geomean over 22 timed kernels: 1.054x
       at f32, 1.012x at f64.  An explicit -fvect-cost-model= still wins, and
       -O3 still selects `dynamic'.  */
    {OPT_LEVELS_2_PLUS_SPEED_ONLY, OPT_fvect_cost_model_, NULL,
     VECT_COST_MODEL_CHEAP},

    /* NOT -funroll-loops.  LMS's own UNFOLD does this job and does it
       better for a pipelined loop: it duplicates the body BEFORE modulo
       scheduling and renames as it goes, where the RTL unroller duplicates
       after register allocation has already assigned the body and so
       reuses the same registers in every copy.  Those reused registers
       become anti-dependences, and anti-dependences that renaming cannot
       be proven to remove are kept in the dependence graph, where they
       close circuits and raise RecMII.

       Measured on TSVC's s254 -- `a[i] = (b[i] + b[i-1]) * .5', a loop with
       no recurrence at all -- unrolling four times took the partial
       register overlaps from 3 to 15, the kept anti-dependences from 17 to
       136, and RecMII from 23 to 52, putting the interval ABOVE the body's
       own makespan of 29 so that pipelining it cost 47% against not
       pipelining it.  The unfold reaches the same duplication without any
       of that, which is the motivation it was written for.

       -funroll-loops remains available explicitly; it is only no longer
       implied by -O3.  */

    /* LATE MODULO SCHEDULING AT -O3, for the reason -funroll-loops used to
       sit here: it is a space-for-speed transformation.  A pipelined loop costs
       a prologue of NSTAGES - 1 stages, a kernel unrolled KUNROLL times, and
       one epilogue per exit, so it is exactly what -O2 is meant not to spend
       -- and exactly what -O3 is.  GCC's own -fmodulo-sched is in no -O level
       at all; this target has more to gain, a VLIW inner loop being where its
       issue width is won or lost, but not enough to make -O2 grow.

       -mlms-pipeline requires -mlms-codegen and is refused without it, so
       both are set.  Neither reaches -Os or -Oz: OPT_LEVELS_3_PLUS excludes
       them, which is the point.  */
    {OPT_LEVELS_3_PLUS, OPT_mlms_codegen, NULL, 1},
    {OPT_LEVELS_3_PLUS, OPT_mlms_pipeline, NULL, 1},

    {OPT_LEVELS_NONE, 0, NULL, 0}
  };

/* Implement TARGET_OPTION_INIT_STRUCT.  */
static void
lvx_option_init_struct (struct gcc_options *opts)
{
  opts->x_flag_trapping_math = 0;
  opts->x_flag_signaling_nans = 0;
}

#undef TARGET_OPTION_OPTIMIZATION_TABLE
#define TARGET_OPTION_OPTIMIZATION_TABLE lvx_option_optimization_table
#undef TARGET_OPTION_INIT_STRUCT
#define TARGET_OPTION_INIT_STRUCT lvx_option_init_struct
#undef TARGET_EXCEPT_UNWIND_INFO
#define TARGET_EXCEPT_UNWIND_INFO sjlj_except_unwind_info
#undef TARGET_DEFAULT_TARGET_FLAGS
#define TARGET_DEFAULT_TARGET_FLAGS \
  (MASK_HWLOOP | MASK_SCHED2_DATES | MASK_DIVMOD0_TRAP)

struct gcc_targetm_common targetm_common = TARGETM_COMMON_INITIALIZER;
