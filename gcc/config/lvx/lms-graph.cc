/* Late Modulo Scheduling: the dependence graph.
   Copyright (C) 2026 Free Software Foundation, Inc.

This file is part of GCC.

GCC is free software; you can redistribute it and/or modify it under
the terms of the GNU General Public License as published by the Free
Software Foundation; either version 3, or (at your option) any later
version.

GCC is distributed in the hope that it will be useful, but WITHOUT ANY
WARRANTY; without even the implied warranty of MERCHANTABILITY or
FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License
for more details.

You should have received a copy of the GNU General Public License
along with GCC; see the file COPYING3.  If not see
<http://www.gnu.org/licenses/>.  */

/* THE DEPENDENCE GRAPH AND WHAT IS COMPUTED ON IT: loop admission and
   shape (the trip count, the entry block, the inductions, the memory
   induction variables, speculative-load promotion), the resource model
   with its prefix sharing and the rolling MRT, the schedule shaping
   (squeeze, stage scheduling, lineages), and the graph itself with its
   bounds, heights, acceptance and copy propagation.  */

#include "config.h"

/* Asks "system.h" to include the c++ header file `string'.  */
#define INCLUDE_STRING

/* Base headers which need to be included before everything else.  */
#include "system.h"
#include "coretypes.h"
#include "backend.h"
#include "target.h"
#include "rtl.h"
#include "tree.h"
#include "memmodel.h"
#include "tm_p.h"

#include "attribs.h"
#include "builtins.h"
#include "calls.h"
#include "cfganal.h"
#include "cfgcleanup.h"
#include "cfghooks.h"
#include "cfgloop.h"
#include "cfgrtl.h"
#include "cfgloopmanip.h"
#include "cgraph.h"
#include "ddg.h"
#include "df.h"
#include "diagnostic.h"
#include "dumpfile.h"
#include "dwarf2.h"
#include "emit-rtl.h"
#include "explow.h"
#include "expmed.h"
#include "expr.h"
#include "flags.h"
#include "fold-const.h"
#include "gimple.h"
#include "gimplify.h"
#include "hw-doloop.h"
#include "ifcvt.h"
#include "insn-attr.h"
#include "langhooks.h"
#include "optabs.h"
#include "opts.h"
#include "output.h"
#include "predict.h"
#include "profile.h"
#include "recog.h"
#include "regs.h"
#include "selftest.h"
#include "function-abi.h"
#include "regrename.h"
#include "config/lvx/lms-plc.h"
#include "config/lvx/lms-network.h"
#include "reload.h"
#include "rtl-iter.h"
#include "sched-int.h"
#include "sel-sched.h"
#include "stor-layout.h"
#include "stringpool.h"
#include "tm-constrs.h"
#include "tree-vectorizer.h"
#include "varasm.h"

#define NULL_BLOCK ((basic_block) NULL)

/* This file should be included last.  */
#include "target-def.h"
#include "targhooks.h"
#include "config/lvx/lvx-issue-table.inc"
#include "config/lvx/lms.h"
#include "config/lvx/lms-int.h"

const char *const lms_arc_kind_name[] = {
  "reg-raw", "reg-war", "reg-waw", "mem-intra", "mem-cross",
  "ctrl-order", "ctrl-store", "ctrl-liveout", "ctrl-backedge",
  "reg-relax"
};

/* LMS AND CMS, AND WHY THERE ARE TWO PREFIXES BELOW.

   LMS is LATE MODULO SCHEDULING: the framework, late because it runs after
   register allocation and after the hardware-loop mapping.  Everything an
   engine needs but does not decide is `lms_' -- loop admission and
   preconditioning, ResMII and RecMII, the dependence graph, the relaxations
   (Estart/Lstart, MCRL), the resource model and the acceptance oracle
   (lms_verify plus the colouring), live ranges, register allocation and
   the pipeline construction and emission.

   CMS is CONVERGENT MODULO SCHEDULING: one engine, and only six functions of
   it -- lms_cms_converge, which schedules unwound copies against a monotone
   clock and projects, and lms_cms_swo_at_ii, which drives it through a
   Squeaky Wheel cycle, with earliest_cycle, rnd and rwc_weight in support.
   Its own options keep the `-mcms-' spelling and the `lms_cms_' prefix.

   The line between them is the question "would another engine decide this
   differently?".  A rule that is about the PROGRAM belongs in LMS and every
   engine then inherits it -- the tainted-load rule is the worked example,
   since it lands in lms_build_graph as ordinary arcs and an engine never
   learns it exists.  A rule that is about the SEARCH belongs in CMS.

   THE OPTIONS FOLLOW THE SAME LINE: the generic ones are `-mlms-', the ones
   that steer CMS's own search are `-mcms-', and the `-mcms-' spellings of
   the generic ones survive as Aliases.  The dump prefix is `;; lvx cms:' for
   both; harnesses match the field names, not the prefix.  In the comments,
   CMS names the ENGINE -- its Squeaky Wheel cycle, its convergence, its
   options -- and LMS the framework.  */

/* THE TRIP COUNT, RECOVERED AFTER RELOAD.

   get_max_loop_iterations needs loop->any_upper_bound, which record_niter_bound
   sets at TREE level, while loop_optimizer_init here re-discovers loops from the
   CFG and hands back fresh structures, so the field is never set by the time
   LMS runs and no rule here can rely on it.

   What survives reload is the DOLOOP COUNTER.  LVX's doloop_end_<mode> tests
   `(ne (match_operand 0) (const_int 1))' and decrements match_dup 0, and that
   register holds the iterations still to start -- so when the loop's entry
   block initialises it from a constant, that constant IS the trip count.  The
   pattern is present whichever side of reorg_loops LMS runs on: a mapped loop
   keeps its doloop_end as the latch, and an unmappable one has been converted
   back to a decrement and a branch.

   Deliberately narrow, because a wrong trip count is a miscompile and a missing
   one only costs an optimisation: a single_set of the counter to a CONST_INT in
   the entry block, nothing traced further back, nothing reconstructed from an
   exit test.  A loop with no doloop, a counter set from a register, or an
   initialisation further away all return -1 and the callers behave as they did
   when nothing was known.  */

HOST_WIDE_INT
lms_doloop_trip_count (class loop *loop, basic_block *body)
{
  rtx cnt = NULL_RTX;
  basic_block entry = NULL;
  edge e;
  edge_iterator ei;

  /* THE COUNTER IS WHAT THE HW-DOLOOP CALLBACK SAYS IT IS.  reorg_loops gets
     it from `hooks->end_pattern_reg', which for LVX is lvx_hwloop_pattern_reg:
     it recognises the insn by CODE_FOR_doloop_end_si/di rather than by pattern
     shape, and takes the register from the DECREMENT's SET_DEST, which is where
     the counter is defined.  Calling the same callback here is not tidiness --
     it makes LMS and reorg_loops agree on which insn ends the loop and which
     register counts it, by construction rather than by two derivations that
     can drift.  The REG_P test inside it also covers doloop_end_<mode>'s
     second alternative, which allows the counter in memory.  */
  for (unsigned i = 0; i < loop->num_nodes && cnt == NULL_RTX; i++)
    cnt = lvx_hwloop_pattern_reg (BB_END (body[i]));
  if (cnt == NULL_RTX)
    return -1;

  /* The entry edge, found rather than taken from loop_preheader_edge: LMS runs
     loop_optimizer_init with AVOID_CFG_MODIFICATIONS, so there may be no
     preheader to ask for.  */
  FOR_EACH_EDGE (e, ei, loop->header->preds)
    if (!flow_bb_inside_loop_p (loop, e->src))
      {
	if (entry)
	  return -1;		/* two entries: no single initialisation */
	entry = e->src;
      }
  if (!entry)
    return -1;

  for (rtx_insn *insn = BB_END (entry);
       insn && insn != PREV_INSN (BB_HEAD (entry));
       insn = PREV_INSN (insn))
    {
      rtx set;

      if (!NONDEBUG_INSN_P (insn))
	continue;
      set = single_set (insn);
      if (!set || !REG_P (SET_DEST (set))
	  || REGNO (SET_DEST (set)) != REGNO (cnt))
	{
	  /* Any other write to the counter in between makes the constant below
	     the wrong one, so stop rather than look past it.  */
	  if (reg_set_p (cnt, insn))
	    return -1;
	  continue;
	}
      if (!CONST_INT_P (SET_SRC (set)) || INTVAL (SET_SRC (set)) <= 0)
	return -1;
      return INTVAL (SET_SRC (set));
    }
  return -1;
}

/* THE BLOCK THE LOOP IS ENTERED FROM, PAST THE EMPTY FORWARDERS A REFUSED
   EMISSION LEAVES BEHIND.  lms_make_nodes splits the
   preheader edge before lms_emit_pipeline runs, and an emission refused
   after that leaves those blocks in place, empty: the next analysis of the
   same loop -- the interval retry, or the run after an unfold is rolled back
   -- then finds an empty block where the entry was, and neither the LOOPDO
   nor the counter's initialisation in it.  The LOOPDO is where it always was,
   one or more empty single-predecessor blocks up.  Returns NULL when the
   header has no single out-of-loop predecessor.  */
basic_block
lms_loop_entry_block (class loop *loop)
{
  basic_block entry = NULL;
  edge e;
  edge_iterator ei;

  if (loop->header == NULL)
    return NULL;
  FOR_EACH_EDGE (e, ei, loop->header->preds)
    if (!flow_bb_inside_loop_p (loop, e->src))
      {
	if (entry != NULL)
	  return NULL;
	entry = e->src;
      }
  for (int guard = 0; entry != NULL && guard < 16; guard++)
    {
      rtx_insn *i;
      bool empty = true;

      FOR_BB_INSNS (entry, i)
	if (NONDEBUG_INSN_P (i))
	  { empty = false; break; }
      if (!empty || !single_pred_p (entry)
	  || single_pred (entry) == ENTRY_BLOCK_PTR_FOR_FN (cfun))
	break;
      entry = single_pred (entry);
    }
  return entry;
}

/* The LOOPDO reorg_loops has ALREADY put on LOOP, or NULL.

   Only non-NULL when LMS runs second (-mcms-after-hwloop), and then it is the
   whole of the hardware-loop decision: an insn here means the loop IS mapped,
   its doloop_end survives as a decoration over an intact software loop and
   emits no instruction, so charging it is wrong; its
   absence means either the loop never was a doloop or lvx_hwloop_fail has
   already converted it to decrement-test-branch, and then the latch is real.

   Searched in the block the loop is entered from, which is where
   lvx_hwloop_optimize emits it -- and the entry is found by hand for the same
   reason lms_pipeline_loop finds its own: LMS runs loop_optimizer_init
   with AVOID_CFG_MODIFICATIONS, so there may be no preheader to ask for.  */
rtx_insn *
lms_find_loopdo (class loop *loop)
{
  basic_block entry = NULL;
  rtx_insn *insn;

  entry = lms_loop_entry_block (loop);
  if (entry == NULL)
    return NULL;		/* two entries: not a hardware loop's shape */
  FOR_BB_INSNS_REVERSE (entry, insn)
    if (NONDEBUG_INSN_P (insn)
	&& recog_memoized (insn) == CODE_FOR_lvx_loopdo)
      return insn;
  return NULL;
}

/* The latency GCC would charge a dependence of DEP_TYPE from PROD to CONS,
   composed as haifa-sched.cc's dep_cost_1 does, and in particular passed
   through TARGET_SCHED_ADJUST_COST.  That hook is not a refinement here: it
   zeroes the cost of an arc into a branch that does not test the produced
   value, and a superblock body ends every one of its blocks in a branch, so
   taking insn_default_latency alone charges full producer latency on a great
   many arcs that cost nothing, and inflates both the height and the
   recurrence bound.

   The base is taken directly rather than from insn_sched_cost, which caches
   into the haifa insn data and so may only be called inside the scheduler.
   For the same reason note that lvx_sched_adjust_cost's REG_DEP_ANTI branch
   walks SD_LIST_BACK when the producer is a CLOBBER.  That is unreachable here
   three times over -- lms_build_graph skips USE and CLOBBER patterns, skips
   anything with recog_memoized < 0, and the guard below returns 0 when either
   side fails recog_memoized, which a CLOBBER always does -- but it is why this
   function must not be handed arbitrary insns.

   DO NOT replace this with dep_cost.  dep_cost takes a dep_t, which exists
   only in sched_analyze's lists, and those carry the omega = 0 dependences
   and nothing else; LMS is the single-copy design and computes omega itself
   from reaching definitions, so sourcing arcs from sched_analyze would mean
   giving that up and going back to two loop copies, which cannot represent
   omega > 1.  Nor would it gain anything: on the SMS ddg, whose latencies
   are dep_cost-derived, the recurrence bound comes out the same.  */

/* Dump to DUMP_FILE if there is one.

   DUMP_FILE may be null: `-mlms-codegen' runs the probe for its side effect
   -- the schedule -- with no dump requested, and an unguarded fprintf would
   hand a null FILE * to vfprintf.

   One guard in one place, rather than twenty `if (dump_file)' at the call
   sites: the probe's dumping is unconditional by design and the condition
   belongs to the sink, not to each caller.  */

void ATTRIBUTE_PRINTF_1
lms_dump (const char *fmt, ...)
	      {
	      va_list ap;

  if (!dump_file)
    return;

  va_start (ap, fmt);
  vfprintf (dump_file, fmt, ap);
  va_end (ap);
}

/* How much longer -mlms-load-latency says this instruction's result takes than
   the machine description does, or 0.

   A load carries a "variant" (cached, speculate, non-temporal, streaming) and the
   description prices them apart: a cached or speculative load is 3 cycles (4
   for an xload) while an UNCACHED one is 15, because it commits at SR, the last
   pipeline stage.  The probe otherwise sees whatever GCC emitted, which is the
   cached form -- so every figure it reports is a cached-memory figure.  A
   kernel streaming data it will not reuse, or one whose speculated loads can
   only be had as `.us' (STREAMING: not retained AND dismissible), pays 15.  This lever
   charges that so the sensitivity can be measured rather than guessed.

   Returned as a DELTA added to whatever the normal path computed, so that the
   bypasses survive: a load feeding a store's data operand keeps its one-cycle
   discount rather than having it overwritten.  */

/* THE LOADS THIS RUN WILL PROMOTE TO STREAMING, recorded BEFORE the graph is
   built and consulted by the latency below.

   It exists because two requirements cannot both be met by moving the
   promotion.  The LATENCY has to be known before the graph is built:
   lvx_arc_latency weights every arc, and lms_critical_path and TOSINK read it
   again for the bounds.  The ADDRESS SPACE must not change until after the
   interval search: may_alias_p answers `may alias' for any two MEMs in
   different spaces, so a body promoted early finds every load conflicting with
   every store -- lms.cc records the arc count growing by an order of magnitude
   and the recurrence bound with it.  (On this target the space carries no
   aliasing information at all, the four spaces naming one memory, and
   lvx_addr_space_subset_p says so; alias.cc never asks.  See
   docs/lms-load-variants.md S5 and gcc-upstream-candidates.md S12.)

   So the KNOWLEDGE is separated from the ACT: this set says which loads will
   become `.us', and lms_force_speculative_loads still does the rewriting late.
   Keyed by INSN_UID like lms_pipelined, and rebuilt per loop -- a stale entry
   would charge 17 for a load that is not promoted, which is the same defect
   in the other direction.  */

static char *lms_stream_uid;
static int lms_stream_uid_max;

/* Forget the previous loop's answer.  Called at the top of lms_build_graph,
   which is the only producer, so the set cannot outlive the graph it was
   built for.  */

static void
lms_stream_set_clear (void)
{
  if (lms_stream_uid)
    memset (lms_stream_uid, 0, lms_stream_uid_max);
}

static void
lms_stream_set_mark (rtx_insn *insn)
{
  int uid = INSN_UID (insn);

  if (uid >= lms_stream_uid_max)
    {
      int old = lms_stream_uid_max;

      lms_stream_uid_max = uid + 256;
      lms_stream_uid = XRESIZEVEC (char, lms_stream_uid, lms_stream_uid_max);
      memset (lms_stream_uid + old, 0, lms_stream_uid_max - old);
    }
  lms_stream_uid[uid] = 1;
}

static bool
lms_stream_set_has (rtx_insn *insn)
{
  int uid = INSN_UID (insn);

  return lms_stream_uid && uid < lms_stream_uid_max && lms_stream_uid[uid];
}

int
lms_load_latency_delta (rtx_insn *insn)
{
  if (recog_memoized (insn) < 0)
    return 0;
  if (!lvx_load_class_p (get_attr_type (insn)))
    return 0;

  int have = insn_default_latency (insn);
  int want = 0;

  /* THE SCHEDULER-ONLY MARGIN, ON THE VARIANTS IT IS DEFINED FOR.
     CPUCore@l1BypassLoadPadding is what a scheduler adds to the machine's
     minimum to get the latency it should schedule to: the machine delivers
     SR - RR = 15 and memory bank conflicts expose a cycle or two often enough
     that a schedule built on the minimum stalls on the common case.  The ISS
     must NOT charge it -- assumed 17, charged 15, differing by exactly this.

     PER VARIANT, NOT GLOBAL, and that is the whole point: the same 2 on a
     cached load's CR - RR = 3 would be 67% and would wreck every tight
     schedule, which is why CPUCore.yml marks the padding L1-BYPASS ONLY.  A
     single global load-latency override cannot express this whatever value it
     is given -- the variant and the latency are one decision taken per load.
     Read from the generated header, so the description stays the one source;
     until this line there was no consumer of that constant at all.

     AND IT DOES NOT YET REACH A PROMOTED LOAD, which is an ORDERING gap and is
     measured rather than suspected.  lvx_insn_variant reads the MEM's address
     space, and lms_force_speculative_loads sets that AFTER the II search, so
     while the bounds are being computed a load destined for `.us' still looks
     CACHED here and is charged 3.  Measured on one streaming loop: declaring
     the pointer __streaming in the source gives cpl=21, while letting
     -mlms-stream-loads promote the same load gives cpl=7 -- the emitted
     mnemonic is `.us' either way, so only the SCHEDULE differs.

     This is the same ordering that lms_promotable_load_p exists to paper over
     for the taint fixpoint, and the fix is the same shape: ask "is this load
     GOING to be promoted", which needs BODYDEF, which lms_latency's callers do
     not carry.  Closing it means either threading the body through lms_latency
     or recording the prospective set once where the graph is built.  Until then
     -mlms-stream-loads changes the emitted variant and not the interval, which
     understates it: the schedule is built as though the load still cost 3.  */
  if (lvx_l1bypass_variant_p (lvx_insn_variant (insn)))
    /* Already `.u'/`.us', so HAVE is the description's bypass figure.  */
    want = have + LVX_L1BYPASS_LOAD_PADDING;
  else if (lms_stream_set_has (insn))
    /* GOING to be, so HAVE is still the CACHED figure and adding the padding
       to it would charge 5 rather than 17.  The absolute bypass latency is
       what is wanted and is not exported -- see the FIXME in lvx_rtx_costs --
       so the same 15 appears here, for the same reason and with the same
       obligation to become LVX_L1BYPASS_LOAD_LATENCY.  */
    want = 15 + LVX_L1BYPASS_LOAD_PADDING;

  /* And the measurement lever, which overrides upward only.  */
  if ((int) lms_load_latency > want)
    want = (int) lms_load_latency;

  return want > have ? want - have : 0;
}

