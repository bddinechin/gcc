/* Late Modulo Scheduling: the construction.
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

/* THE CONSTRUCTION: the plan and the reserved registers, the skeleton
   blocks, the intra-cycle order, the parallel copy, the counted-exit
   placement, the emitter and its phases, the spill and split repairs, and
   the bundle carrier that hands the emitted kernels to the back end.  */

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
#include "config/lvx/lvx-meld.h"
#include "config/lvx/lms-int.h"

/* The pipelined loop an emitting walk belongs to, for the dataflow check
   (see THE BUNDLE CARRIER at the end of this file).  */
static int lms_flow_region;

/* THE PIPELINE PLAN: what codegen would emit, settled before an edge moves.

   kvx-unfold.cc keeps a two-phase split -- build the whole CFG, then fill it
   -- which is what allows the epilogue shape to be settled before a single
   insn is committed.  This goes one phase earlier: the shape is settled
   before a single EDGE is committed, by computing the master schedule and the
   node assignment as data.  Nothing here touches the CFG, so it is checkable
   and measurable at no risk, and it produces the quantity Llosa's axis is
   about and that SC, BS and Kmin measure only indirectly: HOW MUCH CODE a
   pipelined loop costs.

   THE MASTER SCHEDULE, after PaCT 1997.  An instance of task I is a copy at
   (issuedate + l * II, iteration + l), and the order is the paper's total
   order on (issuedate, iteration, ordering).  Instances run over
   0 . nstages + kunroll - 1, which is what `unfold_codegen_make_nodes' uses.

   ITER_SLOT closes the kernel, and is the constraint that matters: it must be
   an instance of the ORIGINAL LOOPBACK BRANCH, not any conditional branch, or
   the kernel's back edge cannot fold into a doloop_end.  kvx-unfold.cc carries
   UNFOLD_TASK_FLAG_LOOP for exactly this and tests the narrow flag; here the
   loopback is the last JUMP_P in SEQ, which is in chain order from the header
   and so is the latch terminator.  The `iteration > 0' conjunct is a second
   and different constraint -- it forces a non-zero iteration so the insns can
   be recycled rather than copied.

   Reports, per loop: the master slot count, how many fall in the prologue, the
   kernel and the main epilogue, how many blocks would be REUSED against
   ALLOCATED (three cases), and how many per-exit epilogues the structure
   needs.  */


void
lms_build_plan (const auto_vec<rtx_insn *> &seq,
		    const auto_vec<int> &sigma, int ii, int kunroll,
		    int nstages, unsigned nblocks, struct lms_plan *pl,
		    auto_vec<lms_slot> *slots,
		    auto_vec<lms_node> *nodes_out)
{
  memset (pl, 0, sizeof (*pl));
  pl->why = "no loopback branch";
  int loopback = -1;
  for (unsigned i = 0; i < seq.length (); i++)
    if (JUMP_P (seq[i]))
      loopback = (int) i;		/* the LAST jump: the latch terminator */
  if (loopback < 0 || seq.is_empty () || ii <= 0)
    return;

  int lo = lms_sigma_min (sigma);
  int instances = nstages + kunroll;

  /* ITER_SLOT: the lowest instance of the LOOPBACK branch whose iteration is
     non-zero and which sits at or after the adjusted slot, the latter being
     the loopback at iteration kunroll - 1.  */
  /* THE ADJUSTED SLOT IS MEASURED FROM THE LAST-SCHEDULED INSTRUCTION, not
     from the loopback.  The kernel window ends at ITER_SLOT and is
     kunroll * II cycles long, so every instruction's phase must fall inside
     it -- and an instruction scheduled AFTER the loopback has a phase beyond
     iter_date, which clips its instances and leaves the kernel short of a
     steady state by exactly those instructions.  The branch being last is an
     assumption, not a property, since sigma places it wherever the resources
     allow.

     With the maximum phase the window is [iter_date - kunroll * II + 1,
     iter_date] and every phase from 0 to max is inside it, so each
     instruction contributes exactly kunroll instances.  For a loop whose
     branch IS last the two formulas agree.  */
  int maxphase = 0;
  for (unsigned i = 0; i < seq.length (); i++)
    if (sigma[i] - lo > maxphase)
      maxphase = sigma[i] - lo;
  int adjusted = maxphase + (kunroll - 1) * ii;
  int iter_date = -1, iter_iteration = -1;
  for (int l = 1; l < instances; l++)
    {
      int d = sigma[loopback] - lo + l * ii;
      if (d >= adjusted)
	{
	  iter_date = d;
	  iter_iteration = l;
	  break;
	}
    }
  pl->why = "no qualifying loopback instance";
  if (iter_date < 0)
    return;
  /* THE KERNEL IS THE KUNROLL * II CYCLES ENDING AT ITER_SLOT, not the dates
     at or after (nstages - 1) * II.

     "(nstages - 1) * II is the cycle by which every stage has started, which
     is where the steady state begins" is true and is not the same statement
     as "the kernel starts there".  The kernel must execute every instruction
     exactly KUNROLL times per trip -- that is what a steady state IS -- and
     the window has to be KUNROLL * II cycles long for that to hold.  The
     loopback instance that closes it sits at ITER_SLOT, so the window is the
     one ENDING there.  A window two cycles short can hold two of every
     instruction but ONE of some -- a loop that advances its pointer twice per
     accumulate -- and nothing in the plan's own counts can show it: 12 slots
     is 12 slots however they are distributed, which is why the check below
     counts per instruction.

     KERNEL_FIRST can go negative when the schedule is shorter than the
     unrolled period; clamped to zero, where the prologue is empty and the
     kernel starts at the first date.  */
  int kernel_first = iter_date - kunroll * ii + 1;
  if (kernel_first < 0)
    kernel_first = 0;


  /* Walk every instance of every task in (date, iteration, order) order,
     counting what falls where.  Everything after ITER_SLOT is filtered out,
     which is what leaves prolog + unrolled kernel + main epilog.  */
  int prev_exit = 0, nodes = 0, split = 0;
  bool kernel_seen = false;
  auto_vec<int> exit_date, exit_iter, exit_insn;
  if (slots)
    slots->truncate (0);
  if (nodes_out)
    nodes_out->truncate (0);
  /* TWO PASSES OVER THE FINAL DATE, so the closing branch is emitted LAST
     without the instances beside it being thrown away.

     At the final date the walk visits instances in ascending iteration, so
     the chosen loopback instance -- the lowest iteration reaching that date
     -- comes first.  A filter dropping everything after ITER_SLOT would drop
     every instance of a LATER iteration at the same cycle; those instances
     are the pipelined work of later iterations and belong to the kernel, and
     losing them leaves it short of a steady state, which is a wrong answer
     on every trip (see STEADYBAD below).

     They sit in the SAME CYCLE as the branch, so there is nothing to order
     between them -- the bundler decides that -- and the only requirement is
     that the branch be the block's terminator.  Hence the two passes: pass 0
     emits every instance at this date except the chosen loopback, pass 1
     emits the chosen loopback.  For every other date pass 1 emits nothing.  */
  for (int d = 0; d <= iter_date; d++)
    for (int pass = 0; pass < 2; pass++)
    for (int l = 0; l < instances; l++)
      for (unsigned i = 0; i < seq.length (); i++)
	{
	  bool chosen = (d == iter_date && l == iter_iteration
			 && (int) i == loopback);

	  if (sigma[i] - lo + l * ii != d)
	    continue;
	  if (pass == 0 ? chosen : !chosen)
	    continue;
	  pl->slots++;
	  if (d < kernel_first)
	    pl->prologue++;
	  else
	    pl->kernel++;

	  /* A new node after every exit, and at the kernel head -- the first
	     because an exit must end a block, the second because the kernel
	     head must be a branch target.  */
	  /* THE KERNEL BEGINS AT THE FIRST SLOT AT OR AFTER KERNEL_FIRST, not
	     at a slot whose date EQUALS it.

	     KERNEL_FIRST is iter_date - kunroll * II + 1, an arithmetic cycle
	     number that no instance need occupy: phases 0, 1, 5, 9 and 12 at
	     II = 5 put the instances on 9, 10, 11, 12, .. with KERNEL_FIRST 8.
	     With an equality test the kernel node would never be created at the
	     boundary and every slot from 9 onwards appended to the last PROLOGUE
	     node -- PL->KERNEL, counted by date, would be right while a quarter
	     of the kernel's work sat in a node of prologue kind.  STEADYBAD
	     counts per instruction in nodes of kernel kind rather than trusting
	     the by-date total, which is what catches it.  */
	  bool enter_kernel = (d >= kernel_first && !kernel_seen);
	  if (prev_exit || enter_kernel || nodes == 0)
	    {
	      if (d >= kernel_first)
		kernel_seen = true;
	      if (nodes && !prev_exit)
		split++;		/* case 1: the kernel begins mid-block */
	      if (nodes - split >= (int) nblocks)
		pl->blocks_allocated++;	/* case 2: source blocks used up */
	      else
		pl->blocks_reused++;	/* case 3: reuse the source node */
	      nodes++;
	      if (nodes_out)
		{
		  lms_node n;
		  n.kind = (d < kernel_first ? LMS_NODE_PROLOGUE
			    : LMS_NODE_KERNEL);
		  n.stage = d / ii;
		  n.exit_date = n.exit_iter = n.exit_insn = -1;
		  n.main_epilogue = false;
		  nodes_out->safe_push (n);
		}
	    }
	  if (slots)
	    {
	      lms_slot sl;
	      sl.insn = (int) i;
	      sl.iter = l;
	      sl.date = d;
	      sl.node = nodes - 1;
	      slots->safe_push (sl);
	    }
	  prev_exit = JUMP_P (seq[i]) ? 1 : 0;
	  /* EVERY JUMP INSTANCE IN THE WALK EXCEPT ITER_SLOT ITSELF IS AN
	     EARLY EXIT, the loopback's own instances included: the chosen
	     instance closes the k-unrolled kernel and the other K-1 instances
	     become inverted early exits from it.  Nor is the loopback always in
	     the last stage -- a loop may schedule it at stage 1 of 3, so its
	     iteration-0 instance lands in the PROLOGUE and is an exit from there.
	     This figure sizes make_insns, so counting only the non-loopback exits
	     (`i != loopback') would badly understate the epilogue machinery
	     needed.  */
	  if (JUMP_P (seq[i])
	      && !(d == iter_date && l == iter_iteration
		   && (int) i == loopback))
	    {
	      pl->exit_epilogues++;
	      exit_date.safe_push (d);
	      exit_iter.safe_push (l);
	      exit_insn.safe_push ((int) i);
	    }
	}

  /* THE EPILOGUES, ENUMERATED RATHER THAN ASSUMED SYMMETRIC.

     The ramp down mirrors the ramp up in STAGE COUNT, not in slot count: the
     walk up to ITER_SLOT is truncated by the ITER_SLOT filter and the drain is
     not, so the two tails hold different numbers of instances.  The symmetric
     value `pl->epilogue = pl->prologue' is kept as EPILOGUE_SYM so the two can
     be compared rather than one silently standing for the other.

     An epilogue drains the iterations in flight when its exit is taken.  Exit
     at the loopback's instance for iteration L_E means no iteration after L_E
     will start, and the iterations already past their own test are L <= L_E --
     so the drain is every slot of those iterations that the walk has not
     already emitted.  Iterations above L_E may have begun speculatively; they
     are discarded, which is sound only because the control dependences from
     the loopback to anything with a side effect are real arcs in the graph
     (that is what -fno-hwloop buys) and the schedule therefore never
     put such an instruction before the test that guards it.

     The main epilogue is the same formula at the ITER_SLOT instance, which is
     why there is one loop here and not two.  */
  int maxd = 0;
  for (unsigned i = 0; i < seq.length (); i++)
    if (sigma[i] - lo > maxd)
      maxd = sigma[i] - lo;

  pl->epilogue_sym = pl->prologue;
  for (unsigned e = 0; e <= exit_date.length (); e++)
    {
      /* THE MAIN EPILOGUE IS FIRST, so its block is the one immediately after
         the last kernel node and the kernel can FALL THROUGH into it.  Taking it
         last would put the early-exit epilogues between the kernel and the drain,
         so the kernel's fall-through would land in an epilogue reachable only
         from an exit that has not been taken.  The early exits keep the walk's
         order after it.  */
      bool is_main = (e == 0);
      int de = is_main ? iter_date : exit_date[e - 1];
      int le = is_main ? iter_iteration : exit_iter[e - 1];
      int ie = is_main ? loopback : exit_insn[e - 1];
      int node = -1;

      /* THE NODE IS CREATED WHETHER OR NOT IT HOLDS A SLOT.  An epilogue can
         be legitimately EMPTY -- in a two-stage pipeline whose loopback sits
         in the last stage, the iteration whose test fails has already
         finished, and the later ones are the speculatively started ones that
         get discarded -- but it is still the block the exit branches to, so
         it has to exist.  Created lazily it would have no block at all, and
         the node count would describe only the prologue and the kernel.  */
      if (nodes_out)
	{
	  lms_node n;
	  n.kind = LMS_NODE_EPILOGUE;
	  n.stage = (int) e;
	  n.exit_date = de;
	  n.exit_iter = le;
	  n.exit_insn = ie;
	  n.main_epilogue = is_main;
	  nodes_out->safe_push (n);
	  node = nodes_out->length () - 1;
	}
      else
	node = nodes++;

      for (int d = de; d <= maxd + le * ii; d++)
	for (int l = 0; l <= le; l++)
	  for (unsigned i = 0; i < seq.length (); i++)
	    {
	      if (sigma[i] - lo + l * ii != d)
		continue;
	      /* ALREADY RUN IS A POSITION IN THE WALK, NOT A BODY INDEX.

	         At the exit's own date every slot the walk reached BEFORE the
	         exit has executed -- the walk order there is (iteration,
	         insn), and the intra-cycle order moves jumps last within
	         their group, so no non-jump at that date in that node follows
	         the branch.  Comparing `i <= ie' alone would keep an instance of
	         an EARLIER iteration whose insn index happens to be higher,
	         and the drain would then re-run it.

	         Re-running is harmless only if the instance is idempotent,
	         and it need not be: its INPUTS may have been destroyed by the
	         branch's own bundle.  On
	         `if (A[i] == stop) break; s += A[i] * 3 + B[i];' the kernel
	         emits

	             addd $r2 = $r9, $r8      <- the term, iteration 0
	             muld $r9 = $r10, 3       <- iteration 1, clobbers r9
	             ccb.deq $r10, $r1?.L11

	         all in one bundle, which is correct because a VLIW reads
	         every operand before any write lands.  A drain re-running the
	         first of those finds r9 already holding iteration 1's product,
	         so the term comes out A[1]*3 + B[0] instead of A[0]*3 + B[0]
	         and the sum is high by one term on every data-exit path that
	         has accumulated at least one iteration.

	         So the test is lexicographic on (iteration, insn) against the
	         exit's, which is the walk's own order.  */
	      if (d < de
		  || (d == de
		      && (l < le || (l == le && (int) i <= ie))))
		continue;
	      /* THE EXITING ITERATION STOPS AT ITS EXIT.

	         The iteration bound above (l <= le) already keeps the drain
	         from running iterations the exit discarded.  What it does not
	         do is stop iteration LE itself: an instance of LE scheduled
	         after the exit's date would be included, and in program order
	         it comes AFTER the exit, so the original loop never ran it.

	         That is invisible for a BOTTOM test, where the exit is the
	         last instruction of the body and `i > ie' is impossible --
	         so a single-exit loop cannot show it.  For a TOP test it is
	         the whole difference: without this the drain runs `acc += A[i]'
	         and `i++' for the very iteration whose test has just broken
	         out, so both the sum and the returned index come out wrong.
	         Instances of LE BEFORE the exit stay: the original loop did run
	         them, and the schedule may have placed them after the exit's
	         date.  */
	      if (l == le && (int) i > ie)
		continue;
	      /* NO JUMP IN AN EPILOGUE, whichever jump it is.

	         A drain is entered because some exit fired at iteration L.
	         Every iteration below L completed in the original program, so
	         none of ITS jumps would have exited; every iteration above L
	         must not run at all, so none of its jumps may exit.  Either
	         way a jump instance reaching the drain would not branch, and
	         dropping it is what emits the drain as the straight line it
	         is.  The epilogue's own redirect carries it to the right
	         destination.

	         Testing `i == loopback' instead is the same statement for a
	         single-jump body but leaves a second jump to be emitted as an
	         exit the drain has no epilogue for.  */
	      if (JUMP_P (seq[i]))
		continue;
	      if (is_main)
		pl->epilogue++;
	      else
		pl->exit_slots++;
	      if (slots)
		{
		  lms_slot sl;
		  sl.insn = (int) i;
		  sl.iter = l;
		  sl.date = d;
		  sl.node = node;
		  slots->safe_push (sl);
		}
	    }
    }

  /* STEADYBAD: instructions not appearing exactly KUNROLL times in the
     kernel.  IT IS A CORRECTNESS CRITERION.  The argument that it is not --
     a kernel closed at ITER_SLOT is asymmetric whenever the loopback is not
     the last slot of the window, the instances after the branch belong to the
     epilogue by construction, and the deficit is absorbed across trips by the
     prologue and the epilogue -- is wrong in an instructive way.

     THE PROLOGUE AND THE EPILOGUE COVER THE BOUNDARY, NOT THE MIDDLE.  A
     kernel block short of one instance of one instruction is short of it on
     EVERY trip: the steady state executes kunroll iterations' work minus that
     instance, and nothing ever supplies it.  The entry and the drain fix up
     the first and last trips, which is why a short trip count still agrees
     and why a loop can look like a counterexample.  A signed-modulo fixup
     `sraw $rX = $rIV, 31' present in three of four kernel copies computes
     every fourth remainder without the negative-value correction, while a
     body needing no fixup passes.

     So PLKER must be KUNROLL * |body| exactly, and this counts the shortfall.
     The construction that produces it -- walking the master schedule and
     cutting at ITER_SLOT, rather than folding each instruction's KUNROLL
     instances into the block by sigma mod (KUNROLL * II) -- is the thing to
     fix; until then the emission refuses a loop with STEADYBAD != 0.  */
  {
    auto_vec<int> per;
    per.safe_grow_cleared (seq.length ());
    if (slots)
      for (unsigned q = 0; q < slots->length (); q++)
	{
	  int nd = (*slots)[q].node;
	  if (nodes_out && nd >= 0 && nd < (int) nodes_out->length ()
	      && (*nodes_out)[nd].kind == LMS_NODE_KERNEL
	      && (*slots)[q].insn >= 0
	      && (*slots)[q].insn < (int) seq.length ())
	    per[(*slots)[q].insn]++;
	}
    for (unsigned i = 0; i < seq.length (); i++)
      if (slots && per[i] != kunroll)
	pl->steady_bad++;
    if (slots && pl->steady_bad && lms_probe && dump_file)
      {
	lms_dump (";; lvx cms:   steadybad kunroll=%d per-insn:", kunroll);
	for (unsigned i = 0; i < seq.length (); i++)
	  lms_dump (" %u:%d%s", i, per[i],
			per[i] != kunroll ? "*" : "");
	lms_dump ("\n");
      }
  }

  pl->ok = true;
  pl->why = NULL;
}

/* THE REGISTERS THE PIPELINE MUST NOT TOUCH.

   Everything the body reads or writes, minus the values the renaming will
   rewrite every reference to.  That subtraction is computable BEFORE the
   colouring, which is what breaks the apparent circularity -- AVAIL is an
   input to the colouring, the colouring decides which values get expansion
   names, and the names decide what is freed.  But a value gets a name exactly
   when its adjusted life is positive, and that is a function of the schedule
   alone.  A USE_FIRST value is not freed: its name 0 IS the original register
   and has to stay.

   Without this the colouring is handed AVAIL = all ones and hands back
   registers the loop is already using: the schedule is right, the colouring
   is internally consistent, and the code is wrong -- the shape of defect an
   OPTIMISTIC colouring produces.  */

void
lms_reserved_regs (const auto_vec<rtx_insn *> &seq,
		       const auto_vec<int> &def_, const auto_vec<int> &last_,
		       const auto_vec<int> &nregs_, const auto_vec<int> &ec_,
		       const auto_vec<int> &vregno,
		       const auto_vec<int> &vusefirst,
		       bitmap livein, HARD_REG_SET *reserved)
{
  /* A register is FREEABLE only when EVERY definition of it in the body
     belongs to a value the renaming rewrites.  Clearing it per value is not
     enough: RA reuses a register for two values in one loop, so one register
     can hold both a renamed value and a zero-life one, and freeing it for the
     first destroys the second.  Counting definitions per register is what
     separates them.

     Reads need no separate treatment while AMBIG is zero, which is gated:
     with each read of a register belonging to exactly one producing value,
     a read of a freeable register is a consumer of the value that defines it
     and is rewritten with it.  A register with no in-body definition is a
     live-in and is never freeable, which the ndefs > 0 test gives.  */
  int ndefs[FIRST_PSEUDO_REGISTER], nren[FIRST_PSEUDO_REGISTER];

  CLEAR_HARD_REG_SET (*reserved);
  memset (ndefs, 0, sizeof (ndefs));
  memset (nren, 0, sizeof (nren));

  /* THE BODY'S OWN REFERENCES ARE NOT THE WHOLE HELD SET.  A register can be
     live ACROSS the loop and never mentioned inside it -- the stack pointer
     is the obvious one, and the return address, and any callee-saved register
     the function is using elsewhere.  None appears in SEQ, so from the body
     alone all of them look free, and the colouring would hand one out -- the
     STACK POINTER as an expansion register, or a clobbered return address --
     which presents as a control-flow defect and is not one.

     FIXED_REG_SET covers the architectural ones; the loop's LIVE-IN covers
     everything the function is using around it.  Values the renaming rewrites
     are subtracted below, so a live-in that IS a renamed value -- the
     induction variable, the accumulator -- is still freed.  */
  /* The reservations nothing in the loop can release, kept aside so the
     body-derived subtraction below cannot clear them.  */
  HARD_REG_SET hard;

  *reserved = fixed_reg_set;

  /* A CALLEE-SAVED REGISTER THE FUNCTION HAS NOT ALREADY SAVED IS NOT
     AVAILABLE.  The prologue's save set was decided by
     pass_thread_prologue_and_epilogue, which runs BEFORE machine reorg, so
     nothing will go back and save a register this pass decides to use; a
     callee-saved register taken in a function with no stack frame destroys
     the caller's values.

     So a register is usable only if the function already has it live --
     df_regs_ever_live_p, which is what drove the prologue -- or if the ABI
     lets a call clobber it, which makes it free inside a loop that contains
     no call (and eligibility rejects a loop that holds one).  */
  for (int r = 0; r < FIRST_PSEUDO_REGISTER; r++)
    if (!df_regs_ever_live_p (r) && !crtl->abi->clobbers_full_reg_p (r))
      SET_HARD_REG_BIT (*reserved, r);

  if (livein)
    {
      bitmap_iterator bi;
      unsigned r;
      EXECUTE_IF_SET_IN_BITMAP (livein, 0, r, bi)
	if (r < FIRST_PSEUDO_REGISTER)
	  SET_HARD_REG_BIT (*reserved, r);
    }
  /* The unfold's bound register is written in the preheader and read only
     by guards the emission has not produced yet, so no liveness problem can
     hold it; it is held here, and in HARD so that the freeing below cannot
     release it.  */
  if (lms_unfold_limitreg >= 0)
    SET_HARD_REG_BIT (*reserved, lms_unfold_limitreg);
  hard = *reserved;

  for (unsigned i = 0; i < seq.length (); i++)
    {
      df_ref r;
      FOR_EACH_INSN_DEF (r, seq[i])
	if (DF_REF_REGNO (r) < FIRST_PSEUDO_REGISTER)
	  {
	    SET_HARD_REG_BIT (*reserved, DF_REF_REGNO (r));
	    ndefs[DF_REF_REGNO (r)]++;
	  }
      FOR_EACH_INSN_USE (r, seq[i])
	if (DF_REF_REGNO (r) < FIRST_PSEUDO_REGISTER)
	  SET_HARD_REG_BIT (*reserved, DF_REF_REGNO (r));
    }

  for (unsigned v = 0; v < def_.length (); v++)
    {
      /* Same convention as lms_colour: [def + !earlyclobber, last].  A
	 check that models the schedule differently from the allocator tests a
	 different program.  */
      int life = last_[v] - def_[v] + (ec_[v] ? 1 : 0);
      int reg = v < vregno.length () ? vregno[v] : -1;
      bool uf = v < vusefirst.length () && vusefirst[v];
      if (life <= 0 || reg < 0 || uf)
	continue;
      for (int w = 0; w < MAX (nregs_[v], 1); w++)
	if (reg + w < FIRST_PSEUDO_REGISTER)
	  nren[reg + w]++;
    }

  /* THE SUBTRACTION MUST NOT FREE A HARD RESERVATION.  Run last, the
     subtraction clears any register whose definitions all belong to renamed
     values, and a register can satisfy both tests at once: it holds a renamed
     value AND is the array base of a store, the base being a loop-invariant
     defined in the preheader and therefore not in the value table at all.
     Freed and handed to the value, the substitution would rewrite EVERY
     occurrence in the pattern including the base, and the emitted store would
     use one register as base and as data.

     So the hard set is kept aside and ORed back after the freeing.  The
     body-derived bits remain freeable, which is the whole point of the
     subtraction; what is not freeable is what something outside the loop
     relies on.  */
  for (int r = 0; r < FIRST_PSEUDO_REGISTER; r++)
    if (ndefs[r] > 0 && ndefs[r] == nren[r])
      CLEAR_HARD_REG_BIT (*reserved, r);

  *reserved |= hard;
}

/* THE BLOCK A JUMP LEAVES THE LOOP FOR, or null if it has none.  A multi-exit
   body needs this per jump: a body may exit to one block from the header and
   to another from the latch, so one SITE->EXIT_DEST cannot describe both.  */

static basic_block
lms_jump_exit_dest (const struct lms_site *site, rtx_insn *jmp)
{
  basic_block bb = BLOCK_FOR_INSN (jmp);
  edge e;
  edge_iterator ei;

  if (!bb || !site->loop)
    return NULL;
  FOR_EACH_EDGE (e, ei, bb->succs)
    if (!flow_bb_inside_loop_p (site->loop, e->dest))
      return e->dest;
  return NULL;
}

/* SAVE THE BORROWED REGISTERS BEFORE THE LOOP AND RESTORE THEM AFTER IT.
   Returns how many registers were saved, or -1 when the area is too small --
   which the escalation already prevents, so -1 is a bug rather than a
   configuration.

   WHERE.  One store at the end of the PREHEADER, which every path into the
   pipeline passes through exactly once, and one load at the end of EVERY
   epilogue, which is where every path out of it converges.  The pipeliner
   builds those epilogues itself -- one per early exit plus the main one -- and
   already fills them with the parallel copies that move each live-out range
   back to the register the code after the loop reads, so a restore is the
   same kind of insertion into the same block.  That is what makes this
   cheap: no dominance question to settle, because the transformation has
   already interposed a block on every exit path.

   WHY THE RESTORE GOES LAST.  An epilogue is drain code, and the drain may
   use a borrowed register as scratch -- that is the whole point of borrowing
   it.  So the reload must follow every instruction in the block that still
   wants the borrowed value gone; appending it is what guarantees that.  The
   live-out copies are already in the block when this runs, so appending puts
   the reload after them too, which is right: a live-out copy reads a kernel
   name, never the borrowed register's incoming value.  */

/* APPEND TO A BLOCK, BEFORE ITS CONTROL TRANSFER IF IT HAS ONE.
   emit_insn_after_noloc on BB_END is wrong whenever the block ends in a jump,
   and both of this feature's insertion points do: a preheader falls through
   via a jump the layout gave it, and every pipeline epilogue is REDIRECTED to
   the loop's exit, so it ends in one by construction.  Appending there would
   put an instruction after the control transfer, which `verify_flow_info'
   rejects as "flow control insn inside a basic block".  JUMP_P rather than
   control_flow_insn_p because that is the predicate this file already tests
   BB_END with, and cfgbuild.h is not included here.  */

/* AND BEFORE A `loopdo', WHICH IS NOT A CONTROL TRANSFER AND IS WORSE.

   LOOPDO arms the fetch engine: it loads the loop's start, end and count, and
   the body is every bundle from the next one to the end address.  So an insn
   appended after it is INSIDE the loop and runs every iteration, which no
   caller of this function ever wants -- both of them are placing a value the
   loop reads, once.  Nothing warns, the CFG is well formed, and the loop
   simply computes the wrong thing.

   Found 2026-12-29 by the kernel copy for a kept WAR: `tiedacc' in
   validation/tests/micro/indexiv.c had its preheader copy `r6 = r4' land
   after the LOOPDO, so the accumulator was reset from the untouched
   architected register on every iteration and the test returned a wrong
   value (`MISMATCH x86=898359877 lvx=615586068').  The bug is this helper's,
   not that caller's -- the existing CTRL_LIVEOUT trigger had simply never
   co-occurred with a mapped hardware loop in the corpus.

   Scanning back over a trailing jump as well, because a preheader can carry
   both and inserting before the jump alone would still be after the
   LOOPDO.  */

rtx_insn *
lms_emit_at_block_end (rtx pat, basic_block bb)
{
  rtx_insn *last = BB_END (bb);
  rtx_insn *insn, *stop;

  stop = BB_HEAD (bb) != NULL ? PREV_INSN (BB_HEAD (bb)) : NULL;
  for (insn = last; insn != NULL && insn != stop; insn = PREV_INSN (insn))
    {
      if (!NONDEBUG_INSN_P (insn))
	continue;
      if (NONJUMP_INSN_P (insn)
	  && recog_memoized (insn) == CODE_FOR_lvx_loopdo)
	return emit_insn_before_noloc (pat, insn, bb);
      if (!JUMP_P (insn))
	break;			/* a real instruction, and no LOOPDO past it */
    }

  /* Returns the insn it made, which the unfold's materialiser needs so it can
     record which copy the instruction came from (lms_unfold_tag_copy).  */
  if (last != NULL && JUMP_P (last))
    return emit_insn_before_noloc (pat, last, bb);
  return emit_insn_after_noloc (pat, last, bb);
}

int
lms_emit_borrow_saves (const struct lms_site *site,
			   const auto_vec<lms_node> &nodes,
			   const auto_vec<basic_block> &blocks,
			   HARD_REG_SET borrowed)
{
  int k = 0, n = 0;

  if (hard_reg_set_empty_p (borrowed))
    return 0;
  if (site->preheader == NULL)
    return -1;
  for (int r = 0; r < 64 && r < FIRST_PSEUDO_REGISTER; r++)
    {
      rtx reg, mem;

      if (!TEST_HARD_REG_BIT (borrowed, r))
	continue;
      if (k >= lms_borrow_slots)
	return -1;
      reg = gen_rtx_REG (DImode, r);
      mem = lms_borrow_slot_mem (k);
      /* The save: at the end of the preheader, so it precedes the prologue
	 stages that may already be using the register.  */
      lms_emit_at_block_end (gen_rtx_SET (mem, reg), site->preheader);
      /* The restore: appended to every epilogue.  */
      for (unsigned q = 0; q < nodes.length () && q < blocks.length (); q++)
	if (nodes[q].kind == LMS_NODE_EPILOGUE && blocks[q] != NULL)
	  lms_emit_at_block_end (gen_rtx_SET (gen_rtx_REG (DImode, r),
						  lms_borrow_slot_mem (k)),
				     blocks[q]);
      k++, n++;
    }
  return n;
}

/* Does this jump CONTINUE the loop when taken?  The early-exit emission has to
   invert such a jump so that leaving becomes the taken direction, and must NOT
   invert one that already exits when taken -- which is the difference between
   a bottom test and a top test, and the reason a second jump cannot simply be
   treated like the loopback.  */