/* Declared here, defined with the rest of the promotion machinery: a load LMS
   is going to rewrite to its dismissible form.  */

static bool lms_promotable_load_p (rtx_insn *, bitmap);

/* WHY INSN cannot be speculated, as one word for the probe, and
   "speculatable" when it can be.  The tests are in the SAME
   ORDER as lvx_speculatable_p and test the same things, so the two
   cannot disagree about which property is the obstacle -- a probe that named
   a different reason than the predicate acted on would be worse than none.
   Keep them together if either changes.  */

static const char *
lms_unspec_reason (rtx_insn *insn, bitmap bodydef)
{
  if (!NONDEBUG_INSN_P (insn))
    return "not-an-insn";
  /* A load LMS will promote is speculatable: saying otherwise pins its
     consumers against a state the emitted code does not have.  */
  if (bodydef != NULL && lms_promotable_load_p (insn, bodydef))
    return "speculatable";
  if (CALL_P (insn))
    return "call";
  if (JUMP_P (insn))
    return "jump";
  if (volatile_insn_p (PATTERN (insn))
      || asm_noperands (PATTERN (insn)) >= 0)
    return "volatile-or-asm";
  if (lvx_mem_write_insn_p (insn))
    return "store";
  if (lvx_mem_read_insn_p (insn))
    {
      enum lvx_variant v = lvx_insn_variant (insn);

      if (v != LVX_VARIANT_SPECULATE && v != LVX_VARIANT_STREAMING)
	return "load-not-dismissible";
    }
  if (flag_trapping_math && lvx_fp_insn_p (insn))
    return "trapping-fp";
  return "speculatable";
}

/* THE RELAXED READS OF THE LOOP BEING PIPELINED.  Reset per loop by
   lms_pipeline_loop, appended by every graph build: the ladder and the tie
   variant analyse other bodies beside the one that is emitted, and keying
   on the insn keeps their entries apart.  */
static auto_vec<lms_relax_use> lms_relax_tab;

void
lms_relax_reset (void)
{
  lms_relax_tab.truncate (0);
}

const lms_relax_use *
lms_relax_lookup (const rtx_insn *insn, int slot)
{
  for (unsigned k = 0; k < lms_relax_tab.length (); k++)
    if (lms_relax_tab[k].insn == insn && lms_relax_tab[k].slot == slot)
      return &lms_relax_tab[k];
  return NULL;
}

bool
lms_relax_any (void)
{
  return !lms_relax_tab.is_empty ();
}

static void
lms_relax_note (rtx_insn *insn, int slot, unsigned regno,
		    HOST_WIDE_INT delta, rtx_insn *bump, int omega)
{
  lms_relax_use u = { insn, slot, regno, delta, bump, omega };

  if (!lms_relax_lookup (insn, slot))
    lms_relax_tab.safe_push (u);
}

/* The one memory reference of PAT, or NULL if it has none or several.  */

static rtx *
lms_single_mem_loc (rtx *pat)
{
  subrtx_ptr_iterator::array_type array;
  rtx *loc = NULL;

  FOR_EACH_SUBRTX_PTR (iter, array, pat, NONCONST)
    if (MEM_P (**iter))
      {
	if (loc != NULL)
	  return NULL;
	loc = *iter;
      }
  return loc;
}

/* Does INSN still recognise, as the same instruction of the same length,
   with its memory reference's displacement moved by ADJ?  Asked of a scratch
   copy, so that no cache attached to INSN itself sees the change.  The
   reservation was fixed when the loop was scheduled, so a displacement that
   needs an extension syllable, or a different pattern, is not one the
   emission may write.  This is the field's own predicate answering, which a
   range written here could only restate -- and restate wrongly for the
   operands whose predicate is narrower than an ordinary load's.  */

static bool
lms_disp_adjust_recog_p (rtx_insn *insn, HOST_WIDE_INT adj)
{
  int code0, len0, code1, len1;
  rtx_insn *t;
  rtx *mloc;
  HOST_WIDE_INT disp;
  rtx base;

  start_sequence ();
  t = emit_insn (copy_rtx (PATTERN (insn)));
  code0 = recog_memoized (t);
  len0 = code0 >= 0 ? get_attr_length (t) : -1;
  end_sequence ();
  if (code0 < 0)
    return false;

  start_sequence ();
  t = emit_insn (copy_rtx (PATTERN (insn)));
  mloc = lms_single_mem_loc (&PATTERN (t));
  code1 = len1 = -1;
  if (mloc)
    {
      base = lvx_split_plus_const (XEXP (*mloc, 0), &disp);
      XEXP (*mloc, 0) = plus_constant (Pmode, base, disp + adj);
      code1 = recog_memoized (t);
      len1 = code1 >= 0 ? get_attr_length (t) : -1;
    }
  end_sequence ();
  return code1 == code0 && len1 == len0;
}

/* A SIMPLE INDUCTION, after Dupont de Dinechin, "A Unified Software Pipeline
   Construction Scheme for Modulo Scheduled Loops", PaCT 1997, section 4: a
   register updated with only ONE addition or subtraction in the loop body,
   whose step fits in an immediate constant.

   Why they are worth recovering as a kind of their own.  A use of a simple
   induction as the BASE of a base+displacement operand does not need that
   iteration's value: successive values differ by a multiple of the step, so the
   displacement can absorb the difference and the operand can read whichever
   instance was most recently computed.  Every arc from the induction's
   definition to such a use may therefore be dropped from the scheduling graph.
   That is INDUCTIVE RELAXATION, and it is what replaces modulo expansion for
   the induction register itself -- the register pressure win being the reason
   the technique exists.

   The paper's own caution is worth carrying, because it predicts the result of
   measuring this: against generalized modulo expansion, removing the arcs made
   no significant difference to schedule quality, "although generalized modulo
   expansion keeps flow dependences in the scheduling problem, these cannot
   close a recurrence cycle in the case of a simple induction".  So the expected
   effect is a smaller and less constrained graph, NOT a lower RecMII.  An
   induction's own self-recurrence contributes a circuit of theta = the add's
   latency over omega = 1, which is 1, and its def-to-use arcs run forward
   within the iteration, so neither can bind.

   Fills DELTA[r] with the step of each simple induction and sets its bit in
   INDUCTIONS.  A zero step is not an induction.  */

static void
lms_find_simple_inductions (const auto_vec<rtx_insn *> &seq,
				auto_vec<HOST_WIDE_INT> &delta,
				bitmap inductions)
{
  unsigned n = seq.length ();

  delta.safe_grow_cleared (FIRST_PSEUDO_REGISTER);

  /* Count the definitions of every register in the body, and remember the one
     insn that defines each.  More than one disqualifies it outright: the paper
     asks for ONE addition or subtraction, and two updates make the step depend
     on where in the body a use sits.  */
  auto_vec<int> ndefs, where;
  ndefs.safe_grow_cleared (FIRST_PSEUDO_REGISTER);
  where.safe_grow_cleared (FIRST_PSEUDO_REGISTER);
  for (unsigned i = 0; i < FIRST_PSEUDO_REGISTER; i++)
    where[i] = -1;

  for (unsigned i = 0; i < n; i++)
    {
      df_ref def;

      if (!NONDEBUG_INSN_P (seq[i]))
	continue;
      FOR_EACH_INSN_DEF (def, seq[i])
	{
	  unsigned r = DF_REF_REGNO (def);
	  if (r >= FIRST_PSEUDO_REGISTER)
	    continue;
	  ndefs[r]++;
	  where[r] = (int) i;
	}
    }

  for (unsigned r = 0; r < FIRST_PSEUDO_REGISTER; r++)
    {
      if (ndefs[r] != 1 || where[r] < 0)
	continue;

      rtx pat = PATTERN (seq[where[r]]);
      if (GET_CODE (pat) != SET
	  || !REG_P (SET_DEST (pat))
	  || REGNO (SET_DEST (pat)) != r
	  || GET_CODE (SET_SRC (pat)) != PLUS
	  || !REG_P (XEXP (SET_SRC (pat), 0))
	  || REGNO (XEXP (SET_SRC (pat), 0)) != r
	  || !CONST_INT_P (XEXP (SET_SRC (pat), 1)))
	continue;

      /* A subtraction reaches here as an addition of a negative constant,
	 which is how the RTL spells it.  */
      HOST_WIDE_INT d = INTVAL (XEXP (SET_SRC (pat), 1));
      /* Whether the step can be absorbed is the displacement's question,
	 asked per use; here only that LMS_MAX_OVERLAP steps do not
	 overflow.  */
      if (d == 0 || d > HOST_WIDE_INT_MAX / (LMS_MAX_OVERLAP + 1)
	  || d < -(HOST_WIDE_INT_MAX / (LMS_MAX_OVERLAP + 1)))
	continue;

      delta[r] = d;
      bitmap_set_bit (inductions, r);
    }
}

/* True if INSN uses REGNO as the base of a base+displacement memory operand
   whose displacement can still absorb an adjustment of up to
   LMS_MAX_OVERLAP steps of DELTA -- the paper's `displacement +- o.delta
   still fits in the operand', asked of the operand's own predicate by
   lms_disp_adjust_recog_p.  Only the two extremes are tried: the
   displacement field is an interval, so every adjustment between them
   fits as well.  Such a use is RELAXED: it may read any instance
   of the induction, so it needs no dependence on the one definition.  */

static bool
lms_relaxed_base_use_p (rtx_insn *insn, unsigned regno,
			    HOST_WIDE_INT delta)
{
  subrtx_iterator::array_type array;
  rtx mem = NULL_RTX;

  if (!NONDEBUG_INSN_P (insn))
    return false;

  FOR_EACH_SUBRTX (iter, array, PATTERN (insn), NONCONST)
    if (MEM_P (*iter))
      {
	if (mem != NULL_RTX)
	  return false;
	mem = const_cast<rtx> (*iter);
      }
  if (mem == NULL_RTX)
    return false;

  HOST_WIDE_INT disp;
  rtx base = lvx_split_plus_const (XEXP (mem, 0), &disp);
  if (!REG_P (base) || REGNO (base) != regno)
    return false;

  /* The register must be used ONLY as that base.  A second use of it in the
     same instruction -- as the stored value, say -- needs the real value and
     cannot be relaxed.  */
  df_ref use;
  int uses = 0;
  FOR_EACH_INSN_USE (use, insn)
    if (DF_REF_REGNO (use) == regno)
      uses++;
  if (uses != 1)
    return false;

  HOST_WIDE_INT reach = LMS_MAX_OVERLAP * (delta > 0 ? delta : -delta);
  return (lms_disp_adjust_recog_p (insn, reach)
	  && lms_disp_adjust_recog_p (insn, -reach));
}

/* Collect a description of every memory reference in SEQ, LOOP's body in chain
   order, as an affine function of the iteration number.

   NOT via iv_analyze, which cannot serve here: loop-iv.cc's simple_reg_p
   refuses hard registers outright --

       r = REGNO (reg);
       if (HARD_REGISTER_NUM_P (r))
         return false;

   -- and machine_reorg runs after reload, where every register is hard.  So
   every reference comes back unanalysed, systematically, for a reason no
   amount of plumbing fixes.  It also needs LOOPS_HAVE_PREHEADERS, because it goes
   through df_analyze_loop; doing the recognition here needs no preheader, no
   DF rebuild and no df_analyze per loop, so the probe stays read-only.

   What is recognised is the one form that matters post-reload: an address
   register whose every definition in the body is `R = R + constant'.  The step
   is then the total of those constants, and a reference's own offset is its MEM
   displacement plus the increments that PRECEDE it in chain order -- which is
   what makes a load before the pointer bump and a store after it come out at
   the same address, as they must for `C[i][j] *= beta'.

   Anything else -- a register written by something other than such an
   increment, a reference whose address is not a register plus a constant, an
   unknown access size, an instruction holding two references -- leaves the
   description invalid, and an invalid description never disproves a
   dependence.  */

void
lms_collect_mem_ivs (class loop *, const auto_vec<rtx_insn *> &seq,
			 auto_vec<lvx_mem_iv> &ivs)
{
  unsigned n = seq.length ();

  ivs.safe_grow_cleared (n);
  if (!lms_stride_test)
    return;

  /* Pass 1: each reference's MEM, its displacement off a base register, and
     its size.  SYM holds the base register for now; STEP is filled in below.  */
  auto_vec<int> base;
  base.safe_grow_cleared (n);
  for (unsigned i = 0; i < n; i++)
    {
      subrtx_iterator::array_type array;
      rtx mem = NULL_RTX;
      bool twice = false;

      base[i] = -1;
      if (!NONDEBUG_INSN_P (seq[i]))
	continue;

      FOR_EACH_SUBRTX (iter, array, PATTERN (seq[i]), NONCONST)
	if (MEM_P (*iter))
	  {
	    if (mem != NULL_RTX)
	      twice = true;
	    mem = const_cast<rtx> (*iter);
	  }
      if (mem == NULL_RTX)
	{ ivs[i].why = lvx_mem_iv::MEM_IV_NO_MEM; continue; }
      if (twice)
	{ ivs[i].why = lvx_mem_iv::MEM_IV_TWO_MEMS; continue; }
      if (!MEM_SIZE_KNOWN_P (mem))
	{ ivs[i].why = lvx_mem_iv::MEM_IV_SIZE_UNKNOWN; continue; }

      HOST_WIDE_INT size;
      if (!MEM_SIZE (mem).is_constant (&size) || size <= 0)
	{ ivs[i].why = lvx_mem_iv::MEM_IV_SIZE_UNKNOWN; continue; }

      HOST_WIDE_INT off;
      rtx addr = lvx_split_plus_const (XEXP (mem, 0), &off);
      if (!REG_P (addr))
	{
	  ivs[i].why = lvx_mem_iv::MEM_IV_ADDR_SHAPE;
	  ivs[i].addr_code = (int) GET_CODE (addr);
	  continue;
	}

      base[i] = (int) REGNO (addr);
      ivs[i].off = off;
      ivs[i].size = size;
    }

  /* Pass 2: for every base register used, check that its definitions in the
     body are all constant increments, and total them.  */
  for (unsigned i = 0; i < n; i++)
    {
      if (base[i] < 0)
	continue;

      unsigned regno = (unsigned) base[i];
      HOST_WIDE_INT step = 0;
      HOST_WIDE_INT before = 0;
      bool ok = true;

      for (unsigned j = 0; j < n && ok; j++)
	{
	  if (!NONDEBUG_INSN_P (seq[j]) || !lvx_insn_defs_regno_p (seq[j], regno))
	    continue;

	  rtx pat = PATTERN (seq[j]);
	  HOST_WIDE_INT c;

	  /* The shape test is lms_regno_increment_p, below, which exists to
	     BE this test: restating it here is how the unfold's notion of an
	     increment and the memory-IV collection's come apart.  */
	  if (!lms_regno_increment_p (seq[j], regno, &c))
	    {
	      /* WHAT the definition is instead, so a scaled add can be told
		 from everything else.  ADDX<N>D is the suspect: it computes
		 reg * N + reg, which reaches RTL as a PLUS over a MULT or an
		 ASHIFT and fails the reg + const test on its FIRST operand.
		 Recorded as the code of the offending sub-expression: the
		 PLUS's first operand where SET_SRC is a PLUS, the SET_SRC
		 itself otherwise.  */
	      if (GET_CODE (pat) == SET && GET_CODE (SET_SRC (pat)) == PLUS)
		ivs[i].addr_code = (int) GET_CODE (XEXP (SET_SRC (pat), 0));
	      else if (GET_CODE (pat) == SET)
		ivs[i].addr_code = (int) GET_CODE (SET_SRC (pat));
	      else
		ivs[i].addr_code = (int) GET_CODE (pat);
	      ok = false;
	      break;
	    }
	  step += c;
	  if (j < i)
	    before += c;
	}

      if (!ok)
	{ ivs[i].why = lvx_mem_iv::MEM_IV_BASE_NOT_IV; continue; }

      ivs[i].sym = regno_reg_rtx[regno];
      ivs[i].off += before;
      ivs[i].step = step;
      ivs[i].valid = true;
    }
}

/* True if INSN is `REGNO = REGNO + constant', the one definition shape
   lms_collect_mem_ivs's pass 2 accepts.  *C gets the constant.  */

bool
lms_regno_increment_p (rtx_insn *insn, unsigned regno, HOST_WIDE_INT *c)
{
  rtx pat;

  if (!NONDEBUG_INSN_P (insn))
    return false;
  pat = PATTERN (insn);
  if (GET_CODE (pat) != SET
      || !REG_P (SET_DEST (pat))
      || REGNO (SET_DEST (pat)) != regno
      || GET_CODE (SET_SRC (pat)) != PLUS
      || !REG_P (XEXP (SET_SRC (pat), 0))
      || REGNO (XEXP (SET_SRC (pat), 0)) != regno
      || !CONST_INT_P (XEXP (SET_SRC (pat), 1)))
    return false;
  *c = INTVAL (XEXP (SET_SRC (pat), 1));
  return true;
}

/* True if reference A in some iteration and reference B in the iteration D
   later provably do not overlap.

   With both addresses affine in the iteration number and sharing a symbolic
   base, their separation is a constant:

       b (k + d) - a (k)  =  (off_b - off_a) + step * d

   and two byte ranges overlap exactly when that separation lies strictly
   between -size_b and +size_a.  Outside it, there is no dependence at distance
   D however the two instructions are ordered.

   This is what disproves the arcs a type-based alias oracle cannot: for
   `C[i][j] *= beta' the load and the store touch one address per iteration and
   advance by eight bytes, so the store of iteration k and the load of
   iteration k + 1 are eight bytes apart and cannot conflict, while the pair
   within one iteration is zero apart and does.  may_alias_p sees only that
   both references are to C and says yes to both.

   Requiring the SAME step is what keeps this honest: two references advancing
   at different rates meet periodically, and deciding when needs a diophantine
   argument this does not make.  */

static bool
lms_mem_independent_p (const struct lvx_mem_iv &a,
			   const struct lvx_mem_iv &b, HOST_WIDE_INT d)
{
  if (!a.valid || !b.valid)
    return false;
  if (a.step != b.step)
    return false;
  if (a.sym == NULL_RTX || b.sym == NULL_RTX
      || !rtx_equal_p (a.sym, b.sym))
    return false;

  /* Guard the multiply: a distance times a stride can overflow for an absurd
     stride, and a wrong answer here is a miscompile rather than a lost
     optimisation.  */
  if (d != 0 && a.step != 0
      && (d > HOST_WIDE_INT_MAX / (a.step > 0 ? a.step : -a.step)))
    return false;

  HOST_WIDE_INT delta = (b.off - a.off) + a.step * d;
  return !(delta > -b.size && delta < a.size);
}

void
lms_push_arc (auto_vec<lms_arc> &arcs, unsigned src, unsigned dst,
		  HOST_WIDE_INT theta, HOST_WIDE_INT omega,
		  enum lms_arc_kind kind)
{
  lms_arc a = { src, dst, theta, omega, kind, -1 };
  arcs.safe_push (a);
}

/* The position of LOC in a sub-rtx walk of PAT, counting only REGs, or -1 if
   it is not there.  The same walk at rewrite time finds the same position in
   a copy of PAT, which is what makes the index portable where the pointer is
   not.  */

int
lms_reg_index (rtx pat, rtx *loc)
{
  subrtx_ptr_iterator::array_type array;
  int i = 0;

  if (!loc)
    return -1;
  FOR_EACH_SUBRTX_PTR (it, array, &pat, NONCONST)
    {
      rtx *here = *it;
      if (!here || !*here || !REG_P (*here))
	continue;
      if (here == loc)
	return i;
      i++;
    }
  return -1;
}

/* The REG at index IDX of that walk, or null.  */

rtx *
lms_reg_at (rtx *pat, int idx)
{
  subrtx_ptr_iterator::array_type array;
  int i = 0;

  if (idx < 0)
    return NULL;
  FOR_EACH_SUBRTX_PTR (it, array, pat, NONCONST)
    {
      rtx *here = *it;
      if (!here || !*here || !REG_P (*here))
	continue;
      if (i == idx)
	return here;
      i++;
    }
  return NULL;
}

/* True if INSN loads through an address that varies across iterations, i.e. one
   whose base is written somewhere in BODYDEF.  Such a load is the one a modulo
   schedule actually speculates: it gets hoisted into an earlier stage, above
   the exit test of the iteration it belongs to.  A loop-INVARIANT load would
   have been hoisted out of the loop entirely instead.

   This matters because the dependence graph's branch constraint (1) already
   lets a load cross a conditional branch -- "a load may cross, which is what
   the dismissible variant is for".  That is not an optimisation the codegen may
   decline: a plain `ld' can fault, so the schedule is only legal if every such
   load is emitted as `.s' or `.us'.  Counting them is how a measurement stays
   honest about what it is assuming.  */

bool
lms_speculated_load_p (rtx_insn *insn, bitmap bodydef)
{
  subrtx_iterator::array_type array;
  rtx pat = PATTERN (insn);

  if (!lvx_mem_read_insn_p (insn) || lvx_mem_write_insn_p (insn))
    return false;

  enum lvx_variant v = lvx_insn_variant (insn);
  if (v == LVX_VARIANT_SPECULATE || v == LVX_VARIANT_STREAMING)
    /* Already dismissible, so nothing to promote.  */
    return false;

  FOR_EACH_SUBRTX (iter, array, pat, NONCONST)
    {
      const_rtx x = *iter;
      if (!MEM_P (x))
	continue;
      subrtx_iterator::array_type inner;
      rtx addr = XEXP (x, 0);
      FOR_EACH_SUBRTX (ait, inner, addr, NONCONST)
	if (REG_P (*ait) && bitmap_bit_p (bodydef, REGNO (*ait)))
	  return true;
    }
  return false;
}

/* True if INSN is a load LMS IS GOING TO REWRITE to `.s'/`.us'.

   This exists because of an ORDERING, not a capability: the taint fixpoint
   runs in lms_build_graph, the promotion below runs after the II search,
   so without it every promotable load looks NON-dismissible to the analysis
   and taints whatever feeds its address -- pinning consumers against a state
   the emitted code does not have.

   THE CONDITIONS MIRROR THE PROMOTER EXACTLY and must keep doing so: it is a
   candidate by lms_speculated_load_p, and every MEM in it is in the
   generic address space, because that is the only one set_mem_addr_space is
   applied to below.  If they ever drift apart the taint under-approximates
   and the graph misses a constraint, which is wrong code, so the promoter
   asserts that nothing promotable survives it.  */

static bool
lms_promotable_load_p (rtx_insn *insn, bitmap bodydef)
{
  subrtx_iterator::array_type array;

  if (!lms_force_spec_loads || bodydef == NULL)
    return false;
  if (!lms_speculated_load_p (insn, bodydef))
    return false;
  FOR_EACH_SUBRTX (iter, array, PATTERN (insn), NONCONST)
    if (MEM_P (*iter) && MEM_ADDR_SPACE (*iter) != ADDR_SPACE_GENERIC)
      return false;
  return true;
}

/* True if INSN may be speculated once LMS has promoted what it promotes.  The
   taint fixpoint asks THIS, not lvx_speculatable_p, because it runs before the
   promotion.  */

static bool
lms_speculatable_after_promotion_p (rtx_insn *insn, bitmap bodydef)
{
  return (lvx_speculatable_p (insn)
	  || lms_promotable_load_p (insn, bodydef));
}

/* Promote the loop-variant-address loads of SEQ to their dismissible variant.

   This is not an optimisation: the dependence graph's branch constraint (1)
   already lets a load cross a conditional branch, so a schedule built on that
   graph is legal ONLY if every such load cannot fault.  `.s' keeps the cached
   latency -- it is Dismissible, not uncached -- so promoting changes the
   emitted mnemonic and nothing the scheduler reasoned about.  Returns the
   count.  */

int
lms_force_speculative_loads (const auto_vec<rtx_insn *> &seq,
				 bitmap bodydef, vec<rtx_insn *> *changed_insns,
				 vec<rtx> *changed_mems)
{
  int promoted = 0;

  for (unsigned i = 0; i < seq.length (); i++)
    {
      if (!lms_speculated_load_p (seq[i], bodydef))
	continue;

      subrtx_ptr_iterator::array_type array;
      rtx pat = PATTERN (seq[i]);
      bool changed = false;
      FOR_EACH_SUBRTX_PTR (iter, array, &pat, NONCONST)
	if (MEM_P (**iter)
	    && MEM_ADDR_SPACE (**iter) == ADDR_SPACE_GENERIC)
	  {
	    /* DISMISSIBLE IS THE REQUIREMENT; STREAMING IS A CHOICE ON TOP.
	       `.s' is what legality needs -- the graph already let this load
	       cross its guarding branch, so it must not fault.  `.us' is that
	       plus MemoryLevel=2, which bypasses the L1 for data the loop
	       streams through and is priced at 15 rather than 3 by the
	       variant-keyed reservations in scheduling.md.

	       The SET is the same either way: a load whose address base is
	       written in the body, which is what lms_speculated_load_p above
	       selects and what a loop streaming an array looks like.  What the
	       option buys is the cache-level half, and it is off by default
	       because loop-VARIANT is not loop-NOT-REUSED: a stencil reading
	       a[i-1], a[i], a[i+1] has a variant address and genuine reuse,
	       and bypassing the L1 for it trades 3 cycles for 15.  Telling
	       those apart wants a reuse distance, which GCC computes in
	       tree-ssa-loop-prefetch.cc and spends only on stores.  */
	    set_mem_addr_space (**iter,
				lms_stream_loads ? LVX_ADDR_SPACE_STREAMING
						 : LVX_ADDR_SPACE_SPECULATE);
	    if (changed_mems)
	      changed_mems->safe_push (**iter);
	    changed = true;
	  }
      if (changed)
	{
	  df_insn_rescan (seq[i]);
	  if (changed_insns)
	    changed_insns->safe_push (seq[i]);
	  promoted++;
	}
    }

  /* THE TIE.  lms_build_graph's taint fixpoint treats every promotable
     load as speculatable on the strength of this function promoting it.  If
     one survives, that assumption was false for it and the graph is missing
     a constraint -- wrong code.  Checked rather than commented.  */
  if (flag_checking)
    for (unsigned i = 0; i < seq.length (); i++)
      gcc_assert (!lms_promotable_load_p (seq[i], bodydef));

  return promoted;
}

/* The furthest iteration distance the scheduler keeps copies for.  Beyond it an
   arc is slack by arithmetic; see lms_delta.  */
#define LMS_MAX_DELTA 8

/* Delta: the largest iteration distance any arc spans that can bind.  A
   two-copy unfold (kvx-unfold.cc's `max_distance = 1') asserts that nothing
   spans more than one instance, an artefact of having two physical copies
   rather than anything LMS requires.  LVX's graph carries omega explicitly,
   so Delta is simply measured.  */

int
lms_delta (const auto_vec<lms_arc> &arcs)
{
  int delta = 1;
  for (unsigned i = 0; i < arcs.length (); i++)
    {
      HOST_WIDE_INT w = arcs[i].omega < 0 ? -arcs[i].omega : arcs[i].omega;
      if (w > LMS_MAX_DELTA)
	/* An arc reaching farther than the window cannot bind -- its
	   requirement theta - omega * II is already hugely negative -- so it
	   must not inflate the window itself.  This is the rule that a
	   dependence farther away than the iterations in flight may be
	   dropped, applied at the window rather than at a stage count the
	   scheduler does not know until it has finished.  A safelen of INT_MAX
	   from #pragma GCC ivdep arrives here.  */
	continue;
      if (delta < (int) w)
	delta = (int) w;
    }
  return delta;
}

/* True if INSN can join the bundle already accumulated in SLOT.  Checked
   against the counted resource model -- the availabilities Resource.yml emits
   as lvx_issue_availability -- rather than against the scheduling automaton,
   so this needs no dfa_start.  The DFA fit kvx-unfold.cc uses is portable to
   a target with no counted resources, but where the counters exist they give
   the exact subset bound instead of an order-dependent greedy fit.  */

/* Accumulate INSN's demand on a bundle for LMS, which is the machine
   description's answer for everything EXCEPT a doloop_end.

   A doloop_end carries no `issue' attribute, so it takes the default, which is
   `all' -- the saturating vector that claims every function unit and so an
   entire exclusive bundle.  As a description of the code that is emitted that
   is badly wrong in one direction: the instruction prints `# loopdo end', a
   comment, and the loop engine does the decrement and the branch for free.  As
   a description of what LMS would emit it is wrong in the other, because a
   modulo schedule cannot keep the hardware loop as it stands: the trip count
   changes by the stages in flight, and a prolog and epilog need somewhere to
   branch, which an implicit loopback has not got.

   So the honest charge is neither `all' nor zero but the decrement-test-branch
   the hardware loop stands for: one ALU_TINY for `addd $r = $r, -1' and one
   BCU reading it for `cb.dnez $r?.L'.  That is what the RTL already says --
   the pattern is a PARALLEL of exactly that branch and that decrement, so
   the register dependences follow from the RTL and only the resource charge
   needs this special case.

   It is conservative by one branch in K, and deliberately.  With the unroll
   factor a power of two the k-unrolled kernel's own loopback converts back to
   a hardware loop cheaply, the trip-count division being a shift, while the
   other K - 1 exits inverted become early exits from the kernel and stay real
   branches.  So one iteration in K pays nothing and K - 1 pay in full, and
   charging every iteration in full overstates by 1/K -- which is the right
   direction for a bound, and vanishes as K grows.  */

/* THE PREFIX A GUARDED OR MASKED OP CARRIES, CHARGED ONCE PER DISTINCT
   PREFIX IN THE CYCLE.

   THE BUNDLER'S RULE.  lvx_sched_dfa_new_cycle accounts for GUARD, MASKS and
   MASKM exactly -- get_attr_bcu_used says whether an op needs a BCU slot, a
   COND_EXEC's guard condition is the key and a mask register with its lanetodo
   is the key for the masked form, and lvx_bcu_prefix_shared_p makes a prefix
   already in the bundle cost nothing more, so every op under ONE GUARD spends
   one BCU slot between them.  lvx_sched_resources_add charges only
   get_attr_issue, the bare insn, so without this LMS could build a cycle the
   bundler then has to split -- harmless while SCHED2 owns the bundles, and
   an assembler error (BRRP over-used) the moment an LMS cycle IS one.

   Charging one BCU_BRRP per prefixed op, with no sharing, would be sound but
   an over-charge wherever the bundler shares: three ops under one guard in
   one cycle are legal.  The bundler's rule is a SET FUNCTION of the
   cycle's contents -- the BCU cost is the number of DISTINCT prefixes among
   its ops -- so the counting model carries it exactly and stays
   order-independent: the row remembers the prefixes it holds, each with the
   number of ops under it, and an op whose prefix is already there is free.
   That is the hook's bcu_use[] bookkeeping, which only ever asks what is
   already in the cycle being filled -- the one question a cycle-based
   scheduler can answer from its current cycle alone.

   THE KEY IS (WHEN, KIND, LANETODO, RTX), and WHEN is what a modulo schedule
   adds to the bundler's rule.  The rtx is syntactic: two instances of
   `guard $r5' are one prefix only if they read the same register AFTER the
   register assignment, and a kernel row holds instances from several
   iterations whose predicate is renamed when its lifetime exceeds II.  Two
   ops read one lifetime exactly when they issue in the same cycle of the same
   iteration -- a redefinition cannot share their cycle, since the old reader
   may sit beside the writer (a same-cycle WAR is legal) while the new reader
   needs the RAW latency -- so WHEN is the op's date IN THE SINGLE-ITERATION
   FRAME: sigma for a kernel row, clock - copy * II for the CMS clock walk.
   Same frame date, same prefix; otherwise two prefixes, which is conservative
   across stages and exact within one.  A prologue or epilogue cycle is a
   subset of a kernel row, and the distinct-prefix count is monotone under
   subsets, so what fits the kernel fits them.  LMS_NO_DATE means "do not
   share", for the body-wide sums (ResMII, scarcity weights) that have no
   cycle to share within.

   A prefix syllable is NOT an issued instruction, so it is not charged to
   NINSNS: haifa never counts the bundler's cond_insn against the issue rate.

   The table is bounded (LMS_NPREFIX); a prefix that finds it full is
   charged without being remembered, through PREFIX_EXTRA, and so is one with
   no date.  Add and sub stay balanced because every add puts exactly one op
   under one entry or into the extra count, and every sub takes one back from
   wherever its key is found -- the charge is always entries + extra, which is
   at least the distinct prefixes and never less.

   Charged only when LMS owns the bundles.  Otherwise SCHED2 still decides
   them and enforces the real rule, so the charge would buy nothing and cost
   II on every pipelined loop.  */

/* Which prefix INSN carries, as the bundler keys it; false for an unprefixed
   op, a plain BCU op (branch, jump, sysget -- the BCU op itself, which its
   own reservation already charges), or when SCHED2 owns the bundles.  */
static bool
lms_prefix_key (rtx_insn *insn, enum lvx_bcu_kind *kind, rtx *key,
		    int *lanetodo)
{
  if (!lms_own_bundles)
    return false;
  if (!NONDEBUG_INSN_P (insn) || INSN_CODE (insn) < 0)
    return false;
  if (get_attr_bcu_used (insn) != BCU_USED_YES)
    return false;
  if (GET_CODE (PATTERN (insn)) == COND_EXEC)
    {
      *kind = BCU_GUARD;
      *key = XEXP (PATTERN (insn), 0);
      *lanetodo = 0;
      return true;
    }
  return lvx_masked_prefix (insn, kind, key, lanetodo);
}

static struct lms_prefix *
lms_prefix_find (struct lvx_sched_resources *resources, int when,
		     enum lvx_bcu_kind kind, rtx key, int lanetodo)
{
  for (int s = 0; s < LMS_NPREFIX; s++)
    {
      struct lms_prefix *p = &resources->prefix[s];

      if (p->key != NULL_RTX && p->when == when
	  && p->kind == (unsigned char) kind && p->lanetodo == lanetodo
	  && rtx_equal_p (p->key, key))
	return p;
    }
  return NULL;
}

/* One prefix syllable's reservation, the shared BCU_BRRP row, charged (ADD)
   or released.  Not NINSNS: a prefix is a syllable, not an instruction.  */
static void
lms_prefix_charge (struct lvx_sched_resources *resources, bool add)
{
  const struct lvx_issue_resources *br = &lvx_issue_table[ISSUE_BCU_BRRP];

#define LMS_PREFIX_CHARGE(R)					\
  if (add)								\
    resources->R##_count += br->R;					\
  else									\
    resources->R##_count -= br->R;
  LVX_ISSUE_RESOURCES (LMS_PREFIX_CHARGE)
#undef LMS_PREFIX_CHARGE
}

static void
lms_resources_add_prefix (struct lvx_sched_resources *resources,
			      rtx_insn *insn, int when)
{
  enum lvx_bcu_kind kind;
  rtx key;
  int lanetodo;

  if (!lms_prefix_key (insn, &kind, &key, &lanetodo))
    return;
  if (when != LMS_NO_DATE)
    {
      struct lms_prefix *p
	= lms_prefix_find (resources, when, kind, key, lanetodo);

      if (p != NULL)
	{
	  /* SHARED: the prefix is already in the cycle, the op is free.  */
	  p->count++;
	  return;
	}
      for (int s = 0; s < LMS_NPREFIX; s++)
	if (resources->prefix[s].key == NULL_RTX)
	  {
	    p = &resources->prefix[s];
	    p->key = key;
	    p->when = when;
	    p->kind = (unsigned char) kind;
	    p->lanetodo = lanetodo;
	    p->count = 1;
	    lms_prefix_charge (resources, true);
	    return;
	  }
    }
  /* No date, or no entry left: charged and not remembered.  */
  resources->prefix_extra++;
  lms_prefix_charge (resources, true);
}

/* Whether the loop being scheduled is MAPPED to a hardware loop, which decides
   whether its doloop_end costs anything.  A per-loop fact rather than an
   option -- see the charge below.  */
bool lms_loop_is_hwloop;

static void
lms_resources_sub_prefix (struct lvx_sched_resources *resources,
			      rtx_insn *insn, int when)
{
  enum lvx_bcu_kind kind;
  rtx key;
  int lanetodo;

  if (!lms_prefix_key (insn, &kind, &key, &lanetodo))
    return;
  if (when != LMS_NO_DATE)
    {
      struct lms_prefix *p
	= lms_prefix_find (resources, when, kind, key, lanetodo);

      if (p != NULL)
	{
	  if (--p->count == 0)
	    {
	      p->key = NULL_RTX;
	      lms_prefix_charge (resources, false);
	    }
	  return;
	}
    }
  gcc_checking_assert (resources->prefix_extra > 0);
  resources->prefix_extra--;
  lms_prefix_charge (resources, false);
}

void
lms_resources_add (struct lvx_sched_resources *resources, rtx_insn *insn,
		       int when)
{
  if (!lvx_doloop_end_p (insn))
    {
      lvx_sched_resources_add (resources, insn);
      lms_resources_add_prefix (resources, insn, when);
      return;
    }

  /* A mapped doloop_end emits `# loopdo end' and occupies no syllable, so it
     is charged nothing; an unmapped one's decrement and branch are real
     instructions, so they are charged.  Whether the loop is mapped is a fact
     of the loop (lms_loop_is_hwloop), not a prediction -- which is what
     retired the option that used to free them unconditionally: the pass order
     makes the mapping known here rather than guessed at.  */
  if (lms_loop_is_hwloop)
    return;

  const struct lvx_issue_resources *dec = &lvx_issue_table[ISSUE_TINY];
  const struct lvx_issue_resources *br = &lvx_issue_table[ISSUE_BCU_BRRP];

  resources->insn_count++;
  resources->ninsns_count += dec->ninsns + br->ninsns;
#define LMS_DOLOOP_ADD(R) resources->R##_count += dec->R + br->R;
  LVX_ISSUE_RESOURCES (LMS_DOLOOP_ADD)
#undef LMS_DOLOOP_ADD
}