static bool
lms_jump_taken_stays_p (const struct lms_site *site, rtx_insn *jmp)
{
  basic_block bb = BLOCK_FOR_INSN (jmp);
  edge ft, taken = NULL;
  edge e;
  edge_iterator ei;

  if (!bb || !site->loop)
    return true;
  ft = find_fallthru_edge (bb->succs);
  FOR_EACH_EDGE (e, ei, bb->succs)
    if (e != ft)
      taken = e;
  if (!taken)
    return true;
  return flow_bb_inside_loop_p (site->loop, taken->dest);
}

/* THE SKELETON BLOCKS.

   This is what `lms_node' is, and the name is unfortunate because two
   different things in LMS are called nodes:

     SKELETON BLOCK   one lms_node, one BASIC BLOCK of the emitted
		      pipeline.  BLOCKS[k] is the block, NODES[k].kind says
		      which part of the pipeline it is, and SLOTS[q].node says
		      which block a slot is emitted into.
     ANODE            a node of the circular-arc INTERFERENCE graph, one per
		      (value, name) pair -- lms_anode_of, counted by NN.
		      Nothing to do with blocks.

   A software pipeline is a chain of skeleton blocks, in this order, and this
   is the whole construct:

     PREHEADER        not a skeleton block: the original loop's, where the
		      trip count is divided when the kernel is k-unrolled.

     PROLOGUE[0..]   the stages being filled.  Each block is a PARTIAL copy
		      of the body, and the chain lengthens as the pipe fills.

     KERNEL[0..]     the steady state, entered with every stage occupied.
		      The last block closes with the loop-back branch.
		      KUNROLL copies of the body live here when the kernel is
		      unrolled, and the modulo-expanded names rotate across
		      them.

   HOW MANY BLOCKS EACH PART HAS IS NOT A FUNCTION OF NSTAGES.  One rule in
   lms_build_plan decides every boundary --

     if (prev_exit || enter_kernel || nodes == 0) .. new block ..

   -- so a block starts at the beginning, after EVERY EXIT INSTANCE, and where
   the kernel begins, and nothing counts stages.  A body with several exit
   instances at one date has a prologue block cut after each of them, and its
   kernel is cut the same way.

   `S - 1' HOLDS FOR A SINGLE-BASIC-BLOCK BODY, S being the number of stages:
   a doloop or a while whose body is one block has only the loop-back as an
   exit instance, one per stage being filled, so the cuts land one per stage
   and the prologue has S - 1 blocks.  That is the textbook picture, and it
   follows FROM the exit-cutting rule under that shape rather than being a
   second rule.  Once the body is more than one block, S says nothing about
   the count.

     EPILOGUE[0..]   the DRAINS, one per exit -- EXEP of them, plus the main
		      one for the loop-back falling out.  A drain is NOT just
		      cleanup: it REPLAYS the work still in flight when its
		      exit was taken, so it holds the later stages of the
		      iterations that had already started (EPISYM counts those
		      replicated slots).  It then ends with the live-out
		      reconciliation copies, which is why a
		      live-out value must survive to the END OF ITS DRAIN and
		      not merely to its exit: the replayed work can overwrite
		      the register the copy is about to read.

   PATHS is the number of ways through this chain -- one per epilogue plus the
   bare kernel path -- and lms_verify_slots checks each separately,
   because an instance's operands must be defined on EVERY path that reaches
   it, not merely somewhere in the schedule.

   A fact the emission's edge work depends on:
   `redirect_edge_and_branch' retargets the JUMP and
   REFUSES a fall-through edge outright, while `redirect_edge_succ' moves the
   edge and leaves the jump alone -- right for a fall-through, silently wrong
   for a branch.  And which edge is which is not what intuition says: in a
   bottom-tested loop the latch branches BACK to the header and FALLS THROUGH
   to the exit, so the back edge is the branch and the loop's exit is the
   fall-through.  */

/* EVERY BLOCK'S SUCCESSORS, so a verify_flow_info failure can be READ rather
   than guessed at.  */
void
lms_dump_cfg (const char *when)
{
  basic_block bb;

  if (!dump_file)
    return;
  fprintf (dump_file, ";; lvx cms: CFGALL %s:\n", when);
  FOR_EACH_BB_FN (bb, cfun)
    {
      edge e;
      edge_iterator ei;

      fprintf (dump_file, ";;   bb%d%s ->", bb->index,
	       (BB_END (bb) && JUMP_P (BB_END (bb)))
	       ? (any_condjump_p (BB_END (bb)) ? " C" : " J") : "");
      /* Counted the way verify_flow_info counts: n_branch excludes
	 fall-through, EH and abnormal edges.  */
      int nbr = 0;

      FOR_EACH_EDGE (e, ei, bb->succs)
	{
	  const char *k = ((e->flags & EDGE_EH) ? "e"
			   : (e->flags & EDGE_ABNORMAL_CALL) ? "c"
			   : (e->flags & EDGE_SIBCALL) ? "s"
			   : (e->flags & EDGE_FALLTHRU) ? "f"
			   : (e->flags & EDGE_ABNORMAL) ? "a" : "b");

	  if (*k == 'b')
	    nbr++;
	  fprintf (dump_file, " bb%d%s", e->dest->index, k);
	}
      fprintf (dump_file, "  nbranch=%d%s\n", nbr,
	       (nbr > 1 && BB_END (bb) && JUMP_P (BB_END (bb))
		&& (any_condjump_p (BB_END (bb))
		    || any_uncondjump_p (BB_END (bb)))) ? "  ILLEGAL" : "");
    }
}

bool
lms_make_nodes (const struct lms_site *site,
		    const auto_vec<lms_node> *nodes,
		    auto_vec<basic_block> *blocks, const char **why)
{
  int nstages = site->nstages;
  *why = "plan unusable";
  if (!site->plan.ok || nstages < 2)
    return false;

  /* Both edges are re-derived from the recorded blocks rather than stored:
     an edge pointer is CFG state and survives, but re-finding it is cheap and
     cannot go stale against a redirect somewhere else.  */
  /* NULL when the header has no single out-of-loop predecessor; find_edge
     would dereference it.  */
  edge pre = (site->preheader != NULL
	      ? find_edge (site->preheader, site->header) : NULL);
  *why = "no single preheader outside the loop";
  if (!pre)
    return false;

  /* THE DRAIN GOES ON THE LATCH'S EXIT EDGE, not on "the loop's single exit".
     Requiring exactly one edge leaving the loop would reject every multi-block
     body: a chain body has one exit per block, which IS the superblock shape
     LMS exists for.  What the drain actually needs is the edge the kernel
     falls out of, which is the latch's.  */
  edge exit_e = find_edge (site->exit_src, site->exit_dest);
  *why = "latch exit edge is gone";
  if (!exit_e)
    return false;


  /* PROLOGUE and DRAIN, both by `split_edge'.

     WHY NOT `create_basic_block (NULL, NULL, after)': it does not put the
     new block's insn where AFTER is.  `create_basic_block_structure' does

         head = end = bb_note
           = emit_note_after (NOTE_INSN_BASIC_BLOCK, get_last_insn );

     so with a null head the note is appended after the last insn of the WHOLE
     FUNCTION, and AFTER only positions the block in the block list.  The block
     order and the insn chain then disagree, and a later pass deleting such a
     block ICEs: remove_insn's gcc_assert (seq) fires because the note has no
     NEXT_INSN and is not the recorded last of any sequence.  GCC's own code
     never passes a null head for this -- see force_nonfallthru_and_redirect,
     which hands it BB_HEAD (e->dest).

     `split_edge' is the maintained way to put an empty block on an existing
     edge, and it does every part correctly: the note in the right place, the
     layout, the loop registration, and the redirect -- which also settles the
     fall-through-versus-branch question, since split_edge picks the right
     mechanism itself.

     The usual reason for NOT using it when building a pipeline -- "cannot use
     split_edge since block from_edge->src is still empty" -- does not apply
     here: it is about filling blocks that do not exist yet, where this is
     inserting a block between two blocks that both have insns.  Hand-rolling
     is needed for the emission, not for make_nodes.  */
  /* ONE BLOCK PER PLAN NODE, in the plan's own order, all on the preheader
     edge.

     The plan's blocks are the prologue stages SPLIT AT EVERY EXIT, the
     k-unrolled kernel split the same way, and one epilogue per exit plus the
     main one (plexep = kunroll - 1, so there is always more than one) -- not
     `nstages - 1' stage blocks plus one drain on the latch's exit, which is
     the skeleton of a pipeline with no early exits.  Creating them all here,
     in node order, means the emission places by index rather than re-deriving
     a structure that has to agree with the plan's counts.

     THE WHOLE CHAIN GOES ON THE PREHEADER EDGE, including the epilogues.
     That looks wrong and is not: the epilogues are laid out after the main
     one, which jumps over them, and each is reached only from its own exit.
     A block in the fall-through chain that nothing falls into is reached only
     by its edges, so building them here costs an edge to remove later and buys
     a single creation path.  While the blocks are empty the chain is a
     sequence of no-ops and the loop still runs exactly as before -- which is
     the property that lets the skeleton be verified against a working program
     before an instruction moves.

     Each split takes the edge still reaching the HEADER, so the chain grows
     in order and there is nothing to walk.  */
  *why = "no node list";
  if (!nodes || nodes->is_empty ())
    return false;

  *why = "cannot split the preheader edge";
  basic_block prev = site->preheader;
  for (unsigned k = 0; k < nodes->length (); k++)
    {
      edge e = find_edge (prev, site->header);
      if (!e)
	return false;
      basic_block bb = split_edge (e);
      if (!bb)
	return false;
      bb->count = site->header->count;
      if (blocks)
	blocks->safe_push (bb);
      prev = bb;
    }

  /* EXIT_E is read for its existence only: the drain is the main epilogue
     node, created above.  The test is not redundant -- a loop whose latch has
     no exit edge is one whose kernel cannot fall out, and the emission has
     nowhere to send the main epilogue.  */
  (void) exit_e;

  *why = NULL;
  return true;
}

/* -mlms-codegen alone builds the block skeleton and emits nothing: the edge
   surgery is verified against a working program before the schedule is
   allowed to move an instruction.  -mlms-pipeline is what emits.  */

/* THE ANTI-DEPENDENCES RENAMING DOES NOT REMOVE.

   The graph drops register WAR and WAW arcs where modulo expansion is
   expected to rename the conflict away, which is right and is most of what
   modulo scheduling buys.  What is left is what the renaming does not reach,
   and that has an exact answer.

   DERIVATION.  Take a class with owner O (its write) and a consumer C at
   distance OMEGA.  Instance (O, L) writes name L mod P2; instance (C, M)
   reads name (M - OMEGA) mod P2.  The read must happen before the NEXT write
   to that name, which is instance (O, M - OMEGA + P2):

       sigma (C) + M * II  <  sigma (O) + (M - OMEGA + P2) * II
       sigma (C) - sigma (O) + OMEGA * II  <  P2 * II
       life  <  P2 * II

   which is exactly what P2 = ceil (life / II) gives.  So for a properly
   expanded class THERE IS NOTHING TO CHECK: the degree computation IS the
   anti-dependence constraint.  That is why the arcs can be dropped.

   WHAT PINNING BREAKS is therefore exact.  A pinned class is given degree 1
   whatever its life, so the inequality fails precisely when its life
   exceeds II.  One comparison per class, not a bound over pairs.

   WHAT HAS NO CLASS still needs the pair test: a register the body writes
   that no class owns is renamed by nothing, so its accesses keep their order
   -- 0 <= sigma (j) - sigma (i) < II, the pair of arcs the graph would have
   carried.  That set is far smaller than "every surviving register": a
   class's original register is surviving, and part one already covers it.  */

bool
lms_verify_antidep (const auto_vec<rtx_insn *> &seq,
			const auto_vec<int> &sigma, int ii,
			const HARD_REG_SET *surviving,
			const auto_vec<int> &classreg,
			const auto_vec<int> &classlife,
			const auto_vec<int> &classnames,
			int *short_out, int *pair_out,
			int *first_a, int *first_b, int *first_c)
{
  int nshort = 0, npair = 0;

  *short_out = *pair_out = 0;
  *first_a = *first_b = *first_c = -1;
  if (ii <= 0)
    return false;

  /* PART ONE: every class needs at least ceil (life / II) names.  */
  for (unsigned c = 0; c < classlife.length (); c++)
    {
      int life = classlife[c];
      int need = life <= 0 ? 1 : (life + ii - 1) / ii;

      if (classnames[c] <= 0 || classnames[c] >= need)
	continue;
      if (nshort == 0)
	{
	  *first_a = (int) c;
	  *first_b = classnames[c];
	  *first_c = need;
	}
      nshort++;
    }

  /* PART TWO: a register no class owns is renamed by nothing.  */
  for (unsigned i = 0; i < seq.length (); i++)
    for (unsigned j = i + 1; j < seq.length (); j++)
      {
	int d = sigma[j] - sigma[i];
	df_ref ra, rb;
	int reg = -1;

	if (d >= 0 && d < ii)
	  continue;

	FOR_EACH_INSN_DEF (ra, seq[j])
	  {
	    unsigned r = DF_REF_REGNO (ra);
	    if (r >= FIRST_PSEUDO_REGISTER
		|| !TEST_HARD_REG_BIT (*surviving, r)
		|| (r < classreg.length () && classreg[r]))
	      continue;
	    FOR_EACH_INSN_USE (rb, seq[i])
	      if (DF_REF_REGNO (rb) == r)
		reg = (int) r;
	    FOR_EACH_INSN_DEF (rb, seq[i])
	      if (DF_REF_REGNO (rb) == r)
		reg = (int) r;
	  }
	if (reg < 0)
	  FOR_EACH_INSN_USE (ra, seq[j])
	    {
	      unsigned r = DF_REF_REGNO (ra);
	      if (r >= FIRST_PSEUDO_REGISTER
		  || !TEST_HARD_REG_BIT (*surviving, r)
		  || (r < classreg.length () && classreg[r]))
		continue;
	      FOR_EACH_INSN_DEF (rb, seq[i])
		if (DF_REF_REGNO (rb) == r)
		  reg = (int) r;
	    }

	if (reg < 0)
	  continue;
	if (npair == 0 && nshort == 0)
	  {
	    *first_a = (int) i;
	    *first_b = (int) j;
	    *first_c = reg;
	  }
	npair++;
      }

  *short_out = nshort;
  *pair_out = npair;
  return nshort == 0 && npair == 0;
}

/* READS BEFORE WRITES WITHIN A CYCLE.

   A VLIW bundle reads its operands before it writes them, and the modulo
   schedule uses that: a value's live interval is [def + !earlyclobber, last],
   so another live range may be DEFINED in the very cycle this one is last READ,
   and the colouring will hand both the same register.  Emitted RTL is not a
   bundle -- it is a sequential stream that the bundler groups afterwards --
   so a reader placed after the writer reads the new value.

   The plan walks (date, iteration, body index), so within a cycle the order
   is body order, which has nothing to do with it.  When body order puts the
   writer first, the reader takes the new value, the old value's producer
   becomes dead and DCE deletes it -- so the symptom is a missing instruction
   in the emitted function, not a visible misordering.

   The constraint is on the RENAMED registers, not the original ones: two
   slots touching one original register in one cycle are unconstrained if
   their live ranges were given different registers, which after modulo expansion
   is the common case.  So the registers are resolved from the live ranges first,
   then each cycle's slots are ordered by `every reader of a register written
   here comes before its writer'.

   A CYCLE IN THAT ORDER CANNOT BE EMITTED.  Two slots exchanging registers in
   one bundle -- A reads r writes s, B reads s writes r -- is legal in a VLIW
   and inexpressible as a sequential stream.  It arises when the colouring
   packs two live ranges into one register with touching intervals in both
   directions, so the caller's answer is to recolour with the definition cycle
   CLAIMED, which makes touching intervals interfere and removes every
   intra-cycle edge; only if that fails too is the loop declined.

   ASKED BEFORE ANYTHING IS EMITTED, which is why this is a function and not
   part of the emission: the emission mutates RTL, so a failure discovered
   half way through cannot be retried.  */

bool
lms_slot_order (const auto_vec<rtx_insn *> &seq,
		    const auto_vec<lms_slot> &slots,
		    const auto_vec<lms_lrange_part *> &lr, int loopback,
		    auto_vec<int> &order, bool *any_rw,
		    const auto_vec<lms_node> &nodes)
{
  /* ANY_RW: did ANY cycle hold a reader-writer pair on one register, cyclic
     or not?  The return value answers the CYCLIC question -- do those pairs
     form a circuit, so that no sequential order exists -- and the colouring
     escalates CLAIM on it.  But the allocation fact is the PAIR: one instance
     reads a register another instance writes in the same cycle, which is what
     says the current KUNROLL has them sharing a name.  A single non-mutual
     pair linearises, so the circuit test does not see it.  This out-parameter
     is how the two are compared without changing either.  */
  if (any_rw)
    *any_rw = false;
  auto_vec<unsigned HOST_WIDE_INT> srd, swr;

  order.truncate (0);

  for (unsigned q = 0; q < slots.length (); q++)
    {
      unsigned HOST_WIDE_INT rd = 0, wr = 0;
      unsigned i = (unsigned) slots[q].insn;

      if (i < seq.length ())
	{
	  df_ref ref;

	  FOR_EACH_INSN_USE (ref, seq[i])
	    {
	      unsigned r = DF_REF_REGNO (ref);
	      int slot = lms_reg_index (PATTERN (seq[i]),
					    DF_REF_LOC (ref));
	      bool dly = false;
	      int off = 0, wid = 1;
	      lms_lrange_part *g = lms_lrange_of (lr, i, slot, &dly, &off,
						     &wid);
	      /* THE EFFECT'S SPAN, NOT THE RANGE'S.  Taking the range's
		 name and width would record a partial reference as
		 touching the WHOLE span, manufacturing intra-cycle edges
		 in both directions between a wide reference and a narrow
		 one inside it -- a spurious circuit that looks like two
		 writers of one register.  */
	      int neu = g ? lms_lrange_reg (g, slots[q].iter, dly) + off
			  : (int) r;
	      int nw = g ? wid : 1;

	      for (int w = 0; w < nw; w++)
		if (neu + w >= 0 && neu + w < 64)
		  rd |= (unsigned HOST_WIDE_INT) 1 << (neu + w);
	    }
	  FOR_EACH_INSN_DEF (ref, seq[i])
	    {
	      unsigned r = DF_REF_REGNO (ref);
	      int slot = lms_reg_index (PATTERN (seq[i]),
					    DF_REF_LOC (ref));
	      int off = 0, wid = 1;
	      lms_lrange_part *g = lms_lrange_of (lr, i, slot, NULL, &off,
						     &wid);
	      int neu = g ? lms_lrange_reg (g, slots[q].iter, false) + off
			  : (int) r;
	      int nw = g ? wid : 1;

	      for (int w = 0; w < nw; w++)
		if (neu + w >= 0 && neu + w < 64)
		  wr |= (unsigned HOST_WIDE_INT) 1 << (neu + w);
	    }
	}
      srd.safe_push (rd);
      swr.safe_push (wr);
    }

  /* A READER ON A LATER NODE OF THE SAME CYCLE CANNOT BE ORDERED.

     The runs below are (node, date), and read-before-write is enforced
     inside one.  A cycle's slots are spread over several nodes, each closed
     by its jump, and the nodes are emitted in this order: across two of
     them the pair is a sequential stream, as the comment on the edge set
     says, and nothing can move the reader across the jump.  So a slot that
     reads a register a slot on an EARLIER node of the same date writes
     reads the new value.  The colouring allowed it -- a live interval is
     [def + 1, last], so a range may be defined in the cycle another is last
     read -- on the bundle's read-before-write, which a jump in between
     takes away.  Left alone, the old value is dead in the sequential
     stream, DCE deletes its producer, and the loop computes a wrong answer.

     Reported as the unorderable case, which the colouring answers by
     CLAIMING the definition cycle -- touching intervals then interfere and
     the two ranges get different registers.  Slots are in date order, so
     the scan is over each date's stretch.

     ONLY THE MAIN WALK IS ONE STREAM.  Prologue and kernel nodes follow one
     another through the not-taken side of each jump; an EPILOGUE node is
     entered by an exit jump instead, so it is an alternative to the walk's
     next node, and the same instance can sit on both.  A pair with an
     epilogue end is not ordered by node number and is left alone --
     counting those would report an instance reading its own write across
     the two paths.  */
  for (unsigned a = 0; a < slots.length (); )
    {
      unsigned b = a;
      while (b < slots.length () && slots[b].date == slots[a].date)
	b++;
      for (unsigned p = a; p < b; p++)
	for (unsigned q = p + 1; q < b; q++)
	  if (slots[q].node != slots[p].node && (srd[q] & swr[p]) != 0
	      && slots[p].node >= 0 && slots[q].node >= 0
	      && (unsigned) slots[p].node < nodes.length ()
	      && (unsigned) slots[q].node < nodes.length ()
	      && nodes[slots[p].node].kind != LMS_NODE_EPILOGUE
	      && nodes[slots[q].node].kind != LMS_NODE_EPILOGUE)
	    {
	      if (any_rw)
		*any_rw = true;
	      if (lms_probe)
		lms_dump (";; lvx cms:   slot order: %d/%d on node %d"
			      " reads a register %d/%d writes on node %d,"
			      " date %d\n", slots[q].insn, slots[q].iter,
			      slots[q].node, slots[p].insn, slots[p].iter,
			      slots[p].node, slots[p].date);
	      return false;
	    }
      a = b;
    }

  /* Each run of slots sharing (node, date), topologically sorted.  */
  for (unsigned a = 0; a < slots.length (); )
    {
      unsigned b = a;
      while (b < slots.length () && slots[b].node == slots[a].node
	     && slots[b].date == slots[a].date)
	b++;
      {
	unsigned n = b - a;
	auto_vec<int> deg, pick;
	auto_vec<bool> done;

	for (unsigned x = 0; x < n; x++)
	  {
	    deg.safe_push (0);
	    done.safe_push (false);
	  }
	/* THE EDGE SET, BUILT ONCE AND USED FOR BOTH THE IN-DEGREES AND THE
	   DECREMENTS.

	   Two expressions of the same relation -- an in-degree loop incrementing
	   on one condition and a selection loop decrementing on a RE-DERIVED copy
	   of it -- would need every new edge kind added in both places, or a
	   slot's in-degree never drains and the circuit report names a single
	   slot.  One matrix, two readers.

	   EDGE[x * n + y] means x must be emitted before y.  Three kinds:

	   1 reader -> writer, so a read of a register another slot in this
	     cycle writes is emitted first;
	   2 everything -> the loopback, which closes the kernel;
	   3 every non-jump -> a jump SHARING ITS NODE, because the plan walk
	     closes a node at each jump and refuses a slot following its node's
	     jump.

	   Kind 1's exemption and kind 3 are behind -mcms-jump-last-on-node, which
	   is Init(0) because with them on the emitted code can loop forever on
	   some programs.  The matrix itself is unconditional.

	   Kind 1 is dropped where the reader is a jump on the writer's own
	   node: same date and same node is the same BLOCK, hence one bundle,
	   and a bundle reads every operand before writing any -- so the jump
	   sees the old value whatever the textual order, and read-before-write
	   has nothing to enforce.  Keeping both edges deadlocks the sort.  The
	   exemption stays inside one node deliberately: a cycle's slots are
	   spread over skeleton blocks, and across two blocks the pair is a
	   sequential stream where order is the semantics.

	   THE EXEMPTION THAT USED TO SIT HERE IS GONE.  It ordered every jump
	   last among the slots of its node and dropped the read-before-write
	   edge for the jump's own reads, which cleared the refusals of a slot
	   emitted after a branch -- and miscompiled, because the colouring was
	   free to pair the jump's read with a definition in that cycle.  That
	   pairing is now an interference (JUMP_TAIL), so the reason the
	   exemption was unsound is gone; whether it is worth reinstating is a
	   question for a measurement, not for a flag.  */
	auto_vec<bool> edge;

	edge.safe_grow_cleared (n * n);
	for (unsigned x = 0; x < n; x++)
	  for (unsigned y = 0; y < n; y++)
	    {
	      unsigned uy = (unsigned) slots[a + y].insn;
	      bool e = false;

	      if (x == y)
		continue;
	      if ((srd[a + x] & swr[a + y]) != 0)
		{
		  if (any_rw)
		    *any_rw = true;
		  e = true;			/* 1 */
		}
	      if ((int) uy == loopback)
		e = true;			/* 2 */
	      if (e)
		{
		  edge[x * n + y] = true;
		  deg[y]++;
		}
	    }

	for (unsigned step = 0; step < n; step++)
	  {
	    int take = -1;

	    for (unsigned x = 0; x < n && take < 0; x++)
	      if (!done[x] && deg[x] == 0)
		take = (int) x;
	    if (take < 0)
	      {
		/* THE OFFENDING PAIR, PRINTED.  The slots
		   still undone with a nonzero in-degree are the circuit;
		   every edge among them is a register that one of them reads
		   and another writes in this same cycle, which is a swap --
		   legal in a bundle, inexpressible as a sequential stream.
		   Reporting only "cannot be linearised" would leave no way to
		   tell an unlucky colouring from a forced one.  */
		if (lms_probe)
		  {
		    /* WHETHER THE CIRCUIT IS CONFINED TO ONE NODE.  A circuit whose
		       members all share a node is one BLOCK, hence one bundle by the
		       design's invariant, where a read precedes a write whatever the
		       textual order -- so it needs no extra names and this failure is
		       too strong.  A circuit spanning nodes really is a sequential
		       stream and the names are needed.  The colouring's model search
		       escalates CLAIM on this failure, so which kind it is decides
		       whether that escalation is necessary or waste.  */
		    {
		      int n0 = -1;
		      bool onenode = true;

		      for (unsigned x = 0; x < n; x++)
			if (!done[x])
			  {
			    if (n0 < 0)
			      n0 = slots[a + x].node;
			    else if (slots[a + x].node != n0)
			      onenode = false;
			  }
		      lms_dump (";; lvx cms:   LINEARSPAN %s nodes"
				    " date=%d\n",
				    onenode ? "ONE" : "MANY", slots[a].date);
		    }
		    lms_dump (";; lvx cms:   LINEAR node%d date%d: circuit",
				  slots[a].node, slots[a].date);
		    for (unsigned x = 0; x < n; x++)
		      if (!done[x])
			lms_dump (" %d/%d", slots[a + x].insn,
				      slots[a + x].iter);
		    lms_dump ("\n");
		    for (unsigned x = 0; x < n; x++)
		      if (!done[x])
			for (unsigned y = 0; y < n; y++)
			  if (!done[y] && x != y)
			    {
			      unsigned HOST_WIDE_INT m
				= srd[a + x] & swr[a + y];

			      for (int rr = 0; rr < 64; rr++)
				if ((m >> rr) & 1)
				  lms_dump (";; lvx cms:     %d/%d reads"
						" r%d that %d/%d writes\n",
						slots[a + x].insn,
						slots[a + x].iter, rr,
						slots[a + y].insn,
						slots[a + y].iter);
			    }
		  }
		return false;
	      }
	    done[take] = true;
	    pick.safe_push (a + take);
	    for (unsigned y = 0; y < n; y++)
	      if (!done[y] && edge[(unsigned) take * n + y])
		deg[y]--;
	  }
	for (unsigned x = 0; x < n; x++)
	  order.safe_push (pick[x]);
      }
      a = b;
    }

  return true;
}

/* MAKE_INSNS, PHASE TWO: emit the pipeline.

   Phase one put one block's instructions into schedule order and changed no
   edge.  This fills the skeleton: every slot of the master schedule, renamed
   for its iteration, into the block its node names, with the control flow
   closed around them.

   WHAT THE SKELETON LEAVES TO DO.  The blocks exist, empty, in a fall-through
   chain from the preheader, in plan-node order: the prologue stages, then the
   k-unrolled kernel, then the main epilogue, then the early-exit epilogues.
   Three things make that a pipeline:

     - every epilogue is redirected to the loop's exit, so it leaves the chain
       and is reachable only from its own exit (a layout where the main
       epilogue "jumps over" the others);
     - the ITER_SLOT instance of the loopback closes the kernel, branching to
       the first kernel block and falling through to the main epilogue;
     - every other loopback instance is INVERTED into a branch to its
       epilogue, falling through to the next block in the chain.

   The inversion is not an optimisation.  A block ends with one jump, whose
   two successors are the target and the layout successor, so "if continuing
   go on, else drain" can only be spelled as "if NOT continuing go to the
   epilogue" -- otherwise the epilogue would have to be the layout successor
   of every exit, and there are kunroll - 1 of them.

   THE ORIGINAL BODY IS LEFT TO DIE.  Once the last epilogue is redirected to
   the exit, nothing reaches the header, and an unreachable block is removed
   by the cleanup that follows.  Deleting it here would mean unlinking a block
   that is still a live loop's header while the loop structures exist, which
   is an ICE.  */

/* SEQUENTIALISE A PARALLEL COPY.  Boissinot, Darte, Rastello, Dupont de
   Dinechin and Guillon, "Revisiting Out-of-SSA Translation for Correctness,
   Code Quality, and Efficiency", CGO 2009, Algorithm 1 -- transcribed rather
   than reinvented, and the reference says a similar algorithm is C. May's.

   The epilogue copies are PARALLEL: each live-out live range moves its last
   name back to the register the code after the loop reads, and one live range's
   source may be another's destination.  Emitted in an arbitrary sequential
   order they clobber a source before it is read -- and for a cyclic
   permutation no order works at all, which is what the one fresh register is
   for.  The algorithm emits the minimum number of copies: one extra per
   cycle, none otherwise.

   PSRC/PDST/PMODE are the parallel copies (PDST[k]:= PSRC[k]), whose
   destinations must be distinct -- which the live-range disambiguation
   guarantees, one live-out live range per register, and which is also the
   algorithm's "(unique) predecessor" requirement.  SCRATCH is the fresh
   register, or -1 when none was free: then a cycle is refused rather than
   broken wrongly.  LOC and PRED are indexed by register number, which is
   what lets the whole thing be two arrays and two stacks.  */

static bool
lms_seq_pcopy (const auto_vec<int> &psrc, const auto_vec<int> &pdst,
		   const auto_vec<machine_mode> &pmode, int scratch,
		   auto_vec<int> *osrc, auto_vec<int> *odst,
		   auto_vec<machine_mode> *omode)
{
  int loc[FIRST_PSEUDO_REGISTER], pred[FIRST_PSEUDO_REGISTER];
  machine_mode vmode[FIRST_PSEUDO_REGISTER];
  auto_vec<int> ready, todo;
  unsigned k;

  if (psrc.length () != pdst.length () || psrc.length () != pmode.length ())
    return false;
  for (int r = 0; r < FIRST_PSEUDO_REGISTER; r++)
    {
      loc[r] = pred[r] = -1;
      vmode[r] = VOIDmode;
    }
  for (k = 0; k < pdst.length (); k++)
    if (psrc[k] < 0 || pdst[k] >= FIRST_PSEUDO_REGISTER
	|| pdst[k] < 0 || psrc[k] >= FIRST_PSEUDO_REGISTER)
      return false;
  /* DISTINCT DESTINATIONS, CHECKED.  Line 6 below overwrites PRED, so a
     second copy into one register would silently replace the first and the
     drain would restore whichever range was pushed last.  Two values for one
     register is a defect upstream of this function; refusing it here keeps
     the defect a refusal rather than wrong code.  */
  for (k = 0; k < pdst.length (); k++)
    for (unsigned j = 0; j < k; j++)
      if (pdst[j] == pdst[k])
	return false;

  /* Lines 2-3: clear the destinations' locations and the sources'
     predecessors, before line 4 fills them in -- the order matters for a
     register that is both.  */
  for (k = 0; k < pdst.length (); k++)
    {
      loc[pdst[k]] = -1;
      pred[psrc[k]] = -1;
    }
  /* Lines 4-7.  */
  for (k = 0; k < pdst.length (); k++)
    {
      loc[psrc[k]] = psrc[k];
      vmode[psrc[k]] = pmode[k];
      pred[pdst[k]] = psrc[k];
      todo.safe_push (pdst[k]);
    }
  /* Lines 8-9: a destination nothing needs can be overwritten at once.  */
  for (k = 0; k < pdst.length (); k++)
    if (loc[pdst[k]] < 0)
      ready.safe_push (pdst[k]);

  while (!todo.is_empty ())
    {
      int b;

      while (!ready.is_empty ())
	{
	  int a, c;

	  b = ready.pop ();
	  a = pred[b];
	  if (a < 0)
	    continue;
	  c = loc[a];
	  if (c < 0)
	    continue;
	  if (c != b)			/* a copy to itself is not one */
	    {
	      osrc->safe_push (c);
	      odst->safe_push (b);
	      omode->safe_push (vmode[c] != VOIDmode ? vmode[c] : DImode);
	    }
	  vmode[b] = vmode[c];
	  loc[a] = b;			/* now available in b */
	  if (a == c && pred[a] >= 0)
	    ready.safe_push (a);	/* just copied, can be overwritten */
	}

      b = todo.pop ();
      if (pred[b] >= 0 && b != loc[pred[b]])
	{
	  /* A circuit: break it through the fresh register.  */
	  if (scratch < 0 || scratch >= FIRST_PSEUDO_REGISTER)
	    return false;
	  osrc->safe_push (b);
	  odst->safe_push (scratch);
	  omode->safe_push (vmode[b] != VOIDmode ? vmode[b] : DImode);
	  vmode[scratch] = vmode[b];
	  loc[b] = scratch;
	  ready.safe_push (b);
	}
    }
  return true;
}