/* THE ROLLING MRT.

   An II-row residue table carrying exactly ONE instance per instruction -- the
   latest placed.  When instance i of X is scheduled, X's instance i-1 is
   subtracted from the row it occupied and instance i added at its new row.  So
   the table always holds the n latest instances folded by residue, which is
   exactly the candidate SIGMA the oracle would verify: the residues of a
   periodic schedule are instance-invariant, instance q of task i sitting at
   sigma_i + (q-1) II, so the latest instance's residue IS sigma_i mod II.

   Transient overflow is expected during ramp-up and is not an error.  When no
   counter is violated, the latest-instance set is resource-feasible at this
   II -- the resource half of lms_verify, maintained incrementally instead
   of rebuilt per call.

   READ-ONLY HERE.  No placement policy consults the table; it measures
   whether the violation count FALLS as a schedule converges, so that it is a
   usable gradient, and whether it reaches zero EARLIER than the
   copy-completion checkpoint the oracle fires on.  Deprioritising a candidate
   whose placement would overflow a residue -- a hybrid with classic modulo
   scheduling -- is worth building only if both answers are yes.

   The subtraction must use the row the previous instance ACTUALLY occupied,
   not one derived from the new date: the two coincide only once the schedule
   is stationary for that task, which is the property being converged to.  */

void
lms_resources_sub (struct lvx_sched_resources *resources, rtx_insn *insn,
		       int when)
{
  struct lvx_sched_resources one;
  bool doloop = lvx_doloop_end_p (insn);

  /* The bare reservation (or the doloop_end's decrement and branch), as the
     add charged it; the prefix is a question for THIS row's table, not for a
     fresh one, so it is released separately below.  */
  memset (&one, 0, sizeof (one));
  if (doloop)
    lms_resources_add (&one, insn);
  else
    lvx_sched_resources_add (&one, insn);
  resources->insn_count -= one.insn_count;
  resources->ninsns_count -= one.ninsns_count;
#define LMS_SUB(R) resources->R##_count -= one.R##_count;
  LVX_ISSUE_RESOURCES (LMS_SUB)
#undef LMS_SUB
  if (!doloop)
    lms_resources_sub_prefix (resources, insn, when);
}

/* How many counters are over their availability across the whole table: the
   distance to resource feasibility, zero meaning feasible.  */

unsigned
lms_mrt_violations (const auto_vec<struct lvx_sched_resources> &mrt)
{
  unsigned v = 0;

  for (unsigned r = 0; r < mrt.length (); r++)
    {
      const struct lvx_sched_resources *slot = &mrt[r];

#define LMS_MRTV(R)							      if (slot->R##_count > (unsigned) lvx_issue_availability.R)			v += slot->R##_count - (unsigned) lvx_issue_availability.R;
      LVX_ISSUE_RESOURCES (LMS_MRTV)
#undef LMS_MRTV
      if (slot->ninsns_count > (unsigned) lvx_sched_issue_rate ())
	v += slot->ninsns_count - (unsigned) lvx_sched_issue_rate ();
    }
  return v;
}

/* The violation count the rolling MRT WOULD have if task I's latest instance
   moved to ROW.  Mutate and undo: exact, and cheaper than a copy of the whole
   table.  */

unsigned
lms_mrt_trial (auto_vec<struct lvx_sched_resources> &mrt,
		   const auto_vec<int> &mrow, const auto_vec<int> &mwhen,
		   rtx_insn *insn, unsigned i, int row, int when)
{
  int old = mrow[i];
  unsigned v;

  if (old >= 0)
    lms_resources_sub (&mrt[(unsigned) old], insn, mwhen[i]);
  lms_resources_add (&mrt[(unsigned) row], insn, when);
  v = lms_mrt_violations (mrt);
  lms_resources_sub (&mrt[(unsigned) row], insn, when);
  if (old >= 0)
    lms_resources_add (&mrt[(unsigned) old], insn, mwhen[i]);
  return v;
}

const int lms_rclass_size[LVX_RC_N] = { 64, 32, 16 };

/* worst_1 (N, C): the most names of class N that one neighbour of class C can
   deny.  Nine numbers, and they are this simple only because LVX's tuples are
   ALIGNED, which makes the alias relation a laminar family -- a single belongs
   to exactly one pair and one quad, never to two overlapping ones.  Smith's
   motivating case has worst_1 (double, single) = 2 as well, which needs
   unaligned doubles; here every reverse direction is 1.  And because aligned
   classes partition rather than overlap,

       worst_m (N, C) = min (m * worst_1 (N, C), |N|)

   so no search over subsets is needed.  */
static const int lms_worst1[LVX_RC_N][LVX_RC_N] = {
  /*        C=SINGLE  PAIR  QUAD */
  /* N=SINGLE */ { 1,   2,   4 },
  /* N=PAIR   */ { 1,   1,   2 },
  /* N=QUAD   */ { 1,   1,   1 },
};

enum lms_rclass
lms_rclass_of (int nregs)
{
  if (nregs >= 4)
    return LVX_RC_QUAD;
  if (nregs >= 2)
    return LVX_RC_PAIR;
  return LVX_RC_SINGLE;
}

/* Smith's squeeze for node N given how many live neighbours it has of each
   class, with the saturation bound: several classes together cannot deny more
   than their alias sets hold, which on a laminar family is |N| itself.  */
int
lms_squeeze (enum lms_rclass n, const int deg[LVX_RC_N])
{
  int sq = 0;
  for (int c = 0; c < LVX_RC_N; c++)
    {
      int w = deg[c] * lms_worst1[n][c];
      int cap = lms_rclass_size[n];
      sq += MIN (w, cap);
    }
  return MIN (sq, lms_rclass_size[n]);
}

/* STAGE SCHEDULING: shift operations by whole multiples of II to shorten live
   ranges.  Eichenberger's skip factors (MICRO-27 1994, thesis ch. 4).

   Moving a node by a multiple of II leaves SIGMA mod II unchanged, so it keeps
   its slot in the modulo reservation table: resources stay feasible by
   construction and the II cannot change.  Only the STAGE moves, which is what
   lifetimes are measured in.

   Only OUTGOING arcs can break when a node moves LATER, since every incoming
   constraint sigma(i) - sigma(h) >= theta - omega*II only loosens.  So the room
   a node has is

       min over arcs (i -> j) of  floor ((sigma(j) - sigma(i) - theta
                                         + omega*II) / II)

   and shifting a definition later by that much shortens its own value's range
   without touching anything else's lower bound.  Applied greedily, which
   Mangione-Smith et al. proved optimal only for values with a single use --
   the graphs here have CSE and loop-carried dependences, so this is a
   heuristic.  */

int
lms_stage_schedule (const auto_vec<lms_arc> &arcs, unsigned n,
			auto_vec<int> &sigma, int ii)
{
  int moved = 0;
  for (int round = 0; round < 8; round++)
    {
      bool any = false;
      for (unsigned i = 0; i < n; i++)
	{
	  /* How many whole periods this node may be delayed.  */
	  int room = INT_MAX;
	  for (unsigned a = 0; a < arcs.length (); a++)
	    if (arcs[a].src == i)
	      {
		int lhs = sigma[arcs[a].dst] - sigma[i]
			  - (int) arcs[a].theta + (int) arcs[a].omega * ii;
		int k = lhs / ii;
		if (lhs < 0)
		  k = 0;
		if (k < room)
		  room = k;
	      }
	  if (room == INT_MAX)
	    room = 0;		/* nothing reads it: moving buys nothing */
	  if (room <= 0)
	    continue;

	  /* Delaying I shortens the ranges of the values I defines, and
	     lengthens those of the values it reads -- so take the step only
	     if the sum of the spans it touches falls.  */
	  int before = 0, after = 0;
	  for (unsigned a = 0; a < arcs.length (); a++)
	    {
	      if (arcs[a].kind != LVX_ARC_REG_RAW)
		continue;
	      if (arcs[a].src == i)
		{
		  before += sigma[arcs[a].dst] + (int) arcs[a].omega * ii
			    - sigma[i];
		  after += sigma[arcs[a].dst] + (int) arcs[a].omega * ii
			   - (sigma[i] + ii);
		}
	      else if (arcs[a].dst == i)
		{
		  before += sigma[i] + (int) arcs[a].omega * ii
			    - sigma[arcs[a].src];
		  after += sigma[i] + ii + (int) arcs[a].omega * ii
			   - sigma[arcs[a].src];
		}
	    }
	  if (after >= before)
	    continue;

	  sigma[i] += ii;
	  moved++;
	  any = true;
	}
      if (!any)
	break;
    }
  return moved;
}

/* Would splitting the value defined by SEQ[I], or spilling it, still fit the II
   being tried?

   The constraint, and what distinguishes this from Touzeau, Dehnert and
   Ruttenberg: only consider a range split or a spill/restore that does not
   push either bound above the II being scheduled and allocated for.  All
   three references let the II grow -- Touzeau's binary search on DEPTH,
   Dehnert's reschedule-and-retry, Ruttenberg's doubling escalation -- so none
   of them needs this test.  Under it a repair is free in rate or it is not a
   candidate.

   Note the bound is the CURRENT II, not MinII, and the difference matters:
   a loop scheduled above its lower bound has slack, and a repair may consume
   that slack without costing anything.  Testing against MinII would reject
   repairs that are in fact free.  Equivalently, each of ResMII and RecMII must
   stay at or below the II being tried -- which is weaker than "MinII must not
   change" and is the right question.

   Two ways to break it, both checkable before anything is emitted:

   ResMII -- the added operations must fit in the resource budget the current II
             already provides.  COST_TINY extra TINY slots raise ResMII only if
             they push the counted demand past II * availability.

   RecMII -- a copy on the dataflow path from a definition to its consumers
             lengthens every path through it, so a circuit containing it grows
             by the copy's latency.  Re-solving the parametric period with the
             affected arcs lengthened answers it exactly, which is cheap enough
             to do per candidate: the graph is small and lms_plc is a label
             correcting solve, not an enumeration.

   A spill is the same test with two instructions and the load's latency in
   place of a copy's one -- which is why an UNCACHED spill reload (15 cycles)
   can almost never be MinII-preserving inside a recurrence, and why the
   distinction between a value on a critical circuit and one off it decides
   everything here.  */

bool
lms_repair_fits_ii_p (const auto_vec<rtx_insn *> &seq,
			    const auto_vec<lms_arc> &arcs,
			    const struct lvx_sched_resources *demand,
			    unsigned i, int ii, int extra_lat, int cost_tiny,
			    int cost_lsu, int cost_memw)
{
  unsigned n = seq.length ();

  /* ResMII: would the extra operations need another bundle?  A copy takes a
     TINY; a store or a reload takes a TINY and an LSU, and a store takes the
     MEMW write port too, so the caller passes all three.  */
  struct lvx_sched_resources with = *demand;
  with.tiny_count += cost_tiny;
  with.lsu_count += cost_lsu;
  with.memw_count += cost_memw;
  with.ninsns_count += cost_tiny;
  if ((int) lvx_sched_resources_full_bundles (&with) > ii)
    return false;

  /* RecMII: lengthen every true-dependence arc out of I by the inserted
     latency -- the copy or the reload sits between the definition and its
     readers -- and ask the parametric period again.  */
  lms_plc plc;
  for (unsigned k = 0; k <= n; k++)
    plc.add_node ();
  for (unsigned k = 0; k < n; k++)
    plc.add_arc (0, k + 1, 0, 0);
  for (unsigned a = 0; a < arcs.length (); a++)
    {
      HOST_WIDE_INT th = arcs[a].theta;
      if (arcs[a].src == i && arcs[a].kind == LVX_ARC_REG_RAW)
	th += extra_lat;
      plc.add_arc (arcs[a].src + 1, arcs[a].dst + 1, th, arcs[a].omega);
    }
  if (plc.solve (1) != LMS_PLC_SOLVED)
    return false;
  return (int) plc.period () <= ii;
}

/* MRIS lineage formation on the OMEGA = 0 SUBGRAPH.

   Govindarajan et al. (IPDPS 2001, IEEE TC 2003) form lineages -- chains of
   descendants that can all share one register, the register passing from each
   node to its HEIR -- and add a sequencing edge from every other descendant to
   the heir, so the heir really is the last use of its parent's value.  The
   construction is defined on a DAG and the heir is chosen by HEIGHT so that the
   added edges cannot close a cycle.

   A modulo-scheduling graph is not a DAG, which is why the construction is
   restricted here to the omega = 0 arcs: those are the intra-iteration
   dataflow and they ARE acyclic (a zero-distance circuit with positive latency
   is infeasible, so lms_plc would already have refused the loop).  Height is
   therefore well founded on that subgraph and the heir rule keeps its
   guarantee.

   A value whose consumers are all cross-iteration ends its lineage: it is live
   across the back edge, so it cannot hand its register to a consumer inside the
   iteration.  That is the natural boundary the restriction creates, and it is
   where this departs from the papers.  */

/* Heights over the omega = 0 true-dependence subgraph: 1 for a node with no
   such consumer, else one more than the tallest consumer.  */
static void
lms_lineage_heights (const auto_vec<lms_arc> &arcs, unsigned n,
			 auto_vec<int> &ht)
{
  ht.safe_grow_cleared (n);
  for (unsigned i = 0; i < n; i++)
    ht[i] = 0;
  /* Longest path by relaxation; the subgraph is acyclic so n rounds suffice.  */
  for (unsigned round = 0; round < n; round++)
    {
      bool moved = false;
      for (unsigned a = 0; a < arcs.length (); a++)
	if (arcs[a].omega == 0 && arcs[a].kind == LVX_ARC_REG_RAW)
	  {
	    int want = ht[arcs[a].dst] + 1;
	    if (ht[arcs[a].src] < want)
	      ht[arcs[a].src] = want, moved = true;
	  }
      if (!moved)
	break;
    }
}

/* Form lineages and report what they cost and buy.  LIN[i] is the lineage id
   of the value defined by SEQ[i], or -1 if SEQ[i] defines nothing read.  */
void
lms_lineages (const auto_vec<lms_arc> &arcs, unsigned n,
		  const auto_vec<bool> &defines,
		  auto_vec<int> &lin, int *nlin_out, int *nseq_out)
{
  auto_vec<int> ht;
  lms_lineage_heights (arcs, n, ht);

  /* HEIR[i] is the consumer that inherits i's register, or -1.  A node can be
     the heir of at most one parent, which is what makes the lineages disjoint
     chains rather than a tree.  */
  auto_vec<int> heir, taken;
  heir.safe_grow_cleared (n);
  taken.safe_grow_cleared (n);
  for (unsigned i = 0; i < n; i++)
    heir[i] = -1, taken[i] = 0;

  int nseq = 0;
  for (unsigned i = 0; i < n; i++)
    {
      if (!defines[i])
	continue;
      int best = -1, bestht = -1, cons = 0;
      for (unsigned a = 0; a < arcs.length (); a++)
	if (arcs[a].src == i && arcs[a].omega == 0
	    && arcs[a].kind == LVX_ARC_REG_RAW)
	  {
	    unsigned d = arcs[a].dst;
	    cons++;
	    /* Height priority, and only a node nobody has claimed: that is
	       what keeps the augmented graph acyclic and the chains
	       disjoint.  */
	    if (!taken[d] && defines[d] && ht[d] > bestht)
	      bestht = ht[d], best = (int) d;
	  }
      if (best >= 0)
	{
	  heir[i] = best;
	  taken[best] = 1;
	  /* One sequencing edge from each OTHER descendant to the heir.  */
	  if (cons > 1)
	    nseq += cons - 1;
	}
    }

  /* Walk the chains from their heads.  */
  lin.safe_grow_cleared (n);
  for (unsigned i = 0; i < n; i++)
    lin[i] = -1;
  int nlin = 0;
  for (unsigned i = 0; i < n; i++)
    {
      if (!defines[i] || taken[i])
	continue;			/* not a chain head */
      int id = nlin++;
      for (int at = (int) i; at >= 0; at = heir[at])
	{
	  lin[at] = id;
	  if (heir[at] < 0)
	    break;
	}
    }
  *nlin_out = nlin;
  *nseq_out = nseq;
}

/* SIGMA's minimum, the schedule's origin.  */
int
lms_sigma_min (const auto_vec<int> &sigma)
{
  int lo = sigma.is_empty () ? 0 : sigma[0];
  for (unsigned i = 1; i < sigma.length (); i++)
    if (sigma[i] < lo)
      lo = sigma[i];
  return lo;
}

int
lms_latency (rtx_insn *insn)
{
  if (lvx_doloop_end_p (insn))
    return 1;
  return MAX (1, insn_default_latency (insn)
		 + lms_load_latency_delta (insn));
}

/* HOW MANY HARD REGISTERS THE VALUE INSN DEFINES OCCUPIES: one for a single,
   two for a pair, four for a quad.  At least one, and one for an instruction
   with no single destination register, which is what every pressure and
   expansion count wants of a value it cannot size.

   One spelling, because every caller multiplies a lifetime or a name count by
   it: two spellings that disagree about an unsizeable destination disagree
   about the pressure of the same kernel.  */

int
lms_def_nregs (rtx_insn *insn)
{
  rtx set = single_set (insn);

  if (set == NULL_RTX || !REG_P (SET_DEST (set)))
    return 1;
  return MAX ((int) REG_NREGS (SET_DEST (set)), 1);
}

/* THE LAST DATE THE VALUE DEFINED AT I IS READ, in the absolute frame of
   SIGMA at initiation interval II: max over I's register-RAW consumers of
   `sigma (consumer) + omega * II', or -1 when nothing reads it.

   The value's lifetime is that less SIGMA[I], and modulo variable expansion
   needs `ceil (lifetime / II)' names for it -- which is why this has to be
   ONE function: the pressure report, the value collection, the MVE degrees
   and the split/spill candidacy all key on the same date, and a second
   spelling of it is a second opinion about how many names a kernel needs.  */

int
lms_last_read_date (const auto_vec<lms_arc> &arcs, const auto_vec<int> &sigma,
		    int ii, unsigned i)
{
  int last = -1;

  for (unsigned a = 0; a < arcs.length (); a++)
    if (arcs[a].src == i && arcs[a].kind == LVX_ARC_REG_RAW)
      {
	int when = sigma[arcs[a].dst] + (int) arcs[a].omega * ii;

	if (when > last)
	  last = when;
      }
  return last;
}

bool
lms_slot_fits_p (const struct lvx_sched_resources *slot, rtx_insn *insn,
		     int when)
{
  struct lvx_sched_resources trial = *slot;
  lms_resources_add (&trial, insn, when);

  if (trial.ninsns_count > (unsigned) lvx_sched_issue_rate ())
    return false;
#define LMS_FITS(R)							  if (trial.R##_count > (unsigned) lvx_issue_availability.R)		    return false;
  LVX_ISSUE_RESOURCES (LMS_FITS)
#undef LMS_FITS
  return true;
}