/* Whether live range G -- any part of its union -- recorded an indirect use
   at EXIT_INSN, the exit jump (a seq index) whose edge reads the register.
   This is the per-exit record lms_capture_exit_live leaves on the range
   open at each jump; EXIT_LIVE is its union over the exits.  */

static bool
lms_lrange_indirect_at (const auto_vec<lms_lrange_part *> &lr, int g,
			    unsigned exit_insn)
{
  for (unsigned p = 0; p < lr.length (); p++)
    {
      if (lr[p]->effects.is_empty ()
	  || lms_lrange_root (lr, (int) p) != g)
	continue;
      for (unsigned e = 0; e < lr[p]->effects.length (); e++)
	if (lr[p]->effects[e].slot == LMS_SLOT_INDIRECT
	    && lr[p]->effects[e].insn == exit_insn)
	  return true;
    }
  return false;
}

/* PLACE A COUNTED EXIT'S SOFTWARE INSTANCE INTO BUNDLES THAT HAVE ROOM.

   The modulo schedule is one schedule for the loopback INSTRUCTION, and since
   a doloop_end is charged exactly, a mapped loop's loopback costs it nothing;
   the emission then materialises some INSTANCES of it -- the prologue's and
   the leftover copy's -- as a real decrement and a real branch, in a cycle
   the schedule never costed them in.  Giving the decrement a bundle of its
   own would cost one cycle per instance, which a wide VLIW cannot afford.

   IT REACHES THE COUNTED KERNEL, which is where the cycles matter: putting
   the decrement in the loopback's cycle and the branch in a bundle after it
   would cost one cycle per counted exit per TRIP of a counted kernel, K - 1
   of them, against a schedule that reserved the TINY and the BCU slot in ONE
   cycle for the two.

   The bundles of the node emitted so far are read back from their group tags
   and costed with the same resource model the schedule used
   (lms_resources_add / lms_slot_fits_p), so "room" means exactly what
   it meant to the scheduler.  The BRANCH goes into the loopback's own cycle
   when a BCU slot is free there: it is that cycle's terminator and the block
   ends with it, so it joins the bundle rather than following it.  The
   DECREMENT then needs an EARLIER bundle, because the branch reads what it
   writes and a VLIW bundle reads before it writes; it is moved back to the
   latest earlier bundle of the node with a free slot and tagged into it.
   Nothing between that bundle and the branch may touch the counter -- only
   loopback instances do, and each ends its block -- and the move is checked
   against that rather than assumed.  When the branch did NOT fit its cycle it
   has a bundle of its own after the cycle, and the decrement may then use the
   cycle itself.  Only when no bundle of the node has room does the decrement
   keep a bundle of its own, and that case is counted and dumped.

   In the CHARGED case -- an unmapped loop, any loop under -fno-hwloop, and
   the counted kernel -- the loopback's cycle holds the TINY and BCU slots the
   schedule reserved, so the branch always fits it and the decrement needs
   only some earlier cycle with a free TINY.

   DECR and JUMP are the already-emitted instructions, JUMP possibly null (a
   decrement kept under a constant trip); AFTER is the last instance of the
   loopback's cycle, the insn DECR follows.  Returns the new tail of the node.
   MAY_TAG false leaves everything untagged, for the mode that hands epilogue
   blocks to SCHED2.  */

static int lms_cex_placed_dec, lms_cex_placed_br, lms_cex_extra;

static rtx_insn *
lms_place_counted_exit (basic_block bb, int nd, rtx_insn *after, int date,
			    int key, rtx_insn *decr, rtx_insn *jump,
			    bool may_tag)
{
  rtx_insn *tail = jump ? jump : decr;

  if (!may_tag)
    return tail;
  /* RECOGNISED FIRST, or they cost nothing: lvx_sched_resources_add charges
     no resource for an insn whose INSN_CODE is still -1, and a freshly
     emitted insn's is.  Without this every bundle looks to have room, from a
     fit test that has added zero.  */
  if (decr)
    recog_memoized (decr);
  if (jump)
    recog_memoized (jump);

  /* The node's bundles so far: (first insn, last insn, tag).  */
  auto_vec<rtx_insn *> gfirst, glast;
  auto_vec<int> gtag;
  int cur = 0;

  for (rtx_insn *i = BB_HEAD (bb); i != NULL; i = NEXT_INSN (i))
    {
      if (NONDEBUG_INSN_P (i) && GET_CODE (PATTERN (i)) != USE
	  && GET_CODE (PATTERN (i)) != CLOBBER)
	{
	  int g = lms_group_of_uid (INSN_UID (i));

	  if (g != 0 && g == cur)
	    glast[glast.length () - 1] = i;
	  else
	    {
	      gfirst.safe_push (i);
	      glast.safe_push (i);
	      gtag.safe_push (g);
	      cur = g;
	    }
	}
      if (i == after)
	break;
    }

  /* THE BRANCH, into the loopback's cycle if that bundle has a BCU slot.  */
  bool br_in_cycle = false;
  unsigned ng = gtag.length ();

  if (jump && ng > 0 && gtag[ng - 1] != 0 && glast[ng - 1] == after)
    {
      struct lvx_sched_resources res;

      memset (&res, 0, sizeof (res));
      for (rtx_insn *i = gfirst[ng - 1]; ; i = NEXT_INSN (i))
	{
	  /* Recognised for the same reason as DECR and JUMP above: a group
	     member emitted by gen_move_insn -- an entry or tied copy -- has
	     no INSN_CODE yet and would cost nothing.  */
	  if (NONDEBUG_INSN_P (i) && recog_memoized (i) >= 0)
	    lms_resources_add (&res, i, 0);
	  if (i == glast[ng - 1])
	    break;
	}
      if (lms_slot_fits_p (&res, jump, 0))
	br_in_cycle = true;
    }

  /* THE DECREMENT, into the latest bundle with room that it may precede.  */
  bool dec_placed = false;
  rtx dset = decr ? single_set (decr) : NULL_RTX;
  rtx creg = dset ? SET_DEST (dset) : NULL_RTX;

  if (decr && creg != NULL_RTX)
    for (int k = (int) ng - 1; k >= 0 && !dec_placed; k--)
      {
	struct lvx_sched_resources res;
	bool clean = true;

	if (gtag[k] == 0)
	  continue;			/* a bundle of one untagged insn */
	if (k == (int) ng - 1 && br_in_cycle)
	  continue;			/* the branch reads the result */
	/* Nothing after this bundle, up to the decrement, may touch the
	   counter.  */
	for (rtx_insn *i = NEXT_INSN (glast[k]); i && i != decr && clean;
	     i = NEXT_INSN (i))
	  if (NONDEBUG_INSN_P (i) && reg_mentioned_p (creg, PATTERN (i)))
	    clean = false;
	if (!clean)
	  break;
	memset (&res, 0, sizeof (res));
	for (rtx_insn *i = gfirst[k]; ; i = NEXT_INSN (i))
	  {
	    if (NONDEBUG_INSN_P (i) && recog_memoized (i) >= 0)
	      lms_resources_add (&res, i, 0);
	    if (i == glast[k])
	      break;
	  }
	if (!lms_slot_fits_p (&res, decr, 0))
	  continue;
	if (glast[k] != PREV_INSN (decr))
	  {
	    reorder_insns (decr, decr, glast[k]);
	    /* THE NODE'S TAIL IS NO LONGER THE DECREMENT once it has moved
	       back: a later instance emitted after it would land in the
	       middle of the block, ahead of the cycles between.  Without a
	       branch the tail is the cycle's last instance.  */
	    if (jump == NULL)
	      tail = after;
	  }
	lms_group_tag (glast[k], nd, (gtag[k] - 1) & 0xffff, key);
	dec_placed = true;
      }

  /* NOTHING EARLIER HAD ROOM, BUT THE CYCLE ITSELF MAY: then the decrement
     takes the cycle and the branch, which must follow it, gives up the cycle
     for a bundle of its own -- one bundle added where leaving both out would
     add two.  */
  if (decr && !dec_placed && br_in_cycle && ng > 0 && gtag[ng - 1] != 0
      && glast[ng - 1] == after && PREV_INSN (decr) == after)
    {
      struct lvx_sched_resources res;

      memset (&res, 0, sizeof (res));
      for (rtx_insn *i = gfirst[ng - 1]; ; i = NEXT_INSN (i))
	{
	  if (NONDEBUG_INSN_P (i) && recog_memoized (i) >= 0)
	    lms_resources_add (&res, i, 0);
	  if (i == glast[ng - 1])
	    break;
	}
      if (lms_slot_fits_p (&res, decr, 0))
	{
	  lms_group_tag (after, nd, date, key);
	  dec_placed = true;
	  br_in_cycle = false;
	}
    }

  if (br_in_cycle)
    {
      /* With the decrement moved out of the way the branch follows AFTER
	 directly and joins its cycle's bundle; if the decrement could not be
	 placed it stays between them, untagged, and the branch then starts a
	 bundle of its own as before.  */
      if (PREV_INSN (jump) == after)
	lms_group_tag (after, nd, date, key);
      else
	br_in_cycle = false;
    }

  if (dec_placed)
    lms_cex_placed_dec++;
  else if (decr)
    lms_cex_extra++;
  if (br_in_cycle)
    lms_cex_placed_br++;
  else if (jump)
    lms_cex_extra++;
  if (decr && !dec_placed)
    lms_dump (";; lvx cms:   counted exit at node %d date %d: no bundle"
		  " with room for the decrement, one cycle added\n", nd, date);
  return tail;
}

/* THE STATE OF ONE EMISSION, carried from phase to phase.  The first
   eleven members are the emitter's arguments; the rest were its locals.
   Each phase below aliases the members it reads or writes, so the list at
   its top is its interface.  */
struct lms_emit_ctx
{
  const struct lms_site *site;
  const auto_vec<rtx_insn *> &seq;
  const auto_vec<lms_slot> &slots;
  const auto_vec<lms_node> &nodes;
  const auto_vec<basic_block> &blocks;
  const auto_vec<lms_lrange_part *> &lr;
  unsigned HOST_WIDE_INT avail;
  int *nemit_out;
  const char **why;
  struct lms_hwkernel *hk;
  int hwres;
  /* A dry run (lms_emit_pipeline_dry): the decisions before the walk,
     asked before lms_make_nodes has built the blocks.  */
  bool dry = false;

  lms_emit_ctx (const struct lms_site *site_,
		const auto_vec<rtx_insn *> &seq_,
		const auto_vec<lms_slot> &slots_,
		const auto_vec<lms_node> &nodes_,
		const auto_vec<basic_block> &blocks_,
		const auto_vec<lms_lrange_part *> &lr_,
		unsigned HOST_WIDE_INT avail_,
		int *nemit_out_,
		const char **why_,
		struct lms_hwkernel *hk_,
		int hwres_)
    : site (site_),
      seq (seq_),
      slots (slots_),
      nodes (nodes_),
      blocks (blocks_),
      lr (lr_),
      avail (avail_),
      nemit_out (nemit_out_),
      why (why_),
      hk (hk_),
      hwres (hwres_)
  {}

  unsigned nnode;
  int nemit = 0;
  int loopback = -1;
  int njump = 0;
  bool doloop;
  bool data_exit = false;
  bool uguard;
  bool hwkern;
  int kfirst = -1;
  int mainep = -1;
  bool ctrip = false;
  bool ct_cut = false;
  bool ct_prolog = false;
  bool ct_nohw = false;
  int ct_R = 0;
  int ct_T = 0;
  int ct_live_iter = -1;
  int ct_nlb = 0;
  int ct_creg = -1;
  int hwreg = -1;
  basic_block hw_sbb = NULL;
  basic_block hw_kbb = NULL;
  basic_block hw_last = NULL;
  int ugreg = -1;
  int ubidx = -1;
  int ubslot = -1;
  int nuguard = 0;
  int nudrop = 0;
  rtx ulimit_rtx;
  int nse0 = 0;
  int nsel = 0;
  int nse0g = 0;
  int nse0u = 0;
  auto_vec<rtx_insn *> tail;
  auto_vec<int> order;
};

static bool
lms_emit_pipeline_pre (lms_emit_ctx &ctx)
{
  auto &site = ctx.site;
  auto &seq = ctx.seq;
  auto &nodes = ctx.nodes;
  auto &blocks = ctx.blocks;
  auto &lr = ctx.lr;
  auto &avail = ctx.avail;
  auto &nemit_out = ctx.nemit_out;
  auto &why = ctx.why;
  auto &hk = ctx.hk;
  auto &hwres = ctx.hwres;
  auto &nnode = ctx.nnode;
  auto &loopback = ctx.loopback;
  auto &njump = ctx.njump;
  auto &doloop = ctx.doloop;
  auto &data_exit = ctx.data_exit;
  auto &uguard = ctx.uguard;
  auto &hwkern = ctx.hwkern;
  auto &kfirst = ctx.kfirst;
  auto &mainep = ctx.mainep;
  auto &ctrip = ctx.ctrip;
  auto &ct_prolog = ctx.ct_prolog;
  auto &ct_nohw = ctx.ct_nohw;
  auto &ct_R = ctx.ct_R;
  auto &ct_T = ctx.ct_T;
  auto &ct_live_iter = ctx.ct_live_iter;
  auto &ct_creg = ctx.ct_creg;
  auto &hwreg = ctx.hwreg;

  nnode = nodes.length ();

  if (hk)
    memset (hk, 0, sizeof (*hk));
  *nemit_out = 0;
  *why = "skeleton does not match the plan";
  if ((!ctx.dry && blocks.length () != nnode) || nnode == 0)
    return false;

  /* THE LOOPBACK IS THE LATCH'S JUMP, not the last jump in body order.

     A multi-exit body -- a loop tested at the top AND at the bottom -- has
     two jumps, told apart by the CFG: the loopback is the one whose block is
     the latch and which has the header among its successors; every other
     jump is an exit with its own destination.  The last jump in body order
     often happens to agree, and agreeing by accident is not the same as
     being derived.  */
  for (unsigned i = 0; i < seq.length (); i++)
    if (JUMP_P (seq[i]))
      {
	basic_block jb = BLOCK_FOR_INSN (seq[i]);

	njump++;
	if (jb && jb == site->latch)
	  {
	    edge e;
	    edge_iterator ei;

	    FOR_EACH_EDGE (e, ei, jb->succs)
	      if (e->dest == site->header)
		loopback = (int) i;
	  }
      }
  *why = "no jump in the latch returns to the header";
  if (loopback < 0)
    return false;

  /* A DOLOOP LATCH IS NOT A BRANCH TO RETARGET.

     reorg_loops turns a counted loop's latch into `doloop_end', a PARALLEL of
     (set (pc) (if_then_else (ne counter 1) (label_ref top) (pc))), the
     counter's own decrement, and an UNSPEC_ENDLOOP marker -- which it later
     consumes into a LOOPDO in the preheader and a `# loopdo end' comment,
     the hardware repeating the body with no branch at all.

     Treated as an ordinary conditional branch, invert-and-retarget fails on
     it: the inversion succeeds and the REDIRECT does not, and a refusal
     raised there -- after the epilogue edges are redirected -- leaves the
     CFG half-built (verify_flow_info: `wrong amount of branch edges after
     conditional jump').  Pipelining such a loop means re-forming the DOLOOP
     -- the kernel repeating under LOOPDO with the count divided by KUNROLL --
     not approximating it by retargeting the pattern.  */
  /* RE-FORMING THE HARDWARE LOOP.

     The doloop latch is kept rather than declined: the kernel's own closing
     instance stays a doloop_end, which reorg_loops -- running after this
     pass -- consumes into a LOOPDO over the kernel, and every OTHER loopback
     instance becomes an explicit `counter -= 1; if zero goto drain' on the
     loop counter.  That is what keeps the counter's updates alive for the
     early exits while the kernel's repetition costs no instruction at all.

     Leaving the loop early is legal: the loop-back is the fetch engine's,
     taken when the SEQUENTIAL next bundle reaches LE, and a branch taken in
     that bundle wins over the loop-back and jumps out of the loop.  LC is
     decremented only on the fall-through, so an early exit simply leaves it,
     and the next LOOPDO reloads LS/LE/LC.  So the final partial trip needs no
     peeling -- the kernel's own early exits end it.

     At KUNROLL == 1 the count is the loop's own and nothing has to be
     computed: the hardware loop is exactly the one the loop already had.
     KUNROLL > 1 needs the count divided, and the division is not the whole
     story -- see ROUNDING DOWN below.  */
  doloop = lvx_doloop_end_p (seq[loopback]);

  /* The pipeliner considers any superblock inner loop, doloop or while; the
     doloop form is the cheaper one in code, since the loopback branch is
     implicit and the exit test costs no issue slot.  Two refusals apply to
     it: a power-of-two unroll factor is what makes the trip-count division a
     shift, and a kunroll > 1 kernel needs a prologue to set the count up
     from.  */
  /* An already-mapped loop -- one whose latch reorg_loops has already turned
     into a doloop_end -- is handled by the hwkern structure below, which
     relinks the inherited LOOPDO onto the kernel with the count divided.
     SITE->LOOPDO records that LOOPDO, found before make_nodes splits the
     preheader edge, and the stats line reports such a loop as
     `hwloop mapped'.  */

  *why = "a doloop kernel's unroll factor is not a power of two";
  if (doloop && (site->kunroll < 1
		 || (site->kunroll & (site->kunroll - 1)) != 0))
    return false;
  /* ROUNDING DOWN, AND WHY THERE IS NO CHOICE ABOUT IT.

     An unrolled kernel holds KUNROLL instances of the loopback, one per copy,
     and all but the closing one are early exits.  The obvious way to keep the
     hardware loop would be to divide the count UP -- ceil (M / KUNROLL)
     trips, the exits ending the final partial trip, which the architecture
     permits.  It does not work, and the reason is in hw-doloop.cc rather than in the
     architecture: `scan_loop' sets ITER_REG_USED for any insn in the loop
     other than the doloop_end that so much as MENTIONS the counter, and
     (lvx_hwloop_optimize) refuses on it.  A counted early exit mentions the
     counter by construction.  So the exits cannot stay inside the body.

     They therefore leave it, which is what rounding the count DOWN buys: the
     hardware loop runs the complete trips and a SECOND copy of the kernel,
     executed at most once after it, carries the leftover iterations and the
     exits that end them.  The leftover is never zero, so that copy needs no
     guard:

       M        REMAINING LOOPBACK INSTANCES when the kernel is reached, which
		is what the counter holds -- every remaining instance decrements
		it and the one that sees 1 exits.  This is NOT "iterations
		still to start", which differs from it by up to NSTAGES - 2:
		the prologue starts NSTAGES - 1 iterations but executes only
		the loopback instances whose dates fall inside it.  The code
		reads the counter, and its consumers are instances -- KUNROLL
		per hardware trip, R in the remainder,
       T        = (M - 1) / KUNROLL, the complete trips: a trip is complete
		when all KUNROLL of its instances see a count above 1, so the
		exit always falls in the trip after the last complete one,
       R        = M - T * KUNROLL = ((M - 1) mod KUNROLL) + 1, in [1, KUNROLL].

     T may be zero, and LOOPDO with a count of zero skips the body entirely
     (as Tensilica's LOOPNEZ does) rather than looping forever, so there is
     nothing to guard there either.

     The remainder copy is the kernel the plan already built: its KUNROLL - 1
     early exits are the explicit counter tests above, and its CLOSING
     instance -- reached exactly when R == KUNROLL -- is dropped so the block
     falls into the main epilogue, which is the drain that instance's exit
     would have gone to.

     Two registers are in play and they must be different ones: the hardware
     loop's own counter, which nothing but its doloop_end may mention, and the
     pipeline's counter live range, which the remainder copy's tests read.  */
  /* HWKERN IS ON BY DEFAULT: -mlms-hwkern and -mlms-hwkern-dataexit are both
     Init(1), so a body with a data-dependent exit is admitted too.  The
     refusals that remain are decided BEFORE any RTL is touched and DEMOTE
     rather than abort.

     Demoting is never a loss of correctness: the loop falls back to the
     counted kernel the plan already built, whose KUNROLL - 1 counter tests
     make reorg_loops decline the mapping (ITER_REG_USED) so lvx_hwloop_fail
     turns it into a branch loop.  That is slower and right.  */
  /* A DATA-DEPENDENT EXIT IN THE EXIT-FREE COPY IS ADMITTED.  What it
     requires of the drain is that it decide what it still owes
     lexicographically on (iteration, insn), never by body index: a drain
     that re-ran, at the exit's own date, an earlier iteration's instance
     whose operand the branch's bundle had legitimately clobbered would
     compute from a stale value -- a VLIW reads every operand before any
     write lands, a replay does not.  -mno-lms-hwkern-dataexit restores the
     single-jump restriction for bisection.  */
  for (unsigned i = 0; i < seq.length (); i++)
    if (JUMP_P (seq[i]) && (int) i != loopback)
      data_exit = true;
  /* AN UNFOLDED LOOP WHOSE LAST TRIP IS PARTIAL NEEDS THE EXIT-FREE COPY AT
     EVERY FACTOR.  Its surplus copies are suppressed by
     guards in the prologue, the leftover copy and the drains, and the kernel
     the hardware loop runs must carry none of them -- which is sound because
     no non-speculatable instance of the exiting iteration can fall inside
     it: the control arc from the loopback to every such instruction has
     theta = 1 at distance 1, so a store of iteration L is dated no earlier
     than the first cycle of L's slab, and the slab whose loopback exits is
     by construction in the leftover copy.  At KUNROLL = 1 the structure is
     the same with T = M - 1 trips and a leftover of one window.  */
  uguard = (lms_unfold_did && lms_unfold_rem != 0);
  /* A DYNAMIC SURPLUS CANNOT BE LEFT TO THE EXIT-FREE COPY.

     The argument above -- that no non-speculatable instance of the exiting
     iteration falls inside the hardware loop, so the kernel it runs needs no
     guard -- is about the iteration whose LOOPBACK exits, and the slab of
     that one is in the leftover copy by construction.  The round-up's surplus
     is a different iteration: it is the one the loop must not execute at all,
     and which one that is is decided by LIMIT at run time, not by the
     counter.  With a run-time trip count (LMS_UNFOLD_REM == 2) its
     instances can therefore fall inside the T trips the hardware loop runs,
     where there is no guard to suppress them, and the loop writes one
     element past the end at every trip count the factor does not divide.

     Measured: `A[i] = B[i] + 1' unfolded at u = 2 under -mlms-unfold-force
     wrote A[n] for every ODD n -- and the same compilation with -fno-hwloop,
     where there is no exit-free copy and every instance is in a guarded one,
     was correct at every n.  That is what says the exit-free copy is the
     whole of it.

     A constant count is unaffected: its surplus is known, so the instances
     are dropped outright rather than predicated (`the static form'), and
     LMS_UNFOLD_REM is 1 or 0.  So the demotion is to the counted kernel for
     the dynamic case only, which is slower and right.  */
  if (doloop && lms_hwkern && lms_unfold_did && lms_unfold_rem == 2)
    lms_dump (";; lvx cms:   hwkern declined: the unfold's surplus is"
		  " dynamic, and the exit-free copy carries no guard\n");
  hwkern = (doloop && (site->kunroll > 1 || uguard) && lms_hwkern
	    && !(lms_unfold_did && lms_unfold_rem == 2)
	    && (!data_exit || lms_hwkern_dataexit));
  if (doloop && (site->kunroll > 1 || uguard) && lms_hwkern && data_exit
      && !lms_hwkern_dataexit)
    lms_dump (";; lvx cms:   hwkern declined: a data-dependent exit"
		  ", the kernel stays counted\n");
  /* Every jump must have a destination outside the loop to drain to, or it is
     an intra-loop branch this emission does not model.  */
  /* ONE REGION PER EMITTING WALK: the flow check compares
     live-range roots, which are only meaningful within a single loop's
     colouring, so each walk that emits gets its own id and the checker drops
     its OWNER map when the id changes.  */
  lms_flow_region++;

  *why = "a jump has no exit out of the loop";
  for (unsigned i = 0; i < seq.length (); i++)
    if (JUMP_P (seq[i]) && (int) i != loopback
	&& !lms_jump_exit_dest (site, seq[i]))
      return false;

  /* The first kernel node is the branch target that closes the loop, and the
     main epilogue carries the ITER_SLOT instance -- which is how an emitted
     loopback is told from an early exit.  Reading the kernel node's own
     EXIT_DATE would not work: a kernel node has none, it is -1.  */
  for (unsigned k = 0; k < nnode; k++)
    if (nodes[k].kind == LMS_NODE_KERNEL)
      {
	kfirst = (int) k;
	break;
      }
  for (unsigned k = 0; k < nnode; k++)
    if (nodes[k].kind == LMS_NODE_EPILOGUE && nodes[k].main_epilogue)
      mainep = (int) k;
  *why = "no kernel node or no main epilogue";
  if (kfirst < 0 || mainep < 0)
    return false;

  /* A NOTE ON WHAT IS *NOT* A PRECONDITION.  The plan splits the kernel at
     every exit and the loopback's own KUNROLL - 1 non-closing instances ARE
     exits, so a kernel node count of one is not the condition.  Nor is the
     absence of a data-dependent exit: the exit-free copy carries those too, as
     a chain of blocks, each branching to the SAME drain the leftover copy's
     instance branches to.  "Exit-free" means free of the COUNTED exits, which
     is the whole of what hw-doloop.cc's ITER_REG_USED forbids.  A data exit
     in the exit-free chain is an ordinary, correct path -- see the note at
     `hwkern' above.  */
  /* HWKERN'S REFUSALS ARE DECIDED HERE, BEFORE ANYTHING IS TOUCHED.  A
     refusal in the middle of emission -- "no free register for the hardware
     loop's own counter", "the kernel is not entered by a fall-through" --
     after the slot loop has emitted the whole plan and DELETED the kernel's
     closing doloop_end would be taken by the caller as "nothing built", and
     the inherited LOOPDO left over a half-built pipeline with no terminator:
     a LOOPDO naming an end marker nothing prints, which gas accepts and ld
     refuses as an undefined reference, invisible to any -S sweep.  The rule
     is: refuse before touching.

     So the two refusals that depend on the loop -- a register free of every
     live range for the trip count, and a fall-through from the last
     prologue node into the kernel -- are asked here, on the plan and the
     skeleton, and a `no' DEMOTES hwkern to the counted kernel instead of
     aborting the emission.  The counted kernel is always right; it is only
     a branch loop.  */
  /* A CONSTANT TRIP COUNT RESOLVES THE COUNTED EXITS.

     The loopback instance of iteration L exits iff L = N - 1, N being the
     trip count -- the counter's initial value, which the preheader often
     sets from a constant.  So when N is known the counted exits are not
     tests but facts: the prologue's P = LK - K + 1 instances (iterations
     0 .. P - 1, LK the ITER_SLOT iteration) never fire
     when N > P; the kernel is reached with M = N - P instances remaining;
     the hardware loop runs T = (M - 1) div K complete trips; and the
     leftover copy exits at its R-th loopback instance, R = M - T * K in
     [1, K], which is iteration LK - K + R.  Everything else is dead: the
     other K - 1 leftover exits, their drains, the leftover slots past the
     cut, and SETUP's three instructions of mask-and-shift, which fold to
     `hw = T'.  For K = 1 the same P exits go and nothing else changes: the
     relinked LOOPDO reads the counter, and the prologue's decrements are
     kept so that it reads M.

     The prologue decrements are KEPT, and that is the whole of the
     bookkeeping: without them the counter would hold N at the kernel, and
     every consumer of M -- SETUP, the LOOPDO -- would need N - P folded in
     by hand.  A decrement is one TINY the schedule already had room for.

     N <= P is the short loop whose exit falls inside the prologue, and it
     keeps the run-time path: nothing here is wrong for it, it is simply not
     the case this is for.  The counted kernel (hwkern demoted, K > 1) is
     excluded too, because its K - 1 exits are INSIDE the loop it runs and
     must keep counting -- decided below, once hwkern's own refusals have
     been asked, since one of them is answered by the constant trip: a
     hardware loop that mentions the pipeline's counter nowhere can count
     its trips in the counter's own register.  */
  /* The counted exits' software instances are PLACED into bundles with room
     by lms_place_counted_exit, which also counts what it could not
     place.  */
  lms_cex_placed_dec = lms_cex_placed_br = lms_cex_extra = 0;
  /* CT_PROLOG: N <= P, the exit is a prologue instance and nothing after it
     runs -- no kernel, no hardware loop.  CT_NOHW: T <= 1, the hardware loop
     would run zero or one trips, so none is issued and the exit-free copy
     runs once in straight line (T = 1) or not at all (T = 0).  A trip count
     shorter than the pipeline exits from the prologue and needs no guard; a
     hardware loop counted to one is only its overhead.  */
  if (lms_const_trip && doloop && site->trip > 0
      && (hwkern || site->kunroll == 1))
    {
      int ck = site->kunroll;
      int lk = nodes[mainep].exit_iter;
      HOST_WIDE_INT cp = lk - ck + 1, cn = site->trip;

      if (cp >= 0 && cn > cp)
	{
	  HOST_WIDE_INT cm = cn - cp;

	  ct_T = (int) ((cm - 1) / ck);
	  ct_R = (int) (cm - (HOST_WIDE_INT) ct_T * ck);
	  ct_live_iter = lk - ck + ct_R;
	  ctrip = true;
	  ct_nohw = hwkern && ct_T <= 1;
	  lms_dump (";; lvx cms:   const trip N=" HOST_WIDE_INT_PRINT_DEC
			" P=" HOST_WIDE_INT_PRINT_DEC " M="
			HOST_WIDE_INT_PRINT_DEC " T=%d R=%d: the loopback"
			" exits at iteration %d, %s%s\n", cn, cp, cm, ct_T, ct_R,
			ct_live_iter, hwkern ? "hwkern" : "relink",
			ct_nohw ? ", no hardware loop" : "");
	}
      else if (cp > 0 && kfirst > 0)
	{
	  /* The exit is the prologue's instance for iteration N - 1: emit
	     the prologue up to it, jump to its drain, and nothing else --
	     the kernel is never reached, so no hardware loop is set up.  */
	  ct_live_iter = (int) cn - 1;
	  ct_prolog = true;
	  ctrip = true;
	  hwkern = false;
	  lms_dump (";; lvx cms:   const trip N=" HOST_WIDE_INT_PRINT_DEC
			" <= P=" HOST_WIDE_INT_PRINT_DEC ": the loopback exits"
			" at prologue iteration %d, no kernel\n", cn, cp,
			ct_live_iter);
	}
      else
	lms_dump (";; lvx cms:   const trip N=" HOST_WIDE_INT_PRINT_DEC
		      " declined: P=" HOST_WIDE_INT_PRINT_DEC " kfirst=%d\n",
		      cn, cp, kfirst);
    }
  /* The counter's register, for that fallback: the one SETUP would read,
     found as SETUP finds it, and only when the range does not rotate.  */
  if (ctrip)
    {
      rtx cpat = PATTERN (seq[loopback]);
      rtx cnt = SET_DEST (XVECEXP (cpat, 0, 1));
      int cslot = lms_reg_index (cpat, &SET_DEST (XVECEXP (cpat, 0, 1)));
      bool cdly = false;
      lms_lrange_part *cg = lms_lrange_of (lr, loopback, cslot, &cdly);

      if (REG_P (cnt) && (!cg || cg->p2unroll == 1))
	ct_creg = cg ? lms_lrange_reg (cg, 0, cdly) : (int) REGNO (cnt);
    }

  /* The hardware loop's own blocks -- SETUP and the exit-free chain -- kept
     so the whole pipeline can be marked as built at the end.  */
  if (hwkern && kfirst == 0)
    {
      lms_dump (";; lvx cms:   hwkern declined: no prologue to set the"
		    " count up from, the kernel stays counted\n");
      hwkern = false;
    }
  if (hwkern)
    {
      unsigned HOST_WIDE_INT free_regs = ct_nohw ? 0 : avail;
      for (unsigned g = 0; g < lr.length (); g++)
	{
	  lms_lrange_part *q = lr[g];
	  for (int x = 0; x < q->p2unroll && x < LMS_MAX_KUNROLL; x++)
	    if (q->reg[x] >= 0 && q->reg[x] < 64)
	      for (int t = 0; t < MAX (q->nregs, 1) && q->reg[x] + t < 64; t++)
		free_regs &= ~((unsigned HOST_WIDE_INT) 1 << (q->reg[x] + t));
	}
      /* The reserved register first -- it is in AVAIL and no range holds it,
	 since the colouring never saw it; the search below is what finds one
	 when nothing was reserved.  */
      if (hwres >= 0 && hwres < 64 && ((free_regs >> hwres) & 1))
	hwreg = hwres;
      for (int r = 0; r < 64 && hwreg < 0; r++)
	if ((free_regs >> r) & 1)
	  {
	    hwreg = r;
	    break;
	  }
      /* Under a constant trip nothing in the hardware loop mentions the
	 pipeline's counter -- the prologue's decrements precede SETUP, SETUP
	 writes `hw = T' and reads nothing, the exit-free copy has no counted
	 instance, and the leftover's one exit zeroes it outside the loop --
	 so the counter's own register can count the trips when no other is
	 free.  */
      if (hwreg < 0 && ctrip && !ct_nohw && ct_creg >= 0)
	{
	  hwreg = ct_creg;
	  lms_dump (";; lvx cms:   hwkern: no free register for the trip"
			" count, the counter's own r%d serves under the"
			" constant trip\n", ct_creg);
	}
      /* The skeleton does not exist yet in a dry run; make_nodes lays the
	 last prologue node out before the kernel, so this is the backstop.  */
      edge ke = (kfirst > 0 && !ctx.dry
		 ? find_edge (blocks[kfirst - 1], blocks[kfirst]) : NULL);
      if ((hwreg < 0 && !ct_nohw)
	  || (!ctx.dry && (ke == NULL || !(ke->flags & EDGE_FALLTHRU))))
	{
	  lms_dump (";; lvx cms:   hwkern declined: %s, the kernel stays"
			" counted\n",
			hwreg < 0 ? "no free register for the trip count"
				  : "no fall-through into the kernel");
	  hwkern = false;
	}
    }
  /* Settled here: a demoted kernel is the counted one, whose exits must keep
     counting.  */
  if (ctrip && !hwkern && !ct_prolog && site->kunroll > 1)
    {
      ctrip = false;
      lms_dump (";; lvx cms:   const trip withdrawn: the kernel stays"
		    " counted\n");
    }
  if (hk)
    hk->const_trip = ctrip;

  return true;
}