/* THE ACYCLIC MAKESPAN: the date by which every value a single iteration
   produces is available, max over i of ASAP (i) + p_i.

   This is the LATENCY-INCLUSIVE figure, SPANLAT's acyclic twin, and it is
   NOT the schedule length and NOT a stage count.  A zero-resource end task
   O_{n+1} depending at latency ZERO on every other is scheduled at the last
   ISSUE date, and the MAKESPAN as a length is that plus the resource dangle
   of the last task, one cycle on LVX where an instruction occupies its issue
   slot and nothing more.  That quantity is lms_sigma_span (hi - lo + 1),
   and a stage count must come from it and not from here: an iteration is in
   flight in the kernel from its first issue to its last issue, and the
   latency still in the pipe is paid by the consumer, in the consumer's own
   stage.

   WHICH IS WHY THIS IS NOT CALLED A MAKESPAN.  It was -- the function, its
   local, the dump's `M=' and one dump line that said "below the makespan" --
   and the documents had to carry a standing warning against what the code
   itself asserted.  A warning in prose against the code is the weakest
   defence there is, and it failed: a corpus census derived a makespan from
   `M' and had to be withdrawn and recaptured.  The makespan now exists under
   its own name, printed as `makespan=' beside `spanlat=' it is computed from,
   so a reader who wants one no longer reaches for the nearest symbol.

   What THIS one is for is ALAP, where it is the right reference precisely
   because TOSINK counts latencies too: ALAP = cpl - TOSINK is then the
   latest start that does not delay the completion of the critical chain, and
   both sides of the subtraction are in the same units.  The formula lives
   here alone so that every consumer uses the same quantity.  */

int
lms_critical_path (const auto_vec<rtx_insn *> &seq, const auto_vec<int> &asap)
{
  int cpl = 1;

  for (unsigned i = 0; i < seq.length () && i < asap.length (); i++)
    cpl = MAX (cpl, asap[i] + lms_latency (seq[i]));
  return cpl;
}

/* Longest path from each node to the end over the INTRA-iteration arcs,
   counting the node's own processing time: TOSINK.  ALAP is the acyclic
   critical path above less TOSINK, and SLACK is the room between ALAP and ASAP --
   how many cycles a node may be delayed without lengthening one iteration.

   ASAP, passed in, is HEIGHT: a FORWARD relaxation, so it is the longest path
   FROM the source, not to the sink.  The two are different orderings with
   different characters: ASAP ascending issues breadth-first from the inputs,
   TOSINK descending issues the critical path first.  */

void
lms_path_metrics (const auto_vec<rtx_insn *> &seq,
		      const auto_vec<lms_arc> &arcs,
		      const auto_vec<int> &asap,
		      auto_vec<int> &tosink, auto_vec<int> &slack)
{
  unsigned n = seq.length ();

  tosink.truncate (0);
  slack.truncate (0);
  tosink.safe_grow_cleared (n);
  slack.safe_grow_cleared (n);

  for (unsigned i = 0; i < n; i++)
    tosink[i] = lms_latency (seq[i]);

  /* Reverse relaxation.  An omega = 0 arc runs forward in chain order, so one
     reverse sweep settles it; a second costs nothing at these sizes and makes
     the result independent of that assumption.  */
  for (unsigned round = 0; round < 2; round++)
    for (int i = (int) n - 1; i >= 0; i--)
      for (unsigned a = 0; a < arcs.length (); a++)
	if (arcs[a].omega == 0 && arcs[a].src == (unsigned) i)
	  {
	    int cand = (int) arcs[a].theta + tosink[arcs[a].dst];
	    if (tosink[i] < cand)
	      tosink[i] = cand;
	  }

  int cpl = lms_critical_path (seq, asap);
  for (unsigned i = 0; i < n; i++)
    slack[i] = (cpl - tosink[i]) - asap[i];
}

/* ACCEPTANCE, WHICH EVERY ENGINE IS JUDGED BY.

   A schedule is accepted when it VERIFIES -- every arc satisfied and the
   modulo reservation table within its availabilities -- and when the kernel it
   implies can be COLOURED.  Both tests are properties of the schedule and of
   the machine, not of the search that found it, so they belong to LMS and not
   to any one engine: CMS calls this inside its Squeaky Wheel cycle because a
   rejection is its squeak, and an engine with no search of its own calls it
   once.  Judging two engines by two tests would make the comparison
   meaningless before it started.

   Returns NULL when the schedule is accepted, and otherwise the reason, which
   the caller reports as its last failure.  BLAME and CULPRIT, when given,
   receive the instructions a rejection implicates, which is what SWO
   reads.  */

const char *
lms_accept_p (const auto_vec<rtx_insn *> &seq,
		  const auto_vec<lms_arc> &arcs,
		  int ii, const auto_vec<int> &sigma, bitmap livein,
		  auto_vec<int> *blame, auto_vec<int> *culprit)
{
  unsigned n = seq.length ();
  const char *bad = lms_verify (seq, arcs, ii, sigma);

  if (bad)
    return bad;

  /* ALLOCATION IS PART OF ACCEPTANCE, AT THIS II.
     A schedule that verifies may still produce a kernel the
     allocator cannot colour, even at a pressure that fits.
     Colourability is NOT wired into the II search: raising II is
     not the answer, and among the schedules SWO explores at a
     given II some will allocate and some will not.  So an
     uncolourable kernel is just another squeak -- the values whose
     nodes could not be removed are blamed, the parameters move,
     and the budget is spent looking for a schedule at THIS II that
     both verifies and allocates.  Only when the budget runs out
     does the II rise, by the ordinary path.  */
  const char *why = NULL;
  if (lms_regalloc_feasible)
    {
      /* ONE MODEL FOR THE SEARCH AND FOR CODEGEN.

	 Asking the VALUE colouring here, with AVAIL defaulting to all
	 64 registers, while codegen asks the LIVE RANGE colouring
	 against the registers actually free, would be two models and
	 two register files: the search could accept an II whose
	 kernel codegen then cannot colour.

	 So the test is the same build, the same colouring and the
	 same AVAIL the emission will use.  It is more expensive
	 per candidate II, and it raises II where the registers are
	 genuinely not there, which is the honest answer: the lower
	 II was not achievable, it was only unmeasured.  */
      auto_vec<lms_lrange_part *> flr;
      auto_vec<int> fstuck;
      HARD_REG_SET fresv;
      unsigned HOST_WIDE_INT favail = 0;
      int fnn = 0, fst = 0, fmx = -1, fkun = 1;
      int fpin = 0, fpinf = 0, fwide = 0;

      lms_build_lranges (seq, flr, NULL, NULL, NULL);
      lms_set_lrange_dates (seq, flr, sigma, ii, NULL);
      lms_lrange_reserved (seq, flr, livein, &fresv);
      favail = lms_avail_mask (fresv);

      /* THE BORROW MUST BE HERE TOO, AND THIS IS THE SITE THAT MATTERS FOR
	 THE INTERVAL.  Wired only into the codegen colouring it would never
	 fire: by then the ladder has already moved past the interval the
	 loan would have rescued, and the wider interval colours without any
	 loan.  Acceptance is what refuses an interval, so acceptance is
	 where lending has to be tried.

	 The loan taken here is ADVISORY: it decides the interval, and the
	 codegen colouring re-derives its own over the live ranges it will
	 actually emit.  They can differ, and codegen's is the one that is
	 spilled; if codegen needs more than the frame reserved, its
	 escalation stops and the loop is refused, which is the safe
	 direction.  */
      HARD_REG_SET fborrowable, fborrowed;
      int fnborrow = 0;

      lms_borrowable_regs (seq, livein, &fborrowable);
      if (!lms_colour_borrowing (seq, flr, ii,
				     lms_sigma_min (sigma),
				     favail, fborrowable, &fnn, &fst, &fmx,
				     &fkun, &fpin, &fpinf, &fwide,
				     /* THE CLAIM AT ACCEPTANCE IS THE ONE THE
					NEGOTIATION STARTS FROM, which is no
					claim: the exact interval
					[def + !ec, last].  Codegen settles
					on the same one for all but the
					ranges that claim against a jump's
					read, so acceptance predicts the
					allocation it is meant to predict
					without assuming a cycle per range
					that codegen will not take.  */
				     0,
				     &fstuck, 0, NULL,
				     &fborrowed, &fnborrow))
	{

	  why = "kernel not colourable";
	  /* THE NUMBERS BEHIND THE REFUSAL.  Without them the
	     string is unfalsifiable: "not colourable" is equally consistent
	     with a pressure that just misses the pool and one that is multiples
	     of it, and those call for opposite remedies -- borrow a couple of
	     registers, or abandon the schedule.  */
	  if (dump_file && lms_probe)
	    lms_dump (";; lvx cms:   NOCOLOUR fn=%s ii=%d nodes=%d"
			  " stuck=%d maxreg=%d avail=%d kunroll=%d"
			  " pinned=%d\n", current_function_name (), ii,
			  fnn, fst, fmx,
			  (int) __builtin_popcountll ((unsigned long long)
						      favail),
			  fkun, fpin);
	  /* Blame the DEFINING instruction of every live range left
	     uncoloured.  Its range is what interferes, and the
	     release lever below moves a task later -- which
	     shortens a live range from its definition end,
	     lowering interference without touching II.  */
	  for (unsigned q = 0; q < fstuck.length (); q++)
	    {
	      int k = fstuck[q];

	      if (k < 0 || k >= (int) flr.length ()
		  || flr[k]->effects.is_empty ())
		continue;
	      {
		unsigned i = flr[k]->effects[0].insn;

		if (i < n)
		  (*blame)[i]++, (*culprit)[i]++;
	      }
	    }
	}
      /* HELD AGAINST HELD, ASKED HERE INSTEAD OF AFTER EMISSION.

	 A held range is excluded from the colouring's interference graph
	 entirely -- lms_colour_lranges skips every root that is not
	 renamed -- and its register is kept out of AVAIL instead.  That
	 protects RENAMED ranges from landing on it and is all it does: two
	 HELD ranges are invisible to each other, since neither is a node and
	 each is the thing being excluded rather than the thing being placed.
	 So nothing between register allocation and emission asks whether two
	 held ranges' registers overlap -- and they can, because the overlap is
	 TUPLE CONTAINMENT rather than register equality: a narrow range at a
	 register belonging to a wider one.  Sequentially they do not conflict;
	 pipelining is what makes their instances concurrent.

	 Asked here, the ladder absorbs it: this interval is refused and the
	 next is tried, which is what already happens for `the live ranges do
	 not colour'.  Asked only after emission is planned -- where
	 lms_verify_lr_antidep also runs -- the loop is lost instead.
	 A CHECK MOVING EARLIER, NOT A DEPENDENCE MOVING LATER: the graph is
	 untouched, so RecMII is computed from the same arc set and no earlier
	 decision is invalidated.  That distinction is what makes this sound
	 where reinstating a dropped arc is not.

	 NARROW BY CHOICE: only the HELD count gates.  The verifier separates
	 three causes and the other two are already handled -- an invariant
	 breach is our own arithmetic and asserts, and a plain occupancy
	 collision is what the colouring just decided.  Gating on the whole
	 verdict would also catch the self-overlaps, whose requirement is
	 `life <= II' for a range that cannot be expanded; forcing that
	 through the ladder raises the interval several-fold, which lands as
	 `no gain' and recovers nothing.

	 The same interval convention as the allocator, necessarily: the
	 verifier and the colouring both use [def + !earlyclobber, last], and
	 a check that models the schedule differently from the allocator tests
	 a different program.  */
      if (why == NULL && lms_held_interfere)
	{
	  int hnconf = 0, hca = -1, hcb = -1, hcreg = -1, hccyc = -1;
	  int hnheld = 0, hninv = 0, hnocc = 0;

	  if (!lms_verify_lr_antidep (flr, ii,
					  lms_sigma_min (sigma),
					  fkun > 0 ? fkun : 1, &hnconf,
					  &hca, &hcb, &hcreg, &hccyc,
					  &hnheld, &hninv, &hnocc)
	      && hnheld > 0 && hca != hcb)
	    {
	      why = "two held live ranges share a register";
	      if (dump_file && lms_probe)
		lms_dump (";; lvx cms:   HELDSHARE fn=%s ii=%d lr%d/lr%d"
			      " r%d@%d held=%d inv=%d occ=%d\n",
			      current_function_name (), ii, hca, hcb, hcreg,
			      hccyc, hnheld, hninv, hnocc);
	    }
	}
      for (unsigned k = 0; k < flr.length (); k++)
	delete flr[k];
    }

  return why;
}

/* Verify SIGMA is a legal modulo schedule at II.  Returns null, or the first
   violation found.  Two things must hold, and they are the definition:

     every arc:   sigma (dst) - sigma (src)  >=  theta - omega * II
     resources:   the nodes sharing a slot (sigma mod II) fit one bundle

   The second is why a modulo reservation table is the right structure even
   though the scheduler itself works in absolute cycles -- in steady state every
   II cycles the same slot comes round.  */

const char *
lms_verify (const auto_vec<rtx_insn *> &seq,
		const auto_vec<lms_arc> &arcs,
		int ii, const auto_vec<int> &sigma)
{
  if (ii <= 0 || sigma.length () != seq.length ())
    return "malformed schedule";

  for (unsigned a = 0; a < arcs.length (); a++)
    {
      HOST_WIDE_INT need = arcs[a].theta - arcs[a].omega * (HOST_WIDE_INT) ii;
      if ((HOST_WIDE_INT) (sigma[arcs[a].dst] - sigma[arcs[a].src]) < need)
	{
	  /* THE SQUEAK, NAMED.  Both ends are implicated:
	     the destination is too early, or the source too late.  */
	  return "dependence arc violated";
	}
    }

  auto_vec<struct lvx_sched_resources> slot;
  for (int i = 0; i < ii; i++)
    {
      struct lvx_sched_resources empty;
      memset (&empty, 0, sizeof (empty));
      slot.safe_push (empty);
    }
  for (unsigned i = 0; i < seq.length (); i++)
    {
      int at = ((sigma[i] % ii) + ii) % ii;
      /* SIGMA is the single-iteration date, which is the prefix sharing key:
	 two of this row's ops share a GUARD only when they are one cycle of
	 one iteration.  The same key the CMS clock walk uses, so the two
	 cannot disagree.  */
      if (!lms_slot_fits_p (&slot[at], seq[i], sigma[i]))
	{
	  /* THE SQUEAK, NAMED.  An overflow is a COMPETITION
	     for one residue, so everything already standing in it was as much
	     the cause as the instruction that did not fit.  Attributing the
	     refusal to instructions was measured four times and never moved
	     the corpus, so the verifier names the reason and not the
	     accused.  */
	  return "modulo reservation overflows";
	}
      lms_resources_add (&slot[at], seq[i], sigma[i]);
    }
  return NULL;
}

/* Build the LMS dependence graph of innermost LOOP over BODY: the body's
   instructions in chain order into SEQ, the (theta, omega) arcs over them into
   ARCS -- numbered 0-based over SEQ -- and the intra-iteration dependence depth
   of each into HEIGHT.  False if the body is not a chain the walk can cover.

   LMS builds the graph itself rather than sharing the unfold's profitability
   test: the two have DIFFERENT candidate sets, since the unfold declines a
   hardware loop and sends it here, so every doloop reaches LMS without
   passing through the unfold's probe.  */