/* WHICH NODES THE PIPELINER OWNS.  Only a kernel that loops in software
   -- the counted kernel, hwkern demoted -- keeps its group tags and so
   its bundles; the prologue, the leftover copy (the plan's kernel node
   under hwkern, run once) and every drain are left untagged for SCHED2,
   as the exit-free copy is.  Asked after the demotions, since hwkern's
   final value is what says whether the plan's kernel node loops.

   NOT A CHOICE, AND THE OTHER WAY ROUND DOES NOT WORK TODAY.  Owning the
   acyclic blocks as well -- which the plan could do, its dates being one
   schedule over the whole construction -- SPLITS PARALLEL GROUPS: the
   drains insert reconciliation copies among the replayed slots, an
   untagged insn starts its own bundle, and a group straddling one is
   broken apart, so a write and a read of the same group land in different
   bundles and the reader takes the new value.  Eight such splits in the
   gate's `pipe.c' alone; the group assertion catches them and nine of the
   thirteen gate programs stop there.  Two things would have to be built
   before that arm is usable: the inserted copies must carry groups of
   their own placed between, and sched2's finer resource model -- it alone
   models the GUARD/MASK prefixes and the slot they share -- must be
   matched here.

   The cost of leaving them to SCHED2 is that it schedules each as a fresh
   region, assuming every live-in is ready on entry, which a drain's are
   not: a drain replays the iterations in flight, so its live-ins are
   exactly the values a long-latency producer has not delivered yet.  LVX
   interlocks, so that is stalls and not wrong code.  The technique for
   fixing it without taking ownership is meld scheduling (Abraham, Kathail
   and Deitrich, IJPP 1998, 3.10 for the interlocked variant): propagate
   the latency constraints of a scheduled region to the boundaries of the
   regions that follow it.  */
static bool
lms_emit_owned_p (const lms_emit_ctx &ctx, int n)
{
  return ctx.nodes[n].kind == LMS_NODE_KERNEL && !ctx.hwkern;
}

static bool
lms_emit_pipeline_guards (lms_emit_ctx &ctx)
{
  auto &seq = ctx.seq;
  auto &lr = ctx.lr;
  auto &avail = ctx.avail;
  auto &why = ctx.why;
  auto &uguard = ctx.uguard;
  auto &hwkern = ctx.hwkern;
  auto &ctrip = ctx.ctrip;
  auto &ct_prolog = ctx.ct_prolog;
  auto &ct_live_iter = ctx.ct_live_iter;
  auto &hwreg = ctx.hwreg;
  auto &ugreg = ctx.ugreg;
  auto &ubidx = ctx.ubidx;
  auto &ubslot = ctx.ubslot;
  auto &ulimit_rtx = ctx.ulimit_rtx;

  /* THE UNFOLD'S GUARDS: WHAT THEY NEED, DECIDED BEFORE ANYTHING IS TOUCHED.
     Two forms.  Under a constant trip the exiting iteration is CT_LIVE_ITER
     and copies R .. u-1 of it are surplus, so their
     non-speculatable instances are simply not emitted (the STATIC form).
     Otherwise each such instance of a copy j >= 1 is predicated on
     `iv + j * step < limit', computed into one scratch register beside it
     (the DYNAMIC form): `g = iv - limit; g = g + j * step; GUARD (g < 0)'.
     IV is the collapsed base's name for the instance's iteration, read off
     the live range of the bump's own source operand, which is what every
     reference of that iteration reads too.

     The refusals here are those the admission check could not ask -- a free
     register, the exit-free copy having survived its own demotions -- and
     the one it did ask (lms_unfold_guard_feasible_p) re-asked on this
     body.  */
  ulimit_rtx = NULL_RTX;
  if (uguard)
    {
      *why = "the unfold's guard needs the exit-free copy, and hwkern was"
	     " declined";
      if (!hwkern && !ct_prolog)
	return false;
      if (!ctrip)
	{
	  unsigned HOST_WIDE_INT free_regs = avail;

	  *why = "the unfold's guard has no bound register";
	  if (lms_unfold_limitreg < 0 || lms_unfold_basereg < 0)
	    return false;
	  ulimit_rtx = gen_rtx_REG (Pmode, lms_unfold_limitreg);
	  /* THE FIRST READ OF THE INDUCTION VARIABLE IN BODY ORDER is what
	     holds its value at the start of the iteration, whether the
	     variable is a collapsed base (one bump, after the last copy) or a
	     replicated index (one increment per copy): every definition comes
	     after it.  Its live range, at the instance's iteration, names the
	     register the guard subtracts from.  */
	  lms_unfold_base_read (seq, &ubidx, &ubslot);
	  *why = "the unfold's guard cannot find a read of the base";
	  if (ubidx < 0 || ubslot < 0)
	    return false;
	  /* THE SCRATCH IS THE HARDWARE LOOP'S OWN COUNTER.
	     HW is written by SETUP, after the prologue, and is dead once the
	     hardware loop has run -- so it is free in every block a guard is
	     emitted in: the prologue (before SETUP), the leftover copy and the
	     drains (after the loop).  The pipeline's own counter would serve
	     only in the drains, since the prologue's and the leftover copy's
	     counted exits still read it.  No second register is needed; the
	     search below is the fallback for the shapes without a hardware
	     counter, which the static form covers in practice.  */
	  if (hwreg >= 0)
	    ugreg = hwreg;
	  else
	    {
	      for (unsigned g = 0; g < lr.length (); g++)
		{
		  lms_lrange_part *q = lr[g];
		  for (int x = 0; x < q->p2unroll && x < LMS_MAX_KUNROLL; x++)
		    if (q->reg[x] >= 0 && q->reg[x] < 64)
		      for (int t = 0; t < MAX (q->nregs, 1) && q->reg[x] + t < 64;
			   t++)
			free_regs &= ~((unsigned HOST_WIDE_INT) 1
				       << (q->reg[x] + t));
		}
	      free_regs &= ~((unsigned HOST_WIDE_INT) 1
			     << lms_unfold_limitreg);
	      for (int r = 0; r < 64 && ugreg < 0; r++)
		if ((free_regs >> r) & 1)
		  ugreg = r;
	    }
	  *why = "no free register for the unfold's guard";
	  if (ugreg < 0)
	    return false;
	}
      lms_dump (";; lvx cms:   unfold guards: %s form, R=%d live_iter=%d"
		    " scratch=r%d limit=r%d base=r%d bump=%d/%d step="
		    HOST_WIDE_INT_PRINT_DEC "\n",
		    ctrip ? "static" : "dynamic", lms_unfold_r,
		    ct_live_iter, ugreg, lms_unfold_limitreg,
		    lms_unfold_basereg, ubidx, ubslot, lms_unfold_step);
    }
  return true;
}

static bool
lms_emit_pipeline_scan (lms_emit_ctx &ctx)
{
  auto &site = ctx.site;
  auto &seq = ctx.seq;
  auto &slots = ctx.slots;
  auto &nodes = ctx.nodes;
  auto &why = ctx.why;
  auto &nnode = ctx.nnode;
  auto &loopback = ctx.loopback;
  auto &nse0 = ctx.nse0;
  auto &nsel = ctx.nsel;
  auto &nse0g = ctx.nse0g;
  auto &nse0u = ctx.nse0u;

  /* A SIDE EFFECT IN THE PROLOGUE IS NOT THE SAME AS A SPECULATED ONE.

     Refusing every store, call or volatile reference that lands in a prologue
     node, on the reading that "the prologue executes the early stages of
     iterations 0 .. nstages - 2 BEFORE any exit test has run, so every
     instruction it holds is speculated", would be wrong in both directions,
     and the CONTROL DEPENDENCE is what makes it wrong.

     WHAT ADMITS AN ITERATION.  Iteration 0 is admitted by ENTERING THE LOOP:
     the pipeline replaces the original loop and is reached only on the same
     condition, so iteration 0 always runs and nothing of it is speculated.
     Iteration l >= 1 is admitted by the loopback branch of iteration l - 1.

     AND THE GRAPH ALREADY ORDERS THAT.  LVX_ARC_CTRL_STORE is pushed from
     every branch to every store in the block that follows it, at theta = 1
     and -- for a store that precedes the branch in body order, which is the
     shape of every bottom-tested loop -- at omega = 1.  So

         sigma (store) - sigma (branch) >= 1 - II,

     and therefore, instance by instance,

         date (store, l) - date (branch, l - 1)
           = sigma (store) - sigma (branch) + II >= 1,

     STRICTLY after the branch that admits it.  The intra-cycle order
     (lms_slot_order) forces the terminator last in its cycle, so
     `strictly' is what is needed: a store sharing the branch's cycle would
     be emitted before it.  Every jump instance before ITER_SLOT is emitted
     as an early exit, so when that branch is taken the loop leaves for an
     epilogue and the store is never reached.

     So no prologue side effect is speculated, and a blanket refusal would
     refuse the thing the arc exists to make safe.

     WHAT IS DONE IS THE CHECK, not the assumption.  Each prologue side
     effect is asked whether its admitting instance precedes it, which is
     cheap, is decided on the plan, and refuses the loop if the arc is ever
     absent or the dates disagree -- rather than trusting that it is there.  */
  *why = "a prologue side effect precedes the branch that admits it";
  for (unsigned q = 0; q < slots.length (); q++)
    {
      int nd = slots[q].node;
      unsigned i = (unsigned) slots[q].insn;
      bool sideeff = false;

      if (nd < 0 || nd >= (int) nnode || i >= seq.length ())
	continue;
      if (nodes[nd].kind != LMS_NODE_PROLOGUE)
	continue;

      /* A CALL IS STILL REFUSED OUTRIGHT.  Loop eligibility declines a body
	 holding one, so this is unreachable; it is kept because `admitted by
	 its branch' says nothing about a call's other effects.  */
      if (CALL_P (seq[i]))
	{
	  *why = "the prologue would speculate a call";
	  return false;
	}

      /* THE SAME DETECTION THE ARC BUILDER USED, so that what is checked here
	 is what was constrained there.  A MEM in a pattern with no single_set
	 is the case neither can read precisely, and stays a side effect.  */
      if (lvx_mem_write_insn_p (seq[i]) || volatile_insn_p (PATTERN (seq[i])))
	sideeff = true;
      else
	{
	  subrtx_iterator::array_type array;
	  rtx pat = PATTERN (seq[i]);
	  rtx set = single_set (seq[i]);

	  FOR_EACH_SUBRTX (it, array, pat, NONCONST)
	    if (MEM_P (*it) && (!set || *it == SET_DEST (set)))
	      {
		sideeff = true;
		break;
	      }
	}
      if (!sideeff)
	continue;

      /* Iteration 0 is admitted by ENTERING the loop -- but only where
	 entering means the body runs once, which site.entry_admits records
	 and explains.  Where it does not, the side effect would be
	 speculated, and it is refused.  */
      if (slots[q].iter <= 0)
	{
	  /* GUARDED BY AN EARLIER EXIT OF ITS OWN ITERATION.

	     ENTRY_ADMITS is sufficient, not necessary; the iteration >= 1 case
	     below asks the sharper question, whether the admitting branch is
	     actually emitted ahead of the side effect.  Asked here too, the
	     answer is often yes: a side effect downstream of an early exit of
	     the SAME iteration is guarded by that exit exactly as the original
	     program guarded it.

	     That rests on the emission:
	     `prev_exit = JUMP_P (seq[i])' ends a plan node at every jump
	     instance, so the exit and anything after it land in DIFFERENT
	     blocks; each early exit is paired with its own epilogue node by
	     (exit_date, exit_iter, exit_insn); and that epilogue's block is
	     redirected with `redirect_edge_and_branch_force' to
	     `lms_jump_exit_dest', the destination the original jump had.
	     So the branch really is emitted as a branch out, and a later node
	     is on its fall-through path.

	     The epilogue pairing is required rather than JUMP_P alone: a jump
	     with no early-exit epilogue is not emitted as an exit here (the
	     drain emits it as the straight line it is), and would guard
	     nothing.  */
	  bool guarded = false;

	  for (unsigned r = 0; r < q && !guarded; r++)
	    {
	      unsigned j = (unsigned) slots[r].insn;

	      if (slots[r].iter != slots[q].iter
		  || j >= seq.length () || !JUMP_P (seq[j]))
		continue;
	      for (unsigned e = 0; e < nnode; e++)
		if (nodes[e].kind == LMS_NODE_EPILOGUE
		    && !nodes[e].main_epilogue
		    && nodes[e].exit_date == slots[r].date
		    && nodes[e].exit_iter == slots[r].iter
		    && nodes[e].exit_insn == (int) j)
		  {
		    guarded = true;
		    break;
		  }
	    }
	  if (guarded)
	    {
	      nse0g++;
	      lms_dump (";; lvx cms:   prologue iter0 side effect insn=%u"
			    " date=%d guarded by an earlier exit\n", i,
			    slots[q].date);
	      continue;
	    }

	  /* NO BRANCH OF ITS ITERATION PRECEDES IT, SO ENTERING IS THE GUARD.

	     ENTRY_ADMITS asks whether the body runs TO COMPLETION once per
	     entry.  That is the right question for a side effect some branch of
	     the body governs, and it is the WRONG one -- strictly too strong --
	     for one that no branch governs: a slot with no jump before it in the
	     body's program order is performed by every iteration that BEGINS,
	     and iteration 0 begins exactly when the loop is entered.

	     The prologue is where that becomes exact rather than plausible.
	     lms_make_nodes puts every prologue block on
	     `split_edge (find_edge (preheader, header))', so control reaches the
	     prologue on precisely the paths that reached the header.  Performing
	     iteration 0's ungoverned side effect there is therefore not
	     speculation: it is the same unconditional execution loop entry
	     already performed.

	     PROGRAM ORDER IS THE TEST, not the schedule's.  SEQ is ONE body copy
	     -- lms_build_plan replicates it for KUNROLL -- so `no jump below
	     I' is a per-iteration statement, and an insn in a later unrolled copy
	     still has the earlier copy's jumps before it and is refused.  With
	     JOINS refused at admission the body is a chain with exits off it, so
	     program order IS dominance order and no earlier branch means no
	     branch at all.

	     AND THE SKIP DIRECTION NEEDS NO SEPARATE TEST, because the scan above
	     has already consumed it.  The worry is the mirror of speculation: an
	     exit emitted BEFORE a store the original performed unconditionally
	     would LOSE the effect rather than speculate it.  But an earlier
	     same-iteration jump paired with its own epilogue is exactly what
	     GUARDED matched, so reaching here means every earlier jump of this
	     iteration is unpaired -- and an unpaired jump is emitted as the
	     straight line it is, which guards nothing and therefore skips
	     nothing.

	     The typical shape is a store at the head of the body with an early
	     exit AFTER it, which cannot make it conditional.  */
	  {
	    bool governed = false;

	    for (unsigned j = 0; j < i && !governed; j++)
	      if (JUMP_P (seq[j]))
		governed = true;
	    if (!governed)
	      {
		nse0u++;
		lms_dump (";; lvx cms:   prologue iter0 side effect insn=%u"
			      " date=%d ungoverned, entering performs it\n", i,
			      slots[q].date);
		continue;
	      }
	  }

	  if (!site->entry_admits)
	    {
	      *why = "the prologue would speculate iteration 0's side effect";
	      lms_dump (";; lvx cms:   prologue iter0 side effect insn=%u"
			    " date=%d, entry does not admit it\n", i,
			    slots[q].date);
	      return false;
	    }
	  nse0++;
	  continue;
	}
      nsel++;

      /* Otherwise the loopback instance of the previous iteration must be
	 emitted strictly earlier.  */
      {
	int admit = -1;

	for (unsigned r = 0; r < slots.length (); r++)
	  if (slots[r].insn == loopback
	      && slots[r].iter == slots[q].iter - 1
	      && (admit < 0 || slots[r].date < admit))
	    admit = slots[r].date;
	if (admit < 0 || admit >= slots[q].date)
	  {
	    lms_dump (";; lvx cms:   prologue side effect insn=%u iter=%d"
			  " date=%d admit=%d\n", i, slots[q].iter,
			  slots[q].date, admit);
	    return false;
	  }
      }
    }

  /* How many prologue side effects each kind of admission covered.  A zero
     NSEL means the iteration >= 1 case was not exercised, which is worth
     knowing about a path that is trusted to the arc.  */
  lms_dump (";; lvx cms:   prologue sideeffects iter0=%d iter0guarded=%d"
		" iter0ungoverned=%d iterN=%d\n", nse0, nse0g, nse0u, nsel);
  return true;
}

static bool
lms_emit_pipeline_refusals (lms_emit_ctx &ctx)
{
  auto &site = ctx.site;
  auto &seq = ctx.seq;
  auto &slots = ctx.slots;
  auto &nodes = ctx.nodes;
  auto &blocks = ctx.blocks;
  auto &lr = ctx.lr;
  auto &why = ctx.why;
  auto &nnode = ctx.nnode;
  auto &loopback = ctx.loopback;
  auto &tail = ctx.tail;

  /* THE EPILOGUES LEAVE THE CHAIN FIRST, before any insn is emitted: once
     they are redirected the chain no longer reaches the header, so nothing
     that follows can be confused by a fall-through into the old body.
     `redirect_edge_and_branch_force' is the entry that will create the jump a
     fall-through block has not got -- `redirect_edge_and_branch' refuses a
     fall-through outright, which is the distinction make_nodes' note
     records.  */
  /* THE LIVE-OUT COPIES' STRUCTURAL REFUSALS, DECIDED BEFORE ANYTHING IS
     MUTATED.

     The copies themselves are emitted after the slot loop, which is where
     they belong -- they go at the end of each drain.  Their REFUSALS do not:
     a `return false' from there happens with the pipeline already written
     into the blocks, a refusal that has already mutated the CFG.

     AND "BEFORE EMISSION" IS NOT EARLY ENOUGH EITHER.  The first mutation is
     the epilogue redirection below, not the slot loop: a refusal placed
     between the two still leaves every drain redirected to a loop exit it
     will now never reach, so the half-emitted loop runs a kernel whose drain
     never materialises and loses its last iterations.  So this sits ahead
     of the redirection, and anything else that refuses on a property of the
     LIVE RANGES belongs here with it.

     So every refusal that is a property of the LIVE RANGES rather than of the
     emission is taken here.  What remains late is the parallel copy's own
     sequentialisation and the recognition of a hard-register move, and those
     are noted at their site.  */
  for (unsigned g = 0; g < lr.length (); g++)
    {
      lms_lrange_part *q = lr[g];

      if (q->effects.is_empty () || !q->exit_live
	  || lms_lrange_root (lr, (int) g) != (int) g
	  || !q->effects[0].is_def)
	continue;
      /* A TUPLE IS NOT REFUSED: a tuple copy IS the parallel
	 copy of its component registers, so it is decomposed into them and
	 the register-level sequentialisation does the rest.  */
      *why = "a live-out range's definition has no operand";
      if (q->effects[0].insn >= seq.length ()
	  || !lms_reg_at (&PATTERN (seq[q->effects[0].insn]),
			      q->effects[0].slot))
	return false;
    }

  /* NOTHING MAY FOLLOW A PATH'S TERMINATOR, DECIDED BEFORE ANYTHING IS
     MUTATED.

     A path node becomes one basic block and GCC gives a block ONE terminator,
     at the end.  So if any slot is emitted after this node's jump, the result
     is a jump inside a basic block, which the RTL verifier rejects ("flow
     control insn inside a basic block").

     THE CONDITION IS NOT TWO BRANCHES IN A CYCLE, even when two jumps share a
     date.  The node carries ONE jump slot and the blocked slot is an
     ORDINARY instruction: a node spans a range of dates, lms_slot_order
     puts the terminator last only WITHIN A CYCLE, and an ordinary slot at a
     later date in the same node therefore follows it.  Two branches in one
     cycle is a real and separate question -- the architecture allows it, BCU
     availability being 2 and BCU0 resolving first -- but it is not what this
     refuses.

     SO THE TEST IS THE EMITTER'S OWN: walk the order emission will walk, and
     refuse if any slot follows a jump on its node.  Asking
     lms_slot_order here rather than reasoning about dates means the check
     cannot drift from the order it is checking.

     AND IT IS TAKEN HERE rather than inside the emit loop: by then the
     epilogues are redirected and part of the pipeline is written into the
     blocks, so a refusal leaves a half-built loop -- a WRONG ANSWER rather
     than a declined one.  Everything below this line mutates; this is the
     last place to say no.  */
  {
    auto_vec<int> probe_order;
    auto_vec<bool> closed;

    *why = "a cycle's reads and writes cannot be linearised";
    if (!lms_slot_order (seq, slots, lr, loopback, probe_order, NULL,
			     nodes))
      return false;

    auto_vec<int> closedby, closedat;

    closed.safe_grow_cleared (nnode);
    closedby.safe_grow_cleared (nnode);
    closedat.safe_grow_cleared (nnode);
    for (unsigned k = 0; k < nnode; k++)
      closedby[k] = closedat[k] = -1;
    for (unsigned oq = 0; oq < probe_order.length (); oq++)
      {
	unsigned q = (unsigned) probe_order[oq];
	int nd = slots[q].node;
	unsigned i = (unsigned) slots[q].insn;

	if (nd < 0 || nd >= (int) nnode || i >= seq.length ())
	  continue;
	*why = "a slot follows its own path's terminator";
	if (closed[nd])
	  {
	    /* WHICH slot followed WHICH terminator, and on what node.  The
	       node boundaries were assigned by the plan walk in (date, iter)
	       order; this check walks lms_slot_order, the order emission
	       uses.  Where the two disagree a slot can land after its own
	       node's jump, and only the pair tells which it was.  */
	    lms_dump (";; lvx cms:   TWOTERM node=%d kind=%d blocked"
			  " insn=%u date=%d iter=%d jmp=%d, closed by insn=%d"
			  " date=%d\n", nd, (int) nodes[nd].kind, i,
			  slots[q].date, slots[q].iter,
			  JUMP_P (seq[i]) ? 1 : 0, closedby[nd], closedat[nd]);
	    return false;
	  }
	if (JUMP_P (seq[i]))
	  {
	    closed[nd] = true;
	    closedby[nd] = (int) i;
	    closedat[nd] = slots[q].date;
	  }
      }
  }

  *why = "cannot redirect an epilogue to the loop exit";
  for (unsigned k = 0; k < nnode; k++)
    {
      /* EACH DRAIN ENDS WHERE ITS OWN EXIT WENT.  SITE->EXIT_DEST, the
	 latch's out-of-loop successor, is right only while there is one exit.
	 A drain for a jump that left the loop elsewhere has to arrive where
	 that jump went; the MAIN epilogue is the ITER_SLOT fall-out and does
	 belong to the latch.  */
      basic_block dest = site->exit_dest;

      if (nodes[k].kind != LMS_NODE_EPILOGUE)
	continue;
      if (!nodes[k].main_epilogue && nodes[k].exit_insn >= 0
	  && nodes[k].exit_insn < (int) seq.length ())
	{
	  dest = lms_jump_exit_dest (site, seq[nodes[k].exit_insn]);
	  if (!dest)
	    return false;
	}
      if (!single_succ_p (blocks[k]))
	return false;
      if (single_succ (blocks[k]) == dest)
	continue;
      /* The return value is the block this had to SPLIT, and null on the
	 ordinary path -- so testing it for failure would fail on success.
	 The function asserts rather than returning on a redirect it cannot
	 do, which is why there is nothing to test.  */
      redirect_edge_and_branch_force (single_succ_edge (blocks[k]), dest);
    }

  /* EMIT.  The slot list is already in (date, iteration, order), which is the
     order the instructions have to appear in, so this is one pass with no
     sorting and no per-block bookkeeping beyond where the last insn went.  */
  for (unsigned k = 0; k < nnode; k++)
    tail.safe_push (NULL);

  /* The order the slots are emitted in: reads before writes within a cycle,
     the terminator last.  Asked again here rather than passed in, so the
     emission cannot be handed an order computed from a different
     assignment.  */

  *why = "a cycle's reads and writes cannot be linearised";
  return true;
}

/* Floor division, for dates that may precede iteration 0's.  */

static int
lms_floordiv (int a, int b)
{
  return a >= 0 ? a / b : -((-a + b - 1) / b);
}

/* INDUCTIVE RELAXATION AT EMISSION: HOW FAR A RELAXED READ IS FROM THE
   INSTANCE IT SEES.

   The induction is a single register updated in place by its bump (see
   lms_build_graph), so at the read's date it holds the value of the latest
   bump issued before that date on the path the read is emitted on.  Bump
   instance J leaves v0 + (J + 1) * DELTA in it, J = -1 standing for the
   entry value.  The read of iteration K wanted the bump of iteration
   K - OMEGA, so its displacement must move by (K - OMEGA - J) * DELTA.

   Which bumps have issued is a question about the path.  In a prologue or
   kernel node the instances run in date order, so every bump dated before
   the read has.  In a drain, the prologue and kernel ran up to the exit's
   date and then only the drain's own slots: the bumps dated at or before
   the exit, and those of the drain dated before the read.

   *STEPS gets K - OMEGA - J.  False when the bump or the interval cannot be
   found, which the precheck turns into a refusal.  */

static bool
lms_relax_steps (const auto_vec<rtx_insn *> &seq,
		     const auto_vec<lms_slot> &slots,
		     const auto_vec<lms_node> &nodes, unsigned q,
		     const lms_relax_use *u, int *steps)
{
  int bidx = -1, d0 = -1, d1 = -1;

  for (unsigned z = 0; z < seq.length () && bidx < 0; z++)
    if (seq[z] == u->bump)
      bidx = (int) z;
  for (unsigned z = 0; z < slots.length () && bidx >= 0; z++)
    if (slots[z].insn == bidx && slots[z].iter == 0)
      d0 = slots[z].date;
    else if (slots[z].insn == bidx && slots[z].iter == 1)
      d1 = slots[z].date;
  if (bidx < 0 || d0 < 0 || d1 <= d0)
    return false;

  int ii = d1 - d0, t = slots[q].date, nd = slots[q].node;
  int j = lms_floordiv (t - 1 - d0, ii);

  if (nodes[nd].kind == LMS_NODE_EPILOGUE)
    {
      j = MIN (j, lms_floordiv (nodes[nd].exit_date - d0, ii));
      for (unsigned z = 0; z < slots.length (); z++)
	if (slots[z].node == nd && slots[z].insn == bidx
	    && slots[z].date < t && slots[z].iter > j)
	  j = slots[z].iter;
    }
  j = MAX (j, -1);
  *steps = slots[q].iter - u->omega - j;
  return true;
}

/* The relaxed read of slot Q's insn, if it has one.  The base of its one
   memory reference is the only operand that can be relaxed.  */

static const lms_relax_use *
lms_relax_of (rtx_insn *insn)
{
  rtx *mloc;
  HOST_WIDE_INT disp;
  rtx base;

  if (!lms_relax_any () || !NONDEBUG_INSN_P (insn))
    return NULL;
  mloc = NULL;
  {
    subrtx_ptr_iterator::array_type array;
    FOR_EACH_SUBRTX_PTR (iter, array, &PATTERN (insn), NONCONST)
      if (MEM_P (**iter))
	{
	  mloc = *iter;
	  break;
	}
  }
  if (!mloc)
    return NULL;
  base = lvx_split_plus_const (XEXP (*mloc, 0), &disp);
  if (!REG_P (base))
    return NULL;
  /* The base REG's own location, which is what the operand index walks
     to: the address itself, or the first operand of its PLUS.  */
  rtx *bloc = (REG_P (XEXP (*mloc, 0)) ? &XEXP (*mloc, 0)
	       : GET_CODE (XEXP (*mloc, 0)) == PLUS
		 && REG_P (XEXP (XEXP (*mloc, 0), 0))
	       ? &XEXP (XEXP (*mloc, 0), 0) : NULL);
  if (!bloc)
    return NULL;
  return lms_relax_lookup (insn, lms_reg_index (PATTERN (insn), bloc));
}

/* Apply the adjustment to C, the renamed copy emitted for slot Q.  The
   register is already right -- the induction has one name and the renaming
   wrote it -- so only the displacement moves.  */

bool
lms_relax_fix_insn (const auto_vec<rtx_insn *> &seq,
			const auto_vec<lms_slot> &slots,
			const auto_vec<lms_node> &nodes, unsigned q,
			rtx_insn *c, const char **why)
{
  const lms_relax_use *u = lms_relax_of (seq[slots[q].insn]);
  int steps;
  rtx *mloc = NULL;
  HOST_WIDE_INT disp;
  rtx base;

  if (!u)
    return true;
  *why = "a relaxed read's instance cannot be found";
  if (!lms_relax_steps (seq, slots, nodes, q, u, &steps))
    return false;
  /* The bounding arcs promise this; lms_relax_precheck asked it of the
     plan before the CFG was touched, so reaching it is a disagreement.  */
  *why = "a relaxed read is farther than LMS_MAX_OVERLAP from its instance";
  if (steps > LMS_MAX_OVERLAP || steps < -LMS_MAX_OVERLAP)
    return false;
  if (steps == 0)
    return true;
  {
    subrtx_ptr_iterator::array_type array;
    FOR_EACH_SUBRTX_PTR (iter, array, &PATTERN (c), NONCONST)
      if (MEM_P (**iter))
	{
	  mloc = *iter;
	  break;
	}
  }
  *why = "the relaxed read's displacement does not recognise";
  if (!mloc)
    return false;
  base = lvx_split_plus_const (XEXP (*mloc, 0), &disp);
  return validate_change (c, &XEXP (*mloc, 0),
			  plus_constant (Pmode, base,
					 disp + (HOST_WIDE_INT) steps
						* u->delta),
			  0);
}

/* ASKED OF THE PLAN BEFORE make_nodes: every relaxed read finds its
   instance within LMS_MAX_OVERLAP, and the induction it reads came out of
   the colouring with one name.  *NRELAX_OUT counts the relaxed instances
   in the plan, *NMOVED_OUT those whose displacement the emission moves.  The second is what the emission's rule
   rests on, and the colouring is free to expand a range however short, so
   it is checked rather than assumed.  */

bool
lms_relax_precheck (const auto_vec<rtx_insn *> &seq,
			const auto_vec<lms_slot> &slots,
			const auto_vec<lms_node> &nodes,
			const auto_vec<lms_lrange_part *> &lr,
			int *nrelax_out, int *nmoved_out, const char **why)
{
  int nrelax = 0, nmoved = 0;

  *nrelax_out = *nmoved_out = 0;
  if (!lms_relax_any ())
    return true;
  for (unsigned i = 0; i < seq.length (); i++)
    {
      const lms_relax_use *u = lms_relax_of (seq[i]);
      bool dly = false;
      lms_lrange_part *g;

      if (!u)
	continue;
      g = lms_lrange_of (lr, i, u->slot, &dly, NULL);
      *why = "a relaxed induction has more than one name";
      if (!g || g->p2unroll != 1)
	return false;
    }
  for (unsigned q = 0; q < slots.length (); q++)
    {
      const lms_relax_use *u;
      int steps;

      if (slots[q].insn < 0 || (unsigned) slots[q].insn >= seq.length ())
	continue;
      u = lms_relax_of (seq[slots[q].insn]);
      if (!u)
	continue;
      *why = "a relaxed read's instance cannot be found";
      if (!lms_relax_steps (seq, slots, nodes, q, u, &steps))
	return false;
      *why = "a relaxed read is farther than LMS_MAX_OVERLAP from its"
	     " instance";
      if (steps > LMS_MAX_OVERLAP || steps < -LMS_MAX_OVERLAP)
	return false;
      nrelax++;
      nmoved += (steps != 0);
    }
  *nrelax_out = nrelax;
  *nmoved_out = nmoved;
  return true;
}

/* THE BASE A GUARDED INSTANCE CAN READ, for the unfold's dynamic guard.

   The guard wants base(k), the induction value at the start of the slot's
   iteration K -- but the guard is not in the dependence graph, so nothing
   kept the instance after the bump that defines base(k), nor before the
   bump that overwrites it.  symm's init_array scheduled its copies at dates
   2..8 of a body whose bump is at 19: every instance read a base from the
   wrong iteration, iteration 1 a register not yet written, and the guards
   switched real copies off.

   So take the instance J of the base that IS live at the slot's date, and
   correct it by the trips between: base(k) = value(J) + (K - 1 - J) * U *
   STEP.  The value defined at iteration J holds from its bump + 1 to the
   range's last date, shifted by J * II; the entry value (J = -1) up to that
   last date shifted back one period.  J may exceed K - 1 -- a later value
   corrected back is as good -- provided its bump has executed by the date:
   in the prologue and the kernel every instance dated earlier has, in a
   drain only those issued before the exit or of an iteration it completes.

   The correction needs the per-trip advance, summed over the body: a
   collapsed base has one bump of U * STEP, a replicated index one of STEP
   per copy, and only the last of those is in this range.  Any write of the
   base that is not an increment makes it unknowable.

   BG is the live range of the base's first read, which must be a delayed
   read.  *BNAME gets the register, *BSHIFT what to add to it; false when no
   instance of the base is live at the date.  Shared by
   lms_unfold_guard_precheck, before lms_make_nodes touches the CFG, and by
   the emission walk, which builds the guard from the answer.  */

bool
lms_unfold_guard_base (const auto_vec<rtx_insn *> &seq,
			   const auto_vec<lms_slot> &slots,
			   const auto_vec<lms_node> &nodes,
			   const auto_vec<lms_lrange_part *> &lr,
			   unsigned q, lms_lrange_part *bg, int ubidx,
			   int *bname, HOST_WIDE_INT *bshift)
{
  int d0 = -1, d1 = -1, bump = -1, bdate = -1, nbump = 0;
  HOST_WIDE_INT binc = 0, tsum = 0;
  HOST_WIDE_INT trip_step
    = (HOST_WIDE_INT) lms_unfold_factor * lms_unfold_step;
  bool allinc = (lms_unfold_basereg >= 0);
  rtx breg = allinc ? gen_rtx_REG (Pmode, lms_unfold_basereg) : NULL_RTX;

  *bname = -1;
  *bshift = 0;
  for (unsigned z = 0; z < slots.length (); z++)
    if (slots[z].insn == ubidx && slots[z].iter == 0)
      d0 = slots[z].date;
    else if (slots[z].insn == ubidx && slots[z].iter == 1)
      d1 = slots[z].date;
  /* The bump may be in another part of the same live range: a
     read-modify-write joins the parts rather than opening one.  */
  for (unsigned p = 0; p < lr.length (); p++)
    if (lr[p]->parent == bg->parent)
      for (unsigned e = 0; e < lr[p]->effects.length (); e++)
	if (lr[p]->effects[e].is_def)
	  {
	    nbump++;
	    if (lms_regno_increment_p (seq[lr[p]->effects[e].insn],
					   lr[p]->regno, &binc))
	      bump = (int) lr[p]->effects[e].insn;
	  }
  for (unsigned z = 0; bump >= 0 && z < slots.length (); z++)
    if (slots[z].insn == bump && slots[z].iter == 0)
      bdate = slots[z].date;
  for (unsigned z = 0; allinc && z < seq.length (); z++)
    {
      HOST_WIDE_INT c;

      if (!NONDEBUG_INSN_P (seq[z]) || !reg_set_p (breg, seq[z]))
	continue;
      if (lms_regno_increment_p (seq[z], (unsigned) lms_unfold_basereg, &c))
	tsum += c;
      else
	allinc = false;
    }
  int ii = d1 - d0;
  if (d0 < 0 || ii <= 0 || nbump != 1 || bump < 0 || bdate < 0 || !allinc
      || tsum != trip_step)
    return false;

  int k = slots[q].iter, date = slots[q].date, nd = slots[q].node;
  int jmax = (date - bdate - 1 >= 0 ? (date - bdate - 1) / ii : -1);
  bool drain = (nodes[nd].kind == LMS_NODE_EPILOGUE);

  for (int j = jmax; j >= -1; j--)
    {
      int lo = (j < 0 ? INT_MIN : bdate + 1 + j * ii);
      int hi = bg->last_date + j * ii;

      if (j >= 0 && drain && j > nodes[nd].exit_iter
	  && bdate + j * ii > nodes[nd].exit_date)
	continue;
      if (date >= lo && date <= hi)
	{
	  *bname = lms_lrange_reg (bg, j + 1, true);
	  *bshift = (HOST_WIDE_INT) (k - 1 - j) * trip_step;
	  return true;
	}
      if (date > hi)
	break;
    }
  return false;
}

/* Is INSN a copy the run-time unfold guards?  A surplus-capable copy (not
   the first) that cannot simply be speculated.  Asked by the walk that
   wraps it, by the precheck that finds its base, and by the live-range
   build that keeps that base live for it -- one predicate, so the three
   cannot disagree about which instances need one.  */

bool
lms_unfold_guarded_p (rtx_insn *insn)
{
  return lms_unfold_copy_of (insn) >= 1 && !lvx_speculatable_p (insn);
}

/* THE FIRST READ OF THE INDUCTION VARIABLE IN BODY ORDER, which holds its
   value at the start of the iteration whether the variable is a collapsed
   base or a replicated index: every definition comes after it.  *UBIDX its
   index in SEQ, *UBSLOT the operand; false if the body has none.  */

bool
lms_unfold_base_read (const auto_vec<rtx_insn *> &seq, int *ubidx,
			  int *ubslot)
{
  *ubidx = *ubslot = -1;
  for (unsigned z = 0; z < seq.length () && *ubidx < 0; z++)
    {
      HOST_WIDE_INT c;
      rtx *loc = NULL;

      if (!NONDEBUG_INSN_P (seq[z])
	  || !refers_to_regno_p ((unsigned) lms_unfold_basereg,
				 (unsigned) lms_unfold_basereg + 1,
				 PATTERN (seq[z]), NULL))
	continue;
      if (lms_regno_increment_p (seq[z], (unsigned) lms_unfold_basereg, &c))
	loc = &XEXP (SET_SRC (PATTERN (seq[z])), 0);
      else
	{
	  subrtx_ptr_iterator::array_type array;
	  FOR_EACH_SUBRTX_PTR (iter, array, &PATTERN (seq[z]), NONCONST)
	    if (REG_P (**iter) && REGNO (**iter) == (unsigned) lms_unfold_basereg)
	      { loc = *iter; break; }
	}
      if (loc)
	{
	  *ubidx = (int) z;
	  *ubslot = lms_reg_index (PATTERN (seq[z]), loc);
	}
    }
  return *ubidx >= 0 && *ubslot >= 0;
}

/* REFUSE AN UNREADABLE GUARD BEFORE THE CFG IS TOUCHED.  A run-time trip
   (lms_unfold_rem == 2) is always guarded in the dynamic form, and every
   guarded instance needs a live base (lms_unfold_guard_base).  The emission
   walk finds out too, but by then lms_make_nodes has split the preheader
   edge and built blocks, and a refusal there left the partial prologue and
   a LOOPDO naming a deleted label behind -- symm failed to link.  Asked
   here, a refusal is an ordinary one, and the caller rolls the unfold back.
   A constant trip normally takes the static form, which reads no base; when
   it falls back to the dynamic one the walk's check is the backstop.  */

bool
lms_unfold_guard_precheck (const auto_vec<rtx_insn *> &seq,
			       const auto_vec<lms_slot> &slots,
			       const auto_vec<lms_node> &nodes,
			       const auto_vec<lms_lrange_part *> &lr,
			       int *nbad_out)
{
  int ubidx, ubslot, nbad = 0;
  bool bdly = false;
  lms_lrange_part *bg;

  *nbad_out = 0;
  if (!lms_unfold_did || lms_unfold_rem != 2 || lms_unfold_basereg < 0)
    return true;
  if (!lms_unfold_base_read (seq, &ubidx, &ubslot))
    return true;		/* the walk refuses it by name */
  bg = lms_lrange_of (lr, (unsigned) ubidx, ubslot, &bdly, NULL, NULL);
  if (!bg || !bdly)
    return true;
  for (unsigned q = 0; q < slots.length (); q++)
    {
      int i = slots[q].insn;
      int bname;
      HOST_WIDE_INT bshift;

      if (i < 0 || (unsigned) i >= seq.length ()
	  || !lms_unfold_guarded_p (seq[i]))
	continue;
      if (!lms_unfold_guard_base (seq, slots, nodes, lr, q, bg, ubidx,
				      &bname, &bshift))
	nbad++;
    }
  *nbad_out = nbad;
  return nbad == 0;
}

/* THE WAIT A DRAIN INHERITS, COUNTED RATHER THAN GUESSED, AND HANDED TO THE
   MELD MODULE.

   A drain is left to SCHED2 (lms_emit_owned_p), which schedules it as a fresh
   region and assumes every live-in is ready on entry.  A drain's live-ins are
   exactly the values the iterations in flight have not delivered: the exit is
   taken at the plan's date E, a producer issued at date d is ready at d + its
   latency, and a consumer SCHED2 puts in the drain's first cycle waits
   d + latency - E - the taken branch's own delivery - the anchor's own cycle.
   That difference is the exposure, and it is an UPPER bound on the stall,
   reached when the consumer is placed first.

   THAT IS ALL THIS FUNCTION KNOWS.  How the residual is carried to SCHED2 --
   the anchor insn, why it is a pass-through definition and not a clobber, why
   it occupies a whole bundle, when it is emitted and when it is deleted -- is
   lvx-meld.cc's, and is documented once, in lvx-meld.h.  This half computes
   the number and hands it over; the pipeliner is one producer of meld
   constraints and the mechanism is not its.

   The split is not tidiness.  The two halves used to sit in this file and in
   lvx.cc, ten thousand lines apart, each carrying its own copy of the design
   note -- and when the clobber became a pass-through definition BOTH copies
   were left describing the clobber, including the reasoning that had just
   been shown to be the bug.  A fact kept in two places goes stale in at least
   one.

   Reported per loop so that `is meld scheduling worth building here'
   (Abraham, Kathail and Deitrich, IJPP 1998) has a number rather than an
   argument.  Probe only, and quadratic in the slots, which is why.  */

static void
lms_drain_wait_report (const lms_emit_ctx &ctx, class loop *loop)
{
  int ndrain = 0, nval = 0, maxw = 0, sumw = 0, nleft = 0;

  for (unsigned n = 0; n < ctx.nnode; n++)
    {
      int E = ctx.nodes[n].exit_date;
      auto_vec<int> regs, waits;

      /* THE DRAINS, AND THE LEFTOVER COPY.  Under a hardware loop the plan's
	 KERNEL node is not a kernel: it is the leftover copy, run at most once
	 after the exit-free copy, carrying the leftover iterations and the
	 exits that end them (lms_emit_owned_p says the same thing from the
	 ownership side).  It runs with iterations still in flight, exactly as
	 a drain does, and it was the one post-kernel block getting no dangle
	 -- which matters because a surplus peeled into it would then be
	 scheduled by SCHED2 with no knowledge of the kernel's latencies.

	 THE LEFTOVER IS NEVER SKIPPED, so a dangle recorded on it is always
	 reached: R = M - T * K lies in [1, K] and is never zero, which is why
	 that copy needs no guard.  What CAN vanish is the exit-free copy
	 before it -- T = (M - 1) div K is zero when the loop is short, and the
	 prologue then falls straight into the leftover.  For a run-time trip
	 that is not a compile-time fact: the same code serves both, and a
	 LOOPDO whose count is zero skips its body.

	 WHICH WAY THAT CUTS, and here the MAX is the relevant discipline --
	 the opposite of the per-consumer MIN below, for a different reason.
	 With T > 0 the producer is the exit-free copy's LAST trip, immediately
	 before the leftover, so the residual is LARGE; with T = 0 it is in the
	 prologue, several stages back, so more time has elapsed and the
	 residual is SMALLER.  T > 0 is therefore both the larger wait and the
	 common case -- skipping the kernel needs a loop short enough that
	 (M - 1) div K is zero -- so carrying the T = 0 value would under-charge
	 every ordinary execution and stall it, which costs far more than
	 over-charging the rare short loop.

	 THE WALK BELOW ALREADY DOES THIS: it takes the LATEST producer of R
	 outside the node, which under a hardware loop is the exit-free copy's,
	 not the prologue's.  So the T > 0 answer is what is carried and the
	 short-loop case is over-charged by construction.  The MIN further down
	 is a different question -- the smallest requirement across the several
	 CONSUMERS of one register, where over-charging one to help another is
	 the loss being avoided.  */
      if (ctx.nodes[n].kind != LMS_NODE_EPILOGUE
	  && !(ctx.nodes[n].kind == LMS_NODE_KERNEL && ctx.hwkern))
	continue;
      if (ctx.nodes[n].kind == LMS_NODE_KERNEL)
	nleft++;
      ndrain++;
      for (unsigned z = 0; z < ctx.slots.length (); z++)
	{
	  df_ref use;
	  rtx_insn *c;

	  if (ctx.slots[z].node != (int) n
	      || ctx.slots[z].insn < 0
	      || (unsigned) ctx.slots[z].insn >= ctx.seq.length ())
	    continue;
	  c = ctx.seq[ctx.slots[z].insn];
	  if (!NONDEBUG_INSN_P (c))
	    continue;
	  FOR_EACH_INSN_USE (use, c)
	    {
	      unsigned r = DF_REF_REGNO (use);
	      int bestd = INT_MIN, wait = 0;
	      rtx_insn *bestp = NULL;

	      if (r >= FIRST_PSEUDO_REGISTER)
		continue;
	      /* The latest producer of R outside this drain that the exit
		 has already issued.  */
	      for (unsigned q = 0; q < ctx.slots.length (); q++)
		{
		  bool part = false;
		  rtx_insn *pi;

		  if (ctx.slots[q].node == (int) n
		      || ctx.slots[q].date > E
		      || ctx.slots[q].insn < 0
		      || (unsigned) ctx.slots[q].insn >= ctx.seq.length ())
		    continue;
		  pi = ctx.seq[ctx.slots[q].insn];
		  if (!NONDEBUG_INSN_P (pi)
		      || !lvx_insn_defs_regno_p (pi, r, &part))
		    continue;
		  if (ctx.slots[q].date > bestd)
		    bestd = ctx.slots[q].date, bestp = pi;
		}
	      if (bestp == NULL)
		continue;
	      /* The drain does not begin at the exit's own cycle: the taken
		 branch costs its delivery first, and a residual measured from
		 E would delay every drain by that much for nothing.  One
		 further cycle of that bubble is the ANCHOR's own, it being a
		 whole-bundle reservation that emits nothing (lvx.md's
		 `lvx_dangle'), so the consumer it delays by W sits at the
		 anchor's cycle plus W and the cycle the anchor occupied was
		 never issuable.  Charging W without this would count that
		 bubble cycle twice.  */
	      wait = (bestd + lvx_arc_latency (bestp, c, REG_DEP_TRUE)
		      - E - LMS_TAKEN_BRANCH_CYCLES - LMS_MELD_ANCHOR_CYCLES);
	      if (wait <= 0)
		continue;
	      {
		unsigned k;

		for (k = 0; k < regs.length (); k++)
		  if (regs[k] == (int) r)
		    break;
		/* THE LARGEST REQUIREMENT OVER THE CONSUMERS.  One element per
		   register is all the carrier can say, and the hook charges
		   every consumer of R whatever it says -- but consumers
		   differ, one reading the operand later than another (the
		   bypasses).

		   THIS WAS THE MINIMUM UNTIL 2026-12-26, on the argument that
		   LVX interlocks and the two errors are not symmetric:
		   under-charging puts a consumer where the hardware would have
		   stalled it anyway, while over-charging delays an instruction
		   that was READY.  Both halves of that are true and the
		   conclusion does not follow, because it makes the mechanism
		   help only the consumer that needed it least.  The residual
		   exists to keep a consumer OUT of a stall; carrying the
		   minimum protects the earliest reader -- which was closest to
		   ready -- and leaves every later one to stall exactly as it
		   would with no anchor at all.  The consumer the dangle was
		   built for is the one it then fails.

		   So the carried residual is the maximum: no consumer of R
		   stalls, at the price of delaying the readers that could have
		   issued sooner.  Exactness would need the price computed per
		   dependence in the hook, which would have to recover the
		   producer this loop already has -- and is what makes this a
		   choice between two approximations rather than a correctness
		   question, since a dangle is a pass-through definition and
		   carries no value.  */
		if (k < regs.length ())
		  waits[k] = MAX (waits[k], wait);
		else
		  regs.safe_push ((int) r), waits.safe_push (wait);
	      }
	      nval++;
	      sumw += wait;
	      if (wait > maxw)
		maxw = wait;
	    }
	}
      /* RECORDED, NOT EMITTED.  lvx-meld.cc owns the anchor and materialises
	 every one of them after the whole pass is done -- the anchor being a
	 pass-through definition of what it names, and this emitter reading
	 definitions to decide what a drain still needs.  See lvx-meld.h.  */
      if (lms_drain_dangles && !regs.is_empty ())
	lvx_meld_record (ctx.blocks[n], regs, waits);
    }
  if (ndrain)
    lms_dump (";; lvx cms: fn=%s loop %d DRAINWAIT drains=%d leftover=%d"
	      " waiting=%d maxwait=%d sumwait=%d\n", current_function_name (),
	      loop->num, ndrain, nleft, nval, maxw, sumw);
}