bool
lms_build_graph (class loop *loop, basic_block *body,
		     auto_vec<rtx_insn *> &seq,
		     auto_vec<lms_arc> &arcs,
		     auto_vec<int> &height,
		     int *dropped_safelen, int *lrdrop_out /* [6] */,
		    const auto_vec<lms_prop> *prop,
		    const char **why)
{
  /* EVERY EXIT NAMES ITSELF, so that two different declines stay
     distinguishable and are not double-counted by a blanket reason printed
     in the caller: a bucket that cannot be attributed cannot be sized.  */
  if (why)
    *why = "the body graph cannot be built";

  lms_stream_set_clear ();
  /* The weakest safelen of any memory arc dropped below, or 0 if none was.
     The caller must check it against the converged NSTAGES: dropping is sound
     only while safelen >= nstages.  */
  *dropped_safelen = 0;
  auto_bitmap inloop;
  rtx_insn *insn;
  /* For the trip-count rule below.  -1 when unknown, which post-reload is the
     common case; see the note at its use.  */
  HOST_WIDE_INT maxtrip = get_max_loop_iterations_int (loop);
  const char *tripsrc = maxtrip > 0 ? "niter" : "none";
  unsigned ntripdrop = 0;

  if (maxtrip <= 0)
    {
      maxtrip = lms_doloop_trip_count (loop, body);
      tripsrc = maxtrip > 0 ? "doloop" : "none";
    }

  for (unsigned i = 0; i < loop->num_nodes; i++)
    bitmap_set_bit (inloop, body[i]->index);

  /* The body in chain order from the header.  */
  basic_block walk = loop->header;
  for (unsigned i = 0; i < loop->num_nodes; i++)
    {
      edge e;
      edge_iterator ei;
      basic_block nxt = NULL;

      FOR_BB_INSNS (walk, insn)
	if (NONDEBUG_INSN_P (insn)
	    && GET_CODE (PATTERN (insn)) != USE
	    && GET_CODE (PATTERN (insn)) != CLOBBER
	    && recog_memoized (insn) >= 0)
	  seq.safe_push (insn);

      FOR_EACH_EDGE (e, ei, walk->succs)
	if (bitmap_bit_p (inloop, e->dest->index))
	  nxt = e->dest;
      if (nxt == NULL)
	{
	  /* Not a chain: measuring a prefix would be worse than refusing.
	     The gate above should have caught this already.  */
	  if (why)
	    *why = "a body block has no successor inside the loop";
	  return false;
	}
      walk = nxt;
    }

  unsigned n = seq.length ();
  if (n == 0)
    {
      if (why)
	*why = "the body holds no schedulable instruction";
      return false;
    }

  /* Addresses as affine functions of the iteration, for the stride test that
     the memory arcs below use to disprove what the alias oracle cannot.  */
  /* THE PROSPECTIVE STREAMING SET, AS SOON AS SEQ EXISTS AND BEFORE ANY ARC IS
     WEIGHTED.  lvx_arc_latency adds lms_load_latency_delta on every flow arc
     below, and lms_critical_path and TOSINK read the latency again for the
     bounds, so a load destined for `.us' has to be known by now or the whole
     graph is built as though it still cost 3.  The promotion itself cannot
     move earlier -- see the note on lms_stream_uid.

     AT THIS POINT AND NOT AT THE FUNCTION'S ENTRY: SEQ is an OUTPUT of this
     function, filled by the walk just above, so a loop over it at entry
     iterates nothing and leaves the set silently empty -- which is exactly
     what the first attempt did, with cpl unchanged at 7 and no diagnostic.  */
  if (lms_force_spec_loads && lms_stream_loads)
    {
      auto_bitmap pbody;

      for (unsigned i = 0; i < seq.length (); i++)
	{
	  df_ref bd;

	  FOR_EACH_INSN_DEF (bd, seq[i])
	    bitmap_set_bit (pbody, DF_REF_REGNO (bd));
	}
      for (unsigned i = 0; i < seq.length (); i++)
	if (lms_speculated_load_p (seq[i], pbody))
	  lms_stream_set_mark (seq[i]);
    }

  auto_vec<lvx_mem_iv> mivs;
  lms_collect_mem_ivs (loop, seq, mivs);

  /* Simple inductions, for inductive relaxation below.  */
  auto_vec<HOST_WIDE_INT> ivdelta;
  auto_bitmap inductions;
  lms_find_simple_inductions (seq, ivdelta, inductions);

  /* WHICH INDUCTIONS ARE RELAXED: those whose every read, other than its own
     bump's, is a relaxable base.  Then nothing but the bump reads the value
     in order, its live range is one period long -- defined by the bump,
     read by the next one -- and it gets a single register updated in place.
     That register holds the latest value the bump wrote at every date, in
     the kernel and in every drain, and nothing else is coloured onto it,
     which is the whole of what the emission's displacement adjustment
     needs.  An induction with one ordinary read besides would be expanded
     for it, and a relaxed read would then have to find which of its names
     is current, and when; that is not attempted.

     The unfold's dynamic guard reads its base as an ordinary instance
     (lms_unfold_guard_base), so that register is not relaxed.  */
  auto_vec<int> relaxbump;
  relaxbump.safe_grow_cleared (FIRST_PSEUDO_REGISTER);
  for (unsigned r = 0; r < FIRST_PSEUDO_REGISTER; r++)
    relaxbump[r] = -1;
  if (lms_inductive_relaxation)
    {
      bitmap_iterator bi;
      unsigned r;

      EXECUTE_IF_SET_IN_BITMAP (inductions, 0, r, bi)
	{
	  int bump = -1;
	  bool ok = !(lms_unfold_did && lms_unfold_rem == 2
		      && (int) r == lms_unfold_basereg);

	  for (unsigned i = 0; i < n && bump < 0; i++)
	    if (NONDEBUG_INSN_P (seq[i]) && lvx_insn_defs_regno_p (seq[i], r))
	      bump = (int) i;
	  for (unsigned i = 0; i < n && ok && bump >= 0; i++)
	    {
	      df_ref ref;

	      if (!NONDEBUG_INSN_P (seq[i]) || (int) i == bump)
		continue;
	      FOR_EACH_INSN_USE (ref, seq[i])
		if (DF_REF_REGNO (ref) == r
		    && (!lms_relaxed_base_use_p (seq[i], r, ivdelta[r])
			/* A read issued while the bump is in flight would
			   see the old value on an exposed pipeline and the
			   new one on an interlocked one; at latency 1 there
			   is no such cycle, and the emission's rule -- a
			   read sees every bump issued before it -- holds
			   either way.  */
			|| lvx_arc_latency (seq[bump], seq[i],
					    REG_DEP_TRUE) != 1))
		  ok = false;
	    }
	  if (ok && bump >= 0)
	    relaxbump[r] = bump;
	}
    }

  /* The intra-iteration arcs, kept to compute the dependence height.  */
  height.safe_grow_cleared (n);

  /* RAW, from the REACHING definition only.

     An arc from every def of a register to every use of it would for
     pseudo-registers merely be redundant, but post-RA it is wrong.  A hard
     register is reused as scratch many times over in one body, and "every def
     to every use" then MANUFACTURES loop-carried dependences that do not
     exist: in the chain

         39  r0 = zxn(r2)*zxn(r7)      41  r0 = zxt(r0,..)   ..
         56  r0 = r0*r6                57  [r1-0x8] = r0

     an arc 56 -> 41 at distance 1 says insn 41 reads the r0 that 56 wrote
     last iteration.  It does not: insn 39 defines r0 first and kills that
     value.  Such a phantom circuit sets RecMII several times above the real
     recurrence, the induction variable's own increment, and pins II there
     against a far smaller ResMII.

     The chain order makes the reaching definition exact rather than
     approximate: the body is a chain, each block having one in-loop successor,
     so control flow through it is linear and the def that reaches a use is
     simply the LAST one before it.  If none precedes the use in this iteration
     the value comes from the previous one, from the last def in the body --
     which may be the using instruction itself, the read-modify-write case that
     is a genuine self-loop at distance 1.

     Dropping the non-reaching pairs loses no ordering: the killing definition
     carries its own arcs, and the anti-dependences that would otherwise
     protect the old value are the ones renaming removes, which is the
     assumption this graph already makes below.  */
  unsigned nrelaxed = 0;
  for (unsigned q = 0; q < n; q++)
    {
      df_ref use;

      FOR_EACH_INSN_USE (use, seq[q])
	{
	  unsigned regno = DF_REF_REGNO (use);
	  int p = -1;
	  HOST_WIDE_INT w = 0;
	  /* PROPAGATED: take this operand as reading the copy's source, FROM
	     THE RECORDED DEFINITION.  Searching backward for the nearest write
	     of that register would find the wrong one post-RA: a hard register
	     carries several values, and for a loop-carried read the reader
	     precedes the copy, so the nearest earlier definition is generally
	     not the one that fed it.  */
	  const lms_prop *pe
	    = lms_prop_lookup (prop, q,
				   lms_reg_index (PATTERN (seq[q]),
						      DF_REF_LOC (use)));
	  if (pe)
	    {
	      int lat = lvx_arc_latency (seq[pe->producer], seq[q],
					 REG_DEP_TRUE);

	      lms_push_arc (arcs, pe->producer, q, lat, pe->omega,
				LVX_ARC_REG_RAW);
	      arcs.last ().useidx
		= lms_reg_index (PATTERN (seq[q]), DF_REF_LOC (use));
	      if (pe->omega == 0 && height[q] < height[pe->producer] + lat)
		height[q] = height[pe->producer] + lat;
	      continue;
	    }

	  /* The last definition strictly before Q.  */
	  bool partial_def = false;
	  for (int i = (int) q - 1; i >= 0 && p < 0; i--)
	    if (lvx_insn_defs_regno_p (seq[i], regno, &partial_def))
	      p = i;

	  /* A PARTIAL REACHING DEFINITION NEEDS AN ARC FROM EVERY CONTRIBUTOR.

	     One arc from the last definition would omit the dependence on
	     whatever supplied the rest of the value.  The common shape is a
	     narrow write into r0, this ABI's first argument and return
	     register, feeding a wide read.

	     Refusing the loop would be the conservative answer and the wrong
	     one: the value a use reads is the last FULL definition plus every
	     PARTIAL definition after it, and an arc from each of those is
	     exactly the dependence.  So walk back pushing an arc per
	     contributor and stop at the first full definition, which supplies
	     the whole value and makes anything before it dead.  DF_REF_PARTIAL
	     carries no extents, so coverage cannot be computed -- but it does
	     not need to be: stopping at the full definition is precise, and
	     every arc added is a CONSTRAINT, so the result can only be more
	     constrained than the truth, never less.

	     If the walk reaches the top without a full definition the
	     remainder comes from the previous iteration, which is what the
	     `p < 0' path below already handles, so the loop-carried arc is
	     left to it.  */
	  if (partial_def && lms_partial_arcs)
	    {
	      bool full_seen = false;
	      int nc = 0;

	      for (int i = (int) q - 1; i >= 0; i--)
		{
		  bool ipart = false;

		  if (!lvx_insn_defs_regno_p (seq[i], regno, &ipart))
		    continue;
		  {
		    int lat2 = lvx_arc_latency (seq[i], seq[q], REG_DEP_TRUE);

		    lms_push_arc (arcs, (unsigned) i, q, lat2, 0,
				      LVX_ARC_REG_RAW);
		    arcs.last ().useidx
		      = lms_reg_index (PATTERN (seq[q]), DF_REF_LOC (use));
		    if (height[q] < height[i] + lat2)
		      height[q] = height[i] + lat2;
		    nc++;
		  }
		  if (!ipart)
		    {
		      full_seen = true;
		      break;
		    }
		}
	      if (dump_file && lms_probe)
		lms_dump (";; lvx cms:   PARTIALARCS r%u use=%u arcs=%d"
			      " full=%d\n", regno, q, nc, full_seen ? 1 : 0);
	      /* Covered by the contributors above, or by the previous
		 iteration if no full definition was found -- which the
		 p < 0 path supplies.  */
	      if (full_seen || nc > 0)
		continue;
	    }
	  else if (partial_def)
	    {
	      if (why)
		*why = "a partial definition reaches a use";
	      if (dump_file)
		lms_dump (";; lvx cms: fn=%s loop %d declined, partial"
			      " definition of r%u reaches a use\n",
			      current_function_name (), loop->num, regno);
	      return false;
	    }

	  /* None: the value is the previous iteration's, from the last
	     definition anywhere in the body.  */
	  if (p < 0)
	    {
	      for (int i = (int) n - 1; i >= 0 && p < 0; i--)
		if (lvx_insn_defs_regno_p (seq[i], regno))
		  p = i;
	      w = 1;
	    }

	  /* Live in and never redefined here: no arc.  */
	  if (p < 0)
	    continue;

	  /* INDUCTIVE RELAXATION.  A base+displacement operand based on a
	     simple induction may read any instance of it, the displacement
	     absorbing the difference (lms_relax_fix_insn, at emission), so it
	     needs no flow arc from the one definition.  */
	  if (regno < FIRST_PSEUDO_REGISTER
	      && relaxbump[regno] == p && (int) q != p)
	    {
	      /* NOT DROPPED BUT BOUNDED.  The read may see any instance of
		 the induction within LMS_MAX_OVERLAP of the one it read: the
		 one whose bump, of iteration k - w - o, has landed (P -> Q
		 at distance w + o), and not the one of iteration
		 k - w + o + 1 (Q -> P, which that bump must not land
		 before).  Both are far looser than the flow arc and rarely
		 bind; they are what makes every adjustment the emission
		 writes one lms_relaxed_base_use_p has already recognised.  */
	      int lat = lvx_arc_latency (seq[p], seq[q], REG_DEP_TRUE);
	      int uslot = lms_reg_index (PATTERN (seq[q]), DF_REF_LOC (use));

	      lms_push_arc (arcs, (unsigned) p, q, lat, w + LMS_MAX_OVERLAP,
				LVX_ARC_REG_RELAX);
	      lms_push_arc (arcs, q, (unsigned) p, 1 - lat,
				LMS_MAX_OVERLAP + 1 - w, LVX_ARC_REG_RELAX);
	      lms_relax_note (seq[q], uslot, regno, ivdelta[regno], seq[p],
				  (int) w);
	      nrelaxed++;
	      continue;
	    }

	  int lat = lvx_arc_latency (seq[p], seq[q], REG_DEP_TRUE);
	  lms_push_arc (arcs, (unsigned) p, q, lat, w, LVX_ARC_REG_RAW);
	  arcs.last ().useidx
	    = lms_reg_index (PATTERN (seq[q]), DF_REF_LOC (use));
	  if (w == 0 && height[q] < height[p] + lat)
	    height[q] = height[p] + lat;
	}
    }

  if (dump_file && lms_probe)
    lms_dump (";; lvx cms: fn=%s loop %d, %u simple inductions,"
		  " %u relaxed arcs dropped\n", current_function_name (), loop->num,
		  (unsigned) bitmap_count_bits (inductions), nrelaxed);

  /* THE LIVE RANGE PARTITION, built here because the anti-dependence decisions
     below are made from it.  It needs the body and nothing
     else -- no schedule, no arcs -- which is exactly why it can come first.
     Dates and the expansion degree are set later, by
     lms_set_lrange_dates, once SIGMA exists.  */
  auto_vec<lms_lrange_part *> lrange;
  int ndrop = 0, awhy[5] = { 0, 0, 0, 0, 0 };

  lms_build_lranges (seq, lrange, NULL, NULL, NULL);

  /* WAR, to the KILLING definition only -- the same correction RAW needs, and
     for the same reason.  A use is anti-dependent on the definition that
     destroys the value it read, which is the FIRST one after it, not on every
     later definition of that register.  With one register reused several times
     over in one body, all-pairs produces backward arcs like `use at 56 -> def
     at 41' at distance 1, which close phantom circuits exactly as the RAW ones
     do.

     A use in an instruction that also defines the register needs no arc at
     all: its own definition kills the value, so it is ordered before every
     later one by the output dependences below.  */
  for (unsigned q = 0; q < n; q++)
    {
      df_ref use;

      FOR_EACH_INSN_USE (use, seq[q])
	{
	  unsigned regno = DF_REF_REGNO (use);
	  int p = -1;
	  HOST_WIDE_INT w = 0;
	  /* Here the propagated operand must read rS, so that the
	     anti-dependences keeping rS alive to this reader are the ones
	     built: otherwise nothing stops a later writer of rS being
	     scheduled in between.  */
	  {
	    const lms_prop *pq
	      = lms_prop_lookup (prop, q,
				     lms_reg_index (PATTERN (seq[q]),
							DF_REF_LOC (use)));
	    if (pq)
	      regno = pq->regno;
	  }

	  if (lvx_insn_defs_regno_p (seq[q], regno))
	    continue;
	  /* A relaxed read keeps no value alive: it reads whatever the
	     induction's one register holds when it issues.  */
	  if (lms_relax_lookup (seq[q], lms_reg_index (PATTERN (seq[q]),
							   DF_REF_LOC (use))))
	    continue;

	  /* THE KILLING DEFINITION, AND PAST IT WHILE ITS ARC IS DROPPED.  An
	     arc to the killing definition only is enough because that
	     definition is ordered before every later one by the output
	     dependences -- but only while the arc to it EXISTS.  When renaming
	     gives the killing write a name of its own the arc is dropped,
	     rightly for that write, and the next write to reuse the register
	     is then ordered after this read by nothing: the WAW from the
	     renamed write to it is dropped too, or never relates this read at
	     all.  So the walk goes on to the next definition whenever an arc
	     is dropped, and stops at the first it keeps, or after one turn of
	     the body.  */
	  for (unsigned k = 1; k < n; k++)
	    {
	      unsigned i = (q + k) % n;

	      if (!lvx_insn_defs_regno_p (seq[i], regno))
		continue;
	      p = (int) i;
	      w = (i < q) ? 1 : 0;

	      /* A PARTIAL KILLING WRITE KEEPS ITS ARC, AS ON THE WAW PATH.  The
		 reasoning is the same and does not depend on the arc's kind: a
		 partial write does not fully define its name's instance, since
		 the bytes it does not write still hold what that name held
		 before, which belongs to a DIFFERENT instance, so the expansion
		 does not separate the two references however far apart their
		 iterations are.  */
	      {
		bool wpartial = false;

		lvx_insn_defs_regno_p (seq[p], regno, &wpartial);
		if (wpartial)
		  {
		    awhy[2]++;	/* a PARTIAL killing write */
		    lms_push_arc (arcs, q, (unsigned) p,
				      lvx_arc_latency (seq[q], seq[p],
						       REG_DEP_ANTI),
				      w, LVX_ARC_REG_WAR);
		    break;
		  }
	      }

	      /* Only where renaming cannot remove it, which is a question about
		 the LIVE RANGES the two references belong to and not about the
		 killing instruction's shape.  */
	      if (!lms_antidep_real_p
		     (lrange,
		      lms_lrange_of (lrange, q,
					 lms_reg_index (PATTERN (seq[q]),
							    DF_REF_LOC (use)),
					 NULL),
		      lms_lrange_def_of (lrange, (unsigned) p, regno),
		      awhy, w, q, (unsigned) p))
		{
		  ndrop++;
		  continue;
		}

	      lms_push_arc (arcs, q, (unsigned) p,
				lvx_arc_latency (seq[q], seq[p], REG_DEP_ANTI),
				w, LVX_ARC_REG_WAR);
	      break;
	    }
	}
    }

  /* WAW, to the NEXT definition only.  Chaining consecutive definitions orders
     all of them transitively, which is all an output dependence needs; running
     one from every definition to every other adds the same phantom backward
     arcs.  */
  for (unsigned p = 0; p < n; p++)
    {
      df_ref def;

      FOR_EACH_INSN_DEF (def, seq[p])
	{
	  unsigned regno = DF_REF_REGNO (def);
	  /* A partial write into a register tuple leaves the untouched part in
	     place, which is that same destination-as-source.  */
	  bool partial = (DF_REF_FLAGS (def) & DF_REF_PARTIAL) != 0;
	  int q = -1;
	  HOST_WIDE_INT w = 0;

	  /* PAST A DROPPED ONE, AS ON THE WAR PATH.  Chaining
	     consecutive definitions orders them all only while every link
	     exists; a link dropped because the next write is renamed leaves
	     the write after it -- the one that reuses this register --
	     unordered against this one.  */
	  for (unsigned k = 1; k < n; k++)
	    {
	      unsigned i = (p + k) % n;

	      if (!lvx_insn_defs_regno_p (seq[i], regno))
		continue;
	      q = (int) i;
	      w = (i < p) ? 1 : 0;

	      /* Only where renaming cannot remove it.  Two full, unconditional
		 writes to one register with no read between them are independent
		 once each has its own register; it is only when a write reads its
		 own destination that the later result depends on the earlier --
		 and `reads its own destination' is what puts the two references in
		 ONE LIVE RANGE, which is the question actually asked.  A partial
		 write still keeps its arc unconditionally -- it leaves part of the
		 old value in place, which no live range question captures.  */
	      if (!partial
		  && !lms_antidep_real_p
			(lrange, lms_lrange_def_of (lrange, p, regno),
			 lms_lrange_def_of (lrange, (unsigned) q, regno),
			 awhy, w, p, (unsigned) q, true))
		{
		  ndrop++;
		  continue;
		}

	      lms_push_arc (arcs, p, (unsigned) q,
				lvx_arc_latency (seq[p], seq[q],
						 REG_DEP_OUTPUT),
				w, LVX_ARC_REG_WAW);
	      break;
	    }
	}
    }

  /* Memory arcs, shaped as ddg.cc's add_intra_loop_mem_dep and
     add_inter_loop_mem_dep.  The vocabulary here is the memory one -- flow,
     anti, output, input -- not the register one, and the distinction matters:
     dropping a register anti- or output dependence is sound only where
     MODULO VARIABLE EXPANSION'S OWN renaming removes it, which is why every
     such drop is gated per arc on `lms_antidep_real_p' and the live-range
     test above rather than on a pass having run; whereas nothing renames
     memory, so flow, anti and output are all kept.  Input dependences, read
     after read, constrain nothing and are not built.

     A memory recurrence is usually the cycle that binds the period, so
     leaving these out would make RecMII too small -- the direction that
     unfolds a loop it should refuse.  */
  for (unsigned p = 0; p < n; p++)
    {
      rtx_insn *a = seq[p];
      bool a_w = lvx_mem_write_insn_p (a);
      bool a_r = lvx_mem_read_insn_p (a);

      if (!a_w && !a_r)
	continue;

      for (unsigned q = 0; q < n; q++)
	{
	  rtx_insn *b = seq[q];
	  bool b_w = lvx_mem_write_insn_p (b);
	  bool b_r = lvx_mem_read_insn_p (b);

	  if ((!b_w && !b_r) || !lvx_insns_may_alias_p (a, b))
	    continue;

	  /* Within one iteration, only forward along the chain, and only when
	     the two references cannot be told apart by their addresses.  */
	  if (q > p && !lvx_mems_disjoint_p (seq, p, q))
	    {
	      int lat = 0;
	      if (lms_mem_independent_p (mivs[p], mivs[q], 0))
		continue;

	      bool have = false;
	      if (a_w && b_r)
		lat = lvx_arc_latency (a, b, REG_DEP_TRUE), have = true;
	      else if (a_w && b_w)
		lat = lvx_arc_latency (a, b, REG_DEP_OUTPUT), have = true;
	      else if (b_w)
		lat = lvx_arc_latency (a, b, REG_DEP_ANTI), have = true;
	      if (have)
		{
		  lms_push_arc (arcs, p, q, lat, 0, LVX_ARC_MEM_INTRA);
		  if (height[q] < height[p] + lat)
		    height[q] = height[p] + lat;
		}
	    }

	  /* Across the back edge.  loop->safelen is how many iterations may run
	     concurrently without a memory dependence binding, so a dependence
	     that exists at all cannot bind NEARER than SAFELEN iterations away:
	     its distance is SAFELEN, not one.  #pragma GCC ivdep leaves INT_MAX
	     there and #pragma omp simd safelen(n) leaves n.  The generic ddg
	     does not read it; this does.

	     Carrying it as the distance is both correct and self-limiting,
	     which is why there is no separate rule dropping the arc: the
	     requirement is theta - omega * II, so a large distance makes that
	     hugely negative and the arc simply never binds.  An arc farther
	     away than the iterations in flight is slack by arithmetic rather
	     than by a special case.

	     Dropping the arc outright is WRONG for any finite safelen.  A
	     dependence at distance 4 in a loop scheduled with six stages
	     overlapping does bind, and skipping it would produce a schedule
	     that violates it.

	     SAFELEN is a floor on the distance, not the distance: the stride
	     test below scans upward from it for the first distance that can
	     actually conflict.  */
	  /* ONLY A PAIR THAT GETS AN ARC CAN BE DROPPED.

	     The two branches below report a distance they decline to carry
	     as DROPPED_SAFELEN, which the caller checks against NSTAGES.  They
	     run after this kind test so that a pair of two READS -- an input
	     dependence, which constrains nothing and is not built -- is not
	     reported as a dropped dependence whenever the stride test cannot
	     place it within LMS_MAX_DELTA.  The predicate is the arc kinds
	     pushed below, exactly, so it changes no arc; only the report.  */
	  if (!((a_w && b_r)
		|| (a_w && b_w && p != q)
		|| (a_r && b_w && p != q)))
	    continue;

	  int sl = lms_assume_ivdep ? INT_MAX
		   : (loop->safelen > 1 ? loop->safelen : 1);

	  if (sl > LMS_MAX_DELTA)
	    /* Farther away than the iterations this scheduler ever keeps in
	       flight, so it cannot bind and is dropped rather than carried as
	       a huge distance -- which would be arcs that never bind, and
	       INT_MAX arithmetic through theta - omega * II.  Soundness is not
	       assumed: the weakest dropped safelen is reported out, and the
	       caller rejects the schedule unless safelen >= nstages.  */
	    {
	      if (*dropped_safelen == 0 || *dropped_safelen > sl)
		*dropped_safelen = sl;
	      continue;
	    }

	  /* The stride test, which is what makes a self-dependence of one array
	     through a unit-stride pointer go away without a pragma.

	     SCANNED, not tested once.  Testing only at SL would be unsound: for
	     `b[i] = b[i-4] + a[i]' the two references are four elements apart,
	     so they are provably independent at distance one, yet the real
	     dependence has distance four and binds as soon as five iterations
	     are in flight.

	     So find the SMALLEST distance at or beyond SL at which the two are
	     not provably independent, and carry the arc at that distance.  The
	     scan is what lets a computed distance exceed SL at all, and so it is
	     the only mechanism here that produces omega > 1 -- neither safelen,
	     which is 0 in practice, nor the generic ddg, which hard-codes 1.

	     Independent at every distance in range means the references never
	     conflict within the window the scheduler can overlap.  Beyond the
	     window nothing is claimed: the distance is reported out as a dropped
	     safelen, and the caller rejects the schedule unless it is at least
	     nstages -- the same check that already guards the SL > MAX_DELTA
	     case above.  */
	  HOST_WIDE_INT mw = sl;
	  while (mw <= LMS_MAX_DELTA
		 && lms_mem_independent_p (mivs[p], mivs[q], mw))
	    mw++;

	  /* THE TRIP-COUNT RULE.

	     A dependence at distance MW cannot bind in a loop whose iterations
	     never get MW apart.  With MAXTRIP iterations the largest separation
	     available is MAXTRIP - 1, so MW >= MAXTRIP is a PROOF that the two
	     references never conflict in this loop -- not a deferral like the
	     MW > MAX_DELTA case below, which only says "farther than this
	     scheduler overlaps" and therefore owes the caller a DROPPED_SAFELEN
	     to re-check against NSTAGES.  Here nothing is owed and nothing is
	     reported: the arc is simply absent.

	     The motivating shape is an FFT butterfly whose trip count is the
	     block size and whose two references are that many elements apart
	     (`k = j + BlockEnd'), so the conflicting distance equals the trip
	     count exactly and the loop is parallel -- which is invisible to a
	     conventional test because the distance and the trip count are each
	     computed in isolation and never compared.  There the memory arcs
	     can set RecMII an order of magnitude above the register recurrence.

	     THIS RARELY FIRES post-reload: get_max_loop_iterations needs
	     loop->any_upper_bound, which record_niter_bound sets at TREE
	     level, while loop_optimizer_init here re-discovers loops from the
	     CFG and hands back fresh structures.  loop-iv.cc could rebuild it
	     but refuses hard registers, and everything is hard after reload.
	     So TRIPDROP in the dump is the figure that says whether recovering
	     the trip count post-reload is worth doing -- and for the FFT shape
	     it would also have to be SYMBOLIC, the count there being a variable.  */
	  if (maxtrip > 0 && mw >= maxtrip)
	    {
	      ntripdrop++;
	      continue;
	    }

	  if (mw > LMS_MAX_DELTA)
	    {
	      if (*dropped_safelen == 0 || *dropped_safelen > mw)
		*dropped_safelen = mw;
	      continue;
	    }

	  if (a_w && b_r)
	    lms_push_arc (arcs, p, q,
			 lvx_arc_latency (a, b, REG_DEP_TRUE), mw,
			 LVX_ARC_MEM_CROSS);
	  else if (a_w && b_w && p != q)
	    lms_push_arc (arcs, p, q,
			 lvx_arc_latency (a, b, REG_DEP_OUTPUT), mw,
			 LVX_ARC_MEM_CROSS);
	  else if (a_r && b_w && p != q)
	    {
	      lms_push_arc (arcs, p, q,
			   lvx_arc_latency (a, b, REG_DEP_ANTI), mw,
			   LVX_ARC_MEM_CROSS);
	      lms_push_arc (arcs, q, p,
			   lvx_arc_latency (b, a, REG_DEP_TRUE), mw,
			   LVX_ARC_MEM_CROSS);
	    }
	}
    }

  /* Reported AFTER the scan, not with the induction counts above, which
     are printed before the memory arcs exist.  MAXTRIP is reported even
     when nothing was dropped, because an unknown bound is itself a
     finding.  */
  if (dump_file && lms_probe)
    lms_dump (";; lvx cms: fn=%s loop %d maxtrip="
		  HOST_WIDE_INT_PRINT_DEC " tripsrc=%s tripdrop=%u\n",
		  current_function_name (), loop->num, maxtrip, tripsrc,
		  ntripdrop);

  /* What a conditional branch constrains.  Three things, each an ordering
     rather than a delay.

     (1) It guards every instruction below it that cannot be speculated --
     a store or a volatile reference; a load may cross, which is what the
     dismissible variant is for.  For the loop-closing branch, "below it"
     means the next iteration, which is what the distance of one expresses.

     (2) It implicitly USES every register live on the edge by which it
     leaves the EBB, so a write to one of those must not be hoisted above it:
     on the exit path the live-out value would already be clobbered.  This
     one has to be carried here rather than left to the renaming, because
     renaming will not preserve it -- which is the difference from software
     pipelining, where modulo expansion renames and the constraint dissolves.

     (3) Branches keep their relative order, which is the one rule a
     multiple-exit software pipeline construction needs of a local schedule.

     The distance is one for anything that is not forward in the chain, since
     the instance it constrains is then the next iteration's.

     THE LATENCY IS ONE, NOT ZERO.  Theta = 0 would permit
     sigma (guarded) == sigma (branch) -- the guarded instruction BUNDLED WITH
     the branch.  On a VLIW that is not "after": both issue together and the
     store executes whatever the branch decides, so a theta of zero expresses
     "may be speculated" while the whole purpose of the arc is to say it may
     not.  Theta of one makes it strictly later.

     BRANCH-TO-BRANCH IS ALSO ONE.  Zero would be legal for the machine -- LVX
     has two BCU slots, so keeping two branches in relative order does not
     require separating them -- but a BLOCK holds one terminator, so two jump
     instances at one date would be split across two plan nodes and repaired
     late.  Expressing the separation here is what makes "one date in one
     node" mean "one bundle".

     With theta = 1 a prologue cannot run a stage containing a store before
     any branch has executed -- iteration L's store is strictly after
     iteration L-1's branch in absolute date -- so the emission's "refuse a
     prologue store" precondition is a check that should never fire rather
     than the thing standing between the analysis and a wrong store.  */
  /* WHOSE RESULT REACHES AN INSTRUCTION THAT CANNOT BE SPECULATED.
     Constraint (1) exempts every load from a branch's guard, on the ground
     that a dismissible load may cross.  It may -- the FAULT is suppressed --
     but the VALUE it read is then garbage, and that is only harmless while
     nothing consumes it.  An instruction using a speculated result must
     itself be speculatable, and a conditional branch and a store are not.

     The hazard: a pipelined loop speculatively reads one element past the
     end of an array, gets zero, and the zero reaches the conditional branch
     of an isolated divide-by-zero check, which traps.

     TRANSITIVE through speculatable consumers, because a load feeding an add
     feeding a branch is the same bug one step removed.  The fixpoint is over
     the body, whose length is tens of insns, so its cost is nothing against
     the II search.  A use ANYWHERE in the body counts, including one textually
     before the def -- that is the cross-iteration use, and counting it is the
     conservative direction.  */
  auto_vec<bool> tainted;
  /* WHO tainted each insn, so the probe can name the obstacle rather
     than only count it, and WHICH loads the rule pinned -- npinned
     counts ARCS, one per guarding branch, which is not the number of
     loads.  */
  auto_vec<int> taint_via;
  auto_vec<bool> pinned_load;
  int npinned = 0;
  /* The body's own definitions -- what makes a load's address
     loop-variant, and so makes it one LMS is going to promote to `.s'.  The
     same set lms_force_speculative_loads builds; built again here because
     the fixpoint below runs BEFORE that promotion and has to judge a load by
     what it is going to be rather than by what it still is.  */
  auto_bitmap bodydef;

  for (unsigned i = 0; i < n; i++)
    {
      df_ref bd;

      if (!NONDEBUG_INSN_P (seq[i]))
	continue;
      FOR_EACH_INSN_DEF (bd, seq[i])
	bitmap_set_bit (bodydef, DF_REF_REGNO (bd));
    }

  tainted.safe_grow_cleared (n);
  taint_via.safe_grow (n);
  pinned_load.safe_grow_cleared (n);
  for (unsigned i = 0; i < n; i++)
    taint_via[i] = -1;
  if (lms_pin_tainted_loads)
    {
      bool changed = true;

      while (changed)
	{
	  changed = false;
	  for (unsigned i = 0; i < n; i++)
	    {
	      df_ref d;

	      if (tainted[i] || !NONDEBUG_INSN_P (seq[i]))
		continue;
	      FOR_EACH_INSN_DEF (d, seq[i])
		{
		  unsigned r = DF_REF_REGNO (d);

		  for (unsigned j = 0; j < n && !tainted[i]; j++)
		    {
		      df_ref u;
		      bool taints;

		      if (j == i || !NONDEBUG_INSN_P (seq[j]))
			continue;

		      taints = (tainted[j]
				|| !lms_speculatable_after_promotion_p
				     (seq[j], bodydef));

		      /* A consumer that constraint (1) has ALREADY pinned does
			 not taint what feeds it.  (1) gives a store and a
			 volatile reference an arc from the guarding branch, so
			 neither can be scheduled above it and neither executes
			 speculatively.  For a load feeding only such a
			 consumer: if the next iteration exists, the load read
			 the right address and the store commits the CORRECT
			 value; if it does not, that iteration's store never
			 runs and the garbage is never committed.  A load
			 feeding a BRANCH is the opposite case -- with
			 kunroll=2 the duplicated body's branch evaluates its
			 condition in the same kernel pass -- so branches,
			 calls, non-dismissible loads (whose ADDRESS a
			 speculated value can fault) and trapping FP keep
			 tainting.

			 tainted[j] still propagates: an exempt consumer
			 that is itself tainted stays conservative.  */
		      if (taints && !tainted[j]
			  && !lms_taint_through_stores
			  && (lvx_mem_write_insn_p (seq[j])
			      || volatile_insn_p (PATTERN (seq[j]))))
			taints = false;

		      if (!taints)
			continue;

		      FOR_EACH_INSN_USE (u, seq[j])
			if (DF_REF_REGNO (u) == r)
			  {
			    tainted[i] = true;
			    taint_via[i] = (int) j;
			    changed = true;
			    break;
			  }
		    }
		  if (tainted[i])
		    break;
		}
	    }
	}
    }

  int first_branch = -1, prev_branch = -1;
  for (unsigned p = 0; p < n; p++)
    {
      basic_block bb, exitbb = NULL;
      edge e;
      edge_iterator ei;

      if (!JUMP_P (seq[p]))
	continue;

      /* (3), AT THETA ONE.

	 Two branches at one date fit a bundle as far as RESOURCES go, BCU
	 availability being 2; what they do not fit is a basic BLOCK, which
	 holds one terminator.  Two jump instances at one date and iteration
	 would have to be split across two plan nodes, each inverted and
	 redirected to its own drain -- and a schedule group split across
	 blocks is not one bundle.  On LVX an instruction schedule group must
	 always fit in a bundle, and bundling must never break a parallel group
	 the scheduler assembled: that is an irrecoverable error, not a thing
	 to repair.  So the separation belongs in the dependence graph, where
	 the scheduler can honour it.  At theta one two branches never share a
	 cycle, every cycle has at most one terminator, and a cycle's slots in
	 one node really are one bundle.

	 This forbids the dual-jump bundle outright, which costs a few
	 schedules.  The intended recovery is a COMPOSITE INSTRUCTION
	 combining two jumps that presents to GCC as a SINGLE terminator --
	 then the pair occupies one block, the schedule group is
	 bundleable, and the two BCU slots are usable again.  Until it
	 exists this arc is the only thing keeping the scheduler from
	 emitting a group that cannot be bundled, so it must not be relaxed
	 to zero on the grounds that it costs loops -- the loops it costs
	 are the ones whose groups would be split.  */
      if (prev_branch >= 0)
	lms_push_arc (arcs, prev_branch, p, 1, 0, LVX_ARC_CTRL_ORDER);
      else
	first_branch = (int) p;
      prev_branch = (int) p;

      bb = BLOCK_FOR_INSN (seq[p]);
      if (bb != NULL)
	FOR_EACH_EDGE (e, ei, bb->succs)
	  if (!bitmap_bit_p (inloop, e->dest->index)
	      && e->dest != EXIT_BLOCK_PTR_FOR_FN (cfun))
	    exitbb = e->dest;

      /* (1) REACHES ONLY THE BLOCK THAT IMMEDIATELY FOLLOWS, not every
	 store in the body.  Because the branches are serialized by (3), a
	 path p -> p' -> q gives sigma (q) >= sigma (p) + 1, which is
	 exactly what a direct arc p -> q at latency one gives: every arc
	 to a store beyond the next block is implied and only costs graph
	 size.  For a single-block loop the next block IS the block itself,
	 so the two formulations coincide.  An implied arc that is also
	 pushed is a second statement of one rule, and those go stale.  */
      basic_block nextbb = bb;
      if (bb != NULL)
	{
	  FOR_EACH_EDGE (e, ei, bb->succs)
	    if (bitmap_bit_p (inloop, e->dest->index))
	      nextbb = e->dest;
	}

      for (unsigned q = 0; q < n; q++)
	{
	  HOST_WIDE_INT w = (q > p) ? 0 : 1;
	  df_ref def;

	  if (q == p)
	    continue;

	  /* (1) -- and a TAINTED LOAD is guarded exactly as a store is:
	     the exemption for loads holds only while nothing consumes what
	     a speculated one read.  */
	  if ((lvx_mem_write_insn_p (seq[q])
	       || volatile_insn_p (PATTERN (seq[q]))
	       || (lms_pin_tainted_loads && tainted[q]
		   && lvx_mem_read_insn_p (seq[q])
		   && !lvx_mem_write_insn_p (seq[q])))
	      && BLOCK_FOR_INSN (seq[q]) == nextbb)
	    {
	      if (lms_pin_tainted_loads && tainted[q]
		  && lvx_mem_read_insn_p (seq[q])
		  && !lvx_mem_write_insn_p (seq[q]))
		{
		  npinned++;
		  pinned_load[q] = true;
		}
	      lms_push_arc (arcs, p, q, 1, w, LVX_ARC_CTRL_STORE);
	    }

	  /* (2) */
	  if (exitbb == NULL)
	    continue;
	  /* MEASUREMENT ONLY, AND UNSOUND WITHOUT THE SPLIT.  Dropping
	     these arcs is what the SPLIT achieves soundly -- compute into
	     a scratch register and copy to the architected one, so only
	     the copy carries the arc.  Dropping them alone lets the next
	     iteration's definition of a live-out register move above the
	     exit branch, so the exit returns a value one iteration too
	     far: a wrong program, not a faster one.  The lever exists to
	     size the OPPORTUNITY, and lvx_option_override refuses it with
	     codegen.  */
	  if (lms_drop_liveout_arcs)
	    continue;
	  /* THE SPLIT, WHICH THE RENAMING ALREADY PERFORMS.

	     The arc exists because a body instruction writes a register the
	     exit edge reads, so the branch must precede it.  That is only true
	     if the body instruction writes the ARCHITECTED register -- and
	     where the range is renamed it does not: it writes a name of its
	     own and the drain copies that back on the way out, which is Young
	     & Smith's live off-trace renaming with the reconciliation
	     off-trace rather than in the loop.  For such a range the arc is a
	     constraint on a write that does not happen.

	     Whether a range IS renamed is decided after scheduling, so the
	     arc is dropped optimistically and the commitment verified
	     before emission: every exit-live range with a body definition
	     must come out with no name equal to its architected register,
	     or the loop is refused.  Bound, transform, re-bound.  */
	  FOR_EACH_INSN_DEF (def, seq[q])
	    if (DF_REF_REGNO (def) < FIRST_PSEUDO_REGISTER
		&& bitmap_bit_p (df_get_live_in (exitbb), DF_REF_REGNO (def)))
	      {
		lms_push_arc (arcs, p, q, 1, w, LVX_ARC_CTRL_LIVEOUT);
		/* Whether this arc is DROPPED is decided after the bounds,
		   not here -- it turns on RecMII exceeding ResMII, and
		   neither exists yet.  What is decided here is whether it
		   is droppable at all: a range carried across the back
		   edge is use-headed, its name 0 pinned to the register
		   the preheader wrote, so it does write the architected
		   register in the body and its arc is real whatever the
		   bounds say.  Marked by leaving OMEGA alone and recording
		   the register, which the filter below reads.  */
		break;
	      }
	}
    }

  /* (3) across the back edge: the last branch still precedes the first.  */
  /* Report what the rule cost, so it is a measurement and not an
     assumption.  Printed even at zero: "no load in this loop feeds a
     branch or a store" is the finding for most loops, and the number only
     means something against the loops where it is not.  */
  if (dump_file && lms_probe && lms_pin_tainted_loads)
    {
      int ntaint = 0, nloads = 0;

      for (unsigned i = 0; i < n; i++)
	{
	  if (tainted[i])
	    ntaint++;
	  if (pinned_load[i])
	    nloads++;
	}
      lms_dump (";; lvx cms: fn=%s loop %d PINNED loads=%d arcs=%d of %d"
		    " tainted insns, body=%u\n", current_function_name (),
		    loop->num, nloads, npinned, ntaint, n);

      /* And NAME THE OBSTACLE for each load pinned.  A count cannot say WHY a
	 given load is tainted, and that is what decides whether exempting the
	 store half of the rule or fixing the drain would recover anything.

	 The chain is walked to its ROOT: taint_via[q] is the consumer
	 whose use tainted q, and that consumer is either itself
	 non-speculatable -- the root -- or was tainted in turn, so follow
	 it while the reason reads "speculatable".  The walk is bounded by
	 n because each step moves to a strictly earlier-tainted insn, but
	 it is bounded explicitly anyway: a cycle here would hang the
	 compiler, and a probe must never be able to do that.  */
      for (unsigned q = 0; q < n; q++)
	if (pinned_load[q])
	  {
	    int root = taint_via[q], prev = (int) q;
	    unsigned guard = 0;
	    int qcode = INSN_CODE (seq[q]), rcode;

	    while (root >= 0 && guard++ < n
		   && !strcmp (lms_unspec_reason (seq[root], bodydef),
			       "speculatable"))
	      {
		prev = root;
		root = taint_via[root];
	      }
	    if (root < 0)
	      root = prev;
	    rcode = INSN_CODE (seq[root]);
	    lms_dump (";; lvx cms:   PINWHY fn=%s loop %d load uid=%d %s"
			  " <- uid=%d %s %s\n", current_function_name (),
			  loop->num, INSN_UID (seq[q]),
			  qcode >= 0 ? insn_data[qcode].name : "?",
			  INSN_UID (seq[root]),
			  lms_unspec_reason (seq[root], bodydef),
			  rcode >= 0 ? insn_data[rcode].name : "?");
	  }
    }

  /* THE BACK EDGE AT THETA ONE TOO.  At zero, the latch of iteration J and
     the first exit of iteration J+1 can take ONE date.  The kernel is
     rotated so that its closing branch is last, so of two branches at one
     date the next iteration's is emitted first: when the loop should leave
     through the latch it leaves through an exit of an iteration that never
     began, and that exit's drain replays the iteration's first copy.  At
     theta one every branch instance has its own date, so the one the
     rotation puts last really is the latest.  */
  if (first_branch >= 0 && prev_branch > first_branch)
    lms_push_arc (arcs, prev_branch, first_branch, 1, 1,
		      LVX_ARC_CTRL_BACKEDGE);

  for (unsigned k = 0; k < lrange.length (); k++)
    delete lrange[k];
  /* How many anti-dependences the live range test dropped that the shape test
     would have kept.  The partition itself is not handed out: the caller
     calls the same function on the same body, which is one rule called twice
     rather than two copies of a rule.  */
  if (lrdrop_out)
    lrdrop_out[0] = ndrop, lrdrop_out[1] = awhy[0], lrdrop_out[2] = awhy[1],
    lrdrop_out[3] = awhy[2], lrdrop_out[4] = awhy[3], lrdrop_out[5] = awhy[4];

  return true;
}