static bool
lms_emit_pipeline_walk (lms_emit_ctx &ctx)
{
  auto &site = ctx.site;
  auto &seq = ctx.seq;
  auto &slots = ctx.slots;
  auto &nodes = ctx.nodes;
  auto &blocks = ctx.blocks;
  auto &lr = ctx.lr;
  auto &why = ctx.why;
  auto &hk = ctx.hk;
  auto &nnode = ctx.nnode;
  auto &nemit = ctx.nemit;
  auto &loopback = ctx.loopback;
  auto &uguard = ctx.uguard;
  auto &hwkern = ctx.hwkern;
  auto &kfirst = ctx.kfirst;
  auto &mainep = ctx.mainep;
  auto &ctrip = ctx.ctrip;
  auto &ct_cut = ctx.ct_cut;
  auto &ct_prolog = ctx.ct_prolog;
  auto &ct_R = ctx.ct_R;
  auto &ct_live_iter = ctx.ct_live_iter;
  auto &ct_nlb = ctx.ct_nlb;
  auto &ugreg = ctx.ugreg;
  auto &ubidx = ctx.ubidx;
  auto &ubslot = ctx.ubslot;
  auto &nuguard = ctx.nuguard;
  auto &nudrop = ctx.nudrop;
  auto &ulimit_rtx = ctx.ulimit_rtx;
  auto &tail = ctx.tail;
  auto &order = ctx.order;

  if (!lms_slot_order (seq, slots, lr, loopback, order, NULL, nodes))
    return false;
  for (unsigned oq = 0; oq < order.length (); oq++)
    {
      unsigned q = (unsigned) order[oq];
      int nd = slots[q].node;
      unsigned i = (unsigned) slots[q].insn;
      lms_ufread_node = nd;
      lms_ufread_kind = (nd >= 0 && nd < (int) nnode) ? nodes[nd].kind : -1;
      if (nd < 0 || nd >= (int) nnode || i >= seq.length ())
	continue;
      basic_block bb = blocks[nd];
      bool is_iter = ((int) i == loopback
		      && slots[q].date == nodes[mainep].exit_date
		      && slots[q].iter == nodes[mainep].exit_iter);

      /* Under a constant trip, past the leftover copy's cut nothing of the
	 kernel runs, and a drain for a counted exit that cannot fire is never
	 entered.  Neither is emitted; the caller deletes the blocks.  */
      if (ctrip)
	{
	  if (ct_cut && nodes[nd].kind != LMS_NODE_EPILOGUE)
	    continue;
	  if (nodes[nd].kind == LMS_NODE_EPILOGUE
	      && nodes[nd].exit_insn == loopback
	      && nodes[nd].exit_iter != ct_live_iter)
	    continue;
	}

      /* Where to put it: after the last insn this block received, or after
	 the block note on the first.  BB_HEAD can be a CODE_LABEL, and the
	 note then follows it.  */
      rtx_insn *after = tail[nd];
      if (!after)
	{
	  after = BB_HEAD (bb);
	  if (LABEL_P (after))
	    after = NEXT_INSN (after);
	  if (!after || !NOTE_INSN_BASIC_BLOCK_P (after))
	    {
	      *why = "no NOTE_INSN_BASIC_BLOCK to emit after";
	      return false;
	    }
	}

      /* A PATH THAT HAS ALREADY BRANCHED CANNOT RECEIVE MORE.

	 TAIL[nd] is where this path's next slot goes, and when the previous
	 slot on it was a jump that is the block's TERMINATOR -- emitting after
	 it leaves a flow-control insn inside a basic block, which the RTL
	 verifier rejects outright ("flow control insn inside a basic block",
	 rtl_verify_bb_insns).

	 lms_slot_order puts the terminator last, but it does so WITHIN A
	 CYCLE, and that is not the same thing: in a multi-exit body a
	 data-dependent exit can be scheduled in an earlier cycle than other
	 slots on its own path, and then the order is correct per cycle and
	 wrong per block.  Reachable in practice, at a loop's lower-bound II.

	 Declining is the conservative half: the SCHEDULE is legal, so what is
	 missing is the ability to express it, which needs the block split
	 after the branch and the remaining slots emitted into the fall-through
	 successor -- what the hardware-loop chain already does for its own
	 exits.  LMS gives this II up rather than emitting RTL the verifier
	 will reject.  */
      if (after && JUMP_P (after))
	{
	  *why = "a slot follows its own path's exit branch";
	  return false;
	}

      if (JUMP_P (seq[i]))
	{
	  /* THE BRANCH.  Every jump goes through here, not just the loopback:
	     testing `i == loopback' would send a multi-exit body's OTHER jump
	     down the ordinary-instruction path below, where
	     emit_insn_after_noloc copies a jump pattern into a non-JUMP insn.
	     The CFG then knows nothing of it while the assembler still prints a
	     branch to the original label, which is never emitted -- an
	     undefined reference at link time that nothing that merely compiles
	     can see.

	     What differs between the kinds is where it goes and whether the
	     condition is inverted.  */
	  rtx_insn *j
	    = emit_jump_insn_after_noloc (copy_insn (PATTERN (seq[i])), after);
	  /* The copy carries the original label_ref, so JUMP_LABEL is set to
	     the original target before retargeting: `redirect_jump' and
	     `invert_jump' both read it as the label to replace, and a null one
	     leaves the copy ill-formed rather than merely untargeted.  */
	  JUMP_LABEL (j) = JUMP_LABEL (seq[i]);
	  if (JUMP_LABEL (j) && LABEL_P (JUMP_LABEL (j)))
	    LABEL_NUSES (JUMP_LABEL (j))++;
	  rtx_jump_insn *jj = as_a <rtx_jump_insn *> (j);
	  basic_block target;

	  if (is_iter && hwkern)
	    {
	      /* THE REMAINDER COPY DOES NOT LOOP BACK.  Its closing instance
		 is reached only when R == KUNROLL, and then it always exits,
		 so it is not a branch at all: drop it and let the block fall
		 into the main epilogue, which is where its exit went.  The
		 counter it would have decremented is dead from here on.

		 JUMP_LABEL is left as it was set above: delete_insn reads it
		 to drop the LABEL_NUSES this emission had just claimed.  */
	      delete_insn (j);
	      lms_dump (";; lvx cms:   closing branch dropped, the"
			    " remainder copy falls into the drain\n");
	      continue;
	    }
	  else if (is_iter)
	    {
	      target = blocks[kfirst];
	      if (!redirect_jump (jj, block_label (target), 0))
		{
		  *why = "cannot retarget the kernel's closing branch";
		  return false;
		}
	      /* The one doloop_end the kernel holds.  The caller relinks the
		 inherited LOOPDO onto it, or makes it a branch; either way it
		 must know which insn that is.  */
	      if (hk && lvx_doloop_end_p (seq[i]))
		hk->closing = j;
	    }
	  else if (lvx_doloop_end_p (seq[i]))
	    {
	      /* AN EARLY EXIT OF A DOLOOP IS NOT A COPY OF IT.  Only one
		 doloop_end may exist per loop -- it is what marks LE -- so
		 every instance that is not the kernel's closing one is
		 emitted as the explicit form reorg_loops itself falls back to
		 (lvx_hwloop_fail): decrement the counter, and branch out when
		 it reaches zero.  The sense is inverted against that fallback
		 because this is an EXIT, not a loop-back.

		 The counter is read and written at one operand, so its
		 live range gives one register for both halves of the
		 decrement -- which is sound only if that live range does not
		 rotate, since a rotating one would put the next iteration's
		 counter in a different name than the decrement wrote.

		 Asked per INSTANCE, not per loop: a multi-exit body's other
		 jump is an ordinary cbranch whose pattern is not a PARALLEL,
		 and a loop-level flag would send it in here to read an operand
		 it has not got.  */
	      int ep = -1;
	      rtx cnt = SET_DEST (XVECEXP (PATTERN (seq[i]), 0, 1));
	      int cslot = lms_reg_index (PATTERN (seq[i]),
					     &SET_DEST (XVECEXP (PATTERN
								   (seq[i]),
								 0, 1)));
	      bool cdly = false;
	      lms_lrange_part *cg = lms_lrange_of (lr, i, cslot, &cdly);
	      int creg = cg ? lms_lrange_reg (cg, slots[q].iter, cdly)
			    : (REG_P (cnt) ? (int) REGNO (cnt) : -1);
	      machine_mode cm = GET_MODE (cnt);
	      rtx creg_rtx;

	      for (unsigned e = 0; e < nnode; e++)
		if (nodes[e].kind == LMS_NODE_EPILOGUE
		    && !nodes[e].main_epilogue
		    && nodes[e].exit_date == slots[q].date
		    && nodes[e].exit_iter == slots[q].iter
		    && nodes[e].exit_insn == (int) i)
		  ep = (int) e;
	      *why = "a doloop early exit has no epilogue";
	      if (ep < 0 || creg < 0 || !REG_P (cnt))
		return false;
	      *why = "the doloop counter's range rotates";
	      if (cg && cg->p2unroll != 1)
		return false;
	      creg_rtx = gen_rtx_REG (cm, creg);

	      /* The copied jump is not wanted: delete it and put the two
		 instructions in its place.  */
	      delete_insn (j);
	      /* Under hwkern the plan's kernel is the REMAINDER copy, run at
		 most once after the hardware loop, so its counted exits are
		 outside the loop and do not forbid it.  */
	      if (hk && nodes[nd].kind == LMS_NODE_KERNEL && !hwkern)
		hk->kernel_exits++;
	      /* Under a constant trip, a counted exit whose outcome is known.
		 In the prologue it cannot fire, so only its decrement is kept -- the
		 counter must still reach the kernel holding M.  In the
		 leftover copy the first R - 1 are not emitted at all (the
		 counter is read by nothing after SETUP), and the R-th is the
		 exit: unconditional, the counter zeroed as the software loop
		 would have left it, the fall-through into the rest of the
		 copy removed.  The closing instance at R = K is the hwkern
		 drop above, so it never reaches here.  */
	      if (ctrip && ct_prolog && nodes[nd].kind == LMS_NODE_PROLOGUE
		  && slots[q].iter == ct_live_iter)
		{
		  /* N <= P: this instance is the exit.  Its decrement brings
		     the counter to 0, as the software loop would have, then
		     an unconditional jump to its drain; the rest of the
		     prologue and the whole kernel are never reached.  */
		  rtx decr = (cm == SImode
			      ? gen_addsi3 (creg_rtx, creg_rtx, constm1_rtx)
			      : gen_adddi3 (creg_rtx, creg_rtx, constm1_rtx));
		  rtx_insn *di = emit_insn_after_noloc (decr, after, NULL);
		  rtx_insn *uj = emit_jump_insn_after_noloc
				   (gen_jump (block_label (blocks[ep])), di);
		  edge fe;

		  JUMP_LABEL (uj) = block_label (blocks[ep]);
		  LABEL_NUSES (JUMP_LABEL (uj))++;
		  emit_barrier_after (uj);
		  fe = find_fallthru_edge (bb->succs);
		  if (fe)
		    remove_edge (fe);
		  if (!find_edge (bb, blocks[ep]))
		    {
		      edge ne = make_edge (bb, blocks[ep], 0);
		      ne->probability = profile_probability::always ();
		    }
		  tail[nd] = lms_place_counted_exit (bb, nd, after,
							 slots[q].date,
							 slots[q].iter * 65536
							 + (int) i, di, uj,
							 lms_emit_owned_p (ctx, nd));
		  nemit += 2;
		  ct_cut = true;
		  lms_dump (";; lvx cms:   const trip: prologue counted"
				" exit insn=%u iter=%d is THE exit -> node %d,"
				" nothing after it is emitted\n", i,
				slots[q].iter, ep);
		  continue;
		}
	      if (ctrip && nodes[nd].kind == LMS_NODE_PROLOGUE)
		{
		  rtx decr = (cm == SImode
			      ? gen_addsi3 (creg_rtx, creg_rtx, constm1_rtx)
			      : gen_adddi3 (creg_rtx, creg_rtx, constm1_rtx));
		  rtx_insn *di = emit_insn_after_noloc (decr, after, NULL);

		  tail[nd] = lms_place_counted_exit (bb, nd, after,
							 slots[q].date,
							 slots[q].iter * 65536
							 + (int) i, di, NULL,
							 lms_emit_owned_p (ctx, nd));
		  nemit++;
		  lms_dump (";; lvx cms:   const trip: prologue counted"
				" exit insn=%u iter=%d cannot fire, decrement"
				" kept\n", i, slots[q].iter);
		  continue;
		}
	      if (ctrip && nodes[nd].kind == LMS_NODE_KERNEL)
		{
		  ct_nlb++;
		  if (ct_nlb < ct_R)
		    {
		      lms_dump (";; lvx cms:   const trip: leftover"
				    " counted exit insn=%u iter=%d cannot"
				    " fire, not emitted\n", i, slots[q].iter);
		      continue;
		    }
		  rtx_insn *zi = emit_insn_after_noloc
				   (gen_move_insn (creg_rtx, const0_rtx), after,
				    NULL);
		  rtx_insn *uj = emit_jump_insn_after_noloc
				   (gen_jump (block_label (blocks[ep])), zi);
		  edge fe;

		  JUMP_LABEL (uj) = block_label (blocks[ep]);
		  LABEL_NUSES (JUMP_LABEL (uj))++;
		  /* An unconditional jump ends its block with a BARRIER, or
		     verify_flow_info reports "missing barrier after block".  */
		  emit_barrier_after (uj);
		  fe = find_fallthru_edge (bb->succs);
		  if (fe)
		    remove_edge (fe);
		  if (!find_edge (bb, blocks[ep]))
		    {
		      edge ne = make_edge (bb, blocks[ep], 0);
		      ne->probability = profile_probability::always ();
		    }
		  tail[nd] = lms_place_counted_exit (bb, nd, after,
							 slots[q].date,
							 slots[q].iter * 65536
							 + (int) i, zi, uj,
							 lms_emit_owned_p (ctx, nd));
		  nemit += 2;
		  ct_cut = true;
		  lms_dump (";; lvx cms:   const trip: leftover counted"
				" exit insn=%u iter=%d is THE exit -> node %d,"
				" the copy is cut here\n", i, slots[q].iter,
				ep);
		  continue;
		}
	      {
		rtx decr = (cm == SImode
			    ? gen_addsi3 (creg_rtx, creg_rtx, constm1_rtx)
			    : gen_adddi3 (creg_rtx, creg_rtx, constm1_rtx));
		rtx_insn *di = emit_insn_after_noloc (decr, after, NULL);
		rtx test = gen_rtx_EQ (VOIDmode, NULL_RTX, NULL_RTX);
		rtx cb = (cm == SImode
			  ? gen_cbranchsi4 (test, creg_rtx, const0_rtx,
					    block_label (blocks[ep]))
			  : gen_cbranchdi4 (test, creg_rtx, const0_rtx,
					    block_label (blocks[ep])));
		rtx_insn *cj = emit_jump_insn_after_noloc (cb, di);

		JUMP_LABEL (cj) = block_label (blocks[ep]);
		LABEL_NUSES (JUMP_LABEL (cj))++;
		if (!find_edge (bb, blocks[ep]))
		  {
		    edge ne = make_edge (bb, blocks[ep], 0);
		    edge fe;

		    ne->probability = profile_probability::even ();
		    fe = find_fallthru_edge (bb->succs);
		    if (fe)
		      fe->probability = profile_probability::even ();
		  }
		/* An insn of a node LMS does not own is left untagged, which
		   is what leaves its block to SCHED2 -- lms_own_blocks
		   derives BB_DISABLE_SCHEDULE from these tags, and the group
		   invariant must not be asserted over a block LMS no longer
		   owns.  */
		tail[nd] = lms_place_counted_exit
			     (bb, nd, after, slots[q].date,
			      slots[q].iter * 65536 + (int) i, di, cj,
			      lms_emit_owned_p (ctx, nd));
		nemit++;
		lms_dump (";; lvx cms:   doloop early exit insn=%u iter=%d"
			      " counter=r%d -> node %d\n", i, slots[q].iter,
			      creg, ep);
		continue;
	      }
	    }
	  else
	    {
	      /* Its own epilogue: the node whose EXIT_DATE, EXIT_ITER and
		 EXIT_INSN are this instance.  EXIT_INSN is part of the key
		 because two jumps of a multi-exit body can have instances at
		 one date and iteration, and the drain they need is not the
		 same one.  */
	      int ep = -1;
	      for (unsigned e = 0; e < nnode; e++)
		if (nodes[e].kind == LMS_NODE_EPILOGUE
		    && !nodes[e].main_epilogue
		    && nodes[e].exit_date == slots[q].date
		    && nodes[e].exit_iter == slots[q].iter
		    && nodes[e].exit_insn == (int) i)
		  ep = (int) e;
	      if (ep < 0)
		{
		  *why = "an exit has no epilogue";
		  return false;
		}
	      target = blocks[ep];
	      /* INVERT ONLY A JUMP THAT CONTINUES THE LOOP WHEN TAKEN.  The
		 loopback does, so leaving has to become the taken direction.
		 A top test does not -- it already exits when taken -- and
		 inverting it would send the CONTINUING case to the drain.  */
	      if (lms_jump_taken_stays_p (site, seq[i]))
		{
		  /* AND ONLY ONE WHOSE CONDITION EXISTS.  `invert_jump'
		     ASSERTS rather than returning false when the pattern's
		     SET_SRC is not an IF_THEN_ELSE -- jump.cc's
		     invert_jump_1 does `gcc_assert (ok)' on invert_exp_1 --
		     so an unconditional jump reaching here is an ICE in the
		     mach pass and not the refusal this code is written to
		     take.  lms_jump_taken_stays_p says true when the
		     block has no non-fallthru successor, which is exactly
		     that case.  */
		  if (!any_condjump_p (jj)
		      || !invert_jump (jj, block_label (target), 0))
		    {
		      if (dump_file && !any_condjump_p (jj))
			fprintf (dump_file,
				 ";; lvx cms: exit insn %u is not a"
				 " conditional jump, cannot invert\n", i);
		      *why = "cannot invert an early exit";
		      return false;
		    }
		}
	      else if (!redirect_jump (jj, block_label (target), 0))
		{
		  *why = "cannot retarget an early exit";
		  return false;
		}
	    }

	  /* THE BRANCH'S OPERANDS ARE RENAMED TOO.  A branch reads the
	     induction variable like any other consumer: the ITER_SLOT instance
	     is the loopback at iteration kunroll - 1, so it must compare that
	     iteration's IV name, not name 0.  Emitted unrenamed, the closing
	     test would compare a pointer already advanced kunroll times past
	     the right one and the loop would never exit.

	     After the retarget, because the label is not a register and the
	     substitution walks only REGs.  */
	  {
	    int n = 0;
	    if (!lms_rename_lr_insn_p (seq[i], j, i, slots[q].iter, lr,
					   &n, true))
	      {
		*why = "the renamed branch does not recognise";
		return false;
	      }
	  }

	  if (!find_edge (bb, target))
	    {
	      edge ne = make_edge (bb, target, 0);
	      /* Two successors now, and verify_flow_info wants their
		 probabilities to sum to one.  An even split is a placeholder
		 and says so: the real figures are the kernel's trip estimate
		 for the closing branch and near-never for an early exit, and
		 getting them right is a quality question, not a correctness
		 one -- but leaving them uninitialised is neither.  */
	      ne->probability = profile_probability::even ();
	      edge fe = find_fallthru_edge (bb->succs);
	      if (fe)
		fe->probability = profile_probability::even ();
	    }
	  /* As above: an insn of a node LMS does not own carries no group.  */
	  if (lms_emit_owned_p (ctx, nd))
	    lms_group_tag (after, nd, slots[q].date,
			       slots[q].iter * 65536 + (int) i);
	  tail[nd] = j;
	  nemit++;
	  continue;
	}

      /* An ordinary instruction: a copy, renamed for this iteration.  */
      /* AND, FOR A SURPLUS-CAPABLE COPY, GUARDED.  Every
	 instance reaching here is outside the hardware loop -- the exit-free
	 copy is emitted by its own walk below -- so a prefix here costs the
	 loop once, not per trip.  */
      int ucopy = uguard ? lms_unfold_copy_of (seq[i]) : -1;
      bool ugd = (uguard && lms_unfold_guarded_p (seq[i]));
      rtx_insn *uafter = after;

      if (ugd && ctrip)
	{
	  /* THE STATIC FORM: the exiting iteration is known, so a surplus
	     copy's instance of it is not emitted at all, and every other
	     instance is a real one.

	     NOT IN THE PROLOGUE, unless the exit is there (ct_prolog).
	     CT_LIVE_ITER numbers the exiting iteration in the kernel's and the
	     drains' coordinates, while a prologue node's ITER is the trip
	     itself: with N = 10 trips, P = 1 and K = 4 the loopback exits at
	     iteration 1, and the prologue's iteration 1 is trip 1, which is
	     whole.  Dropping its surplus copies left their results unwritten
	     for the kernel's first stores -- bicg's init_array, A[i][6..7].  */
	  if (slots[q].iter == ct_live_iter && ucopy >= lms_unfold_r
	      && (nodes[nd].kind != LMS_NODE_PROLOGUE || ct_prolog))
	    {
	      nudrop++;
	      lms_dump (";; lvx cms:   unfold: surplus copy %d insn=%u"
			    " iter=%d node %d not emitted\n", ucopy, i,
			    slots[q].iter, nd);
	      continue;
	    }
	  ugd = false;
	}
      if (ugd)
	{
	  /* THE DYNAMIC FORM.  The two computations are untagged on purpose:
	     an untagged insn starts its own bundle (lms_own_blocks), so
	     the chain g1 -> g2 -> GUARD is sequential, as the doloop early
	     exit's decrement-then-branch already is.  */
	  bool bdly = false;
	  lms_lrange_part *bg
	    = lms_lrange_of (lr, (unsigned) ubidx, ubslot, &bdly, NULL,
				 NULL);
	  int bname = -1;
	  HOST_WIDE_INT bshift = 0;
	  rtx g = gen_rtx_REG (Pmode, ugreg);
	  rtx_insn *g1, *g2;

	  if (bg && bdly)
	    {
	      bool found = lms_unfold_guard_base (seq, slots, nodes, lr, q, bg,
						  ubidx, &bname, &bshift);

	      lms_dump (";; lvx cms:   unfold guard insn=%u iter=%d date=%d"
			    " base=r%d shift=" HOST_WIDE_INT_PRINT_DEC "\n", i,
			    slots[q].iter, slots[q].date, bname, bshift);
	      /* lms_unfold_guard_precheck refuses this before the CFG is
		 touched; reaching it here is a disagreement between the two.  */
	      *why = "the unfold's guard has no live instance of the base";
	      if (!found)
		return false;
	    }
	  else
	    bname = bg ? lms_lrange_reg (bg, slots[q].iter, bdly)
		       : lms_unfold_basereg;

	  *why = "the unfold's guard has no name for the base";
	  if (bname < 0)
	    return false;
	  g1 = emit_insn_after_noloc (gen_rtx_SET (g,
						  gen_rtx_MINUS (Pmode,
								 gen_rtx_REG (Pmode,
									      bname),
								 ulimit_rtx)),
				      after, NULL);
	  g2 = emit_insn_after_noloc (gen_rtx_SET (g,
						  gen_rtx_PLUS (Pmode, g,
								GEN_INT ((HOST_WIDE_INT) ucopy
									 * lms_unfold_step
									 + bshift))),
				      g1, NULL);
	  *why = "the unfold's guard arithmetic does not recognise";
	  if (recog_memoized (g1) < 0 || recog_memoized (g2) < 0)
	    return false;
	  uafter = g2;
	  nemit += 2;
	  nuguard++;
	}
      rtx_insn *c
	= emit_insn_after_noloc (copy_insn (PATTERN (seq[i])), uafter, NULL);
      int n = 0;
      /* RESOLVED ON THE ORIGINAL, APPLIED TO THE COPY.  copy_insn produces an
	 insn DF has never seen, so the references are looked up on SEQ[I] and
	 written to C by operand position.  */
      if (!lms_rename_lr_insn_p (seq[i], c, i, slots[q].iter, lr, &n,
				     true, lms_probe != 0))
	{
	  *why = "the renamed copy does not recognise";
	  return false;
	}
      if (!lms_relax_fix_insn (seq, slots, nodes, q, c, why))
	return false;
      if (ugd)
	{
	  /* Wrapped AFTER the renaming, which addresses registers by their
	     position in the pattern: the condition's register would shift
	     every position by one.  */
	  rtx cond = gen_rtx_LT (VOIDmode, gen_rtx_REG (Pmode, ugreg),
				 const0_rtx);

	  *why = "the guarded copy does not recognise";
	  if (!validate_change (c, &PATTERN (c),
				gen_rtx_COND_EXEC (VOIDmode, cond, PATTERN (c)),
				0))
	    return false;
	}
      if (lms_emit_owned_p (ctx, nd))
	lms_group_tag (uafter, nd, slots[q].date,
			   slots[q].iter * 65536 + (int) i);
      tail[nd] = c;
      nemit++;
    }
  if (uguard)
    lms_dump (";; lvx cms:   unfold guards: %d instances guarded, %d"
		  " surplus instances dropped\n", nuguard, nudrop);
  if (lms_cex_placed_dec + lms_cex_placed_br + lms_cex_extra > 0)
    lms_dump (";; lvx cms:   counted exits: %d decrements and %d branches"
		  " placed in bundles with room, %d bundles added\n",
		  lms_cex_placed_dec, lms_cex_placed_br,
		  lms_cex_extra);
  return true;
}

static bool
lms_emit_pipeline_liveout (lms_emit_ctx &ctx)
{
  auto &seq = ctx.seq;
  auto &slots = ctx.slots;
  auto &nodes = ctx.nodes;
  auto &blocks = ctx.blocks;
  auto &lr = ctx.lr;
  auto &avail = ctx.avail;
  auto &why = ctx.why;
  auto &nnode = ctx.nnode;
  auto &nemit = ctx.nemit;
  auto &loopback = ctx.loopback;
  auto &ctrip = ctx.ctrip;
  auto &ct_live_iter = ctx.ct_live_iter;
  auto &tail = ctx.tail;

  /* THE EPILOGUE COPIES FOR THE LIVE-OUT LIVE RANGES.

     A modulo-expanded live range ends its last instance in one of its rotating
     names, while the code after the loop reads the register it was
     originally allocated to.  So each drain ends by moving the value back:
     one copy per live-out live range, from the name that live range's LAST
     executed instance on THAT path wrote.

     Which name is known exactly and needs no analysis -- it is
     reg[(L + use_first - delayed) & (p2unroll - 1)] with L the greatest
     iteration whose heading definition appears on the path into this
     epilogue, taken with the same path filter lms_verify_slots uses so
     the two agree about what a path is.  If no definition appears at all the
     live-out value is the preheader's, which a USE_FIRST live range's pinned
     name 0 already holds, and nothing is copied.

     THE COPIES ARE PARALLEL.  One live range's source name can be another's
     destination register, so emitting them in an arbitrary order clobbers a
     source before it is read, and a cyclic permutation has no valid order at
     all.  They are therefore sequentialised properly -- Boissinot et al.,
     CGO 2009, Algorithm 1 -- which costs one extra copy per cycle through a
     fresh register and nothing otherwise.  */
  for (unsigned k = 0; k < nnode; k++)
    {
      auto_vec<int> psrc, pdst, osrc, odst;
      auto_vec<machine_mode> pmode, omode;
      unsigned HOST_WIDE_INT free_regs = avail;
      int scratch = -1;
      rtx_insn *after;

      if (nodes[k].kind != LMS_NODE_EPILOGUE)
	continue;
      /* Under a constant trip, a drain nothing enters gets no copies
	 either.  */
      if (ctrip && nodes[k].exit_insn == loopback
	  && nodes[k].exit_iter != ct_live_iter)
	continue;

      for (unsigned g = 0; g < lr.length (); g++)
	{
	  lms_lrange_part *q = lr[g];
	  unsigned dins;
	  int dslot, best = -1, nm, nr;
	  rtx *dloc;

	  if (q->effects.is_empty () || !q->exit_live
	      || lms_lrange_root (lr, (int) g) != (int) g
	      || !q->effects[0].is_def)
	    continue;
	  dins = q->effects[0].insn;
	  dslot = q->effects[0].slot;
	  if (dins >= seq.length ())
	    continue;

	  /* THE RANGE MUST BE OPEN AT THIS EXIT, NOT MERELY LEAVE THE LOOP
	     SOMEWHERE.  EXIT_LIVE says the range's value leaves the loop
	     through SOME exit; it does not say which.  A register the body
	     defines several times -- the counter of an unrolled search loop,
	     `for (i..) if (x & (1 << i)) break;', eight increments and ten
	     exits per body -- has one range per definition, each exit-live at
	     the exits between its definition and the next.  Copying every
	     exit-live range of the register on this path would give the
	     parallel copy several sources for one destination, which the
	     sequentialiser would resolve to whichever it saw last.  The
	     indirect use the capture attaches to the range open at each
	     exit jump is the record of which range THIS exit reads; it is
	     unique per register and exit by construction, so it is also
	     the filter.  The effects stay on the part that recorded them
	     when parts are unioned, so every part of the union is asked.  */
	  if (nodes[k].exit_insn >= 0
	      && !lms_lrange_indirect_at (lr, (int) g,
					      (unsigned) nodes[k].exit_insn))
	    continue;

	  /* THE INSTANCE THIS EXIT READS IS FIXED BY PROGRAM ORDER, NOT BY THE
	     SCHEDULE.  The jump that exits in iteration X reads the register
	     as the body left it at the jump's own position in iteration X:
	     the heading definition's instance X when the definition precedes
	     the jump in the body, and instance X - 1 when it follows it --
	     the use-first shape, where the exit reads what the previous
	     iteration wrote.  Taking instead the LAST instance scheduled
	     before the exit's date is right only while nothing later in
	     iteration order has been hoisted above the jump, and a
	     two-stage kernel hoists exactly that: in a digit loop
	     `while (u) { buf[--i] = ..; u /= 10; }', `--i' of iteration
	     X + 1 can be scheduled above iteration X's test of u, and the
	     exit would copy back an i one too small.  The date-ordered
	     search stays as the fallback for a path on which the wanted
	     instance does not appear, which the dump reports.  */
	  int want = ((int) dins < nodes[k].exit_insn
		      ? nodes[k].exit_iter : nodes[k].exit_iter - 1);
	  int latest = -1;
	  for (unsigned z = 0; z < slots.length (); z++)
	    {
	      int nd = slots[z].node;
	      bool is_ep;

	      if (nd < 0 || nd >= (int) nnode
		  || (unsigned) slots[z].insn != dins)
		continue;
	      is_ep = (nodes[nd].kind == LMS_NODE_EPILOGUE);
	      if (is_ep && nd != (int) k)
		continue;
	      if (!is_ep
		  && (slots[z].date > nodes[k].exit_date
		      || (slots[z].date == nodes[k].exit_date
			  && (slots[z].iter > nodes[k].exit_iter
			      || (slots[z].iter == nodes[k].exit_iter
				  && slots[z].insn > nodes[k].exit_insn)))))
		continue;
	      if (slots[z].iter > latest)
		latest = slots[z].iter;
	      if (slots[z].iter == want)
		best = want;
	    }
	  if (best < 0 && want >= 0 && latest >= 0)
	    {
	      lms_dump (";; lvx cms:   LOINST node%u r%u wants instance %d"
			    " of insn %u, path has up to %d: using the"
			    " latest\n", k, q->regno, want, dins, latest);
	      best = latest;
	    }
	  if (best < 0)
	    {
	      /* "LIVE-IN WINS" IS A CONSEQUENCE OF THE PIN.

		 On a path where no instance of the heading definition ran,
		 the architected register still holds what the preheader put
		 there -- so there is nothing to copy.  That is only true
		 while name 0 IS the architected register.  Once the entry
		 copy moves the incoming value into a name of its own, this
		 path would leave the architected register STALE and no copy
		 behind: a promise discharged on one set of paths and
		 assumed on another.

		 So the pin stands and there is nothing to copy on such a
		 path.  */
	      continue;
	    }
	  else
	    nm = lms_lrange_reg (q, best, q->effects[0].delayed);
	  if (nm < 0 || nm == (int) q->regno)
	    continue;		/* already in the architectural register */
	  nr = MAX (q->nregs, 1);
	  /* Both structural refusals were taken before emission began;
	     these are the same conditions, asserted rather than decided,
	     so that a change on one side cannot silently reintroduce a
	     late refusal.  */
	  dloc = lms_reg_at (&PATTERN (seq[dins]), dslot);
	  gcc_checking_assert (dloc && *dloc && REG_P (*dloc));
	  if (!dloc || !*dloc || !REG_P (*dloc))
	    continue;

	  /* A TUPLE COPY IS THE PARALLEL COPY OF ITS COMPONENTS.

	     `[regno, regno+n) <- [nm, nm+n)' is componentwise by definition,
	     so it is pushed as n single-register copies and the existing
	     register-level sequentialisation handles the rest.  That is
	     strictly better than teaching the algorithm about spans: PRED
	     stays unique per register because the destination spans are
	     already disjoint (there is one live-out live range per
	     register), a cycle needs ONE scratch register rather than n
	     consecutive aligned ones, and a copy whose source and
	     destination spans OVERLAP -- r32r33 <- r33r34 -- decomposes into
	     a chain the algorithm already sequentialises, which is what it
	     exists for.  It costs n moves instead of one in drain code that
	     runs once per loop exit.

	     The component mode is DImode and not the tuple's: the register
	     file is 64 bits, so every component of every tuple is one word,
	     whatever the value's own mode is.  A width-one live range keeps its
	     operand's mode, so an SImode value still moves as one.  */
	  for (int k = 0; k < nr; k++)
	    {
	      psrc.safe_push (nm + k);
	      pdst.safe_push ((int) q->regno + k);
	      pmode.safe_push (nr == 1 ? GET_MODE (*dloc) : DImode);
	    }
	}

      if (psrc.is_empty ())
	continue;

      /* The fresh register a cycle would need: one the colouring did not
	 take, and not itself a source or a destination here.  */
      /* A RANGE OCCUPIES NREGS REGISTERS, NOT ONE.  Clearing only the BASE of
	 each name would leave the other registers of a 2- or 4-register value
	 looking free, and the scratch could be chosen INSIDE a live tuple.  */
      for (unsigned g = 0; g < lr.length (); g++)
	for (int x = 0; x < lr[g]->p2unroll && x < LMS_MAX_KUNROLL; x++)
	  if (lr[g]->reg[x] >= 0 && lr[g]->reg[x] < 64)
	    for (int t = 0; t < MAX (lr[g]->nregs, 1)
			    && lr[g]->reg[x] + t < 64; t++)
	      free_regs
		&= ~((unsigned HOST_WIDE_INT) 1 << (lr[g]->reg[x] + t));
      for (unsigned z = 0; z < psrc.length (); z++)
	{
	  free_regs &= ~((unsigned HOST_WIDE_INT) 1 << psrc[z]);
	  free_regs &= ~((unsigned HOST_WIDE_INT) 1 << pdst[z]);
	}
      for (int r = 0; r < 64; r++)
	if ((free_regs >> r) & 1)
	  {
	    scratch = r;
	    break;
	  }

      *why = "a live-out parallel copy cannot be sequentialised";
      if (!lms_seq_pcopy (psrc, pdst, pmode, scratch, &osrc, &odst,
			      &omode))
	return false;

      /* At the END of the drain, after every instance of every definition it
	 holds -- and still before the block's terminator, which
	 emit_insn_after_noloc from TAIL gives.  */
      after = tail[k];
      if (!after)
	{
	  after = BB_HEAD (blocks[k]);
	  if (LABEL_P (after))
	    after = NEXT_INSN (after);
	  *why = "no NOTE_INSN_BASIC_BLOCK for a live-out copy";
	  if (!after || !NOTE_INSN_BASIC_BLOCK_P (after))
	    return false;
	}
      for (unsigned z = 0; z < osrc.length (); z++)
	{
	  rtx_insn *mv
	    = emit_insn_after_noloc (gen_rtx_SET
				       (gen_rtx_REG (omode[z], odst[z]),
					gen_rtx_REG (omode[z], osrc[z])),
				     after, NULL);

	  *why = "a live-out copy does not recognise";
	  if (recog_memoized (mv) < 0)
	    return false;
	  after = mv;
	  tail[k] = mv;
	  nemit++;
	}
      lms_dump (";; lvx cms:   live-out node%u bb%d: %u parallel copies"
		    " -> %u sequential, scratch r%d\n", k, blocks[k]->index,
		    psrc.length (), osrc.length (), scratch);
    }

  return true;
}

static bool
lms_emit_pipeline_entry (lms_emit_ctx &ctx ATTRIBUTE_UNUSED)
{
  /* A DOCUMENTED NO-OP, not an unfinished phase.  It takes the context
     like its sibling phases and reads nothing from it; the eight
     `auto &x = ctx.x' bindings it used to open were dead and are gone.
     Kept because the sequence of emit phases reads as a list and because
     of what follows.  */

  /* THE ENTRY COPY IS NOT HERE, and the reason is worth keeping.

     A use-headed range takes its name 0 from outside the kernel, so name 0
     has to BE the register the preheader wrote: the pin.  One copy
     `reg[0] <- regno' before the pipeline starts would remove that
     constraint, and it was built -- parallel copies through the drain's own
     scratch machinery, componentwise over tuple spans, in a block entered
     only from the preheader.  It miscompiled, and not by an oversight that
     could be patched: with the pin lifted, a drain path on which no instance
     of the heading definition ran leaves the architected register holding
     what the preheader put there while the promise says a copy discharged
     it, and which iteration the drain is in is identified by the schedule's
     own best date.  The part of it that gained anything, dropping the arc of
     a use-headed live-out range, is exactly the unsound part.  The kernel
     copy attacks the same recurrence from the other side, by moving it out
     of the architected register rather than un-pinning it.  */

  return true;
}

static bool
lms_emit_pipeline_hwloop (lms_emit_ctx &ctx)
{
  auto &site = ctx.site;
  auto &seq = ctx.seq;
  auto &slots = ctx.slots;
  auto &nodes = ctx.nodes;
  auto &blocks = ctx.blocks;
  auto &lr = ctx.lr;
  auto &why = ctx.why;
  auto &hk = ctx.hk;
  auto &nnode = ctx.nnode;
  auto &nemit = ctx.nemit;
  auto &loopback = ctx.loopback;
  auto &hwkern = ctx.hwkern;
  auto &kfirst = ctx.kfirst;
  auto &mainep = ctx.mainep;
  auto &ctrip = ctx.ctrip;
  auto &ct_nohw = ctx.ct_nohw;
  auto &ct_T = ctx.ct_T;
  auto &hwreg = ctx.hwreg;
  auto &hw_sbb = ctx.hw_sbb;
  auto &hw_kbb = ctx.hw_kbb;
  auto &hw_last = ctx.hw_last;
  auto &order = ctx.order;

  /* THE HARDWARE LOOP ITSELF: the exit-free copy of the kernel, and the two
     blocks around it, continued from ROUNDING DOWN above.

     Laid out between the last prologue node and the kernel the plan built,
     which becomes the REMAINDER copy:

       .. prologue ..          the counter holds M on leaving it
       SETUP                     hw = M - 1; cnt = (hw & (K-1)) + 1;
				 hw >>= log2 K
       KERNEL (exit-free)        the kernel's slots with no loopback instance
				 at all, closed by a doloop_end on HW, which
				 (reorg_loops) consumes into LOOPDO -- so the
				 repetition costs no instruction
       remainder copy            the plan's kernel, its K-1 counter tests and
       .. epilogues ..         its drains unchanged

     Both new blocks come from SPLIT_EDGE on the fall-through into the kernel,
     which is the one entry a hardware loop may have (process_incoming_edges:
     INCOMING_DEST must be the head) and which also gives (lvx_hwloop_optimize)
     the dedicated preheader it looks for the counter's SET in.  */
  if (ctrip && hwkern && ct_T == 0)
    lms_dump (";; lvx cms:   const trip: T=0, no hardware loop and no"
		  " exit-free copy, the prologue falls into the leftover"
		  " copy\n");
  if (hwkern && !(ctrip && ct_T == 0))
    {
      rtx cpat = PATTERN (seq[loopback]);
      rtx cnt = SET_DEST (XVECEXP (cpat, 0, 1));
      int cslot = lms_reg_index (cpat, &SET_DEST (XVECEXP (cpat, 0, 1)));
      bool cdly = false;
      lms_lrange_part *cg = lms_lrange_of (lr, loopback, cslot, &cdly);
      machine_mode cm = GET_MODE (cnt);
      int creg = cg ? lms_lrange_reg (cg, 0, cdly)
		    : (REG_P (cnt) ? (int) REGNO (cnt) : -1);
      int k2 = site->kunroll, logk = 0;
      rtx cnt_rtx, hw_rtx;
      basic_block sbb, kbb;
      edge e;

      *why = "the doloop counter has no single register";
      if (creg < 0 || !REG_P (cnt) || (cg && cg->p2unroll != 1))
	return false;

      /* A REGISTER NO LIVE RANGE HOLDS, found before emission began: the
	 hardware loop's counter may be mentioned by nothing but its own
	 doloop_end, so it cannot be the pipeline's counter live range --
	 which the remainder copy reads -- nor any other live range's name.  */
      if (!ct_nohw)
	gcc_assert (hwreg >= 0);

      while ((1 << (logk + 1)) <= k2)
	logk++;
      cnt_rtx = gen_rtx_REG (cm, creg);
      hw_rtx = ct_nohw ? NULL_RTX : gen_rtx_REG (cm, hwreg);

      e = find_edge (blocks[kfirst - 1], blocks[kfirst]);
      *why = "the kernel is not entered by a fall-through";
      if (!e || !(e->flags & EDGE_FALLTHRU))
	return false;
      sbb = split_edge (e);
      hw_sbb = sbb;
      e = find_edge (sbb, blocks[kfirst]);
      if (!e)
	return false;
      kbb = split_edge (e);
      hw_kbb = kbb;

      /* SETUP.  The order matters: HW carries M - 1 until the shift, so the
	 remainder is taken from it before it is divided.  */
      {
	rtx_insn *at = BB_END (sbb);
	rtx seq4[4];
	seq4[0] = (cm == SImode ? gen_addsi3 (hw_rtx, cnt_rtx, constm1_rtx)
		   : gen_adddi3 (hw_rtx, cnt_rtx, constm1_rtx));
	seq4[1] = (cm == SImode
		   ? gen_andsi3 (cnt_rtx, hw_rtx, GEN_INT (k2 - 1))
		   : gen_anddi3 (cnt_rtx, hw_rtx, GEN_INT (k2 - 1)));
	seq4[2] = (cm == SImode ? gen_addsi3 (cnt_rtx, cnt_rtx, const1_rtx)
		   : gen_adddi3 (cnt_rtx, cnt_rtx, const1_rtx));
	seq4[3] = (cm == SImode
		   ? gen_lshrsi3 (hw_rtx, hw_rtx, GEN_INT (logk))
		   : gen_lshrdi3 (hw_rtx, hw_rtx, GEN_INT (logk)));
	if (!at || !NOTE_INSN_BASIC_BLOCK_P (at))
	  {
	    at = BB_HEAD (sbb);
	    if (LABEL_P (at))
	      at = NEXT_INSN (at);
	  }
	*why = "no NOTE_INSN_BASIC_BLOCK in the hardware loop's preheader";
	if (!at)
	  return false;
	if (ct_nohw)
	  ;				/* T = 1: the copy runs once, uncounted */
	else if (ctrip)
	  {
	    /* The trips are a constant, and the leftover count is nothing --
	       its exits were resolved, so no instruction reads it.  */
	    at = emit_insn_after_noloc (gen_move_insn (hw_rtx, GEN_INT (ct_T)),
					at, NULL);
	    nemit++;
	  }
	else if (k2 == 1)
	  /* At KUNROLL = 1 the leftover copy has no counted exit to read R,
	     so only the trip count is set up: T = M - 1.  */
	  at = emit_insn_after_noloc (seq4[0], at, NULL), nemit++;
	else
	  for (int x = 0; x < 4; x++)
	    at = emit_insn_after_noloc (seq4[x], at, NULL), nemit++;
      }

      /* THE EXIT-FREE KERNEL, as a chain of blocks.  The same slots, in the
	 same linearised order and renamed for the same iterations as the
	 leftover copy, and carrying the same DATA-dependent exits -- each
	 ends its block and branches to the same drain the leftover copy's
	 instance does.  Only the COUNTED instances are absent, which is the
	 whole of what ITER_REG_USED forbids.  */
      {
	basic_block cur = kbb;
	rtx_insn *at = BB_HEAD (cur);
	rtx_insn *de;
	int nk = 0, nx = 0;

	if (LABEL_P (at))
	  at = NEXT_INSN (at);
	*why = "no NOTE_INSN_BASIC_BLOCK in the exit-free kernel";
	if (!at || !NOTE_INSN_BASIC_BLOCK_P (at))
	  return false;
	lms_dump (";; lvx cms:   K0 trace (exit-free copy):");
	for (unsigned oq = 0; oq < order.length (); oq++)
	  {
	    unsigned q = (unsigned) order[oq];
	    int nd = slots[q].node;
	    unsigned i = (unsigned) slots[q].insn;
	    rtx_insn *c;
	    int n = 0;

	    if (nd < 0 || nd >= (int) nnode || i >= seq.length ())
	      continue;
	    if (nodes[nd].kind != LMS_NODE_KERNEL)
	      continue;

	    if (JUMP_P (seq[i]))
	      {
		int ep = -1;
		rtx_insn *j;
		rtx_jump_insn *jj;
		basic_block target;

		if ((int) i == loopback)
		  continue;		/* no counted instance at all */
		for (unsigned z = 0; z < nnode; z++)
		  if (nodes[z].kind == LMS_NODE_EPILOGUE
		      && !nodes[z].main_epilogue
		      && nodes[z].exit_date == slots[q].date
		      && nodes[z].exit_iter == slots[q].iter
		      && nodes[z].exit_insn == (int) i)
		    ep = (int) z;
		*why = "an exit of the exit-free kernel has no drain";
		if (ep < 0)
		  return false;
		target = blocks[ep];

		j = emit_jump_insn_after_noloc (copy_insn (PATTERN (seq[i])),
						at);
		JUMP_LABEL (j) = JUMP_LABEL (seq[i]);
		if (JUMP_LABEL (j) && LABEL_P (JUMP_LABEL (j)))
		  LABEL_NUSES (JUMP_LABEL (j))++;
		jj = as_a <rtx_jump_insn *> (j);
		if (lms_jump_taken_stays_p (site, seq[i]))
		  {
		    /* See the companion site above: invert_jump asserts on a
		       jump with no condition, so ask first.  */
		    *why = "cannot invert an exit of the exit-free kernel";
		    if (!any_condjump_p (jj)
			|| !invert_jump (jj, block_label (target), 0))
		      return false;
		  }
		else
		  {
		    *why = "cannot retarget an exit of the exit-free kernel";
		    if (!redirect_jump (jj, block_label (target), 0))
		      return false;
		  }
		*why = "the renamed branch does not recognise";
		if (!lms_rename_lr_insn_p (seq[i], j, i, slots[q].iter,
					       lr, &n, true))
		  return false;
		if (!find_edge (cur, target))
		  {
		    edge ne = make_edge (cur, target, 0);
		    edge fe;

		    ne->probability = profile_probability::even ();
		    fe = find_fallthru_edge (cur->succs);
		    if (fe)
		      fe->probability = profile_probability::even ();
		  }
		lms_dump (" bb%d:%u/%d@%dX->bb%d", cur->index, i,
			      slots[q].iter, slots[q].date, target->index);
		/* THE EXIT-FREE COPY IS OWNED.  Its instances carry their kernel
		   node and cycle like the counted kernel's, so lms_own_blocks
		   marks its blocks and the modulo schedule's cycles are its
		   bundles: the unrolled kernel must not be rescheduled by SCHED2.  */
		lms_group_tag (at, nd, slots[q].date,
				   slots[q].iter * 65536 + (int) i);
		nemit++;
		nx++;

		e = find_edge (cur, blocks[kfirst]);
		*why = "the exit-free kernel's chain has no fall-through";
		if (!e || !(e->flags & EDGE_FALLTHRU))
		  return false;
		cur = split_edge (e);
		at = BB_HEAD (cur);
		if (LABEL_P (at))
		  at = NEXT_INSN (at);
		*why = "no NOTE_INSN_BASIC_BLOCK in an exit-free chain block";
		if (!at || !NOTE_INSN_BASIC_BLOCK_P (at))
		  return false;
		continue;
	      }

	    c = emit_insn_after_noloc (copy_insn (PATTERN (seq[i])), at, NULL);
	    *why = "the renamed copy does not recognise";
	    if (!lms_rename_lr_insn_p (seq[i], c, i, slots[q].iter, lr,
					   &n, true))
	      return false;
	    if (!lms_relax_fix_insn (seq, slots, nodes, q, c, why))
	      return false;
	    lms_dump (" bb%d:%u/%d@%d", cur->index, i, slots[q].iter,
			  slots[q].date);
	    lms_group_tag (at, nd, slots[q].date,
			       slots[q].iter * 65536 + (int) i);	/* owned, as above */
	    at = c;
	    nemit++;
	    nk++;
	  }
	lms_dump ("\n");
	hw_last = cur;
	*why = "the exit-free kernel came out empty";
	if (nk == 0)
	  return false;

	if (ct_nohw)
	  {
	    /* T = 1: no loop-back at all.  The chain's last block already
	       falls through into the leftover copy, and with no closing
	       doloop_end the caller drops the inherited LOOPDO.  */
	    de = NULL;
	    lms_dump (";; lvx cms:   const trip: T=1, the exit-free copy"
			  " runs once in straight line, no LOOPDO\n");
	  }
	else
	  {
	    de = emit_jump_insn_after_noloc
		   ((cm == SImode
		     ? gen_doloop_end_si (hw_rtx, block_label (kbb))
		     : gen_doloop_end_di (hw_rtx, block_label (kbb))),
		    at);
	    JUMP_LABEL (de) = block_label (kbb);
	    LABEL_NUSES (JUMP_LABEL (de))++;
	    nemit++;
	    if (!find_edge (cur, kbb))
	      {
		edge be = make_edge (cur, kbb, 0);
		edge fe;

		be->probability = profile_probability::even ();
		fe = find_fallthru_edge (cur->succs);
		if (fe)
		  fe->probability = profile_probability::even ();
	      }
	  }
	lms_dump (";; lvx cms:   hwloop kernel bb%d..bb%d: %d insns,"
		      " %d data exits, counter r%d, trips (M-1)>>%d,"
		      " leftover in r%d bb%d\n", kbb->index, cur->index, nk,
		      nx, hwreg, logk, creg, blocks[kfirst]->index);

	/* THE HARDWARE LOOP IS THIS COPY, so the inherited LOOPDO is relinked
	   onto IT: reorg_loops runs before the pipeliner, so this relink is
	   the only mapper of DE.  Its LOOPDO goes after the SETUP in SBB --
	   where HW holds the trip count it must read -- its marker onto DE,
	   and the exit falls through into the remainder copy.  HW is dead
	   after the loop, so the zero store on the exit is removed by the
	   scheduler's DCE.  No counted exit is inside this copy by
	   construction, and no data exit by the restriction above.  */
	if (hk)
	  {
	    hk->closing = de;
	    hk->before = sbb;
	    hk->entry = kbb;
	    hk->exit = blocks[kfirst];
	    hk->kernel_exits = 0;
	    hk->bytes = 0;
	    for (basic_block b = kbb; b; b = b->next_bb)
	      {
		rtx_insn *bi;
		FOR_BB_INSNS (b, bi)
		  if (NONDEBUG_INSN_P (bi))
		    hk->bytes += get_attr_length (bi);
		if (b == cur)
		  break;
	      }
	  }
      }
    }

  /* THE KERNEL'S GEOMETRY, for the hardware-loop relink.
     The block before the kernel is the last prologue node; the exit is the
     main epilogue, which the closing instance falls into; the size is what
     LOOPDO's reach is checked against.  */
  if (hk && hk->closing != NULL && !hwkern)
    {
      hk->entry = blocks[kfirst];
      hk->before = kfirst > 0 ? blocks[kfirst - 1] : NULL;
      hk->exit = blocks[mainep];
      hk->bytes = 0;
      for (unsigned k = 0; k < nnode; k++)
	if (nodes[k].kind == LMS_NODE_KERNEL)
	  {
	    rtx_insn *bi;
	    FOR_BB_INSNS (blocks[k], bi)
	      if (NONDEBUG_INSN_P (bi))
		hk->bytes += get_attr_length (bi);
	  }
    }

  return true;
}

static bool
lms_emit_pipeline_finish (lms_emit_ctx &ctx)
{
  auto &seq = ctx.seq;
  auto &slots = ctx.slots;
  auto &nodes = ctx.nodes;
  auto &blocks = ctx.blocks;
  auto &nemit_out = ctx.nemit_out;
  auto &why = ctx.why;
  auto &nnode = ctx.nnode;
  auto &nemit = ctx.nemit;
  auto &hw_sbb = ctx.hw_sbb;
  auto &hw_kbb = ctx.hw_kbb;
  auto &hw_last = ctx.hw_last;
  auto &order = ctx.order;

  /* THE INSTANCE SET EACH BLOCK RECEIVED, printed so that what EXECUTES can
     be traced against the plan rather than reasoned about.
     One line per node: its kind, its block, and every (insn/iteration@date)
     it holds in emission order, with X marking a jump.  */
  if (lms_probe)
    for (unsigned k = 0; k < nnode; k++)
      {
	const char *kind = (nodes[k].kind == LMS_NODE_PROLOGUE ? "pro"
			    : nodes[k].kind == LMS_NODE_KERNEL ? "ker"
			    : nodes[k].main_epilogue ? "mainep" : "exitep");

	lms_dump (";; lvx cms:   trace node%u %s bb%d:", k, kind,
		      blocks[k]->index);
	for (unsigned oq = 0; oq < order.length (); oq++)
	  {
	    unsigned q = (unsigned) order[oq];

	    if (slots[q].node != (int) k)
	      continue;
	    lms_dump (" %d/%d@%d%s", slots[q].insn, slots[q].iter,
			  slots[q].date,
			  (slots[q].insn >= 0
			   && (unsigned) slots[q].insn < seq.length ()
			   && JUMP_P (seq[slots[q].insn])) ? "X" : "");
	  }
	lms_dump ("\n");
      }

  /* THE CFG AS BUILT, printed rather than inferred from the assembly:
     the edges are what an emission fault is about, so they are what
     gets dumped.  */
  if (lms_probe)
    for (unsigned k = 0; k < nnode; k++)
      {
	edge e;
	edge_iterator ei;
	const char *kind = (nodes[k].kind == LMS_NODE_PROLOGUE ? "pro"
			    : nodes[k].kind == LMS_NODE_KERNEL ? "ker"
			    : nodes[k].main_epilogue ? "mainep" : "exitep");
	lms_dump (";; lvx cms:   cfg node%u %s bb%d ->", k, kind,
		      blocks[k]->index);
	FOR_EACH_EDGE (e, ei, blocks[k]->succs)
	  lms_dump (" bb%d%s", e->dest->index,
			(e->flags & EDGE_FALLTHRU) ? "f" : "");
	lms_dump ("\n");
      }

  /* EVERYTHING BUILT IS MARKED AS BUILT, whether or not it is owned for
     bundling: the renamer reads this.  The hwkern blocks are
     marked too; the borrow saves the caller adds afterwards land in blocks
     already marked by their other insns.  */
  for (unsigned k = 0; k < blocks.length (); k++)
    {
      rtx_insn *bi;
      FOR_BB_INSNS (blocks[k], bi)
	lms_mark_pipelined (bi);
    }
  if (hw_sbb)
    {
      rtx_insn *bi;
      FOR_BB_INSNS (hw_sbb, bi)
	lms_mark_pipelined (bi);
    }
  for (basic_block b = hw_kbb; b; b = b->next_bb)
    {
      rtx_insn *bi;
      FOR_BB_INSNS (b, bi)
	lms_mark_pipelined (bi);
      if (b == hw_last)
	break;
    }
  *nemit_out = nemit;
  *why = NULL;
  return true;
}

/* THE EMISSION'S OWN REFUSALS, ASKED BEFORE THE CFG IS TOUCHED.  The
   hardware loop's demotions and the unfold guard's needs are decided by
   lms_emit_pipeline_pre and lms_emit_pipeline_guards from the plan, the
   live ranges and the free registers -- nothing there needs the blocks
   lms_make_nodes builds, except the kernel's fall-through, which this
   skips.  Run on the plan alone they answer the question early, and a
   `no' from the guards is an ordinary refusal: asked after make_nodes, as
   it was, the caller's rollback left the partial prologue and a LOOPDO
   naming a deleted label (an out-of-line init_array failed to link on
   "the unfold's guard needs the exit-free copy, and hwkern was declined").

   Only the guards' answer is returned.  If the pre phase itself refuses
   here, the real run is left to say so: its checks read the loop's
   original CFG now and the rebuilt one then, and a refusal that might be
   an artefact of the difference is not one to act on.  Dumps are muted,
   so the probe lines are the real run's.  */

bool
lms_emit_pipeline_dry (const struct lms_site *site,
			   const auto_vec<rtx_insn *> &seq,
			   const auto_vec<lms_slot> &slots,
			   const auto_vec<lms_node> &nodes,
			   const auto_vec<lms_lrange_part *> &lr,
			   unsigned HOST_WIDE_INT avail, int hwres,
			   const char **why)
{
  auto_vec<basic_block> noblocks;
  int nemit = 0;
  FILE *save = dump_file;
  bool ok = true;

  *why = NULL;
  dump_file = NULL;
  {
    lms_emit_ctx c (site, seq, slots, nodes, noblocks, lr, avail, &nemit,
		    why, NULL, hwres);
    c.dry = true;
    if (lms_emit_pipeline_pre (c))
      ok = lms_emit_pipeline_guards (c);
  }
  dump_file = save;
  return ok;
}

bool
lms_emit_pipeline (const struct lms_site *site,
		       const auto_vec<rtx_insn *> &seq,
		       const auto_vec<lms_slot> &slots,
		       const auto_vec<lms_node> &nodes,
		       const auto_vec<basic_block> &blocks,
		       const auto_vec<lms_lrange_part *> &lr,
		       unsigned HOST_WIDE_INT avail,
		       int *nemit_out, const char **why,
		       struct lms_hwkernel *hk,
		       /* The register withheld from the colouring for the
			  hardware loop's counter, or -1.  */
		       int hwres)
{
  lms_emit_ctx c (site, seq, slots, nodes, blocks, lr, avail, nemit_out, why, hk, hwres);

  if (!lms_emit_pipeline_pre (c))
    return false;
  if (!lms_emit_pipeline_guards (c))
    return false;
  if (!lms_emit_pipeline_scan (c))
    return false;
  if (!lms_emit_pipeline_refusals (c))
    return false;
  if (!lms_emit_pipeline_walk (c))
    return false;
  if (!lms_emit_pipeline_liveout (c))
    return false;
  if (!lms_emit_pipeline_entry (c))
    return false;
  if (!lms_emit_pipeline_hwloop (c))
    return false;
  /* LAST, AFTER EVERY STAGE THAT EMITS.  The anchor is a pass-through
     DEFINITION of each register still owed -- which is what keeps the value
     live across it, a CLOBBER having ended the live range and made the
     kernel's producer look dead.  But a definition is exactly what the stages
     that emit read to decide what a block still needs.  Run before them it
     made a drain look as though its incoming induction variable were
     redefined at the head and the reconciliation rebuilt it: `addd $r4 = $r4,
     $r23' once per epilogue stage, a staircase of real instructions caused by
     an insn whose whole purpose is to state a fact and compute nothing.
     Moving it past the walk and the live-out copies removed 50 of the 56
     instructions it was adding to TSVC_2; the last 6 were the entry stage,
     reading it the same way.  It needs only the plan's dates, so it can run
     once everything else has, and the insertion still puts it ahead of the
     drain's first real insn.  Only lms_emit_pipeline_finish follows, which
     reports and verifies rather than emitting.  */
  lms_drain_wait_report (c, c.site->loop);
  return lms_emit_pipeline_finish (c);
}

/* Repair an uncolourable kernel by SPILL/RESTORE at the current II.

   The difference from splitting, and it is the whole point: a split leaves two
   CONTIGUOUS ranges covering the same span, so occupancy -- and therefore
   MaxLive -- is unchanged.  A spill leaves two ranges with a GAP
   between the store and the reload, and across that gap the value is in memory
   and holds no register.  So a spill is the only one of these repairs that
   lowers pressure.

   For a value defined at D with consumers at U1 < .. < Uk, the register must
   be live at D and at every Ui, so the spillable interval is the largest gap
   between consecutive required points.  Store just after the earlier point,
   reload the cached-load latency before the later one, and the value's
   occupancy loses the interior.

   Costs, charged to the II test: two instructions per register, each a TINY and
   an LSU, the store also a MEMW; and the reload's latency on the path, priced
   CACHED at 3 because the slot is in the frame.  One spill slot per expansion
   copy, which the frame pays for and the register file does not, so it does
   not enter this test.  */

#define LMS_RELOAD_LATENCY 3

int
lms_spill_until_colourable (const auto_vec<rtx_insn *> &seq,
				const auto_vec<lms_arc> &arcs,
				const auto_vec<int> &sigma,
				const struct lvx_sched_resources *demand,
				int ii, int lo, int *spill_out, int *nodes_out,
				int *spill0_out)
{
  auto_vec<int> cdef, clast, cdeg, cnr, cec, cown;
  lms_collect_values (seq, arcs, sigma, ii, cdef, clast, cdeg, cnr, cec,
			  &cown);

  auto_vec<int> tiny, lsu;
  for (int c = 0; c < ii; c++)
    tiny.safe_push (0), lsu.safe_push (0);
  for (unsigned i = 0; i < seq.length (); i++)
    {
      struct lvx_sched_resources one;
      memset (&one, 0, sizeof (one));
      lms_resources_add (&one, seq[i]);
      tiny[(sigma[i] - lo) % ii] += (int) one.tiny_count;
      lsu[(sigma[i] - lo) % ii] += (int) one.lsu_count;
    }
  int tinycap = (int) lvx_issue_availability.tiny;
  int lsucap = (int) lvx_issue_availability.lsu;

  auto_vec<bool> declined;
  declined.safe_grow_cleared (cdeg.length ());
  for (unsigned v = 0; v < cdeg.length (); v++)
    declined[v] = false;

  int added_tiny = 0, added_lsu = 0, spills = 0;
  int why_nogap = 0, why_ii = 0, why_slot = 0, why_nocand = 0;
  for (int attempt = 0; attempt <= 8; attempt++)
    {
      int nn, ne, msq, spl, per, kun;
      lms_colour (cdef, clast, cdeg, cnr, cec, ii, lo,
		      &nn, &ne, &msq, &spl, &per, &kun);
      if (attempt == 0)
	*spill0_out = spl;
      if (spl == 0 || attempt == 8)
	{
	  *spill_out = spl;
	  *nodes_out = why_nogap * 1000000 + why_ii * 1000
		       + why_slot + why_nocand * 1000000000;
	  return spills;
	}

      /* Ruttenberg's victim: span over references, the largest first -- a long
	 range with one reader is worth spilling, one with many is not.  */
      int best = -1;
      double bestratio = -1.0;
      for (unsigned v = 0; v < cdeg.length (); v++)
	{
	  if (declined[v] || cdeg[v] <= 1 || cown[v] < 0)
	    continue;
	  int refs = 0;
	  for (unsigned a = 0; a < arcs.length (); a++)
	    if (arcs[a].src == (unsigned) cown[v]
		&& arcs[a].kind == LVX_ARC_REG_RAW)
	      refs++;
	  double ratio = (double) (clast[v] - cdef[v]) / MAX (refs, 1);
	  if (ratio > bestratio)
	    bestratio = ratio, best = (int) v;
	}
      if (best < 0)
	{
	  *spill_out = spl;
	  *nodes_out = why_nogap * 1000000 + why_ii * 1000
		       + why_slot + why_nocand * 1000000000;
	  return spills;
	}

      int d = cdef[best], last = clast[best], nr = cnr[best];
      int i = cown[best];

      /* The required points: the definition and every consumer inside this
	 value's own range.  */
      auto_vec<int> pts;
      pts.safe_push (d);
      for (unsigned a = 0; a < arcs.length (); a++)
	if (arcs[a].src == (unsigned) i && arcs[a].kind == LVX_ARC_REG_RAW)
	  {
	    int when = sigma[arcs[a].dst] + (int) arcs[a].omega * ii;
	    if (when > d && when <= last)
	      pts.safe_push (when);
	  }
      for (unsigned x = 0; x + 1 < pts.length (); x++)
	for (unsigned y = x + 1; y < pts.length (); y++)
	  if (pts[y] < pts[x])
	    std::swap (pts[x], pts[y]);

      /* The widest gap between consecutive required points.  */
      int gp = -1, gq = -1, gap = 0;
      for (unsigned x = 0; x + 1 < pts.length (); x++)
	if (pts[x + 1] - pts[x] > gap)
	  gap = pts[x + 1] - pts[x], gp = pts[x], gq = pts[x + 1];
      if (gp < 0)
	{
	  why_nocand++;
	  declined[best] = true;
	  continue;
	}

      int latd = MAX (1, lms_latency (seq[i]));
      int ts = (gp == d) ? d + latd : gp + 1;
      int tr = gq - LMS_RELOAD_LATENCY;
      if (tr <= ts)
	{
	  why_nogap++;
	  declined[best] = true;	/* no room for a memory round trip */
	  continue;
	}

      struct lvx_sched_resources dem2 = *demand;
      dem2.tiny_count += added_tiny;
      dem2.lsu_count += added_lsu;
      dem2.ninsns_count += added_tiny;
      if (!lms_repair_fits_ii_p (seq, arcs, &dem2, i, ii,
				     LMS_RELOAD_LATENCY, 2 * nr,
				     2 * nr, nr))
	{
	  why_ii++;
	  declined[best] = true;
	  continue;
	}

      /* Slots for the store and the reload, in their own modulo cycles.  */
      int cs = (ts - lo) % ii, cr = (tr - lo) % ii;
      if (tiny[cs] + nr > tinycap || lsu[cs] + nr > lsucap
	  || tiny[cr] + nr > tinycap || lsu[cr] + nr > lsucap)
	{
	  why_slot++;
	  declined[best] = true;
	  continue;
	}
      tiny[cs] += nr, lsu[cs] += nr;
      tiny[cr] += nr, lsu[cr] += nr;
      added_tiny += 2 * nr, added_lsu += 2 * nr;

      /* The value now occupies [D, TS] and [TR, LAST], with no register in
	 between -- which is what lowers MaxLive.  */
      clast[best] = ts;
      cdeg[best] = (ts - d + ii - 1) / ii;
      cdef.safe_push (tr);
      clast.safe_push (last);
      cdeg.safe_push ((last - tr + ii - 1) / ii);
      cnr.safe_push (nr);
      cec.safe_push (0);
      cown.safe_push (-1);		/* the reload, not a graph instruction */
      declined.safe_push (true);
      spills++;
    }
  return spills;
}

/* Repair an uncolourable kernel by SPLITTING RANGES at the current II, and
   report whether it worked.

   Each split replaces one value by two -- definition.copy and copy.last use
   -- and costs one COPYD per register at the copy's cycle.  A candidate is
   taken only if it keeps the II (lms_repair_fits_ii_p: the extra TINY must
   fit the resource budget and the extra cycle of latency must not push the
   parametric period past the II), and only if a cycle exists inside the
   producer-latency window with a free TINY in the cumulative table.

   Victim order is descending degree, which is what sets the expansion and so
   the node count.  Ruttenberg's span-over-references ratio would be the better
   choice for a SPILL, where the cost is the reference count; for a split the
   degree is what the repair reduces, so it is the natural key.  Capped at 8
   splits, after Ruttenberg's cap on escalation.  */

int
lms_split_until_colourable (const auto_vec<rtx_insn *> &seq,
				const auto_vec<lms_arc> &arcs,
				const auto_vec<int> &sigma,
				const struct lvx_sched_resources *demand,
				int ii, int lo, int *spill_out, int *nodes_out,
				int *spill0_out)
{
  auto_vec<int> cdef, clast, cdeg, cnr, cec, cown;
  lms_collect_values (seq, arcs, sigma, ii, cdef, clast, cdeg, cnr, cec,
			  &cown);

  /* Modulo TINY occupancy of the schedule, which the copies draw down.  */
  auto_vec<int> tiny;
  for (int c = 0; c < ii; c++)
    tiny.safe_push (0);
  for (unsigned i = 0; i < seq.length (); i++)
    {
      struct lvx_sched_resources one;
      memset (&one, 0, sizeof (one));
      lms_resources_add (&one, seq[i]);
      tiny[(sigma[i] - lo) % ii] += (int) one.tiny_count;
    }
  int tinycap = (int) lvx_issue_availability.tiny;
  int added_tiny = 0;

  /* Declining a candidate must NOT touch CDEG: that array is the colouring's
     input, so marking a value "skip" by zeroing its degree would shrink the
     graph and manufacture a colouring.  A separate flag keeps the two
     apart.  */
  auto_vec<bool> declined;
  declined.safe_grow_cleared (cdeg.length ());
  for (unsigned v = 0; v < cdeg.length (); v++)
    declined[v] = false;

  int splits = 0;
  for (int attempt = 0; attempt <= 8; attempt++)
    {
      int nn, ne, msq, spl, per, kun;
      lms_colour (cdef, clast, cdeg, cnr, cec, ii, lo,
		      &nn, &ne, &msq, &spl, &per, &kun);
      /* The colouring BEFORE any split, over the complete value list,
	 reported so the caller can compare it with the count the report
	 built.  */
      if (attempt == 0)
	*spill0_out = spl;
      if (spl == 0 || attempt == 8)
	{
	  *spill_out = spl;
	  *nodes_out = nn;
	  return splits;
	}

      /* Pick the splittable value with the largest degree.  */
      int best = -1;
      for (unsigned v = 0; v < cdeg.length (); v++)
	if (!declined[v] && cdeg[v] > 1 && cown[v] >= 0
	    && (best < 0 || cdeg[v] > cdeg[best]))
	  best = (int) v;
      if (best < 0)
	{
	  *spill_out = spl;
	  *nodes_out = nn;
	  return splits;
	}

      int d = cdef[best], last = clast[best], nr = cnr[best];
      int i = cown[best];

      /* Does a copy here keep the II, counting the copies already added?  */
      struct lvx_sched_resources dem2 = *demand;
      dem2.tiny_count += added_tiny;
      dem2.ninsns_count += added_tiny;
      if (!lms_repair_fits_ii_p (seq, arcs, &dem2, i, ii, 1, nr))
	{
	  declined[best] = true;	/* look at the next one */
	  continue;
	}

      /* A cycle in the producer-latency window with NR free TINY.  */
      int lat = MAX (1, lms_latency (seq[i]));
      int t = -1;
      for (int c = d + lat; c <= last - 1 && t < 0; c++)
	if (tiny[(c - lo) % ii] + nr <= tinycap)
	  t = c;
      if (t < 0)
	{
	  declined[best] = true;
	  continue;
	}

      /* Split: the value becomes def.copy, and a new value copy.last use.  */
      tiny[(t - lo) % ii] += nr;
      added_tiny += nr;
      clast[best] = t;
      cdeg[best] = (t - d + ii - 1) / ii;
      cdef.safe_push (t);
      clast.safe_push (last);
      cdeg.safe_push ((last - t + ii - 1) / ii);
      cnr.safe_push (nr);
      cec.safe_push (0);
      cown.safe_push (i);
      declined.safe_push (false);
      splits++;
    }
  return splits;
}

/* THE BUNDLE CARRIER.

   What the back end needs to know about a pipelined kernel is which of its
   instructions share a bundle, and the one place that fact lives after this
   pass is the insn itself: TImode on the first insn of each bundle, haifa's
   own convention, which final reads back.  During the pass the emitter
   works in finer terms -- the (node, date) GROUP each emitted slot belongs
   to, and the slot's place in the program's own order -- and this section
   holds those, derives the modes and the ownership marks from them once the
   emission is complete, checks the plan against the bundles it got, and
   frees everything before the pass ends.  Nothing here outlives the reorg.

   THE INVARIANT: an instruction schedule group always fits in a bundle, and
   bundling must never break a parallel group the scheduler assembled.  It
   is architectural -- bundling is bounded by the ten issue slots and the
   resource counters, while scheduling adds the micro-architectural
   resources on top, so a valid schedule is always bundleable and a
   violation is an authoring error upstream, never a thing to repair late.
   A violation is silent, and the symptom is never a bundle: a bundle reads
   every operand before it writes any, so two slots of one group may
   legitimately read and write the same register; split across two bundles
   that pair becomes a sequential clobber.  Hence an ICE (-mlms-assert-groups,
   on by default): a split group has no correct code to emit.

   ONE INSN PER SLOT IS TAGGED, the first emitted for it.  A slot can
   expand into a DEPENDENT sequence -- a doloop early exit becomes a
   decrement and then a branch reading what it wrote -- which cannot share
   a bundle by construction; the rest of the expansion is untagged and
   each such insn is a bundle alone.

   Keyed by INSN_UID, which restarts per function, so everything is freed
   with the function.  */
static int *lms_group;

static int *lms_key;

static int *lms_tag_region;	/* the emitting walk, see FLOW_REGION */

static int lms_group_max;

/* Where each tagged slot ended up: its group, the bundle it landed in, and
   the insn.  Collected once the bundles are final and checked in one pass,
   because the two slots of a split group need not be ADJACENT across the
   boundary -- a third slot may close the bundle and the hardware-loop setup
   may sit between them -- so an adjacency test sees nothing.  */
struct lms_group_rec
{
  int group;
  int bundle;
  int key;		/* program order of the slot: iteration, then index. */
  int region;		/* which pipelined loop: node numbers restart per
			   loop, so (node, date) alone collides between two
			   loops of one function.  */
  rtx_insn *insn;
};

static struct lms_group_rec *lms_group_recs;

static int lms_group_nrecs;

static int lms_group_recs_max;

/* WHAT THE PLAN MEANT EACH OPERAND TO READ.

   Every other check LMS has validates the MODEL against itself, and all of
   them can pass while the emitted code is wrong: the colouring is
   consistent, the intervals are right, no parallel group spans two bundles.
   What none of them asks is the one question that matters -- does an
   emitted use RECEIVE the value the plan assigned to it?

   Renaming is where the answer is known: for each operand slot it resolves
   the live range and the register that range's name holds.  Recording the
   pair makes the emitted stream checkable against the plan afterwards, which
   is what the group table alone could not do.  */