/* CPL, R and K for a built graph: the critical path of one iteration, the resource
   bound and the recurrence bound.

   R and K bound the RATE -- both are lower bounds on II, and max (K, R) is
   the lower bound LMS searches upward from.  M is a LENGTH, the span of one
   iteration scheduled alone, and is not a bound on II at all: it is the
   numerator of nstages = ceil (span / II), which is why K >= M is the test
   that says pipelining can buy nothing.  The unfold compares all three.

   Returns false if the parametric solve did not converge, which leaves the
   recurrence bound unknown and so the lower bound unknown.  */

bool
lms_bounds (class loop *loop, basic_block *body,
		const auto_vec<rtx_insn *> &seq,
		const auto_vec<lms_arc> &arcs,
		const auto_vec<int> &height, int *pm, int *pr, int *pk,
		auto_vec<int> *crit)
{
  unsigned n = seq.length ();
  rtx_insn *insn;

  /* M, the MAKESPAN of one iteration with no overlap: the last
     instruction's start date plus its own processing time, not plus one.
     HEIGHT[i] is a start date, so a schedule is finished when every
     instruction has had its processing time, which is what lms_latency
     gives -- an issue slot is what an instruction takes, but a multi-cycle
     result is not ready when the slot closes.  Adding 1 instead would
     measure the span as if every instruction retired in the cycle it
     issued, which understates any body ending in a load, a multiply or a
     reduction's FP add.

     THE FORMULA LIVES IN lms_critical_path, and this asks it rather than
     restating it: the same quantity spelled twice is how the two come to
     disagree, and M is what the ladder's lower bound and the DROP_OK gate
     are both measured against.  */
  int m = lms_critical_path (seq, height);

  /* R, from the machine description.  */
  struct lvx_sched_resources resources;
  /* And the same counters with the doloop_end charged NOTHING, to measure
     what charging it costs.  lms_resources_add charges a doloop_end as
     ISSUE_TINY + ISSUE_BCU_BRRP -- a decrement and a branch -- but if
     reorg_loops maps the loop, that insn emits `# loopdo end' and occupies
     no slot at all, so the charge is an OVERCHARGE for exactly the loops
     that become hardware loops.  It is deliberately conservative, LMS
     being unable to know whether the mapping will succeed (LOOPDO's reach
     and ITER_REG_USED can still refuse it), but "deliberately
     conservative" and "free" are different claims and this is the one that
     says which.  */
  struct lvx_sched_resources nodl;
  memset (&resources, 0, sizeof (resources));
  memset (&nodl, 0, sizeof (nodl));
  for (unsigned i = 0; i < loop->num_nodes; i++)
    FOR_BB_INSNS (body[i], insn)
      {
	lms_resources_add (&resources, insn);
	if (!lvx_doloop_end_p (insn))
	  lms_resources_add (&nodl, insn);
      }
  int r = (int) lvx_sched_resources_full_bundles (&resources);
  r = r ? r : 1;
  {
    int rnodl = (int) lvx_sched_resources_full_bundles (&nodl);

    rnodl = rnodl ? rnodl : 1;
    if (dump_file && lms_probe && rnodl != r)
      lms_dump (";; lvx cms: fn=%s loop %d ResMII=%d, uncharged doloop_end"
		    " would give %d\n", current_function_name (), loop->num,
		    r, rnodl);
  }

  /* K, the recurrence bound.  The solver wants node 0 as its root and node
     i + 1 as SEQ[i], with a root arc to every node so each is reachable.  */
  lms_plc plc;
  for (unsigned i = 0; i <= n; i++)
    plc.add_node ();
  for (unsigned i = 0; i < n; i++)
    plc.add_arc (0, i + 1, 0, 0);
  for (unsigned i = 0; i < arcs.length (); i++)
    plc.add_arc (arcs[i].src + 1, arcs[i].dst + 1, arcs[i].theta,
		 arcs[i].omega);
  if (plc.solve (1) != LMS_PLC_SOLVED)
    return false;

  /* The circuit that last forced the period up is the one that sets K.  Map
     its PLC arc indices back onto ARCS: the first N arcs added were the root's
     one-per-node, so PLC arc N + J is ARCS[J], and a root arc -- which cannot
     be part of a circuit -- maps to -1.  */
  if (crit != NULL)
    {
      const vec<unsigned> &circ = plc.critical_circuit ();
      for (unsigned i = 0; i < circ.length (); i++)
	crit->safe_push (circ[i] >= n ? (int) (circ[i] - n) : -1);
    }

  *pm = m;
  *pr = r;
  *pk = (int) plc.period ();
  return true;
}