struct lms_flow_rec
{
  rtx_insn *insn;
  int root;		/* live-range root this operand belongs to.  */
  int reg;		/* the register its name was given.  */
  int nregs;
  int region;		/* which pipelined loop: roots are only comparable
			   within one, so OWNER is scoped by this.  */
  bool is_def;
  int p2;		/* the range's expansion factor.  With p2 > 1 a delayed
			   read names a DIFFERENT register from the def and the
			   linear walk judges it soundly; with p2 == 1 it names
			   the same one and only the order decides.  */
  bool dly;		/* a READ that takes the range's PREVIOUS-iteration
			   instance -- `lms_lrange_of''s delay flag, which
			   `lms_lrange_reg' resolves to another register
			   when the range is expanded and to the same one when
			   it is not.  A linear walk cannot judge it: see
			   `lms_flow_check'.  */
};

static struct lms_flow_rec *lms_flow_recs;

static int lms_flow_nrecs;

static int lms_flow_recs_max;

/* EVERY INSN THE PIPELINER EMITTED, by uid, whichever node it belongs to and
   whether or not its block is owned for bundling.  The group tags say which
   blocks the pipeliner BUNDLES; this says which blocks it BUILT, and the two
   differ because the acyclic blocks are handed to SCHED2: the inner-loop
   renamer is designed for code that never went through the pipeliner, so it
   must leave every pipelined block alone -- prologue, kernel copies,
   exit-free copy, SETUP, leftover copy, drains -- whether SCHED2
   reschedules them or not.  Derived from insns rather than kept as block
   pointers, for the reason the group marks are: blocks are renumbered and
   merged behind the emission's back.  */
static char *lms_pipelined;

static int lms_pipelined_max;

void
lms_mark_pipelined (rtx_insn *insn)
{
  int uid;

  if (insn == NULL || !NONDEBUG_INSN_P (insn))
    return;
  uid = INSN_UID (insn);
  if (uid < 0)
    return;
  if (uid >= lms_pipelined_max)
    {
      int old = lms_pipelined_max;

      lms_pipelined_max = uid + 256;
      lms_pipelined = (char *) xrealloc (lms_pipelined,
					     lms_pipelined_max);
      memset (lms_pipelined + old, 0, lms_pipelined_max - old);
    }
  lms_pipelined[uid] = 1;
}

/* Does BB hold an insn the pipeliner emitted?  */
bool
lms_pipelined_bb_p (basic_block bb)
{
  rtx_insn *insn;

  if (lms_pipelined == NULL)
    return false;
  FOR_BB_INSNS (bb, insn)
    if (NONDEBUG_INSN_P (insn) && INSN_UID (insn) < lms_pipelined_max
	&& lms_pipelined[INSN_UID (insn)])
      return true;
  return false;
}

int
lms_group_of_uid (int uid)
{
  if (lms_group == NULL || uid < 0 || uid >= lms_group_max)
    return 0;
  return lms_group[uid];
}

static int
lms_key_of_uid (int uid)
{
  if (lms_key == NULL || uid < 0 || uid >= lms_group_max)
    return 0;
  return lms_key[uid];
}

/* Tag the first insn emitted after AFTER as belonging to (NODE, DATE), with
   KEY its place in the program's own order -- iteration first, then index in
   SEQ.  The key is what separates a WAR pair from a RAW one, and only the WAR
   pair is at risk from a split.  */
void
lms_group_tag (rtx_insn *after, int node, int date, int key)
{
  rtx_insn *first = after ? NEXT_INSN (after) : NULL;
  int uid;

  if (first == NULL || node < 0 || date < 0)
    return;
  uid = INSN_UID (first);
  if (uid < 0)
    return;
  if (uid >= lms_group_max)
    {
      int old = lms_group_max;

      lms_group_max = uid + 256;
      lms_group = (int *) xrealloc (lms_group,
					lms_group_max * sizeof (int));
      lms_key = (int *) xrealloc (lms_key,
				      lms_group_max * sizeof (int));
      lms_tag_region = (int *) xrealloc (lms_tag_region,
					     lms_group_max * sizeof (int));
      memset (lms_group + old, 0,
	      (lms_group_max - old) * sizeof (int));
      memset (lms_key + old, 0, (lms_group_max - old) * sizeof (int));
      memset (lms_tag_region + old, 0,
	      (lms_group_max - old) * sizeof (int));
    }
  /* Non-zero marks "tagged", so node 0 date 0 is distinguishable from
     untagged.  */
  lms_group[uid] = 1 + (node << 16) + (date & 0xffff);
  lms_key[uid] = key;
  lms_tag_region[uid] = lms_flow_region;
}

/* The insns a bundle is made of: not a note, not a debug insn, and not a
   USE or CLOBBER, which the schedulers never annotate and final never
   prints.  */
static bool
lms_bundle_member_p (rtx_insn *insn)
{
  return (NONDEBUG_INSN_P (insn)
	  && GET_CODE (PATTERN (insn)) != USE
	  && GET_CODE (PATTERN (insn)) != CLOBBER);
}

/* THE BLOCKS THE PIPELINER OWNS, AND THE BUNDLES IT WANTS IN THEM -- ONLY
   THE KERNELS THAT LOOP IN SOFTWARE, and the exit-free copy the hardware
   loop runs.  The prologue, the leftover copy and the drains are emitted
   without group tags and so are never marked: SCHED2 schedules them.

   WHY LMS HAS TO OWN THEM.  Its cycles are otherwise advisory: SCHED2
   rebuilds the dependence graph from the RTL and reschedules.  So "these
   two slots share a cycle, therefore a bundle, therefore the reader sees
   the old value" is not guaranteed by the plan alone.  Marking the blocks
   BB_DISABLE_SCHEDULE keeps SCHED2 out (sched-ebb.cc), after which a LMS
   cycle IS a bundle.

   THE MARK IS DERIVED FROM THE INSNS, NOT FROM THE PLAN'S BLOCK ARRAY,
   because cleanup_cfg runs in between: it renumbers and merges, and a
   pipeline prologue can end up merged into the function's entry block.  A
   block list captured during emission goes stale; BLOCK_FOR_INSN of a
   tagged insn cannot.

   TIMODE IS THE CARRIER, haifa's own convention (haifa-sched.cc: "TImode
   indicates that the instruction is expected not to be able to issue on the
   same cycle as the previous insn"), so it survives the passes between here
   and final with no side table to keep in step.  Three things start a
   bundle:

     the first insn of an owned block -- a bundle cannot be entered in the
       middle, and after this nothing else will annotate these blocks;
     a new (node, date) group -- the group IS the parallel set, and slots of
       one cycle lying in DIFFERENT nodes are already a sequential stream,
       which is why the key is the pair and not the date;
     an untagged insn -- only a slot's first insn carries a tag, and the rest
       are dependent sequences that must not share a bundle: a doloop early
       exit is a decrement and then a branch reading what it wrote, and the
       hardware-loop setup is four insns chained through two registers.

   Returns whether any block is owned.  */
bool
lms_own_blocks (void)
{
  basic_block bb;
  bool any = false;

  if (!lms_own_bundles || lms_group == NULL)
    return false;

  /* Mark first, from the insns, so a merge cannot lose a block.  */
  FOR_EACH_BB_FN (bb, cfun)
    {
      rtx_insn *insn;

      FOR_BB_INSNS (bb, insn)
	if (NONDEBUG_INSN_P (insn)
	    && lms_group_of_uid (INSN_UID (insn)) != 0)
	  {
	    bb->flags |= BB_DISABLE_SCHEDULE;
	    any = true;
	    break;
	  }
    }
  if (!any)
    return false;

  if (dump_file && lms_probe)
    {
      fprintf (dump_file, ";; lvx cms: OWNED blocks:");
      FOR_EACH_BB_FN (bb, cfun)
	if (bb->flags & BB_DISABLE_SCHEDULE)
	  fprintf (dump_file, " bb%d", bb->index);
      fprintf (dump_file, "\n");
    }

  FOR_EACH_BB_FN (bb, cfun)
    {
      rtx_insn *insn;
      int prev_group = -1;
      bool first = true;

      if (!(bb->flags & BB_DISABLE_SCHEDULE))
	continue;
      FOR_BB_INSNS (bb, insn)
	{
	  int g;

	  if (!lms_bundle_member_p (insn))
	    continue;
	  g = lms_group_of_uid (INSN_UID (insn));
	  if (first || g == 0 || g != prev_group)
	    PUT_MODE (insn, TImode);
	  else
	    PUT_MODE (insn, VOIDmode);
	  prev_group = g;
	  first = false;
	}
    }
  return true;
}

/* THE DATES, FOR THE ANNOTATION ONLY.  Final prints `# (end cycle N)' after
   each bundle from CYCLE, a table of MAX_UID entries the list scheduler
   fills for the blocks it schedules; the owned blocks take the plan's own
   date, so the plan can be read off the assembly.  Nothing else reads it.  */
void
lms_seed_dates (short *cycle, int max_uid)
{
  if (cycle == NULL || lms_group == NULL)
    return;
  for (int uid = 0; uid < max_uid && uid < lms_group_max; uid++)
    if (lms_group[uid] != 0)
      {
	int date = (lms_group[uid] - 1) & 0xffff;

	cycle[uid] = date < SHRT_MAX ? date : SHRT_MAX;
      }
}

void
lms_flow_record (rtx_insn *insn, int root, int reg, int nregs, bool is_def,
		     bool dly, int p2)
{
  if (insn == NULL || root < 0 || reg < 0)
    return;
  if (lms_flow_nrecs >= lms_flow_recs_max)
    {
      lms_flow_recs_max = lms_flow_recs_max * 2 + 128;
      lms_flow_recs
	= (struct lms_flow_rec *) xrealloc (lms_flow_recs,
						lms_flow_recs_max
						* sizeof (*lms_flow_recs));
    }
  lms_flow_recs[lms_flow_nrecs].insn = insn;
  lms_flow_recs[lms_flow_nrecs].root = root;
  lms_flow_recs[lms_flow_nrecs].reg = reg;
  lms_flow_recs[lms_flow_nrecs].nregs = MAX (nregs, 1);
  lms_flow_recs[lms_flow_nrecs].region = lms_flow_region;
  lms_flow_recs[lms_flow_nrecs].is_def = is_def;
  lms_flow_recs[lms_flow_nrecs].dly = dly;
  lms_flow_recs[lms_flow_nrecs].p2 = p2;
  lms_flow_nrecs++;
}

static void
lms_group_record (rtx_insn *insn, int g, int bundle)
{
  if (lms_group_nrecs >= lms_group_recs_max)
    {
      lms_group_recs_max = lms_group_recs_max * 2 + 64;
      lms_group_recs
	= (struct lms_group_rec *) xrealloc (lms_group_recs,
						 lms_group_recs_max
						 * sizeof (*lms_group_recs));
    }
  lms_group_recs[lms_group_nrecs].group = g;
  lms_group_recs[lms_group_nrecs].bundle = bundle;
  lms_group_recs[lms_group_nrecs].key = lms_key_of_uid (INSN_UID (insn));
  lms_group_recs[lms_group_nrecs].region
    = lms_tag_region[INSN_UID (insn)];
  lms_group_recs[lms_group_nrecs].insn = insn;
  lms_group_nrecs++;
}

/* EVERY SPLIT GROUP THAT CHANGES THE ANSWER, checked once the function's
   bundles are all decided.

   A split group is not by itself a wrong answer: SCHED2 re-schedules and
   re-bundles the blocks LMS does not own, so a group there is separated
   routinely in code that is correct.  What a bundle gives
   and a split takes away is READ-BEFORE-WRITE -- inside one bundle every
   operand is read before any is written, so a slot may read the register
   another slot of its group writes and see the OLD value.  Split, it sees the
   new one.

   So the error is exactly: one slot WRITES a register that a LATER slot of the
   same group READS, with a bundle boundary between them.  The other direction
   is harmless, the reader having already read before the writer runs, which is
   what the bundle would have done anyway.

   An ICE rather than a diagnostic because there is no correct code to emit
   -- the requirement belongs in the dependence graph, and reaching here
   means it was not expressed there.  */
static void
lms_group_check (FILE *file)
{
  /* IS THE TABLE EVEN POPULATED?  "Zero splits" is only evidence when there
     were pairs to test: LMS places its own boundaries and a group should
     never span two, so a vacuous check and a clean one look identical from
     the outside.  */
  if (lms_probe_groups && file)
    {
      int ngroups = 0, nbundles = 0, npair = 0;
      for (int a = 0; a < lms_group_nrecs; a++)
	{
	  int k;
	  for (k = 0; k < a; k++)
	    if (lms_group_recs[k].group == lms_group_recs[a].group)
	      break;
	  if (k == a)
	    ngroups++;
	  for (k = 0; k < a; k++)
	    if (lms_group_recs[k].bundle == lms_group_recs[a].bundle)
	      break;
	  if (k == a)
	    nbundles++;
	  for (k = a + 1; k < lms_group_nrecs; k++)
	    if (lms_group_recs[k].group == lms_group_recs[a].group
		&& lms_group_recs[k].region == lms_group_recs[a].region
		&& lms_group_recs[k].bundle != lms_group_recs[a].bundle)
	      npair++;
	}
      fprintf (file, ";; lvx cms: GROUPTAB recs=%d groups=%d bundles=%d"
	       " cross-bundle-pairs=%d\n", lms_group_nrecs, ngroups,
	       nbundles, npair);
      /* EVERY RECORD, so "no cross-bundle pair" can be checked against the
	 emitted code rather than believed.  When two plan-simultaneous
	 instances share a register on a read-before-write that only one
	 bundle provides, yet the emitted code places the write bundles before
	 the read, either they are not both recorded or the group key does not
	 separate what it should, and only the records can say which.  */
      for (int a = 0; a < lms_group_nrecs; a++)
	fprintf (file, ";; lvx cms: GROUPREC uid=%d rgn=%d node=%d cycle=%d"
		 " bundle=%d key=%d\n",
		 INSN_UID (lms_group_recs[a].insn),
		 lms_group_recs[a].region,
		 (lms_group_recs[a].group - 1) >> 16,
		 (lms_group_recs[a].group - 1) & 0xffff,
		 lms_group_recs[a].bundle, lms_group_recs[a].key);
    }
  for (int a = 0; a < lms_group_nrecs; a++)
    for (int b = a + 1; b < lms_group_nrecs; b++)
      {
	rtx set;

	/* ONE LOOP'S GROUPS ONLY: the node numbers and the dates both
	   restart with each pipelined loop, so two loops of one function
	   can share a (node, date) and must not be compared.  */
	if (lms_group_recs[a].group != lms_group_recs[b].group
	    || lms_group_recs[a].region != lms_group_recs[b].region
	    || lms_group_recs[a].bundle == lms_group_recs[b].bundle)
	  continue;
	/* A IS THE WRITER AND B THE READER IN EMISSION ORDER.  That is only a
	   LOST value if B came FIRST in the program's own order, so that B
	   must see what was there before A -- which one bundle would have
	   given it and two bundles do not.  The other way round is a RAW pair
	   and emission order is its semantics: B is SUPPOSED to see A's new
	   value, and a boundary between them changes nothing.  Without this
	   test the check fires on correct code.  */
	if (lms_group_recs[b].key >= lms_group_recs[a].key)
	  {
	    /* REPORTED, NOT SILENT, UNDER -mlms-probe-groups.  The filter's
	       premise is that a reader later in program order WANTS this
	       writer's value, so a boundary between them changes nothing.
	       That is false when a THIRD insn writes the same register
	       between them after renaming: the reader's operand then comes
	       from that third insn, renamed to the same register, and
	       program order says nothing about the pair this test drops.  */
	    rtx s2 = single_set (lms_group_recs[a].insn);
	    if (lms_probe_groups && file && s2 != NULL_RTX
		&& REG_P (SET_DEST (s2))
		&& reg_referenced_p (SET_DEST (s2),
				     PATTERN (lms_group_recs[b].insn)))
	      fprintf (file, ";; lvx cms: GROUPRAW insn %d writes %s,"
		       " insn %d reads it LATER in program order,"
		       " node %d cycle %d, keys %d then %d\n",
		       INSN_UID (lms_group_recs[a].insn),
		       reg_names[REGNO (SET_DEST (s2))],
		       INSN_UID (lms_group_recs[b].insn),
		       (lms_group_recs[a].group - 1) >> 16,
		       (lms_group_recs[a].group - 1) & 0xffff,
		       lms_group_recs[a].key, lms_group_recs[b].key);
	    continue;
	  }
	set = single_set (lms_group_recs[a].insn);
	if (set == NULL_RTX || !REG_P (SET_DEST (set)))
	  continue;
	if (!reg_referenced_p (SET_DEST (set),
			       PATTERN (lms_group_recs[b].insn)))
	  continue;
	if (!lms_assert_groups)
	  {
	    /* A report instead of the ICE, under -mno-lms-assert-groups.  */
	    if (file)
	      fprintf (file, ";; lvx cms: GROUPSPLIT insn %d writes %s,"
		       " insn %d reads it, node %d cycle %d\n",
		       INSN_UID (lms_group_recs[a].insn),
		       reg_names[REGNO (SET_DEST (set))],
		       INSN_UID (lms_group_recs[b].insn),
		       (lms_group_recs[a].group - 1) >> 16,
		       (lms_group_recs[a].group - 1) & 0xffff);
	    continue;
	  }
	internal_error ("LVX: bundling split a parallel instruction group "
			"across a write: insn %d writes %s and insn %d reads "
			"it, both slots of node %d at cycle %d, and they "
			"landed in different bundles",
			INSN_UID (lms_group_recs[a].insn),
			reg_names[REGNO (SET_DEST (set))],
			INSN_UID (lms_group_recs[b].insn),
			(lms_group_recs[a].group - 1) >> 16,
			(lms_group_recs[a].group - 1) & 0xffff);
      }
}

/* DOES EVERY EMITTED USE RECEIVE THE VALUE THE PLAN ASSIGNED IT?  The one
   question none of LMS's other checks can ask.

   The flow records say, per emitted operand, which live range the plan meant
   it to be -- `lms_flow_record', filled at renaming.  The group records
   say which BUNDLE each emitted insn landed in (lms_verify_bundles reads
   them off the TImode marks), which is the unit in which a read precedes
   every write.  Joining them gives the emitted dataflow, and
   the check is then simply: walk the bundles in emission order, and before
   applying a bundle's writes, confirm that each of its reads finds the live
   range it expects in the register it reads.

   Why the bundle and not the insn is the step: inside one bundle every source
   is read before any result is written, so a reader and a writer of one
   register coexist legally and the reader sees the OLD value.  That is the
   property GCC's sequential insn stream cannot express, so a same-cycle WAR
   is linearised as a RAW.  Stepping per bundle models the hardware;
   stepping per insn would re-import the confusion.

   OWNER starts unknown, and an unknown register is not reported: the first
   bundle's reads legitimately come from the preheader.  Only a register this
   walk has SEEN written can be judged, which makes the check sound on an
   entry it cannot see rather than noisy.

   AND A LOOP-CARRIED READ IS NOT A LINEAR READ.  The kernel
   is ONE copy of the body that executes once per iteration, so a read whose
   range is taken at a DELAY -- `lms_lrange_of''s `dly', the previous
   iteration's instance -- expects a value this pass has not written.  Where
   the range is expanded that is another register and the walk judges it
   correctly; where it is not, it is the SAME register, and the def of the
   current iteration may sit textually BEFORE the read.  A linear pass then
   finds the new value and calls correct code wrong.

   SEPARATED AS FLOWCARRIED, AND NOT THEREBY DECLARED BENIGN.  The split is
   so that FLOWBAD holds only what one pass can decide, which is what makes a
   FLOWBAD count comparable between two configurations.  It is NOT a
   statement that the carried reads are correct, and the two sub-cases are
   not equally innocent:

     p2 >= 2: expansion gives the delayed read a different register from the
       def, so which copy is current depends on the iteration parity the walk
       does not carry.  Genuinely undecidable here.

     p2 == 1: the def and the delayed read share the one register, so a
       register holding a DIFFERENT range at the read means the previous
       iteration's value is gone, and no iteration subtlety restores it.
       Suspicious: such a report may point at a real miscompile rather than
       being spurious.

   `carried-ambiguous' counts the other side of the same coin: a p2 == 1
   delayed read whose register DOES hold the expected root, which cannot be
   told from this iteration's def having already run.  */
static void
lms_flow_check (FILE *file)
{
  int owner[FIRST_PSEUDO_REGISTER];
  int writer[FIRST_PSEUDO_REGISTER];
  int wregion[FIRST_PSEUDO_REGISTER];
  int cur_region = -1;
  int carried_bad = 0;
  int carried_ambig = 0;
  int a;

  if (lms_flow_nrecs == 0 || lms_group_nrecs == 0)
    return;
  for (int r = 0; r < FIRST_PSEUDO_REGISTER; r++)
    owner[r] = -1, writer[r] = -1, wregion[r] = -1;

  /* The group records are appended in output order, so consecutive ones with
     the same BUNDLE are one bundle.  */
  a = 0;
  while (a < lms_group_nrecs)
    {
      int b = a;

      /* THE REGION, FROM THE RECORDS THEMSELVES.

	 OWNER must not be carried from one pipelined loop into the next: the
	 ordinary code between them writes registers and has no flow records,
	 so the map goes stale and every later read looks wrong, pairing
	 ranges from DIFFERENT LOOPS.

	 A GAP IN THE BUNDLE NUMBERING IS THE WRONG SIGNAL: a loop's prologue,
	 kernel and epilogue bundles are not contiguous in the function's
	 numbering, so invalidating on a gap wipes the map inside the region
	 and a real violation goes unreported.  The region id each record
	 carries is the signal; nothing else distinguishes two loops, since
	 node numbers restart per loop.  */

      while (b < lms_group_nrecs
	     && lms_group_recs[b].bundle == lms_group_recs[a].bundle)
	b++;

      /* This bundle's region, taken from the first flow record that matches
	 any of its insns; -1 when none does, which leaves OWNER alone.  */
      {
	int reg_here = -1;

	for (int i = a; i < b && reg_here < 0; i++)
	  for (int f = 0; f < lms_flow_nrecs && reg_here < 0; f++)
	    if (lms_flow_recs[f].insn == lms_group_recs[i].insn)
	      reg_here = lms_flow_recs[f].region;
	if (reg_here >= 0 && reg_here != cur_region)
	  {
	    for (int r = 0; r < FIRST_PSEUDO_REGISTER; r++)
	      owner[r] = -1, writer[r] = -1;
	    cur_region = reg_here;
	  }
      }

      /* Reads first, against the owners as they stand before this bundle.  */
      for (int i = a; i < b; i++)
	for (int f = 0; f < lms_flow_nrecs; f++)
	  {
	    struct lms_flow_rec *fr = &lms_flow_recs[f];

	    if (fr->insn != lms_group_recs[i].insn || fr->is_def)
	      continue;
	    for (int t = 0; t < fr->nregs; t++)
	      {
		int r = fr->reg + t;

		if (r < 0 || r >= FIRST_PSEUDO_REGISTER || owner[r] < 0)
		  continue;
		if (owner[r] == fr->root)
		  {
		    /* For an UNEXPANDED range the def and the
		       delayed read share the register, so `holds the expected
		       root' is equally consistent with the previous
		       iteration's value still standing (right) and with this
		       iteration's def having already run (wrong).  One pass
		       cannot separate them; the count says how much of the
		       check rests on that.  */
		    if (fr->dly && fr->p2 <= 1)
		      carried_ambig++;
		    continue;
		  }
		if (fr->dly)
		  {
		    /* A read of the previous iteration's instance, which
		       this walk does not hold.  Separated from FLOWBAD so the
		       judged count stays comparable across configurations --
		       not dismissed; p2 == 1 here is suspicious.  */
		    carried_bad++;
		    if (file)
		      fprintf (file, ";; lvx cms: FLOWCARRIED insn %d reads"
			       " %s expecting lr%d(rgn%d) of the PREVIOUS"
			       " iteration; it holds lr%d(rgn%d) written by"
			       " insn %d -- not judged by this walk, p2=%d\n",
			       INSN_UID (fr->insn),
			       reg_names[r], fr->root, fr->region, owner[r],
			       wregion[r], writer[r], fr->p2);
		    continue;
		  }
		if (file)
		  /* BOTH SIDES' REGIONS: roots are per-loop indices, so
		     `expecting lr1 but holds lr2' says nothing until it also
		     says whether the two lr numbers belong to the SAME loop.
		     Without this a genuine report cannot be told from a
		     scoping leak.  */
		  fprintf (file, ";; lvx cms: FLOWBAD insn %d reads %s"
			   " expecting lr%d(rgn%d), but it holds lr%d(rgn%d)"
			   " written by insn %d\n", INSN_UID (fr->insn),
			   reg_names[r], fr->root, fr->region, owner[r],
			   wregion[r], writer[r]);
	      }
	  }

      /* AND THE WRITES THE MODEL DOES NOT TRACK.

	 LMS emits insns inside a region that never go through the renamer --
	 the entry copies, the hardware-loop setup, the drain's reconciliation
	 -- built with `gen_rtx_SET' directly.  They are group-tagged, they
	 write registers, and they leave NO flow record, so without this OWNER
	 would keep naming a range whose register has since been overwritten
	 by one of them.

	 Such an insn makes its destinations UNKNOWN rather than wrong -- the
	 model has nothing to say about them -- so they are cleared, and a
	 cleared register is never judged.  */
      for (int i = a; i < b; i++)
	{
	  bool tracked = false;

	  for (int f = 0; f < lms_flow_nrecs && !tracked; f++)
	    if (lms_flow_recs[f].insn == lms_group_recs[i].insn)
	      tracked = true;
	  if (!tracked && INSN_P (lms_group_recs[i].insn))
	    {
	      HARD_REG_SET stores;

	      CLEAR_HARD_REG_SET (stores);
	      note_stores (lms_group_recs[i].insn, record_hard_reg_sets,
			   &stores);
	      for (int r = 0; r < FIRST_PSEUDO_REGISTER; r++)
		if (TEST_HARD_REG_BIT (stores, r))
		  owner[r] = -1, writer[r] = -1;
	    }
	}

      /* Then the writes, which land at the end of the bundle.  */
      for (int i = a; i < b; i++)
	for (int f = 0; f < lms_flow_nrecs; f++)
	  {
	    struct lms_flow_rec *fr = &lms_flow_recs[f];

	    if (fr->insn != lms_group_recs[i].insn || !fr->is_def)
	      continue;
	    for (int t = 0; t < fr->nregs; t++)
	      {
		int r = fr->reg + t;

		if (r >= 0 && r < FIRST_PSEUDO_REGISTER)
		  owner[r] = fr->root, writer[r] = INSN_UID (fr->insn),
		  wregion[r] = fr->region;
	      }
	  }
      a = b;
    }

  /* COVERAGE, STATED RATHER THAN ASSUMED.  Only insns the group table records
     are walked, and it holds fewer records than the plan has slots.  A flow
     record whose insn is in no bundle is never judged, so the count of those
     is part of the result: a clean report over half the operands is not a
     clean report.  */
  if (file)
    {
      int seen = 0, unseen = 0;

      for (int f = 0; f < lms_flow_nrecs; f++)
	{
	  bool found = false;

	  for (int i = 0; i < lms_group_nrecs && !found; i++)
	    if (lms_group_recs[i].insn == lms_flow_recs[f].insn)
	      found = true;
	  if (found)
	    seen++;
	  else
	    unseen++;
	}
      int nb = 0;

      for (int i = 0; i < lms_group_nrecs; i++)
	if (i == 0 || lms_group_recs[i].bundle
		      != lms_group_recs[i - 1].bundle)
	  nb++;
      int carried_ops = 0;

      for (int f = 0; f < lms_flow_nrecs; f++)
	if (!lms_flow_recs[f].is_def && lms_flow_recs[f].dly)
	  carried_ops++;
      fprintf (file, ";; lvx cms: FLOWTAB operands=%d checked=%d"
	       " not-in-any-bundle=%d bundles=%d loop-carried=%d"
	       " carried-unjudged=%d carried-ambiguous=%d\n",
	       lms_flow_nrecs,
	       seen, unseen, nb, carried_ops, carried_bad, carried_ambig);
    }
}

/* THE PLAN AGAINST THE BUNDLES IT GOT.  Run once the owned blocks carry
   their TImode marks and before anything else runs: nothing reschedules an
   owned block afterwards, so the bundles read here are the bundles final
   prints.  A bundle starts at a TImode member insn or at the first member
   of a block, and the records number them in layout order.  Reports go to
   the dump; a split group is an ICE unless -mno-lms-assert-groups.  */
void
lms_verify_bundles (void)
{
  basic_block bb;
  int bundle = 0;

  if (lms_group == NULL)
    return;
  FOR_EACH_BB_FN (bb, cfun)
    {
      rtx_insn *insn;
      bool first = true;

      if (!(bb->flags & BB_DISABLE_SCHEDULE))
	continue;
      FOR_BB_INSNS (bb, insn)
	{
	  int g;

	  if (!lms_bundle_member_p (insn))
	    continue;
	  if (first || GET_MODE (insn) == TImode)
	    bundle++;
	  first = false;
	  g = lms_group_of_uid (INSN_UID (insn));
	  if (g != 0)
	    lms_group_record (insn, g, bundle);
	}
    }
  lms_group_check (dump_file);
  if (lms_probe_flow)
    lms_flow_check (dump_file);
}

/* THE MARKS, RE-ASSERTED AFTER EVERYTHING THAT CAN DELETE AN INSN.

   A bundle boundary is a TImode mark ON AN INSN, so deleting that insn
   deletes the boundary and merges its bundle into the one before -- which
   puts a producer and its consumer in one bundle, and the consumer then
   reads the previous value.  The reorg itself deletes grouped insns after
   lms_own_blocks has marked them (a dead first-of-group among the pipeline's
   own copies), so the marks must be derived again once nothing else will
   delete: the group table is keyed by uid and says what each SURVIVING insn
   belongs to, so re-deriving is exact rather than approximate.

   Reports, under -mlms-probe, which grouped insns went: a boundary lost this
   way was silent before, and the count is the only sign the repair did
   anything.  */

void
lms_remark_bundles (void)
{
  basic_block bb;
  int nfix = 0;

  if (lms_group == NULL)
    return;
  /* Say what is being repaired before repairing it: a boundary lost this way
     was silent, and the count is the only sign the repair did anything.  */
  if (dump_file && lms_probe)
    FOR_EACH_BB_FN (bb, cfun)
      {
	rtx_insn *insn;
	int prev_group = -1;
	bool first = true;

	if (!(bb->flags & BB_DISABLE_SCHEDULE))
	  continue;
	FOR_BB_INSNS (bb, insn)
	  {
	    int g;
	    machine_mode want;

	    if (!lms_bundle_member_p (insn))
	      continue;
	    g = lms_group_of_uid (INSN_UID (insn));
	    want = (first || g == 0 || g != prev_group) ? TImode : VOIDmode;
	    if (GET_MODE (insn) != want)
	      {
		if (nfix++ == 0)
		  fprintf (dump_file, ";; lvx cms: REMARK fixes:");
		fprintf (dump_file, " %d(bb%d,g%d,%s)", INSN_UID (insn),
			 bb->index, g, want == TImode ? "->TI" : "->VOID");
	      }
	    prev_group = g;
	    first = false;
	  }
      }
  if (nfix)
    fprintf (dump_file, "\n");
  lms_own_blocks ();
}

/* Everything above is per function, keyed by uid: freed at the end of the
   reorg, after the renamer has asked its last question.  */
void
lms_bundles_free (void)
{
  free (lms_group);
  lms_group = NULL;
  free (lms_key);
  lms_key = NULL;
  free (lms_tag_region);
  lms_tag_region = NULL;
  lms_group_max = 0;
  free (lms_pipelined);
  lms_pipelined = NULL;
  lms_pipelined_max = 0;
  free (lms_group_recs);
  lms_group_recs = NULL;
  lms_group_nrecs = 0;
  lms_group_recs_max = 0;
  free (lms_flow_recs);
  lms_flow_recs = NULL;
  lms_flow_nrecs = 0;
  lms_flow_recs_max = 0;
  lms_flow_region = 0;
}