/* Schedule LOOP's body as a modulo schedule and report what it took.  Tries
   initiation intervals from the lower bound upward and reports the first that
   converges AND verifies.

   Convergence is NECESSARY BUT NOT SUFFICIENT, so verification is part of
   acceptance.  The scheduler works in absolute cycles while the product is a
   modulo schedule, and those agree only in steady state: two nodes can each
   fit their own absolute cycle and still collide in slot (date mod II) once
   the kernel repeats.  Rather than constrain the search to reserve a modulo
   table from the start -- which would make it iterative modulo scheduling and
   forfeit the convergent character -- a converged schedule that does not
   verify simply fails that II.

   The measurement is the lowest converging II against the true lower
   bound, which needs no cycle counts and no ISS, being a property of the
   scheduler.  */

/* COPY PROPAGATION ON THE DEPENDENCE GRAPH: THE CANDIDATES.

   An instruction that reads the result of a register copy can be made to read
   the copy's SOURCE instead.  On the graph that is three nodes and two arcs --
   `p -> c' carrying rS into the copy `c: rD = rS', and `c -> u' carrying rD
   into the reader -- and the rewrite replaces the second by

       p -> u    theta = theta (p->c)    omega = omega (p->c) + omega (c->u)

   the omegas ADDING, which is what makes it work across iterations with no
   separate mechanism: `u' in iteration i+1 consumes what `p' produced in i as
   one arc at omega 1.  A circuit through `p -> c -> u' loses the copy's theta.

   It is the one refinement in this file that can move BOTH bounds the right
   way: a copy that loses every reader and is not live out DIES, and its TINY
   slot leaves the body, so ResMII falls as well.

   THIS FUNCTION ONLY COUNTS.  Redirecting the arcs without the matching
   rewrite at emission is not an incomplete feature, it is a miscompile: the
   schedule would assume `u' reads rS while the code still reads rD.  So the
   transformation sits behind an option refused with -mlms-codegen until
   emission can honour it.

   The filters, each able to reject on its own:

     TIED    the operand of `u' that reads rD is matched to u's destination.
	     Post-RA copies often exist precisely so an instruction can hold
	     an input and its output in one register; rewriting the input
	     while the destination stays put gives `fma r1 = a, r41', an
	     unrecognisable insn.  Checked PER OPERAND through the arc's
	     USEIDX -- lvx_insn_has_tied_operand_p answers the coarser
	     question "has any tie" and would reject too much.
     MULTIP  the copy has more than one producing arc, so the reader would
	     have to wait on all of them and the composition is not one arc.
     WIDE    the copy is not a single register, where propagating a part of a
	     tuple is not the same transformation.

   NO GRAPH PREDICATE DECIDES LEGALITY.  Requiring rS to have no other
   definition in the body rejects every copy -- post-RA code reuses every
   hard register, so that is not a conservative subset but an empty one --
   and asks about the REGISTER where the question is about the VALUE.
   Requiring the copy's source reference and the definition reaching it to
   be one live range rejects nothing, because a REG_RAW arc exists exactly
   when a definition reaches a use and the live-range construction puts
   those in one range: the test is a tautology.  What decides legality is
   whether extending rS's range to the new reader leaves the schedule
   feasible -- its life still within p2unroll * II -- and that is a
   property of a schedule, not of the graph.  So the candidate count is an
   UPPER BOUND, and the judge has to be bound/transform/re-bound with the
   colouring and the invariant deciding.  */

/* RECOMPUTE THE DEPENDENCE HEIGHTS FROM THE ARCS.

   lms_build_graph fills HEIGHT as it walks the body, in one forward pass
   (`height[q] = height[p] + lat' for every intra-iteration arc), and
   lms_bounds then READS it to form M.  Redirecting an arc therefore leaves
   HEIGHT describing the graph as it was -- and since a redirection only ever
   shortens a path, the stale value over-states M rather than under-stating it,
   which is conservative and still wrong.

   Longest path by relaxation over the intra-iteration arcs.  n rounds
   suffice because that subgraph is acyclic.  */

void
lms_recompute_heights (const auto_vec<lms_arc> &arcs,
			   auto_vec<int> &height)
{
  unsigned n = height.length ();

  for (unsigned i = 0; i < n; i++)
    height[i] = 0;
  for (unsigned round = 0; round < n; round++)
    {
      bool moved = false;

      for (unsigned a = 0; a < arcs.length (); a++)
	{
	  /* THE SAME KINDS CONSTRUCTION COUNTS, and no others.  It updates
	     HEIGHT in exactly two places, for REG_RAW and for MEM_INTRA at
	     omega 0.  Including the control arcs here would be defensible as
	     an acyclic makespan and would also make this arm incomparable to
	     the baseline, M moving for a reason that is not the propagation.  */
	  if (arcs[a].omega != 0
	      || (arcs[a].kind != LVX_ARC_REG_RAW
		  && arcs[a].kind != LVX_ARC_MEM_INTRA)
	      || arcs[a].src >= n || arcs[a].dst >= n)
	    continue;
	  int want = height[arcs[a].src] + (int) arcs[a].theta;
	  if (height[arcs[a].dst] < want)
	    height[arcs[a].dst] = want, moved = true;
	}
      if (!moved)
	break;
    }
}

/* COPY PROPAGATION: FIND THE CANDIDATES.

   For each candidate `(p, c, u)' replace `c -> u' by `p -> u' at
   theta (p->c) and omega (p->c) + omega (c->u).  Returns how many arcs were
   redirected.

   MEASUREMENT ONLY, AND REFUSED WITH -mlms-codegen.  Doing this without the
   matching rewrite at emission is not an incomplete feature but a miscompile:
   the schedule would assume `u' reads rS while the code still reads rD.  The
   emission side substitutes registers already (the renaming does it per
   operand through the arc's USEIDX), so the rewrite belongs there -- and
   until it exists, this may only inform a bound, never a program.

   The copy is NOT deleted even when it loses every reader.  Its death is what
   would lower ResMII, and claiming that here would overstate the result: a
   dead copy still occupies its slot until emission omits it.  */

int
lms_find_copy_prop (const auto_vec<rtx_insn *> &seq,
			const auto_vec<lms_arc> &arcs,
			auto_vec<lms_prop> *prop)
{
  int ndone = 0;

  for (unsigned c = 0; c < seq.length (); c++)
    {
      rtx set = single_set (seq[c]);
      int np = 0, pidx = -1;

      if (set == NULL_RTX || !REG_P (SET_DEST (set)) || !REG_P (SET_SRC (set)))
	continue;
      if (REGNO (SET_DEST (set)) >= FIRST_PSEUDO_REGISTER
	  || REGNO (SET_SRC (set)) >= FIRST_PSEUDO_REGISTER
	  || REG_NREGS (SET_DEST (set)) != 1
	  || REG_NREGS (SET_SRC (set)) != 1)
	continue;
      for (unsigned a = 0; a < arcs.length (); a++)
	if (arcs[a].dst == c && arcs[a].kind == LVX_ARC_REG_RAW)
	  np++, pidx = (int) a;
      if (np != 1)
	continue;
      for (unsigned a = 0; a < arcs.length (); a++)
	{
	  if (arcs[a].src != c || arcs[a].kind != LVX_ARC_REG_RAW)
	    continue;
	  if (lms_operand_tied_p (seq[arcs[a].dst], arcs[a].useidx))
	    continue;
	  /* ONE OPERAND, ONE ANSWER.  Two arcs reaching one operand from
	     different copies is the graph describing something this rewrite
	     cannot express, and the lookup would answer with whichever was
	     recorded first.  Decline the second rather than lose it.  */
	  if (lms_prop_lookup (prop, arcs[a].dst, arcs[a].useidx))
	    continue;
	  /* One iteration back is all DELAYED can say.  */
	  if (arcs[a].omega + arcs[pidx].omega > 1)
	    continue;
	  {
	    lms_prop pe;

	    pe.insn = arcs[a].dst;
	    pe.slot = arcs[a].useidx;
	    pe.regno = REGNO (SET_SRC (set));
	    /* PINNED: the definition that fed THIS copy, not whichever write
	       of that register happens to precede the reader.  */
	    pe.producer = arcs[pidx].src;
	    pe.omega = arcs[a].omega + arcs[pidx].omega;
	    pe.delayed = pe.omega != 0;
	    prop->safe_push (pe);
	  }
	  lms_dump (";; lvx cms:   cprop insn %u slot %d: r%u<-r%u"
			" from insn %u omega %d\n",
			arcs[a].dst, arcs[a].useidx,
			REGNO (SET_DEST (set)), REGNO (SET_SRC (set)),
			arcs[pidx].src,
			(int) (arcs[a].omega + arcs[pidx].omega));
	  ndone++;
	}
    }
  return ndone;
}

void
lms_count_copy_prop (const auto_vec<rtx_insn *> &seq,
			 const auto_vec<lms_arc> &arcs,
			 int *ncand_out, int *ntied_out, int *nmultidef_out,
			 int *nmultip_out, int *nwide_out)
{
  int ncand = 0, ntied = 0, nmultidef = 0, nmultip = 0, nwide = 0;

  *ncand_out = *ntied_out = *nmultidef_out = *nmultip_out = *nwide_out = 0;

  for (unsigned c = 0; c < seq.length (); c++)
    {
      rtx set = single_set (seq[c]);
      unsigned sreg, dreg;
      int np = 0, pidx = -1, ndefs = 0;

      if (set == NULL_RTX || !REG_P (SET_DEST (set)) || !REG_P (SET_SRC (set)))
	continue;
      dreg = REGNO (SET_DEST (set));
      sreg = REGNO (SET_SRC (set));
      if (dreg >= FIRST_PSEUDO_REGISTER || sreg >= FIRST_PSEUDO_REGISTER)
	continue;
      if (REG_NREGS (SET_DEST (set)) != 1 || REG_NREGS (SET_SRC (set)) != 1)
	{
	  nwide++;
	  continue;
	}

      /* The producing arcs of the copy, and the definitions of rS anywhere
	 in the body.  */
      for (unsigned a = 0; a < arcs.length (); a++)
	if (arcs[a].dst == c && arcs[a].kind == LVX_ARC_REG_RAW)
	  np++, pidx = (int) a;
      if (np != 1)
	{
	  nmultip++;
	  continue;
	}
      (void) ndefs;

      for (unsigned a = 0; a < arcs.length (); a++)
	{
	  if (arcs[a].src != c || arcs[a].kind != LVX_ARC_REG_RAW)
	    continue;
	  if (lms_operand_tied_p (seq[arcs[a].dst], arcs[a].useidx))
	    ntied++;
	  else
	    ncand++;
	}
      (void) pidx;
    }
  *ncand_out = ncand;
  *ntied_out = ntied;
  *nmultidef_out = nmultidef;
  *nmultip_out = nmultip;
  *nwide_out = nwide;
}
