/* Late Modulo Scheduling for LVX: the driver.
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

/* THE DRIVER of the software pipeliner: for each innermost loop the back
   end hands it, the phases that take the loop from its dependence graph to
   an emitted pipeline -- graph, bounds, the interval ladder, the schedule's
   shape and pressure, colouring, plan, renaming, emission, statistics and
   the report -- with the unfold's two phases called from lms-unfold.cc, and
   above them the per-loop entry, eligibility, the II floor and the walk
   over the function's loops.  The work the phases call lives in
   lms-graph.cc, lms-liverange.cc, lms-construct.cc and lms-unfold.cc;
   lms-int.h is what the five files share, lms.h what the back end and the
   engines see.  The engines -- CMS, SMS and the integer program -- decide
   DATES at a given initiation interval and nothing else: a rule that is
   about the PROGRAM belongs to the framework and reaches an engine as an
   arc or as an acceptance refusal, so that no engine has to know it
   exists.  */

#define IN_TARGET_CODE 1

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

static bool
lms_pipeline_loop_graph (lms_loop_ctx &ctx)
{
  auto &loop = ctx.loop;
  auto &body = ctx.body;
  auto &seq = ctx.seq;
  auto &arcs = ctx.arcs;
  auto &height = ctx.height;
  auto &dropped_safelen = ctx.dropped_safelen;
  auto &lrdropped = ctx.lrdropped;
  auto &prop = ctx.prop;



  /* Whether the CTRL_LIVEOUT drop was actually applied to THIS loop, which
     is what the commitment verifier must be gated on -- not on the option
     being enabled.  */

  {
    const char *gwhy = "the body graph cannot be built";

    if (!lms_build_graph (loop, body, seq, arcs, height, &dropped_safelen,
			      lrdropped, NULL, &gwhy))
      {
	lms_dump (";; lvx cms: fn=%s loop %d declined, %s\n",
		      current_function_name (), loop->num, gwhy);
	return false;
      }
  }

  /* COPY PROPAGATION, BETWEEN THE GRAPH AND THE BOUNDS.
     Here because it changes RecMII and the bounds are computed next, and
     because it needs nothing a schedule would have to provide: the candidate
     test is the arcs plus a per-operand tie check.  */
  /* IDENTIFY, THEN REBUILD.

     Redirecting the arcs in place and telling only the live-range builder
     would give the renaming the right register and nothing to protect it: the
     arcs would predate the record, so no anti-dependence would keep the source
     live from its definition to the new reader.

     So the record is made first and the graph is built again knowing it.
     One description of the dependences, derived once, with the flow arc
     and the anti-dependences both coming out of the same walks -- and
     HEIGHT out of the rebuild rather than needing its own repair.  */
  if (lms_copy_prop && lms_find_copy_prop (seq, arcs, &prop))
    {
      lms_dump (";; lvx cms: fn=%s loop %d cprop found=%u, rebuilding\n",
		    current_function_name (), loop->num, prop.length ());
      arcs.truncate (0);
      height.truncate (0);
      if (!lms_build_graph (loop, body, seq, arcs, height,
				&dropped_safelen, lrdropped, &prop))
	{
	  /* The propagated graph need not walk where the original did: the
	     reader may now precede its producer in program order, so an
	     intra-iteration arc runs backward.  Declining is correct -- and
	     it is a decline, not a different graph, because the producer is
	     pinned rather than searched for.  */
	  lms_dump (";; lvx cms: fn=%s loop %d declined, the propagated"
			" graph does not walk\n",
			current_function_name (), loop->num);
	  return false;
	}
    }

  /* THE HEIGHTS, SEPARATELY.

     The propagation needs these recomputed -- lms_bounds READS HEIGHT
     rather than deriving it, so a redirected arc would otherwise leave the
     makespan describing the graph as it was.  But the recompute does not agree
     with construction even when nothing is redirected: construction fills
     HEIGHT DURING the arc-building walk, so an arc out of P can be handled
     before an arc INTO P has raised P's height, and the single interleaved
     pass UNDER-states the longest path.  Redirection alone cannot raise M,
     since it only shortens paths; the recompute can.

     So the recompute is its own lever, and the propagation arm has to be
     read against a baseline that shares it.  Whether construction's
     under-estimate is worth fixing on its own account is a separate
     question with its own answer -- M feeds the stage count and the span.  */
  if (lms_recompute_heights_p)
    lms_recompute_heights (arcs, height);

  return true;
}

static bool
lms_pipeline_loop_bounds (lms_loop_ctx &ctx)
{
  auto &loop = ctx.loop;
  auto &body = ctx.body;
  auto &seq = ctx.seq;
  auto &arcs = ctx.arcs;
  auto &height = ctx.height;
  auto &dropped_safelen = ctx.dropped_safelen;
  auto &lrdropped = ctx.lrdropped;
  auto &losplit_applied = ctx.losplit_applied;
  auto &prop = ctx.prop;
  auto &m = ctx.m;
  auto &r = ctx.r;
  auto &k = ctx.k;
  auto &crit = ctx.crit;
  auto &delta = ctx.delta;
  auto &lower = ctx.lower;
  auto &rdem = ctx.rdem;
  auto &tight_name = ctx.tight_name;
  auto &tight_dem = ctx.tight_dem;
  auto &tight_cap = ctx.tight_cap;
  auto &tight_frac = ctx.tight_frac;

  /* IS THIS LOOP A HARDWARE LOOP?  Set before the bounds, because ResMII is the
     first thing that reads it.  Cleared on every exit from this function, so no
     other caller of lms_resources_add inherits it.  */
  lms_loop_is_hwloop = (lms_find_loopdo (loop) != NULL);

  if (!lms_bounds (loop, body, seq, arcs, height, &m, &r, &k, &crit))
    {
      lms_dump (";; lvx cms: fn=%s loop %d declined, the recurrence"
		    " bound did not solve\n", current_function_name (), loop->num);
      return false;
    }

  /* THE KERNEL COPY FOR A LOOP-CARRIED LIVE-OUT VALUE, decided on the bounds
     and before the live-out drop, which then handles the copy's own arc.
     Only where the recurrence binds and a pinned CTRL_LIVEOUT arc is on the
     critical circuit (lms_kernel_copies reads CRIT); the body is mutated,
     the graph rebuilt and the bound asked again, and the copies are rolled
     back unless the lower bound improves.  */
  if (lms_kernel_copy && k > r && !lms_copy_prop)
    {
      int nkc = lms_kernel_copies (loop, body, seq, arcs, crit);

      if (nkc)
	{
	  auto_vec<rtx_insn *> seq2;
	  auto_vec<lms_arc> arcs2;
	  auto_vec<int> height2, crit2;
	  int m2, r2, k2, ds2 = 0, lrd2[6] = { 0, 0, 0, 0, 0, 0 };
	  const char *gwhy = "";
	  const char *rwhy = NULL;

	  if (!lms_build_graph (loop, body, seq2, arcs2, height2, &ds2, lrd2,
				NULL, &gwhy))
	    rwhy = gwhy;
	  else if (!lms_bounds (loop, body, seq2, arcs2, height2, &m2, &r2,
				&k2, &crit2))
	    rwhy = "the recurrence bound did not solve";
	  else if (MAX (k2, r2) >= MAX (k, r))
	    rwhy = "the bound did not improve";
	  if (rwhy == NULL)
	    {
	      lms_dump (";; lvx cms: fn=%s loop %d kernel copy: %d register(s),"
			" lower %d -> %d\n", current_function_name (),
			loop->num, nkc, MAX (k, r), MAX (k2, r2));
	      seq.truncate (0);
	      for (unsigned i = 0; i < seq2.length (); i++)
		seq.safe_push (seq2[i]);
	      arcs.truncate (0);
	      for (unsigned a = 0; a < arcs2.length (); a++)
		arcs.safe_push (arcs2[a]);
	      height.truncate (0);
	      for (unsigned i = 0; i < height2.length (); i++)
		height.safe_push (height2[i]);
	      crit.truncate (0);
	      for (unsigned a = 0; a < crit2.length (); a++)
		crit.safe_push (crit2[a]);
	      m = m2, r = r2, k = k2;
	      dropped_safelen = ds2;
	      for (int i = 0; i < 6; i++)
		lrdropped[i] = lrd2[i];
	    }
	  else
	    {
	      if (rwhy == gwhy || rwhy[4] == 'r')
		lms_dump (";; lvx cms: fn=%s loop %d kernel copy rolled back:"
			  " lower %d, %s\n", current_function_name (),
			  loop->num, MAX (k, r), rwhy);
	      else
		{
		  lms_dump (";; lvx cms: fn=%s loop %d kernel copy rolled back:"
			    " lower %d -> %d, %s;", current_function_name (),
			    loop->num, MAX (k, r), MAX (k2, r2), rwhy);
		  for (unsigned i = 0; i < crit2.length (); i++)
		    if (crit2[i] >= 0)
		      {
			const lms_arc &a = arcs2[crit2[i]];
			lms_dump (" %s(%d->%d,%d,%d)",
				  lms_arc_kind_name[(int) a.kind],
				  INSN_UID (seq2[a.src]), INSN_UID (seq2[a.dst]),
				  (int) a.theta, (int) a.omega);
		      }
		  lms_dump ("\n");
		}
	      lms_kernel_copies_rollback ();
	    }
	}
    }

  /* THE LIVE-OUT DROP, DECIDED ON THE BOUNDS.

     Dropping a CTRL_LIVEOUT arc can only lower RecMII, never ResMII, so
     `lower' improves only where the RECURRENCE is what binds: `RecMII >
     ResMII', strictly.  At equality the resource bound already pins the
     maximum, so lowering RecMII moves nothing -- and the drop still perturbs
     the scheduler, which can cost a cycle of II.  `>=' would admit precisely
     the cases whose upside is zero and whose downside is not.

     Decided here rather than in the arc builder because neither bound exists
     there.  It needs no graph rebuild: a CTRL_LIVEOUT arc carries theta 1 and
     never feeds HEIGHT, which construction updates for REG_RAW and MEM_INTRA
     alone, so removing one leaves the makespan untouched.

     A range carried across the back edge keeps its arc whatever the bounds
     say: it is use-headed, name 0 pinned to the register the preheader wrote,
     so it does write the architected register and the colouring cannot promise
     otherwise.

     Kept only if the bound STRICTLY improves.  Equal is the perturbation
     without the gain.  */
  if (lms_liveout_split && k > r)
    {
      auto_vec<lms_arc> kept;
      auto_vec<int> crit2;
      auto_vec<lms_lrange_part *> dlr;
      int m2, r2, k2, ndrop = 0;

      /* The same function on the same body: the drop must read the
	 partition the drain will act on, not a different description of
	 the program.  Only EXIT_LIVE, EFFECTS[0] and USE_FIRST are
	 consulted, all of which lms_build_lranges settles without
	 dates.  */
      /* DID THIS LOOP ACTUALLY DROP ANYTHING?  The commitment verifier is
	 gated on LOSPLIT_APPLIED and not on the OPTION: a loop that
	 considers the drop and declines it -- because it does not improve
	 the bounds -- has made no promise and must not be refused for
	 breaking one.  */
      lms_build_lranges (seq, dlr, NULL, NULL, NULL, NULL, &prop);

      for (unsigned a = 0; a < arcs.length (); a++)
	{
	  /* BOTH keeps express the same pin, so the lever has to lift both
	     or it measures nothing.  LMS_LIVEOUT_ARC_PINNED_P keeps
	     the arc of an insn defining a register live-in at the loop
	     HEADER -- the loop-carried case, which is the use-headed case
	     -- so a lever that only relaxed RECONCILED_P's USE_FIRST
	     clause would be unreachable for exactly the arcs it means to
	     free.  */
	  if (arcs[a].kind == LVX_ARC_CTRL_LIVEOUT
	      && !lms_liveout_arc_pinned_p (loop, seq, arcs[a].dst)
	      && lms_liveout_arc_reconciled_p (dlr, arcs[a].dst))
	    {
	      ndrop++;
	      continue;
	    }
	  kept.safe_push (arcs[a]);
	}
      for (unsigned z = 0; z < dlr.length (); z++)
	delete dlr[z];
      dlr.truncate (0);
      if (ndrop
	  && lms_bounds (loop, body, seq, kept, height, &m2, &r2, &k2,
			     &crit2)
	  && MAX (k2, r2) < MAX (k, r))
	{
	  lms_dump (";; lvx cms: fn=%s loop %d liveout split: dropped %d"
			" arc(s), lower %d -> %d\n", current_function_name (),
			loop->num, ndrop, MAX (k, r), MAX (k2, r2));
	  losplit_applied = true;
	  arcs.truncate (0);
	  for (unsigned a = 0; a < kept.length (); a++)
	    arcs.safe_push (kept[a]);
	  m = m2, r = r2, k = k2;
	  crit.truncate (0);
	  for (unsigned a = 0; a < crit2.length (); a++)
	    crit.safe_push (crit2[a]);
	}
    }

  delta = lms_delta (arcs);
  lower = MAX (k, r);

  /* How tight the resource bound is at LOWER: for the most-demanded counter,
     DEMAND against LOWER * AVAILABILITY.  When those are equal, achieving
     ResMII needs a PERFECT packing of the modulo reservation table -- every
     cycle completely full in that resource -- which is a bin-packing question
     and usually infeasible.  Reported because it decides whether an II of
     lower + 1 is a scheduler failure or an unachievable bound.  */
  memset (&rdem, 0, sizeof (rdem));
  for (unsigned i = 0; i < loop->num_nodes; i++)
    {
      rtx_insn *bi;
      FOR_BB_INSNS (body[i], bi)
	lms_resources_add (&rdem, bi);
    }
#define LMS_TIGHT(R)						\
  {									\
    unsigned avail = lvx_issue_availability.R;				\
    if (avail > 0 && rdem.R##_count > 0)				\
      {									\
	double f = (double) rdem.R##_count					\
		   / ((double) lower * avail);				\
	if (f > tight_frac)						\
	  {								\
	    tight_frac = f;						\
	    tight_name = #R;						\
	    tight_dem = (int) rdem.R##_count;				\
	    tight_cap = (int) (lower * avail);				\
	  }								\
      }									\
  }
  LVX_ISSUE_RESOURCES (LMS_TIGHT)
#undef LMS_TIGHT

  return true;
}

static bool
lms_pipeline_loop_ladder (lms_loop_ctx &ctx)
{
  auto &loop = ctx.loop;
  auto &body = ctx.body;
  auto &seq = ctx.seq;
  auto &arcs = ctx.arcs;
  auto &height = ctx.height;
  auto &m = ctx.m;
  auto &crit = ctx.crit;
  auto &delta = ctx.delta;
  auto &lower = ctx.lower;
  auto &sigma = ctx.sigma;
  auto &found = ctx.found;
  auto &last_bad = ctx.last_bad;
  auto &passes = ctx.passes;
  auto &first_ii = ctx.first_ii;
  auto &eng = ctx.eng;
  auto &prob = ctx.prob;
  auto &exitbb = ctx.exitbb;
  auto &exitlive = ctx.exitlive;
  auto &uguardwhy = ctx.uguardwhy;
  auto &uguardn = ctx.uguardn;
  auto &uguardok = ctx.uguardok;
  auto &est = ctx.est;
  auto &found_borrowing = ctx.found_borrowing;
  auto &top_ii = ctx.top_ii;
  auto &hw = ctx.hw;
  auto &loopdo = ctx.loopdo;


  /* At each candidate II, spend the SWO budget before moving on.  A budget
     of one is a single greedy construction, so -mcms-swo-budget=1
     reproduces that baseline.  */
  /* -mlms-ii-bias starts the search above the bound.  It exists to answer a
     question the ordinary search cannot: when two schedulers disagree only
     because one of them had to take a larger II, comparing them needs both to
     be at the SAME larger II.  */
  first_ii = MAX (lower + (int) lms_ii_bias, lms_ii_floor);

  /* THE LADDER, AND IT IS ALL THE DRIVER DOES.

     Ask the engine for a schedule at each interval from the bound upward, and
     take the first it accepts.  Whatever search the engine does at one
     interval -- CMS spends a Squeaky Wheel budget and tries two MCRL arms, an
     integer program would branch and bound -- is behind SCHEDULE_AT_II, so
     that two engines asked for the same II differ in one thing only.  PREPARE
     holds the per-loop work that must not be redone per interval, which for
     LMS is its path metrics and for SMS will be the node ordering its cost
     argument rests on.  */
  eng = (lms_which_engine == 2 ? &lms_rcms_engine : lms_which_engine == 1 ? &lms_sms_engine : &lms_cms_engine);

  /* The loop's first exit block, and which operations' destinations are
     live into it: the test MaxLive applies below, shared with RCMS.  */
  for (unsigned q = 0; q < loop->num_nodes && exitbb == NULL; q++)
    {
      edge e;
      edge_iterator ei;

      FOR_EACH_EDGE (e, ei, body[q]->succs)
	if (!flow_bb_inside_loop_p (loop, e->dest)
	    && e->dest != EXIT_BLOCK_PTR_FOR_FN (cfun))
	  {
	    exitbb = e->dest;
	    break;
	  }
    }
  exitlive.safe_grow_cleared (seq.length ());
  for (unsigned i = 0; i < seq.length (); i++)
    {
      rtx dl = single_set (seq[i]);
      exitlive[i] = (exitbb != NULL && dl != NULL_RTX && REG_P (SET_DEST (dl))
		     && REGNO (SET_DEST (dl)) < FIRST_PSEUDO_REGISTER
		     && bitmap_bit_p (df_get_live_in (exitbb),
				      REGNO (SET_DEST (dl))));
    }
  /* WHETHER THE LAST TRIP'S SURPLUS CAN BE GUARDED, decided on this body's
     graph.  On the original body it is part of the gate; on the
     materialised body it is the emission's precondition, and the two must
     agree.  */
  uguardok = lms_unfold_guard_feasible_p (seq, exitlive, lms_unfold_did, &uguardwhy, &uguardn);
  /* The pool, as lms_lrange_reserved reserves before it knows the
     renaming: fixed registers, call-saved ones never touched, and anything
     live into the header -- less what the body defines, since those are the
     loop's own values and the pressure rows count them.  */
  {
    HARD_REG_SET res = fixed_reg_set, defd;
    CLEAR_HARD_REG_SET (defd);
    for (int r = 0; r < 64 && r < FIRST_PSEUDO_REGISTER; r++)
      if (!df_regs_ever_live_p (r) && !crtl->abi->clobbers_full_reg_p (r))
	SET_HARD_REG_BIT (res, r);
    for (unsigned i = 0; i < seq.length (); i++)
      {
	df_ref d;
	FOR_EACH_INSN_DEF (d, seq[i])
	  if (DF_REF_REGNO (d) < FIRST_PSEUDO_REGISTER)
	    SET_HARD_REG_BIT (defd, DF_REF_REGNO (d));
      }
    bitmap_iterator bi;
    unsigned r;
    EXECUTE_IF_SET_IN_BITMAP (df_get_live_in (loop->header), 0, r, bi)
      if (r < FIRST_PSEUDO_REGISTER && !TEST_HARD_REG_BIT (defd, r))
	SET_HARD_REG_BIT (res, r);
    prob.pool = 0;
    for (int q = 0; q < 64 && q < FIRST_PSEUDO_REGISTER; q++)
      if (!TEST_HARD_REG_BIT (res, q))
	prob.pool++;
  }
  prob.exitlive = &exitlive;

  prob.seq = &seq;
  prob.arcs = &arcs;
  prob.height = &height;
  prob.crit = &crit;
  prob.livein = df_get_live_in (loop->header);
  prob.delta = delta;
  prob.lower = lower;

  est = eng->prepare (&prob);
  /* TWICE: the ordinary ladder, then the same ladder with live-through
     borrowing permitted.  A loop that schedules without a loan never takes
     one, which is what keeps the loan from being spent on loops that did
     not need it.  */
  /* INTERVAL OUTER, LOAN INNER, and that nesting is the whole decision.

     At each interval the ordinary attempt comes first, so a loop that
     schedules without a loan never takes one.  Only when that interval is
     refused is it retried with borrowing, BEFORE the ladder moves up -- which
     is what makes the loan worth taking: a lower interval bought with two
     instructions outside the loop beats a higher one, since the two are paid
     once and the cycle is paid every iteration.

     Nesting it the other way round -- whole ladder without, then whole
     ladder with -- looks equivalent and is not: it only ever lends to a
     loop that NO interval can schedule, so the case the loan exists for,
     an interval one register short, never reaches it.  */
  top_ii = first_ii + 8;
  for (int try_ii = first_ii; try_ii <= first_ii + 8 && !found; try_ii++)
    for (int borrow = 0; borrow <= 1 && !found; borrow++)
      {
	if (borrow && !lms_borrow_livethrough)
	  break;
	lms_borrow_allowed = (borrow != 0);
	if (eng->schedule_at_ii (est, try_ii, sigma, &last_bad, &passes))
	  found = try_ii, found_borrowing = (borrow != 0);
      }
  /* THE CONTINUATION BELOW THE MAKESPAN, FOR A REGISTER REFUSAL.  Eight
     rungs is the ladder's reach, and a loop can end at its top with the
     engine's own kernel colouring refusing every rung.  At II = M the
     kernel holds one iteration, so its register need is the original
     loop's and it is allocatable as that loop was -- a search that keeps
     going must succeed below the CRITICAL PATH.  Below, because at
     nstages = 1 pipelining buys nothing: the interval to find is the smallest
     colourable one with nstages >= 2, which cpl > II gives.  So when, and
     only when, the eighth rung was refused for colouring, the ladder
     continues towards M -- in geometric steps, since every rung is a full
     modulo schedule of the graph and the gap can be dozens of cycles, with
     M - 1 always the last rung tried, and a loan tried at each rung as
     above.  Pressure is not monotone in II in general, so this recovers
     loops rather than proving anything; roughly one loop in fifty needs
     it.  */
  if (!found && last_bad && strcmp (last_bad, "kernel not colourable") == 0)
    {
      int from = first_ii + 9;

      for (int try_ii = from; try_ii < m && !found;)
	{
	  int next = try_ii + MAX (1, try_ii / 4);

	  top_ii = try_ii;
	  for (int borrow = 0; borrow <= 1 && !found; borrow++)
	    {
	      if (borrow && !lms_borrow_livethrough)
		break;
	      lms_borrow_allowed = (borrow != 0);
	      if (eng->schedule_at_ii (est, try_ii, sigma, &last_bad, &passes))
		found = try_ii, found_borrowing = (borrow != 0);
	    }
	  if (next >= m && try_ii < m - 1)
	    next = m - 1;
	  try_ii = next;
	}
      if (found)
	lms_dump (";; lvx cms: fn=%s loop %d CONTINUED past II=%d:"
		      " colourable at II=%d (lower=%d cpl=%d)%s\n",
		      current_function_name (), loop->num, first_ii + 8, found,
		      lower, m, found_borrowing ? " with a loan" : "");
      else
	lms_dump (";; lvx cms: fn=%s loop %d CONTINUED past II=%d to %d"
		      " (cpl=%d): nothing colourable below the critical path\n",
		      current_function_name (), loop->num, first_ii + 8, top_ii,
		      m);
    }
  /* THE PERMISSION HAS TO SURVIVE INTO CODEGEN, and only for a schedule that
     needed it.  The codegen colouring runs below, long after this ladder, and
     it is the authoritative one -- so if the accepted schedule only colours
     with a loan, codegen must be allowed the same loan or it refuses a
     schedule acceptance just approved.  Conversely a schedule found WITHOUT
     borrowing must not be allowed one later, or the spurious loans this
     two-pass structure exists to remove would come back at the second
     colouring instead of the first.  */
  /* ALWAYS ALLOWED, which is a POLICY CHOICE and not a measured improvement.

     The rule this replaces was `lms_borrow_allowed = found_borrowing': the
     loan withheld from the codegen colouring unless the ladder's accepted
     schedule had needed it, so that a schedule colouring without a loan could
     not acquire a spurious one at the second colouring.  That reasoning is
     sound, and the measurement below shows it was doing its job.

     MEASURED ON tsvc.c AT -O3, the two policies against each other:

       loops taking a loan      4  ->  11
       registers lent          24  ->  37
       pipelines built        111  -> 111
       cumulative II         3760  -> 3760
       loops with a lower II         0

     Seven more loops take a loan, thirteen more registers are saved in a
     preheader and restored after the exits, and NOTHING improves -- no
     pipeline gained and no interval lowered.  On this corpus the withheld
     loans were exactly the spurious ones the old rule existed to withhold.

     KEPT ANYWAY, deliberately.  TSVC is not a register-pressure benchmark and
     does not present the case the loan exists for, an interval one register
     short; and withholding the loan leaves the codegen colouring weaker than
     the one that accepted the schedule, which is a disagreement worth removing
     on its own terms.  But the figures above are the state of the evidence: a
     corpus that does exercise pressure should be measured before this is
     called a win.  */
  lms_borrow_allowed = true;
  eng->finish (est);

  /* No counter is blamed for the displacement across the search: that
     needs the per-resource attribution of a forward walk indexing a cycle
     other than the clock.  The static pressure `tight=' is computed from
     the body's own demand and is independent of any schedule.  */

  /* Whether reorg_loops will put a LOOPDO on this loop.  Reported rather than
     refused: a hardware loop is a HELP to a pipeliner, not an obstacle --
     the loopback branch is implicit, so control speculation past it needs no
     justification and the exit test costs no issue slot.  What it does cost is
     codegen, which has to adjust the trip count for the stages in flight.  */
  hw = lvx_loop_has_doloop_p (loop);
  /* And whether the mapping has ALREADY happened, which is what decides
     whether the doloop_end costs anything.  */
  loopdo = lms_find_loopdo (loop);

  if (!found)
    {
      lms_dump (";; lvx cms: fn=%s loop %d NO schedule through II=%d"
		    " (lower=%d delta=%d cpl=%d passes=%d, %u nodes %u arcs)%s%s%s\n",
		    current_function_name (), loop->num, top_ii, lower, delta, m,
		    passes,
		    seq.length (), arcs.length (), hw ? " hwloop" : "",
		    last_bad ? " -- converged but unverified: " : "",
		    last_bad ? last_bad : "");
      if (lms_relaxed_p ())
	lms_retry_wanted = true;
      return false;
    }

  return true;
}

static bool
lms_pipeline_loop_shape (lms_loop_ctx &ctx)
{
  auto &loop = ctx.loop;
  auto &seq = ctx.seq;
  auto &arcs = ctx.arcs;
  auto &dropped_safelen = ctx.dropped_safelen;
  auto &sigma = ctx.sigma;
  auto &found = ctx.found;
  auto &lo = ctx.lo;
  auto &hi = ctx.hi;
  auto &hilat = ctx.hilat;
  auto &span = ctx.span;
  auto &spanlat = ctx.spanlat;
  auto &nstages = ctx.nstages;
  auto &nstageslat = ctx.nstageslat;
  auto &drop_ok = ctx.drop_ok;
  auto &emptycyc = ctx.emptycyc;
  auto &bs = ctx.bs;
  auto &preps = ctx.preps;
  auto &mvemax = ctx.mvemax;
  auto &mvep2 = ctx.mvep2;
  auto &mven = ctx.mven;
  auto &mvetop = ctx.mvetop;
  auto &mve2nd = ctx.mve2nd;
  auto &mveregs = ctx.mveregs;
  auto &sp_def = ctx.sp_def;
  auto &sp_lat = ctx.sp_lat;
  auto &sp_last = ctx.sp_last;
  auto &sp_deg = ctx.sp_deg;
  auto &sp_nregs = ctx.sp_nregs;
  auto &sp_ec = ctx.sp_ec;
  auto &mvelcm = ctx.mvelcm;
  auto &mvelcm_overflow = ctx.mvelcm_overflow;
  auto &bodydef = ctx.bodydef;
  auto &spec = ctx.spec;
  auto &spec_insns = ctx.spec_insns;
  auto &spec_mems = ctx.spec_mems;
  auto &staged = ctx.staged;

  /* SPAN is the ACHIEVED schedule's extent, which can exceed M when resources
     forced stretching; M is its dependence-only lower bound.  nstages counts
     iterations in flight, so it is the achieved one that decides.

     THE CYCLIC MAKESPAN DOES NOT CARRY THE LAST INSTRUCTION'S LATENCY: a
     makespan runs from the first schedule date to the last cycle a RESOURCE is
     in use, and under LMS's model every reservation occupies exactly one cycle
     (lms_slot_fits_p tests a single cycle's counters), so that last cycle
     is the last ISSUE and the makespan is hi - lo + 1.

     Adding the final latency is right ACYCLICALLY, for a reason that is
     specifically acyclic: nothing follows the last instruction, so if the
     region's makespan does not wait for its result, nobody does.  Cyclically
     the latency is on the ARC, and the arcs are what a modulo schedule
     satisfies by construction: a consumer at omega = 0 sits at >= sigma +
     theta, already inside the span, and a consumer at omega > 0 has its
     latency paid by sigma (dst) - sigma (src) >= theta - omega * II, which is
     what RecMII is made of.  Charging it to the span charges it twice.

     And from what nstages is FOR: an iteration is in flight in the KERNEL
     from its first issue to its last issue -- once its last instruction has
     issued the kernel has nothing further to do for it, and the result still
     in the pipe is collected by a consumer that belongs to its own stage and
     is counted THERE.  The one place the latency belongs is the epilogue,
     where a live-out must be complete before the exit reads it; that is the
     live-out reconciliation, an epilogue length rather than a stage count.
     So M keeps the correction (M is one iteration with NO overlap, the
     acyclic figure compared against K) and the span loses it.

     The + 1 is required, not cosmetic: dates 0.6 at II = 3 overlap three
     iterations at cycle 6 -- iteration 0's last, 1's middle, 2's first -- and
     ceil (7/3) = 3 where ceil (6/3) = 2.

     SPANLAT is the latency-inclusive figure, kept for the DROP_OK gate
     below.  */
  lo = sigma[0];
  hi = sigma[0];
  hilat = sigma[0] + lms_latency (seq[0]);
  for (unsigned i = 1; i < sigma.length (); i++)
    {
      int done = sigma[i] + lms_latency (seq[i]);
      if (lo > sigma[i])
	lo = sigma[i];
      if (hi < sigma[i])
	hi = sigma[i];
      if (hilat < done)
	hilat = done;
    }
  span = hi - lo + 1;
  spanlat = hilat - lo;
  nstages = (span + found - 1) / found;

  /* The drop rule, checked rather than assumed: a memory dependence dropped
     at distance SAFELEN is only absent from the schedule if iterations k and
     k + safelen never overlap, which needs safelen >= nstages.  Deliberately
     on the LATENCY-INCLUSIVE span: a correctness gate should not be loosened
     as a side effect of a makespan definition, and spanlat >= span always.  */
  nstageslat = (spanlat + found - 1) / found;
  drop_ok = (dropped_safelen == 0 || dropped_safelen >= nstageslat);

  /* A schedule the delayed-read WAR drop made too deep for a dropped safelen
     is abandoned here, before emission, and the loop is analysed again
     without the drop.  */
  if (!drop_ok && lms_relaxed_p ())
    {
      lms_dump (";; lvx cms: fn=%s loop %d II=%d nstages=%d exceeds"
		    " dropped safelen %d after a relaxation\n",
		    current_function_name (), loop->num, found, nstageslat,
		    dropped_safelen);
      lms_retry_wanted = true;
      return false;
    }

  /* Empty modulo cycles.  Bundle formation on LVX is an annotation: asm output
     closes a bundle only before an insn that starts the next one, and nothing
     materialises a cycle that holds no instruction.  So a kernel whose modulo
     cycle C is empty is emitted one bundle short and runs in fewer than II
     cycles, which is not the schedule that was computed -- on an interlocked
     machine it is correct but stalls, and the achieved II is not the scheduled
     one.  Counting them says whether the annotation has to emit explicit nop
     bundles.  */
  {
    auto_vec<bool> occupied;
    for (int c = 0; c < found; c++)
      occupied.safe_push (false);
    for (unsigned i = 0; i < seq.length (); i++)
      occupied[(sigma[i] - lo) % found] = true;
    for (int c = 0; c < found; c++)
      if (!occupied[c])
	emptycyc++;
  }

  /* BS, the stage in which the loop-back branch issues, and the partial
     epilogues it implies.  Llosa & Freudenberger (MICRO-35 2002) factor a
     pipelined loop's code size into three terms -- the stage count, this
     branch stage, and the modulo expansion degree -- and SC - BS - 1 partial
     epilogues are needed to finish the iterations left in flight by the early
     exits that a prologue-scheduled branch leaves open.  A branch in the last
     stage therefore costs none, which is what a hardware loop gives for free.

     SEQ is in chain order from the header, so the loop-back branch is the LAST
     jump in it; an earlier jump is an exit, not the back edge.  */
  for (unsigned i = 0; i < seq.length (); i++)
    if (JUMP_P (seq[i]))
      bs = (sigma[i] - lo) / found;
  preps = bs < 0 ? 0 : MAX (0, nstages - bs - 1);

  /* The modulo expansion degree, per value and for the loop.  A value defined
     by SEQ[i] and read through a reg-RAW arc (i -> u) of distance OMEGA is
     consumed, in absolute time, at SIGMA[u] + OMEGA * II, so the value's
     lifetime is the latest such date less its own.  Modulo variable expansion
     (Lam, PLDI 1988; Llosa et al., PACT 1997) needs m_i = ceil (lifetime / II)
     names for it.

     Three figures, because the candidate unroll policies differ in exactly
     this: MVEMAX is the largest m_i, which is the kernel unroll factor only if
     every value is expanded that many times (Llosa's global Kmin); MVEP2 is the
     largest m_i rounded up to a power of two, which is what KUNROLL uses and
     is a legal common multiple because the rounding closes the degrees under
     divisibility; MVELCM is what exact per-value degrees would require,
     reported as 0 when it exceeds the 2^20 cap, which already means unusable.
     MVEN counts the values needing expansion at all and MVETOP how many attain
     the maximum -- Llosa observed that a large degree is usually caused by a
     single lifetime, which MVETOP == 1 is the test of.  MVE2ND is the largest
     degree below the maximum, which is what says whether splitting the longest
     lifetime with one copy would actually help: after one split the degree
     becomes max (MVE2ND, ceil (MVEMAX / 2)).  */
  /* Per expanded value, what a splitting copy would have to work with.  */
  for (unsigned i = 0; i < seq.length (); i++)
    {
      int last = lms_last_read_date (arcs, sigma, found, i);
      if (last < 0)
	continue;
      int life = last - sigma[i];
      if (life <= 0)
	continue;
      int m_i = (life + found - 1) / found;
      if (m_i <= 1)
	continue;
      mven++;
      sp_def.safe_push (sigma[i]);
      sp_lat.safe_push (lms_latency (seq[i]));
      sp_last.safe_push (last);
      sp_deg.safe_push (m_i);
      /* How many 64-bit registers the value occupies, which is how many copy
	 instructions a split costs: a pair needs two COPYD or one CATDQ, a
	 quad two CATDQ.  */
      sp_nregs.safe_push (lms_def_nregs (seq[i]));
      sp_ec.safe_push (lvx_insn_dest_earlyclobber_p (seq[i]) ? 1 : 0);
      int p2 = lms_round_p2 (m_i);
      if (m_i > mvemax)
	{
	  if (mvemax > mve2nd)
	    mve2nd = mvemax;
	  mvemax = m_i;
	  mvetop = 1;
	}
      else if (m_i == mvemax)
	mvetop++;
      else if (m_i > mve2nd)
	mve2nd = m_i;
      if (p2 > mvep2)
	mvep2 = p2;

      /* The REGISTER COST of expanding this value: one name per stage it
	 spans, times the registers each name occupies.  This is the figure
	 uncached loads make interesting -- a 15-cycle load at II=4 gives its
	 result a four-stage lifetime, so four names, and a quad result four
	 aligned quads.  Summed over the loop it is what modulo expansion
	 actually demands of the 64 GPRs, and it is the pressure the degree is
	 only a proxy for.  MVEREGS uses the power-of-two degree because that is
	 what the allocation uses; MVEREGSX the degree that survives copy
	 insertion.  */
      mveregs += lms_def_nregs (seq[i]) * p2;
      /* lcm, guarded -- AND IT DOES NOT SATURATE, which this comment used to
	 claim.  Past 2^20 the accumulation STOPS and a flag is set; MVELCM
	 keeps the last value below the cap and the dump reports 0, because
	 there is no useful number to report for "the copies do not divide any
	 unroll factor we would build".  0 is an unambiguous sentinel: MVELCM
	 starts at 1 and an lcm of positive degrees is never zero, so a reader
	 seeing mvelcm=0 is seeing the overflow and not an absent value.
	 Saturating -- reporting 2^20 -- would have been the worse choice: it
	 reads as a number the analysis believes.  */
      if (!mvelcm_overflow)
	{
	  unsigned HOST_WIDE_INT a = mvelcm, b = (unsigned HOST_WIDE_INT) m_i;
	  while (b)
	    {
	      unsigned HOST_WIDE_INT t = a % b;
	      a = b;
	      b = t;
	    }
	  unsigned HOST_WIDE_INT nl = mvelcm / a * (unsigned HOST_WIDE_INT) m_i;
	  if (nl > 1u << 20)
	    mvelcm_overflow = true;
	  else
	    mvelcm = nl;
	}
    }

  /* Loads the schedule relies on being promoted to.s/.us.  */
  for (unsigned i = 0; i < seq.length (); i++)
    {
      df_ref def;
      FOR_EACH_INSN_DEF (def, seq[i])
	bitmap_set_bit (bodydef, DF_REF_REGNO (def));
    }
  for (unsigned i = 0; i < seq.length (); i++)
    if (lms_speculated_load_p (seq[i], bodydef))
      spec++;

  /* What the promotion changed, so a loop analysed again sees the body it
     was first given.  The address space is part of the analysis:
     may_alias_p answers `may alias' for any two MEMs in different spaces, so
     a reanalysis of a promoted body finds every load conflicting with every
     store -- the memory arc count grows by an order of magnitude and the
     recurrence bound with it.  */
  if (lms_force_spec_loads && spec)
    spec = -lms_force_speculative_loads (seq, bodydef, &spec_insns,
					     &spec_mems);

  /* Stage scheduling, if asked: shift operations by whole periods to shorten
     live ranges.  Done here, after the II search has converged and before
     anything measures the result, because it cannot change the II or the
     resource feasibility -- only the stages.  */
  if (lms_stage_sched)
    staged = lms_stage_schedule (arcs, seq.length (), sigma, found);

  return true;
}

static bool
lms_pipeline_loop_pressure (lms_loop_ctx &ctx)
{
  auto &seq = ctx.seq;
  auto &arcs = ctx.arcs;
  auto &sigma = ctx.sigma;
  auto &found = ctx.found;
  auto &exitlive = ctx.exitlive;
  auto &lo = ctx.lo;
  auto &sp_def = ctx.sp_def;
  auto &sp_lat = ctx.sp_lat;
  auto &sp_last = ctx.sp_last;
  auto &sp_deg = ctx.sp_deg;
  auto &sp_nregs = ctx.sp_nregs;
  auto &sp_ec = ctx.sp_ec;
  auto &maxsig = ctx.maxsig;
  auto &mvepress = ctx.mvepress;
  auto &mvesplit0 = ctx.mvesplit0;
  auto &mvesplit = ctx.mvesplit;
  auto &mvesplitr = ctx.mvesplitr;
  auto &mvesplitx = ctx.mvesplitx;
  auto &mvenospl = ctx.mvenospl;
  auto &mvewide = ctx.mvewide;
  auto &mvewidemax = ctx.mvewidemax;
  auto &mvecatdq = ctx.mvecatdq;
  auto &mveregsx = ctx.mveregsx;
  auto &igec = ctx.igec;

  /* REGISTER PRESSURE of the modulo kernel: MaxLive, in registers.  The name
     count is not a useful measure; what counts is pressure and
     colourability.

     In steady state every value recurs every II cycles, so a value defined at
     D with lifetime L has, at the cycle whose phase relative to D is P, exactly

         ceil ((L - P) / II)      instances live, for P in [0, II)

     which is ceil (L/II) at P = 0 and falls by one each time P crosses a
     multiple of II.  Summing that over the values, weighted by how many
     registers each occupies, and taking the maximum over the II cycles of the
     kernel gives MaxLive -- the figure an allocator must fit into 64 GPRs, and
     the one a splitting copy cannot reduce.

     Note this is NOT the sum of the per-value degrees: a value contributes
     ceil(L/II) only at one phase and less at the others, so summing degrees
     over-counts, which is what MVEREGS above does.  */
  /* A VALUE THE LOOP DEFINES AND ONLY THE CODE AFTER IT READS still holds a
     register, from its definition to the exit, although it has no REG_RAW
     successor inside the body.  Its lifetime is taken to the end of the
     schedule, which is what lms_lrange_part::occ_last does for the same
     reason: the drain replays work that must not overwrite the register the
     reconciliation copy will read.  A value with uses on BOTH sides takes the
     later of the two ends.

     What is deliberately NOT counted is a register live THROUGH the loop
     without being referenced in it.  That is not this loop's pressure -- it
     is the allocator's problem outside, and the walk cannot reach it anyway,
     since it iterates over the body's own instructions.  */
  /* EXITLIVE is computed before the II search, whose pressure rows need the
     same exit-live test.  */
  maxsig = sigma.is_empty () ? 0 : sigma[0];
  for (unsigned i = 1; i < sigma.length (); i++)
    maxsig = MAX (maxsig, sigma[i]);

  {
    for (int c = 0; c < found; c++)
      {
	int live = 0;
	for (unsigned i = 0; i < seq.length (); i++)
	  {
	    int lastu = lms_last_read_date (arcs, sigma, found, i);
	    /* To the end of the schedule, as occ_last: the last date plus
	       one interval, which is where the drain's replayed work ends.  */
	    if (exitlive[i])
	      lastu = MAX (lastu, maxsig + found);
	    if (lastu < 0)
	      continue;
	    /* THE COLOURING'S INTERVAL.  It occupies [def + 1 - ec, last],
	       closed, and ec is 1 only for an early-clobber destination or a
	       definition claiming its cycle against a jump's read -- neither
	       distinguished here, so this counts the exact interval, which is
	       what the negotiation settles on for all but a few ranges.  */
	    int e = 0;
	    if (lastu - sigma[i] <= 0)
	      continue;
	    int l = lastu - sigma[i] + e;
	    int ph = ((c - (sigma[i] + 1 - e - lo)) % found + found) % found;
	    if (l <= ph)
	      continue;
	    int inst = (l - ph + found - 1) / found;
	    live += lms_def_nregs (seq[i]) * inst;
	  }
	if (live > mvepress)
	  mvepress = live;
      }
  }

  /* Can a splitting copy actually be placed?  An unconstrained projection of
     the expansion degree after splitting the longest lifetime with one copy
     overstates the gain: a copy reading the value cannot issue before the
     producer's result exists, so the split point is confined to

         [ sigma (def) + latency (def),  last_use - latency (copy) ]

     and if that window is empty there is no split, while if it is narrow the
     split cannot be balanced and buys far less than half.  On an exposed-latency
     VLIW this is a correctness bound rather than a stall, so it is strict.
     Llosa & Freudenberger state the CONSEQUENCE -- Kmin is floored by the
     longest operation latency -- but not the window.

     MVESPLIT applies the window; MVESPLITR additionally requires a free issue
     slot in the copy's modulo cycle, which is the whole premise of doing this
     in spare resources.  MVENOSPL counts values whose window is empty.  */
  {
    /* Modulo-cycle occupancy of the TINY counter, which is what a register
       move takes: availability 4, covering ALU0/ALU1/AUX0/AUX1.  */
    auto_vec<int> tinyuse, liteuse;
    for (int c = 0; c < found; c++)
      {
	tinyuse.safe_push (0);
	liteuse.safe_push (0);
      }
    for (unsigned i = 0; i < seq.length (); i++)
      {
	struct lvx_sched_resources one;
	memset (&one, 0, sizeof (one));
	lms_resources_add (&one, seq[i]);
	tinyuse[(sigma[i] - lo) % found] += (int) one.tiny_count;
	liteuse[(sigma[i] - lo) % found] += (int) one.lite_count;
      }
    int tinycap = (int) lvx_issue_availability.tiny;

    for (unsigned v = 0; v < sp_deg.length (); v++)
      {
	int d = sp_def[v], lat = sp_lat[v], last = sp_last[v];
	int deg = sp_deg[v];
	/* A move costs one cycle before its reader.  */
	int tlo = d + MAX (1, lat), thi = last - 1;
	int best = deg, bestr = deg, best0 = deg;

	/* MVESPLIT0 is the same minimisation with the window ignored -- the
	   unconstrained projection, and the only honest baseline for what the
	   window costs.  Splitting every expanded value once in both, so the
	   two differ in exactly the constraint under test.  */
	for (int t = d; t <= last; t++)
	  {
	    int a = (t - d + found - 1) / found;
	    int b = (last - t + found - 1) / found;
	    int cand = MAX (MAX (a, b), 1);
	    if (cand < best0)
	      best0 = cand;
	  }

	if (tlo > thi)
	  mvenospl++;
	else
	  for (int t = tlo; t <= thi; t++)
	    {
	      int a = (t - d + found - 1) / found;
	      int b = (last - t + found - 1) / found;
	      int cand = MAX (MAX (a, b), 1);
	      if (cand < best)
		best = cand;
	      if (cand < bestr && tinyuse[(t - lo) % found] < tinycap)
		bestr = cand;
	    }
	if (best0 > mvesplit0)
	  mvesplit0 = best0;
	if (best > mvesplit)
	  mvesplit = best;
	if (bestr > mvesplitr)
	  mvesplitr = bestr;
      }

    /* MVESPLITX, the exact figure.  The three above test each value against the
       ORIGINAL occupancy, so each is told a slot is free that an earlier copy
       may already have taken -- optimistic by construction, and a loop needs
       about two copies on average.  This places them for real: largest degree
       first, since that is the value setting the loop's degree, and each
       placement reserves its TINY in a table the next placement sees.

       The window is the same one, and it is where "the producer latency must
       have elapsed" is enforced:

           t >= sigma (def) + latency (def)        the value exists to be copied
           t <= last_use - 1                       the copy lands before its reader

       LAT comes from lms_latency, the producer's own processing time.  That
       is the right number here rather than lvx_arc_latency's bypassed one: the
       bypasses in the scheduling description shorten a producer's latency only
       into a STORE's data operand or an imadd accumulator, and a register copy
       is neither -- so lvx_arc_latency (prod, copy, REG_DEP_TRUE) would return
       insn_default_latency unchanged.  A copy is the one consumer that gets no
       discount, which is exactly why the window binds at all.  */
    auto_vec<int> order;
    for (unsigned v = 0; v < sp_deg.length (); v++)
      order.safe_push ((int) v);
    for (unsigned a = 0; a + 1 < order.length (); a++)
      for (unsigned b = a + 1; b < order.length (); b++)
	if (sp_deg[order[b]] > sp_deg[order[a]])
	  std::swap (order[a], order[b]);

    auto_vec<int> use, luse;
    for (int c = 0; c < found; c++)
      {
	use.safe_push (tinyuse[c]);
	luse.safe_push (liteuse[c]);
      }
    int litecap = (int) lvx_issue_availability.lite;

    for (unsigned oi = 0; oi < order.length (); oi++)
      {
	int v = order[oi];
	int d = sp_def[v], lat = sp_lat[v], last = sp_last[v];
	int deg = sp_deg[v];
	int nr = sp_nregs[v];
	if (nr > 1)
	  {
	    mvewide++;
	    if (nr > mvewidemax)
	      mvewidemax = nr;
	  }
	int tlo = d + MAX (1, lat), thi = last - 1;
	int best = deg, bestt = -1, bestt_t = nr, bestt_l = 0;
	for (int t = tlo; t <= thi; t++)
	  {
	    int slot = (t - lo) % found;

	    /* The copies must all land before the first use of the copy --
	       taken here as the same cycle, which is also the only way the new
	       name is complete at a single date.  Two routes for a value wider
	       than one register, and they spend different counters
	       (lvx-issue-table.inc: a LITE instruction reserves a TINY too):

	         COPYD  one per 64-bit register   NR tiny
	         CATDQ  one per 128 bits          NR/2 lite + NR/2 tiny

	       CATDQ halves the TINY cost of a pair but spends the scarcer
	       counter -- availability 2 against 4 -- and a quad's two CATDQ
	       saturate LITE outright.  With -mlms-split-wide=1 take CATDQ
	       where it fits and fall back to COPYD, which is the better way
	       round: TINY is the counter that binds in most loops.  */
	    int need_t = nr, need_l = 0;
	    if (lms_split_wide == 1 && nr >= 2)
	      {
		int cat = nr / 2;
		if (luse[slot] + cat <= litecap && use[slot] + cat <= tinycap)
		  {
		    need_t = cat;
		    need_l = cat;
		  }
	      }
	    if (use[slot] + need_t > tinycap
		|| luse[slot] + need_l > litecap)
	      continue;
	    int aa = (t - d + found - 1) / found;
	    int bb = (last - t + found - 1) / found;
	    int cand = MAX (MAX (aa, bb), 1);
	    if (cand < best)
	      {
		best = cand;
		bestt = t;
		bestt_t = need_t;
		bestt_l = need_l;
	      }
	  }
	if (bestt >= 0)
	  {
	    use[(bestt - lo) % found] += bestt_t;
	    luse[(bestt - lo) % found] += bestt_l;
	    if (bestt_l > 0)
	      mvecatdq++;
	  }
	if (best > mvesplitx)
	  mvesplitx = best;

	/* The register cost AFTER splitting, and the arithmetic is not the
	   same as the degree's.  MVESPLITX is the larger of the two halves,
	   because the KERNEL UNROLL FACTOR is a maximum over values -- that
	   is a code-size quantity.  The NAME COUNT is not: both halves need
	   names, so it is the SUM.

	   Splitting therefore *raises* the name count.  Lifetime 10 at II 4
	   needs ceil (10/4) = 3 names; split in half it needs
	   ceil (5/4) + ceil (5/4) = 4.  A copy cannot reduce register
	   pressure -- at the copy the source and the destination are both
	   live -- and it cannot reduce the number of names either.  What it
	   buys is a smaller unroll factor and a more colourable interference
	   graph at the same pressure, which is Llosa's claim and Stotzer's.  */
	{
	  int h1 = bestt >= 0 ? (bestt - d + found - 1) / found : deg;
	  int h2 = bestt >= 0 ? (last - bestt + found - 1) / found : 0;
	  /* ESTIMATE ONLY: p2b is deliberately 0 for an empty second piece,
	     which is not a degree -- it feeds mveregsx, a pressure figure, and
	     never a name.  Hence MAX/0 here rather than lms_round_p2's
	     at-least-one contract.  */
	  int p1 = lms_round_p2 (MAX (h1, 1));
	  int p2b = h2 > 0 ? lms_round_p2 (h2) : 0;
	  mveregsx += nr * (p1 + p2b);
	}
      }
  }

  for (unsigned v = 0; v < sp_ec.length (); v++)
    igec += sp_ec[v];
  return true;
}

static bool
lms_pipeline_loop_colour (lms_loop_ctx &ctx)
{
  auto &loop = ctx.loop;
  auto &seq = ctx.seq;
  auto &arcs = ctx.arcs;
  auto &prop = ctx.prop;
  auto &sigma = ctx.sigma;
  auto &found = ctx.found;
  auto &lo = ctx.lo;
  auto &nstages = ctx.nstages;
  auto &spec_insns = ctx.spec_insns;
  auto &spec_mems = ctx.spec_mems;
  auto &ignodes = ctx.ignodes;
  auto &igedges = ctx.igedges;
  auto &igmaxsq = ctx.igmaxsq;
  auto &igspill = ctx.igspill;
  auto &igperiod = ctx.igperiod;
  auto &igkunroll = ctx.igkunroll;
  auto &igmaxreg = ctx.igmaxreg;
  auto &igassigned = ctx.igassigned;
  auto &igpinned = ctx.igpinned;
  auto &igpinfail = ctx.igpinfail;
  auto &igfreeregs = ctx.igfreeregs;
  auto &q_def = ctx.q_def;
  auto &q_last = ctx.q_last;
  auto &q_deg = ctx.q_deg;
  auto &q_nr = ctx.q_nr;
  auto &q_ec = ctx.q_ec;
  auto &q_own = ctx.q_own;
  auto &q_regno = ctx.q_regno;
  auto &q_uf = ctx.q_uf;
  auto &av = ctx.av;
  auto &an = ctx.an;
  auto &ar = ctx.ar;
  auto &plkun = ctx.plkun;
  auto &plclaimed = ctx.plclaimed;
  auto &negotiated = ctx.negotiated;
  auto &emittable = ctx.emittable;

  /* The report asks for the ASSIGNMENT, not only the feasibility answer.
     IGMAXREG is the highest register it needed and IGASSIGNED how many of
     the IGNODES names got one -- the two numbers that say whether the
     kernel can actually be renamed, as against whether a colouring exists.
     The II search's own call (inside SWO acceptance) deliberately asks only
     for feasibility: it is deciding whether to accept a schedule, and the
     assignment is codegen's to take once one is accepted.  */
  /* THE SCHEDULE ITSELF, one line per loop.  Everything else here is an
     aggregate, and an aggregate cannot be checked against the kernel it
     describes.  Each entry is `index:cycle/stage', where cycle is
     (sigma - lo) mod II -- the kernel position the annotation writes -- and
     stage is (sigma - lo) / II, which is the iteration's data and so what
     modulo expansion names.  The two are kept apart throughout, and this is
     where they can be read apart.  */
  if (!seq.is_empty ())
    {
      lms_dump (";; lvx cms: fn=%s loop %d schedule II=%d:",
		    current_function_name (), loop->num, found);
      for (unsigned i = 0; i < seq.length (); i++)
	lms_dump (" %u:%d/%d%s", i, (sigma[i] - lo) % found,
		      (sigma[i] - lo) / found, JUMP_P (seq[i]) ? "J" : "");
      lms_dump ("\n");
    }

  /* REGISTERS OF THE POOL THE KERNEL'S COLOURING LEFT UNASSIGNED.  The
     question this answers is whether an unfold could afford ONE more value
     live through the loop -- the invariant bound an IV-relative guard needs,
     which would let the trip count round UP and remove the peeled remainder
     entirely.  Pressure is what refuses unfolded kernels, so a construction
     costing a register lands on exactly the binding constraint and the
     headroom has to be counted rather than assumed.  */
  /* HOISTED OUT OF THE BLOCK THEY WERE COMPUTED IN, because codegen needs the
     assignment and not just its summary: the rename map is a function of
     (AV, AN, AR) and of the value table, and a count of how many nodes got a
     register says nothing about which.  */
  {
    /* Re-collect with the original regno and the USE_FIRST flag, which the
       assignment needs and the feasibility test does not.  */
    lms_collect_values (seq, arcs, sigma, found, q_def, q_last, q_deg,
			    q_nr, q_ec, &q_own, &q_regno, &q_uf);
    /* AVAIL IS THE ALLOCATABLE SET MINUS WHAT THE LOOP ALREADY HOLDS, not all
       ones.  Passing all ones is what calls the OPTIMISTIC colouring, and for
       a feasibility answer inside the II search that is the intended reading
       -- a failure means something.  For an ASSIGNMENT it is not a reading, it
       is wrong: the colouring hands back registers the body is using and the
       renaming would destroy them.  The II search's own call deliberately
       still passes all ones, so what the search accepts and what can be
       assigned are two different questions, and the gap between them is a
       figure to measure rather than a thing to assume away.  */
    HARD_REG_SET resv;
    lms_reserved_regs (seq, q_def, q_last, q_nr, q_ec, q_regno, q_uf,
			   df_get_live_in (loop->header), &resv);
    unsigned HOST_WIDE_INT avail = lms_avail_mask (resv);
    lms_colour (q_def, q_last, q_deg, q_nr, q_ec, found, lo,
		    &ignodes, &igedges, &igmaxsq, &igspill, &igperiod,
		    &igkunroll, NULL, &av, &an, &ar, &igmaxreg,
		    avail, &q_regno, &q_uf,
		    &igpinned, &igpinfail,
		    /* The defaults between pinfail_out and freeregs_out are
		       spelled out because this call passes positionally.  */
		    NULL, NULL, 0, &igfreeregs);
    for (unsigned q = 0; q < ar.length (); q++)
      if (ar[q] >= 0)
	igassigned++;
  }

  /* THE RENAME MAP, verified against the schedule rather than against the
     graph that produced the assignment.  Reported for every scheduled loop,
     whether or not codegen runs, because the question "could this loop's
     registers be renamed at all" is answerable on the whole population and is
     the precondition make_insns has no way around.  */
  {
    int rc = 0, ru = 0, ra_ = 0, rn = 0, rm = 0, rd = 0, rr = 0, rx = 0;
    bool rok = lms_verify_rename (seq, arcs, q_def, q_last, q_nr, q_ec,
				      q_own, q_regno, q_uf,
				      df_get_live_in (loop->header),
				      av, an, ar, found,
				      lo, igkunroll > 0 ? igkunroll : 1,
				      &rc, &ru, &ra_, &rn, &rm, &rd, &rr, &rx);
    lms_dump (";; lvx cms: fn=%s loop %d rename %s anodes=%u assigned=%d"
		  " values=%u conflicts=%d unseen=%d ambig=%d unassigned=%d"
		  " misaligned=%d nondiv=%d reserved=%d clash=%d\n",
		  current_function_name (), loop->num, rok ? "ok" : "BAD",
		  ar.length (), igassigned, q_def.length (), rc, ru, ra_, rn,
		  rm, rd, rr, rx);
    if (lms_probe && !q_def.is_empty ())
      {
	/* The map itself, one entry per value: the defining instruction, the
	   register RA gave it, its width, and the registers its expansion
	   copies were given in name order.  An aggregate cannot be checked
	   against the kernel it describes, and this is what
	   the per-insn schedule line above has to be read against.  */
	lms_dump (";; lvx cms: fn=%s loop %d rename map:",
		      current_function_name (), loop->num);
	for (unsigned v = 0; v < q_def.length (); v++)
	  {
	    int p2 = lms_value_p2 (av, (int) v);
	    lms_dump (" %u@%d:r%dx%d%s", v, q_own[v], q_regno[v], q_nr[v],
			  q_uf[v] ? "F" : "");
	    for (int j = 0; j < p2; j++)
	      {
		int q = lms_anode_of (av, an, (int) v, j);
		lms_dump ("%sr%d", j ? "," : "->",
			      q < 0 ? -1 : ar[q]);
	      }
	    if (p2 == 0)
	      lms_dump ("->=");
	  }
	lms_dump ("\n");
      }
  }

  /* What codegen would emit, computed as data.  AFTER the colouring, because
     KUNROLL is its output and the plan is a function of it: the master
     schedule runs over nstages + kunroll instances and ITER_SLOT sits at
     (kunroll - 1) * II, so a wrong kunroll is a wrong plan rather than a
     slightly-off one.  */
  /* THE PLAN'S KUNROLL MUST BE THE RENAMING'S.

     Codegen renames from the LIVE RANGE assignment, whose kunroll is its own.
     Were the plan built from the VALUE colouring's IGKUNROLL and the two
     differed, the kernel would be built with one number of copies while the
     names rotate with another: the copy that should write name 1 writes name
     0, so a register the loop depends on is written only in the prologue, and
     an exit test comparing it never terminates.

     So the live range colouring runs FIRST, and only its kunroll reaches the
     plan.  The codegen block below colours again from the same inputs and
     checks the two agree, so a divergence is refused rather than emitted.  */
  /* AND THE RETRY IS SETTLED HERE TOO, not in the codegen block.

     The claim_def_cycle recolour exists because a cycle's reads and writes
     may not be linearisable, and it changes the interval model -- so it can
     change KUNROLL.  Deciding it after the plan is built would let the two
     disagree.

     The decision needs LMS_SLOT_ORDER, which needs slots, which need a
     plan: so the negotiation builds a THROWAWAY plan at each candidate
     kunroll and asks the order of it.  A plan is a walk over the schedule and
     costs nothing to discard, which is what makes trying rather than
     predicting affordable.  What comes out is the kunroll AND the claim flag
     the emission will use, so the codegen block does not decide the retry --
     it is told.  */
  {
    auto_vec<lms_lrange_part *> klr;
    HARD_REG_SET kresv;
    unsigned HOST_WIDE_INT kavail = 0;
    int klb = -1;

    for (unsigned z = 0; z < seq.length (); z++)
      if (JUMP_P (seq[z]) && BLOCK_FOR_INSN (seq[z]) == loop->latch)
	{
	  edge e;
	  edge_iterator ei;

	  FOR_EACH_EDGE (e, ei, BLOCK_FOR_INSN (seq[z])->succs)
	    if (e->dest == loop->header)
	      klb = (int) z;
	}

    lms_build_lranges (seq, klr, NULL, NULL, NULL, NULL, &prop);
    /* No LIVEOUT here: it sets EXIT_LIVE only, which the epilogue copy wants
       and the unroll factor does not, and the bitmap is not in scope yet.  */
    lms_set_lrange_dates (seq, klr, sigma, found, NULL);
    lms_lrange_reserved (seq, klr, df_get_live_in (loop->header), &kresv);
    kavail = lms_avail_mask (kresv);

    plkun = igkunroll > 0 ? igkunroll : 1;
    /* THREE MODELS, AND THE TEST IS WHETHER THE RESULT CAN BE EMITTED.

       The order is NOT least-to-most conservative: attempt 1 claims for EVERY
       range and attempt 2 withholds the claim from tie-carrying ranges, as the
       `ec' expression in lms_colour_lranges says.  So the order is no
       claim, then the MOST conservative model, then the middle one -- which is
       still monotone in what it accepts, because 2 is tried only when 1 has
       been refused.

       The acceptance test asks LMS_RENAME_LR_DRYRUN as well as
       LMS_SLOT_ORDER.  Asking only whether the model linearises would let
       the negotiation choose a model whose renaming the target then refuses --
       `recog' rejecting an FMA whose tie the claim has split -- and lose the
       whole pipeline at emission.  A model that cannot be emitted is not a
       model, and the plan it needs is a throwaway walk -- which is what makes
       asking affordable.  */
    /* FROM THE EXACT INTERVAL UPWARD.  Attempt 0 claims nothing, so an
       interval is [def + !earlyclobber, last] and two ranges may share a
       register across a same-cycle WAR -- which a bundle permits and the
       emission expresses by putting the reader first, except against the
       jump of that node, the case lms_reaching_uses marks as CLAIM_JUMP and
       which claims whatever this attempt says.  Attempt 1 claims the
       definition cycle for every range, removing the sharing altogether;
       attempt 2 claims for every range except one carrying a tie, a tied
       range being unable to take the second name the claim asks for.  So 1
       is the most conservative and 2 the middle, and 2 is reached only after
       1 has been refused, which keeps the ladder monotone in what it
       accepts.  */
    for (int attempt = 0; attempt < 3; attempt++)
      {
	int claim = attempt;
	int knn = 0, kst = 0, kmx = -1, kkun = 1;
	int kpin = 0, kpinf = 0, kwide = 0;

	bool kok = lms_colour_lranges (seq, klr, found, lo, kavail, &knn,
					   &kst, &kmx, &kkun, &kpin, &kpinf,
					   &kwide, claim);

	/* THE KUNROLL IS RECORDED FROM A COLOURING THAT FAILED TOO, and that
	   is sound because the kunroll does not depend on the pool.  It is
	   the lcm of the rounded lifetime degrees, a function of the live
	   ranges, SIGMA, II and the claim alone, fixed before a single
	   register is handed out; `stuck', `pinfail' and `wide' -- every way
	   this colouring reports failure -- are discovered during or after
	   the assignment.  So a model that did not fit the pool still says
	   how many names its ranges rotate through.

	   WITHOUT THIS THE PLAN IS BUILT FROM ANOTHER MODEL'S ANSWER.  When
	   no attempt coloured, PLKUN kept its initialiser IGKUNROLL -- which
	   comes from the class/value colouring, a different model over a
	   different partition -- and the gate below read the two as
	   disagreeing.  turbopfor's `bitd1unpack64_0 loop 1' is the witness,
	   and the only one left in the corpus: every colouring of that loop
	   computes kunroll 2 from one range of degree 2 (`DEG lr14 r15
	   [0,18] ec=0 life=18 ii=16 deg=2 claim=0', identically in all eight
	   of them), the negotiation's three attempts all fail on a pool of
	   21 registers, the codegen's colouring succeeds on 24 by borrowing
	   three, and the loop is refused for a disagreement between 1 and 2
	   in which no live range ever said 1.  The figure was already
	   computed and already dumped, on the `lrcolour no ... kunroll=2'
	   line; it was simply not carried to here.

	   THE PAIR IS ADVANCED TOGETHER, AND ONLY WHERE IT MEANS SOMETHING.
	   PLCLAIMED is the model the emission will colour with, so PLKUN has
	   to be that model's kunroll.  Attempt 0's claim IS PLCLAIMED's
	   initialiser, so its kunroll joins the pair whether or not it
	   coloured; a later attempt joins only if its model coloured, since
	   advancing PLCLAIMED on a failed attempt would tell the emission to
	   use a model this loop has just watched fail to colour.  */
	if (attempt == 0 || kok)
	  {
	    plkun = kkun > 0 ? kkun : 1;
	    plclaimed = claim;
	  }
	if (!kok)
	  {
	    /* THE ATTEMPT THAT DID NOT COLOUR GETS A LINE OF ITS OWN.
	       CLAIMTEST below reports only attempts that reached a plan, so
	       a loop whose every attempt failed here printed nothing at all
	       about the negotiation -- which is why the defect above had to
	       be found by reading a corpus scan backwards from the verdict
	       instead of from this loop's own dump.  */
	    if (dump_file && lms_probe)
	      lms_dump (";; lvx cms: CLAIMFAIL fn=%s loop %d claim=%d"
			    " kunroll=%d stuck=%d pinfail=%d wide=%d"
			    " avail=%d\n", current_function_name (),
			    loop->num, claim, kkun > 0 ? kkun : 1, kst,
			    kpinf, kwide, (int) popcount_hwi (kavail));
	    continue;
	  }
	{
	  struct lms_plan tp;
	  auto_vec<lms_slot> tslots;
	  auto_vec<lms_node> tnodes;
	  auto_vec<int> torder;
	  int tsubst = 0, trefused = 0;

	  lms_build_plan (seq, sigma, found, kkun > 0 ? kkun : 1, nstages,
			      loop->num_nodes, &tp, &tslots, &tnodes);
	  bool torw = false;
	  bool tlin = lms_slot_order (seq, tslots, klr, klb, torder,
					  &torw, tnodes);
	  /* THE TWO TESTS SIDE BY SIDE.  CYCLIC is what decides; PAIR is the
	     direct allocation condition.  Reported per attempt so the two can be
	     compared loop by loop.  */
	  if (dump_file && lms_probe)
	    lms_dump (";; lvx cms: CLAIMTEST fn=%s loop %d claim=%d"
			  " kunroll=%d cyclic=%d pair=%d\n",
			  current_function_name (), loop->num, claim,
			  kkun > 0 ? kkun : 1, tlin ? 0 : 1, torw ? 1 : 0);
	  if (tlin
	      && lms_rename_lr_dryrun (seq, tslots, klr, &tsubst,
					   &trefused))
	    {
	      /* PLKUN and PLCLAIMED are already this attempt's, set above.  */
	      negotiated = true;
	      break;
	    }
	  /* Not usable at this kunroll: fall through to the next model.  If
	     every one fails the pair above has kept the last model that
	     COLOURED, so the plan is still built from an assignment the
	     emission will recompute rather than from a foreign one.  */
	}
      }
    /* NO MODEL WAS ACCEPTED, so the emission will use PLCLAIMED as it
       stands.  Ask the same two questions of it, on a throwaway plan, so a
       refusal that is certain is known before anything is built.
       NOT WHEN A LOAN IS ALLOWED.  Neither the negotiation nor this check
       borrows, but the codegen colouring does, so under
       -mlms-borrow-livethrough a failure here does not predict a refusal.  */
    if (!negotiated && lms_codegen && lms_pipeline && nstages >= 2
	&& !(lms_borrow_livethrough && lms_borrow_allowed))
      {
	int knn = 0, kst = 0, kmx = -1, kkun = 1;
	int kpin = 0, kpinf = 0, kwide = 0;
	int vnr = 0, vorph = 0, vdup = 0, vnoloc = 0, vhole = 0;

	/* AND NOT WHEN THE PARTITION ITSELF IS BAD.  A hole, an orphan or a
	   duplicate is a property of the body, not of the interval, so the
	   emission refuses it at every II and the retry would only spend
	   more searches before the same refusal.  */
	if (lms_verify_lranges (seq, klr, &vnr, &vorph, &vdup, &vnoloc,
				    &vhole))
	  emittable = false;
	if (!emittable
	    && lms_colour_lranges (seq, klr, found, lo, kavail, &knn,
				       &kst, &kmx, &kkun, &kpin, &kpinf,
				       &kwide, plclaimed))
	  {
	    struct lms_plan tp;
	    auto_vec<lms_slot> tslots;
	    auto_vec<lms_node> tnodes;
	    auto_vec<int> torder;
	    int tsubst = 0, trefused = 0;
	    bool torw = false;

	    lms_build_plan (seq, sigma, found, kkun > 0 ? kkun : 1,
				nstages, loop->num_nodes, &tp, &tslots,
				&tnodes);
	    emittable = (lms_slot_order (seq, tslots, klr, klb, torder,
					     &torw, tnodes)
			 && lms_rename_lr_dryrun (seq, tslots, klr,
						      &tsubst, &trefused));
	  }
      }
    for (unsigned z = 0; z < klr.length (); z++)
      delete klr[z];
  }
  if (!emittable)
    {
      lms_dump (";; lvx cms: fn=%s loop %d II=%d no colouring model can"
		    " be emitted (claim=%d) -- search again from II=%d\n",
		    current_function_name (), loop->num, found, plclaimed,
		    found + 1);
      lms_linear_retry_ii = found + 1;
      for (unsigned z = 0; z < spec_mems.length (); z++)
	set_mem_addr_space (spec_mems[z], ADDR_SPACE_GENERIC);
      for (unsigned z = 0; z < spec_insns.length (); z++)
	df_insn_rescan (spec_insns[z]);
      return false;
    }
  return true;
}

static bool
lms_pipeline_loop_plan (lms_loop_ctx &ctx)
{
  auto &loop = ctx.loop;
  auto &seq = ctx.seq;
  auto &arcs = ctx.arcs;
  auto &sigma = ctx.sigma;
  auto &found = ctx.found;
  auto &nstages = ctx.nstages;
  auto &pl = ctx.pl;
  auto &plslots = ctx.plslots;
  auto &plnodes = ctx.plnodes;
  auto &plkun = ctx.plkun;
  auto &slundef = ctx.slundef;
  auto &slorder = ctx.slorder;
  auto &slpaths = ctx.slpaths;
  auto &slok = ctx.slok;

  lms_build_plan (seq, sigma, found, plkun,
		      nstages, loop->num_nodes, &pl, &plslots, &plnodes);

  /* THE LOCAL SCHEDULE, ONE BODY INSTANCE WITH ITS CYCLES.
     SIGMA is the schedule of a single iteration, so this is the thing the
     recurrence and the resource bounds are both statements about, and the
     thing a reader needs to see to judge either.  Printed in cycle order
     rather than program order, since that is what a VLIW schedule means.  */
  if (dump_file && lms_probe)
    {
      int last = 0;

      for (unsigned i = 0; i < seq.length (); i++)
	last = MAX (last, sigma[i]);
      for (int c = 0; c <= last; c++)
	for (unsigned i = 0; i < seq.length (); i++)
	  if (sigma[i] == c)
	    {
	      int code = INSN_CODE (seq[i]);

	      lms_dump (";; lvx cms:   LOCALSCHED fn=%s loop %d cycle=%d"
			    " i=%u uid=%d %s\n", current_function_name (),
			    loop->num, c, i, INSN_UID (seq[i]),
			    code >= 0 ? insn_data[code].name : "?");
	      if (dump_file)
		print_rtl_single (dump_file, seq[i]);
	    }
    }

  /* THE MASTER SCHEDULE'S DATAFLOW, checked on the recorded slots before any
     of it is emitted.  The plan counts and the rename map colours; neither
     answers whether an instance reads a value some earlier instance on the
     same path wrote, and a pipeline can be correctly counted, correctly
     coloured and still deliver an undefined operand -- a wrong answer rather
     than a crash.  */
  slok = lms_verify_slots (seq, arcs, plslots, plnodes, &slundef, &slorder, &slpaths);
  /* The slot table itself, so an abutment in the circular-arc model can be
     checked against the BLOCK each of its two slots lands in: the
     read-before-write exemption that lets two arcs abut is only valid
     inside one bundle, and a cycle's slots are distributed over SKELETON
     BLOCKS -- see the definition at lms_make_nodes.  */
  if (dump_file && lms_probe)
    for (unsigned z = 0; z < plslots.length (); z++)
      {
	int nd = plslots[z].node;
	lms_dump (";; lvx cms:   SLOT fn=%s loop %d z=%u insn=%d iter=%d"
		      " date=%d node=%d kind=%d\n", current_function_name (),
		      loop->num, z, plslots[z].insn, plslots[z].iter,
		      plslots[z].date,
		      nd, (nd >= 0 && nd < (int) plnodes.length ()
			   ? (int) plnodes[nd].kind : -1));
      }

  lms_dump (";; lvx cms: fn=%s loop %d slots %s n=%u nodes=%u paths=%d"
		" undef=%d order=%d pro=%d ker=%d epi=%d episym=%d"
		" exitslots=%d exep=%d steadybad=%d\n", current_function_name (),
		loop->num, slok ? "ok" : "BAD", plslots.length (),
		plnodes.length (), slpaths, slundef, slorder, pl.prologue,
		pl.kernel, pl.epilogue, pl.epilogue_sym, pl.exit_slots,
		pl.exit_epilogues, pl.steady_bad);

  return true;
}

static bool
lms_pipeline_loop_rename (lms_loop_ctx &ctx)
{
  auto &loop = ctx.loop;
  auto &body = ctx.body;
  auto &seq = ctx.seq;
  auto &arcs = ctx.arcs;
  auto &lrdropped = ctx.lrdropped;
  auto &prop = ctx.prop;
  auto &sigma = ctx.sigma;
  auto &found = ctx.found;
  auto &lo = ctx.lo;
  auto &q_def = ctx.q_def;
  auto &q_last = ctx.q_last;
  auto &q_nr = ctx.q_nr;
  auto &q_ec = ctx.q_ec;
  auto &q_own = ctx.q_own;
  auto &q_regno = ctx.q_regno;
  auto &q_uf = ctx.q_uf;
  auto &av = ctx.av;
  auto &an = ctx.an;
  auto &ar = ctx.ar;
  auto &plslots = ctx.plslots;
  auto &rnsubst = ctx.rnsubst;
  auto &rnfail = ctx.rnfail;
  auto &rnok = ctx.rnok;
  auto &tnclass = ctx.tnclass;
  auto &tnmerged = ctx.tnmerged;
  auto &tbiggest = ctx.tbiggest;
  auto &torphan = ctx.torphan;
  auto &cgliveout_renamed = ctx.cgliveout_renamed;
  auto &cgambig_classes = ctx.cgambig_classes;
  auto &liveout = ctx.liveout;
  auto &cmaxreg = ctx.cmaxreg;
  auto &cassigned = ctx.cassigned;
  auto &cnodes = ctx.cnodes;
  auto &cedges = ctx.cedges;
  auto &ckunroll = ctx.ckunroll;
  auto &cgpasses = ctx.cgpasses;
  auto &cgpinned = ctx.cgpinned;
  auto &cgsurv = ctx.cgsurv;
  auto &cgperiod = ctx.cgperiod;
  auto &cglife = ctx.cglife;
  auto &cgnames = ctx.cgnames;
  auto &cgocc = ctx.cgocc;
  auto &cgconf = ctx.cgconf;
  auto &cgunseen = ctx.cgunseen;
  auto &cgambig = ctx.cgambig;
  auto &cgunass = ctx.cgunass;
  auto &cgmisal = ctx.cgmisal;
  auto &cgnondiv = ctx.cgnondiv;
  auto &cgresv2 = ctx.cgresv2;
  auto &cgclash2 = ctx.cgclash2;
  auto &cgi2c = ctx.cgi2c;
  auto &cgcregno = ctx.cgcregno;
  auto &cgav = ctx.cgav;
  auto &cgan = ctx.cgan;
  auto &cgar = ctx.cgar;
  auto &adshort = ctx.adshort;
  auto &adpair = ctx.adpair;
  auto &ada = ctx.ada;
  auto &adb = ctx.adb;
  auto &adc = ctx.adc;
  auto &adok = ctx.adok;

  /* THE RENAME UNIT IS THE CLASS, NOT THE VALUE.

     A tied operand makes two values one register, so they cannot be given
     different expansion names.  The classes are found by asking the target
     (lms_tie_classes), then COLOURED AS VALUES IN THEIR OWN RIGHT: one
     entry per class with the union of its members' ranges, which is the whole
     cost of the merge -- a longer range means a higher degree and possibly an
     extra name.

     The value-level colouring above keeps its own figures; this second
     colouring is the class-level one.  */
  /* The registers live on an edge LEAVING the loop.  A class holding one of
     them cannot be renamed, because nothing rewrites the reader.  */
  liveout = BITMAP_ALLOC (NULL);
  {
    edge e;
    edge_iterator ei;
    for (unsigned b = 0; b < loop->num_nodes; b++)
      FOR_EACH_EDGE (e, ei, body[b]->succs)
	if (!flow_bb_inside_loop_p (loop, e->dest)
	    && e->dest != EXIT_BLOCK_PTR_FOR_FN (cfun))
	  bitmap_ior_into (liveout, df_get_live_in (e->dest));
  }

  CLEAR_HARD_REG_SET (cgsurv);
  /* The class assignment outlives the block that computes it: codegen renames
     from it, so it cannot be scoped to the measurement.  */
  {
    auto_vec<int> tparent;
    lms_tie_classes (seq, arcs, q_own, q_regno, av, an, ar, tparent,
			 &tnclass, &tnmerged, &tbiggest, &torphan);

    /* Dense class indices, and the per-class table: the earliest definition,
       the latest reader, the widest member, and the register they share --
       which they do share, because the tie is what put them in one class and
       RA satisfied it.  */
    auto_vec<int> v2c, c_def, c_last, c_deg, c_nr, c_ec, c_regno, c_uf;
    v2c.safe_grow_cleared (q_own.length ());
    for (unsigned v = 0; v < q_own.length (); v++)
      v2c[v] = -1;
    for (unsigned v = 0; v < q_own.length (); v++)
      {
	int r = lms_tie_find (tparent, (int) v);
	if (v2c[r] < 0)
	  {
	    v2c[r] = (int) c_def.length ();
	    c_def.safe_push (q_def[r]);
	    c_last.safe_push (q_last[r]);
	    c_nr.safe_push (q_nr[r]);
	    c_ec.safe_push (q_ec[r]);
	    c_regno.safe_push (q_regno[r]);
	    c_uf.safe_push (q_uf[r]);
	  }
	int ci = v2c[r];
	if (q_def[v] < c_def[ci])
	  {
	    c_def[ci] = q_def[v];
	    c_ec[ci] = q_ec[v];
	    c_regno[ci] = q_regno[v];
	  }
	if (q_last[v] > c_last[ci])
	  c_last[ci] = q_last[v];
	if (q_nr[v] > c_nr[ci])
	  c_nr[ci] = q_nr[v];
	if (q_uf[v])
	  c_uf[ci] = 1;
      }
    for (unsigned v = 0; v < q_own.length (); v++)
      v2c[v] = v2c[lms_tie_find (tparent, (int) v)];

    /* Insn -> class, which is all the substitution needs: the defining insn
       of every member maps to the class, so a use found through an arc and a
       def found through ownership agree by construction.  Built here, before
       the degrees are adjusted, because the cross-iteration-tie test below
       needs it.  */
    auto_vec<int> insn2cls_pre;
    insn2cls_pre.safe_grow_cleared (seq.length ());
    for (unsigned i = 0; i < seq.length (); i++)
      insn2cls_pre[i] = -1;
    for (unsigned v = 0; v < q_own.length (); v++)
      if (q_own[v] >= 0 && q_own[v] < (int) seq.length ())
	insn2cls_pre[q_own[v]] = v2c[v];
    for (unsigned c = 0; c < c_def.length (); c++)
      c_deg.safe_push ((c_last[c] - c_def[c] + found - 1) / found);

    /* A CLASS LIVE OUT OF THE LOOP CANNOT BE RENAMED, AND THE LOOP IS
       DECLINED RATHER THAN PINNED.

       The renaming rewrites references inside the loop; the code after it is
       untouched and still reads the register RA chose, so renaming a live-out
       class leaves the exit reading a register the kernel stopped writing.

       Pinning instead is unsound.  A pin is USE_FIRST plus degree 1, and
       degree 1 is wrong when the life exceeds II, so pinning a long-lived
       live-out class trades one wrong answer for another.

       So a class that is live out AND would be renamed declines the loop.  The
       fix that buys those loops back is a copy in the epilogue from the final
       name to the original register, which is real work and is not this.  */
    /* TWO CLASSES SHARING AN ORIGINAL REGISTER MAKE THE SUBSTITUTION
       AMBIGUOUS.

       The rewrite finds the operand to change BY REGISTER NUMBER: it walks
       the pattern and replaces every REG whose regno is the class's
       original.  If two classes have the same original -- ordinary RA reuse
       -- an instruction mentioning both has one of them rewritten with the
       other's register: a store whose index and data classes share a
       register reads the data's register as the index.

       Declined rather than repaired.  Repairing it means rewriting by df_ref
       location instead of by regno, so the operand that reads a class is the
       one the arc names; that is the right answer and it is not this.

       NARROWED TO ONE INSTRUCTION AT A TIME.  Declining whenever any two
       classes anywhere in the loop share a register would leave almost no
       loop emitting -- RA reuses registers heavily, so almost every loop has
       a pair.  The substitution is per instruction, so what makes it
       ambiguous is one instruction mentioning the same regno for two
       different classes: its own definition and a class it reads, or two
       classes it reads.  Where no instruction mixes them the blanket regno
       rewrite is unambiguous, because the only references it can reach
       belong to the one class.  */
    for (unsigned i = 0; i < seq.length (); i++)
      {
	/* THE INSTRUCTION'S OWN CLASS COUNTS TOO.  Excluding it, on the reading
	   that the substitution already separates def from use -- SET_DEST alone
	   for the def, everything else for the uses -- would make
	   `fixedd.rz r0 = r0' unambiguous, but the separation is not sufficient:
	   a READ occurrence can belong to the def's own class, where the
	   instruction reads its own previous value at omega >= 1, and the use
	   pass then rewrites it with the other class's register.  So any two
	   classes an instruction touches, however it touches them, make the
	   regno rewrite ambiguous.  */
	auto_vec<int> touched;
	int own = i < insn2cls_pre.length () ? insn2cls_pre[i] : -1;

	if (own >= 0)
	  touched.safe_push (own);
	for (unsigned a = 0; a < arcs.length (); a++)
	  if (arcs[a].kind == LVX_ARC_REG_RAW && arcs[a].dst == i
	      && arcs[a].src < insn2cls_pre.length ()
	      && insn2cls_pre[arcs[a].src] >= 0
	      && !touched.contains (insn2cls_pre[arcs[a].src]))
	    touched.safe_push (insn2cls_pre[arcs[a].src]);

	for (unsigned a = 0; a < touched.length (); a++)
	  for (unsigned b = a + 1; b < touched.length (); b++)
	    if (c_regno[touched[a]] >= 0
		&& c_regno[touched[a]] == c_regno[touched[b]])
	      cgambig_classes++;
      }

    for (unsigned c = 0; c < c_regno.length (); c++)
      {
	if (c_regno[c] < 0 || c_uf[c])
	  continue;		/* USE_FIRST already keeps the original */
	for (int w2 = 0; w2 < MAX (c_nr[c], 1); w2++)
	  if (liveout && bitmap_bit_p (liveout, c_regno[c] + w2))
	    {
	      cgliveout_renamed++;
	      break;
	    }
      }

    /* AVAIL for the class colouring, from the same reserved set -- which is
       computed over values and stays correct, since a class's register is a
       member's register and the freeable rule counts definitions.  */
    HARD_REG_SET cresv;
    lms_reserved_regs (seq, q_def, q_last, q_nr, q_ec, q_regno, q_uf,
			   df_get_live_in (loop->header), &cresv);
    unsigned HOST_WIDE_INT cavail = lms_avail_mask (cresv);

    /* PIN WHAT CANNOT BE RENAMED, BY ASKING RATHER THAN BY REASONING.

       Merging a tied pair fixes the fma whose addend is its own destination,
       and it does not fix every refusal: the consumer may own no class at all
       -- a definition whose only reader is outside the loop is dropped from
       the value table, so there is nothing to merge the producer with -- and
       a destination may be tied to an operand that is no RAW producer, where
       no merge exists either.

       What every such case needs is the same thing: the class must keep the
       register RA gave it.  And that is exactly what a USE_FIRST pin already
       means -- name 0 IS the original register -- so a pinned class is
       spelled as USE_FIRST with degree 1, which leaves it one name, equal to
       the original, and therefore never substituted.  No new mechanism.

       WHICH classes to pin is decided by the dry run, not by a model of the
       constraints.  A refusal names an instruction; its own class and the
       classes it reads are pinned, the colouring is redone, and the dry run
       asked again.  Each pass pins at least one class and a fully pinned
       graph has no substitutions to refuse, so it terminates -- bounded here
       anyway, since a loop that needs many passes is one whose expansion has
       mostly gone and is better declined than ground down.

       Pinning the read classes as well as the defining one is deliberately a
       superset: identifying the single culprit operand would mean probing
       each substitution separately, and the thing being avoided is a second
       model of the target's constraints that can disagree with the first.  */
    auto_vec<int> cav, can, car;
    int cmsq = 0, cspill = 0, cperiod = 0;
    int cpasses = 0, cpinned = 0;
    for (cpasses = 1; cpasses <= 6; cpasses++)
      {
	auto_vec<int> cref;

	cav.truncate (0);
	can.truncate (0);
	car.truncate (0);
	cnodes = cedges = cmsq = cspill = cperiod = 0;
	ckunroll = 1;
	cmaxreg = -1;
	cassigned = 0;
	lms_colour (c_def, c_last, c_deg, c_nr, c_ec, found, lo,
			&cnodes, &cedges, &cmsq, &cspill, &cperiod, &ckunroll,
			NULL, &cav, &can, &car, &cmaxreg, cavail, &c_regno,
			&c_uf, NULL, NULL);
	for (unsigned q = 0; q < car.length (); q++)
	  if (car[q] >= 0)
	    cassigned++;

	rnok = lms_rename_dryrun (seq, arcs, plslots, insn2cls_pre,
				      c_regno, cav, can, car, &rnsubst,
				      &rnfail, &cref);
	if (rnok || cref.is_empty ())
	  break;

	bool progress = false;
	for (unsigned k = 0; k < cref.length (); k++)
	  {
	    int i = cref[k];
	    auto_vec<int> want;

	    if (i >= 0 && i < (int) insn2cls_pre.length ()
		&& insn2cls_pre[i] >= 0)
	      want.safe_push (insn2cls_pre[i]);
	    for (unsigned a = 0; a < arcs.length (); a++)
	      if (arcs[a].kind == LVX_ARC_REG_RAW
		  && arcs[a].dst == (unsigned) i
		  && arcs[a].src < insn2cls_pre.length ()
		  && insn2cls_pre[arcs[a].src] >= 0
		  && !want.contains (insn2cls_pre[arcs[a].src]))
		want.safe_push (insn2cls_pre[arcs[a].src]);

	    for (unsigned w = 0; w < want.length (); w++)
	      {
		int c = want[w];
		if (c_uf[c] && c_deg[c] == 1)
		  continue;		/* already pinned */
		c_uf[c] = 1;
		c_deg[c] = 1;
		cpinned++;
		progress = true;
		/* A PINNED CLASS'S REGISTER GOES BACK INTO THE RESERVED SET.
		   AVAIL was computed from the value-level reserved set, where
		   this class's members looked freeable -- their references
		   were going to be rewritten.  Pinning is the decision not to
		   rewrite them, so the register is held after all, and leaving
		   it in AVAIL would let the colouring hand it to another
		   class.  Re-reserving it and recomputing AVAIL inside the
		   loop is why the loop recolours rather than patching the
		   assignment it already has.  */
		if (c_regno[c] >= 0)
		  for (int w2 = 0; w2 < MAX (c_nr[c], 1); w2++)
		    if (c_regno[c] + w2 < FIRST_PSEUDO_REGISTER)
		      {
			SET_HARD_REG_BIT (cresv, c_regno[c] + w2);
			cavail &= ~((unsigned HOST_WIDE_INT) 1
				    << (c_regno[c] + w2));
		      }
	      }
	  }
	if (!progress)
	  break;
      }
    /* The registers the renaming leaves alone: what the body holds and does
       not rewrite, plus every class the loop above pinned -- CRESV is both by
       the time it gets here.  */
    cgsurv = cresv;
    /* Regno -> the number of names its class was given, so the check knows
       how often the register is actually revisited.  */
    /* VERIFY THE CLASS ASSIGNMENT'S OCCUPANCY.  The CLASS-level assignment
       needs the same check as the value-level one: two names exist only when
       the degree is at least two, which means the life exceeds II, which
       means they interfere, so a colouring that gives both names of a
       two-name class one register puts two live values in it -- a wrong
       answer, a wild address or a hang, depending on what the register
       holds.

       One owner insn per class is needed for the ambiguity walk; the first
       member's will do, since the walk only asks which classes a consumer
       reads.  */
    {
      auto_vec<int> c_own;
      for (unsigned c = 0; c < c_regno.length (); c++)
	c_own.safe_push (-1);
      for (unsigned v = 0; v < q_own.length (); v++)
	if (v2c[v] >= 0 && c_own[v2c[v]] < 0)
	  c_own[v2c[v]] = q_own[v];
      cgocc = lms_verify_rename (seq, arcs, c_def, c_last, c_nr, c_ec,
				     c_own, c_regno, c_uf,
				     df_get_live_in (loop->header),
				     cav, can, car,
				     found, lo, ckunroll > 0 ? ckunroll : 1,
				     &cgconf, &cgunseen, &cgambig, &cgunass,
				     &cgmisal, &cgnondiv, &cgresv2,
				     &cgclash2);
    }

    /* Which registers a class owns -- part two's pair test skips them, since
       part one covers every class by its name count.  And, per class, the
       life the occupancy uses and the names it was actually given.  */
    cgperiod.safe_grow_cleared (FIRST_PSEUDO_REGISTER);
    for (unsigned c = 0; c < c_regno.length (); c++)
      {
	int p2 = lms_value_p2 (cav, (int) c);
	cglife.safe_push (c_last[c] - c_def[c] + (c_ec[c] ? 1 : 0));
	cgnames.safe_push (p2);
	for (int w2 = 0; w2 < MAX (c_nr[c], 1); w2++)
	  if (c_regno[c] >= 0 && c_regno[c] + w2 < FIRST_PSEUDO_REGISTER)
	    cgperiod[c_regno[c] + w2] = 1;
      }
    cgpasses = cpasses;
    cgpinned = cpinned;
    cgi2c.safe_splice (insn2cls_pre);
    cgcregno.safe_splice (c_regno);
    cgav.safe_splice (cav);
    cgan.safe_splice (can);
    cgar.safe_splice (car);
  }
  lms_dump (";; lvx cms: fn=%s loop %d renameable %s subst=%d refused=%d"
		" slots=%u values=%u classes=%d merged=%d biggest=%d"
		" orphan=%d cnodes=%d cassigned=%d cmaxreg=%d ckunroll=%d"
		" pinpasses=%d pinned=%d\n",
		current_function_name (), loop->num, rnok ? "ok" : "BAD",
		rnsubst, rnfail, plslots.length (), q_own.length (), tnclass,
		tnmerged, tbiggest, torphan, cnodes, cassigned, cmaxreg,
		ckunroll, cgpasses, cgpinned);

  /* LIVE RANGES WITH EFFECTS, built and checked: the structure the renaming
     works from, verified against DF before anything is renamed from it.  */
  {
    auto_vec<lms_lrange_part *> lr;
    int nrange = 0, lrorph = 0, lrdup = 0, lrnoloc = 0, lrhole = 0;
    int lrmaxp2 = 0, lruf = 0, lrxl = 0;
    int lrtie = 0, lrunit = 0, lrheld = 0;
    int lrcarveroot = 0, lrcarvedefer = 0, lrcarvemerge = 0, lrcarvewrap = 0;

    int nwar = 0, nwaw = 0, nlo = 0, nlotight = 0;
    for (unsigned a = 0; a < arcs.length (); a++)
      {
	if (arcs[a].kind == LVX_ARC_REG_WAR)
	  nwar++;
	if (arcs[a].kind == LVX_ARC_REG_WAW)
	  nwaw++;
	/* IS A CTRL_LIVEOUT ARC EVER BINDING?  The arc keeps a definition of a
	   live-out register out of its branch's cycle.  A SLACK arc provably
	   costs nothing; only a tight one can be on a critical path.  Counted,
	   not argued.  */
	if (arcs[a].kind == LVX_ARC_CTRL_LIVEOUT
	    && arcs[a].src < sigma.length () && arcs[a].dst < sigma.length ())
	  {
	    nlo++;
	    if (sigma[arcs[a].dst] - sigma[arcs[a].src]
		== arcs[a].theta - arcs[a].omega * found)
	      nlotight++;
	  }
      }
    /* The same function the graph builder called, on the same body: the
       partition the anti-dependence decisions were made from.  */
    /* The same record for every set built here, or two of them would describe
       different programs.  */
    lms_build_lranges (seq, lr, &lrtie, &lrunit, &lrheld,
			   NULL, &prop, &lrcarveroot, &lrcarvedefer,
			   &lrcarvemerge, &lrcarvewrap);
    lms_set_lrange_dates (seq, lr, sigma, found, liveout);
    bool lrok = lms_verify_lranges (seq, lr, &nrange, &lrorph, &lrdup,
					&lrnoloc, &lrhole);
    int lrovl = lms_lrange_overlaps (lr);
    for (unsigned k = 0; k < lr.length (); k++)
      if (!lr[k]->effects.is_empty ())
	{
	  if (lr[k]->p2unroll > lrmaxp2)
	    lrmaxp2 = lr[k]->p2unroll;
	  if (lr[k]->use_first)
	    lruf++;
	  if (lr[k]->exit_live)
	    lrxl++;
	  /* TWO NOTIONS OF `LIVES PAST THE LOOP', COMPARED.
	     EXIT_LIVE is set on a range OPEN AT A JUMP whose exit edge reads
	     the register; LIVEOUT is the union of liveness over every edge
	     leaving the loop.  Only EXIT_LIVE earns a reconciliation copy, so
	     a range whose register is in LIVEOUT while EXIT_LIVE is clear is
	     renamed with nothing to copy it back -- the code after the loop
	     then reads an architectural register the pipeline stopped
	     writing.  */
	  if (dump_file && lms_probe)
	    {
	      bool lo = false;
	      for (int w = 0; w < MAX (lr[k]->nregs, 1); w++)
		if (liveout && bitmap_bit_p (liveout, lr[k]->regno + w))
		  lo = true;
	      if (lo != lr[k]->exit_live)
		lms_dump (";; lvx cms:   XL-DISAGREE g%u r%u nregs=%d"
			      " exit_live=%d liveout=%d uf=%d p2=%d\n", k,
			      lr[k]->regno, MAX (lr[k]->nregs, 1),
			      lr[k]->exit_live ? 1 : 0, lo ? 1 : 0,
			      lr[k]->use_first ? 1 : 0, lr[k]->p2unroll);
	    }
	}
    lms_dump (";; lvx cms: fn=%s loop %d lranges %s n=%d orphan=%d"
		  " dup=%d noloc=%d overlap=%d maxp2=%d usefirst=%d"
		  " exitlive=%d tie=%d units=%d held=%d"
		  " carveroot=%d carvedefer=%d carvemerge=%d carvewrap=%d"
		  " nwar=%d nwaw=%d"
		  " nlo=%d/%d"
		  " adropped=%d akunres=%d akone=%d akpartial=%d akdelayed=%d akkeep=%d narcs=%u"
		  " hole=%d\n",
		  current_function_name (), loop->num,
		  lrok && lrovl == 0 ? "ok" : "BAD",
		  nrange, lrorph, lrdup, lrnoloc, lrovl, lrmaxp2, lruf, lrxl,
		  lrtie, lrunit, lrheld, lrcarveroot, lrcarvedefer,
		  lrcarvemerge, lrcarvewrap,
		  nwar, nwaw, nlotight, nlo,
		  lrdropped[0],
		  lrdropped[1], lrdropped[2], lrdropped[3], lrdropped[4],
		  lrdropped[5], arcs.length (),
		  lrhole);
    /* The copy-propagation candidates, each filter's rejections apart so the
       opportunity and the cost of every rule are both visible.  Reported here
       rather than beside the circuit because the filter asks about LIVE
       RANGES, and this is where they exist.  */
    {
      int pcand, ptied, pmdef, pmp, pwide;

      lms_count_copy_prop (seq, arcs, &pcand, &ptied, &pmdef, &pmp,
			       &pwide);
      lms_dump (";; lvx cms: fn=%s loop %d cprop=%d tiedop=%d"
		    " otherrange=%d multip=%d wide=%d\n",
		    current_function_name (), loop->num, pcand, ptied, pmdef,
		    pmp, pwide);
    }

    if (lms_probe && dump_file)
      lms_dump_lranges (seq, lr, "probe");

    /* COLOUR THE RANGES, and report the assignment beside the class one.
       Nothing is renamed from it here -- the comparison is the point.  */
    if (lrok)
      {
	HARD_REG_SET lrresv;
	unsigned HOST_WIDE_INT lravail = 0;
	int lrnn = 0, lrstuck = 0, lrmax = -1, lrkun = 1;
	int lrpin = 0, lrpinf = 0, lrwide = 0;
	bool lrcok;

	lms_lrange_reserved (seq, lr, df_get_live_in (loop->header),
				 &lrresv);
	lravail = lms_avail_mask (lrresv);

	lrcok = lms_colour_lranges (seq, lr, found, lo, lravail, &lrnn,
					&lrstuck, &lrmax, &lrkun, &lrpin,
					&lrpinf, &lrwide);
	lms_dump (";; lvx cms: fn=%s loop %d lrcolour %s nodes=%d"
		      " stuck=%d maxreg=%d kunroll=%d pinned=%d pinfail=%d"
		      " wide=%d avail=%d cmaxreg=%d ckunroll=%d\n",
		      current_function_name (), loop->num,
		      lrcok ? "ok" : "no", lrnn, lrstuck, lrmax, lrkun,
		      lrpin, lrpinf, lrwide,
		      (int) popcount_hwi (lravail), cmaxreg, ckunroll);

	/* DRY-RUN THE RANGE REWRITE over the same slots the class rewrite is
	   measured on, so the two refusal counts stand side by side.  */
	if (lrcok)
	  {
	    int lrsub = 0, lrfail = 0;
	    bool lrrok = lms_rename_lr_dryrun (seq, plslots, lr, &lrsub,
						   &lrfail);

	    lms_dump (";; lvx cms: fn=%s loop %d lrrename %s subst=%d"
			  " refused=%d slots=%u csubst=%d crefused=%d\n",
			  current_function_name (), loop->num,
			  lrrok ? "ok" : "BAD", lrsub, lrfail,
			  plslots.length (), rnsubst, rnfail);
	  }
      }
    for (unsigned k = 0; k < lr.length (); k++)
      delete lr[k];
  }

  /* THE ANTI-DEPENDENCES RENAMING DOES NOT REMOVE.  Asked of
     the schedule and the surviving-register set, with no slot enumeration:
     for a conflicting pair the condition is 0 <= sigma (j) - sigma (i) < II,
     which is the pair of arcs the graph would have carried had it kept
     them.  */
  adok = lms_verify_antidep (seq, sigma, found, &cgsurv, cgperiod, cglife, cgnames, &adshort, &adpair, &ada, &adb, &adc);
  lms_dump (";; lvx cms: fn=%s loop %d antidep %s short=%d pairs=%d"
		" first=%d/%d/%d\n", current_function_name (), loop->num,
		adok ? "ok" : "BAD", adshort, adpair, ada, adb, adc);
  lms_dump (";; lvx cms: fn=%s loop %d liveoutrenamed=%d"
		" ambigclasses=%d\n", current_function_name (), loop->num,
		cgliveout_renamed, cgambig_classes);
  lms_dump (";; lvx cms: fn=%s loop %d classocc %s conf=%d unseen=%d"
		" ambig=%d unass=%d misal=%d nondiv=%d clash=%d\n",
		current_function_name (), loop->num, cgocc ? "ok" : "BAD",
		cgconf, cgunseen, cgambig, cgunass, cgmisal, cgnondiv,
		cgclash2);

  return true;
}

static bool
lms_pipeline_loop_emit (lms_loop_ctx &ctx)
{
  auto &loop = ctx.loop;
  auto &body = ctx.body;
  auto &seq = ctx.seq;
  auto &dropped_safelen = ctx.dropped_safelen;
  auto &losplit_applied = ctx.losplit_applied;
  auto &prop = ctx.prop;
  auto &sigma = ctx.sigma;
  auto &found = ctx.found;
  auto &loopdo = ctx.loopdo;
  auto &lo = ctx.lo;
  auto &nstages = ctx.nstages;
  auto &nstageslat = ctx.nstageslat;
  auto &drop_ok = ctx.drop_ok;
  auto &pl = ctx.pl;
  auto &plslots = ctx.plslots;
  auto &plnodes = ctx.plnodes;
  auto &plkun = ctx.plkun;
  auto &plclaimed = ctx.plclaimed;
  auto &rnok = ctx.rnok;
  auto &liveout = ctx.liveout;
  auto &cgocc = ctx.cgocc;
  auto &adok = ctx.adok;
  auto &xlcap = ctx.xlcap;
  auto &dem = ctx.dem;

  /* THE RESOURCE DEMAND, TAKEN BEFORE ANY EMISSION.

     Computed here rather than beside its consumer after code generation,
     because by then the caller's BODY array -- filled by get_loop_body before
     this function was entered -- names basic blocks emission has replaced,
     and LOOP->NUM_NODES no longer describes the loop either, so a later walk
     would dereference freed blocks.  The hazard -- state captured before
     emission, used after it -- is enforced structurally, by computing while
     the body is still the loop's.  The value is a property of the ORIGINAL
     body, which is also what its consumer wants.  */
  /* And the per-branch exit liveness, at the same point and for the same
     reason.  */
  lms_capture_exit_live (seq, xlcap);

  memset (&dem, 0, sizeof (dem));
  {
    basic_block *dbody = get_loop_body (loop);
    for (unsigned i = 0; i < loop->num_nodes; i++)
      {
	rtx_insn *bi;
	FOR_BB_INSNS (dbody[i], bi)
	  lms_resources_add (&dem, bi);
      }
    free (dbody);
  }

  /* CODEGEN, phase one: the block structure.  Behind -mlms-codegen and off
     by default.  Without -mlms-pipeline the blocks are built empty and no
     instruction moves, so the loop is unchanged and the edge surgery can be
     verified against a working program before the schedule is allowed to
     touch it.

     Everything the emission reads must be captured before make_nodes mutates
     the CFG: df_get_live_in (e->dest) on an exit edge whose destination
     make_nodes has just created finds a block with no DF info at all.  That
     is why the exit liveness is threaded in from before make_nodes (XLCAP)
     rather than null-checked -- a null check would silently drop a range's
     exit_live flag and miscompile instead of crashing.  */
  /* AN UNSOUND SCHEDULE IS NOT EMITTED.  A schedule that dropped a memory
     dependence nearer than the iterations it keeps in flight stays
     unpipelined -- slower, never wrong.  */
  if (lms_codegen && pl.ok && nstages >= 2 && !drop_ok)
    lms_dump (";; lvx cms: fn=%s loop %d not emitted: II=%d nstages=%d"
		  " overlaps a memory dependence dropped at distance %d\n",
		  current_function_name (), loop->num, found, nstageslat,
		  dropped_safelen);
  if (lms_codegen && pl.ok && nstages >= 2 && drop_ok)
    {
      /* RECORD, do not transform: the loop structures are finalized before
	 anything is built, so what is captured is raw basic
	 blocks -- a `class loop *' does not survive that, and neither does
	 anything reached through it.  */
      struct lms_site site;
      memset (&site, 0, sizeof (site));
      site.header = loop->header;
      site.latch = loop->latch;
      site.nstages = nstages;
      site.plan = pl;
      site.renameable = rnok;
      site.antidep_ok = adok;
      site.classocc_ok = cgocc;
      site.loop = loop;
      site.loopdo = loopdo;
      site.kunroll = plkun;
      site.trip = lms_doloop_trip_count (loop, body);
      /* ENTRY_ADMITS: all exits leave from the loopback's own block, so the
	 body runs to completion once per entry.  */
      {
	int lb = -1;
	int nexit = 0, nelse = 0;

	for (unsigned z = 0; z < seq.length (); z++)
	  if (JUMP_P (seq[z]))
	    lb = (int) z;
	if (lb >= 0 && BLOCK_FOR_INSN (seq[lb]))
	  {
	    basic_block lbb = BLOCK_FOR_INSN (seq[lb]);

	    for (unsigned b = 0; b < loop->num_nodes; b++)
	      {
		edge e;
		edge_iterator ei;

		FOR_EACH_EDGE (e, ei, body[b]->succs)
		  if (!flow_bb_inside_loop_p (loop, e->dest))
		    {
		      nexit++;
		      if (body[b] != lbb)
			nelse++;
		    }
	      }
	  }
	/* AND THE JUMP MUST BE THE LATCH'S TERMINATOR.  `all exits leave from
	   the jump's block' is not enough on its own: a single jump in the
	   MIDDLE of the body -- exit or fall through to further body blocks --
	   also satisfies it, and then those later blocks, iteration 0's side
	   effect among them, are conditional on that very test.  Requiring the
	   jump to close the latch puts it at the bottom, so everything before
	   it is unconditional and entering runs all of it.  */
	site.entry_admits = (lb >= 0 && nexit > 0 && nelse == 0
			     && BLOCK_FOR_INSN (seq[lb]) == loop->latch);

	/* A MULTI-JUMP BODY, PRINTED.  The refusal says only that there is
	   more than one jump; what the fix needs is which jump is the
	   loopback, where the others go, and whether their targets are
	   inside the loop.  */
	{
	  int nj = 0;

	  for (unsigned z = 0; z < seq.length (); z++)
	    if (JUMP_P (seq[z]))
	      nj++;
	  if (nj > 1)
	    for (unsigned z = 0; z < seq.length (); z++)
	      {
		basic_block zb = BLOCK_FOR_INSN (seq[z]);
		int code = INSN_CODE (seq[z]);

		lms_dump (";; lvx cms:   body %u uid=%d bb=%d%s%s %s",
			      z, INSN_UID (seq[z]), zb ? zb->index : -1,
			      zb == loop->header ? " HDR" : "",
			      zb == loop->latch ? " LATCH" : "",
			      code >= 0 ? get_insn_name (code) : "?");
		if (JUMP_P (seq[z]))
		  {
		    edge e;
		    edge_iterator ei;

		    lms_dump (" JUMP label=%d succs=",
				  JUMP_LABEL (seq[z])
				  ? INSN_UID (JUMP_LABEL (seq[z])) : -1);
		    if (zb)
		      FOR_EACH_EDGE (e, ei, zb->succs)
			lms_dump ("%d%s ", e->dest->index,
				      flow_bb_inside_loop_p (loop, e->dest)
				      ? "(in)" : "(OUT)");
		  }
		lms_dump ("\n");
	      }
	}
	lms_dump (";; lvx cms: fn=%s loop %d entryadmits=%d exits=%d"
		      " notlatch=%d jumpislatch=%d\n",
		      current_function_name (), loop->num,
		      site.entry_admits ? 1 : 0, nexit, nelse,
		      (lb >= 0 && BLOCK_FOR_INSN (seq[lb]) == loop->latch)
		      ? 1 : 0);
      }
      edge e;
      edge_iterator ei;
      {
	/* HOW MANY ENTRIES DOES THE HEADER HAVE?  lms_eligible_loop_p never
	   asks, and the preheader search below needs exactly one: with two
	   entries one edge would be split by make_nodes and the other would
	   reach the header with the whole prologue, and the entry copies,
	   bypassed.  Counted before anything relies on it.  */
	unsigned nent = 0;

	FOR_EACH_EDGE (e, ei, loop->header->preds)
	  if (!flow_bb_inside_loop_p (loop, e->src))
	    nent++;
	if (nent != 1)
	  lms_dump (";; lvx cms: fn=%s loop %d ENTRIES=%u"
			" *** NOT ONE ***\n", current_function_name (),
			loop->num, nent);
	/* IS THE BODY A TRACE AT ALL?  A superblock is single-entry and
	   multiple-exit, so a body block with two IN-LOOP predecessors is a side
	   entry and the body is not one.  Counted per loop, with the header
	   excluded because its second predecessor is the back edge by
	   construction.  */
	{
	  unsigned njoin = 0;

	  for (unsigned b = 0; b < loop->num_nodes; b++)
	    {
	      edge e2;
	      edge_iterator ei2;
	      unsigned inpred = 0;

	      if (body[b] == loop->header)
		continue;
	      FOR_EACH_EDGE (e2, ei2, body[b]->preds)
		if (flow_bb_inside_loop_p (loop, e2->src))
		  inpred++;
	      if (inpred > 1)
		njoin++;
	    }
	  lms_dump (";; lvx cms: fn=%s loop %d JOINS=%u blocks=%u\n",
			current_function_name (), loop->num, njoin,
			(unsigned) loop->num_nodes);
	}
      }
      /* THE PREHEADER IS A PREDECESSOR OUTSIDE THE LOOP, not merely a
	 predecessor other than the latch.

	 Those are not the same thing: a header may have an IN-LOOP predecessor
	 that is not the latch -- a join, which the JOINS count just above
	 exists to report -- and taking it as the preheader would have
	 make_nodes split an in-loop edge and insert the prologue chain into the
	 loop body.  The shape that produces is a conditional jump with an edge
	 to its own block, which verify_flow_info rejects as "too many outgoing
	 branch edges".  The shape arises after reorg_loops' process_incoming_edges
	 has restructured the header's incoming edges to give the LOOPDO a
	 dedicated preheader.  Two entries leave it NULL and the loop is
	 declined, which is what lms_pipeline_loop's own entry search does
	 for the same reason.  */
      site.preheader = NULL;
      FOR_EACH_EDGE (e, ei, loop->header->preds)
	if (!flow_bb_inside_loop_p (loop, e->src))
	  {
	    if (site.preheader != NULL)
	      {
		site.preheader = NULL;	/* two entries: no single preheader */
		break;
	      }
	    site.preheader = e->src;
	  }
      /* The drain goes on the LATCH's exit -- the edge the kernel falls out
	 of.  See lms_make_nodes on why the loop's single exit is not the
	 criterion.  */
      FOR_EACH_EDGE (e, ei, loop->latch->succs)
	if (!flow_bb_inside_loop_p (loop, e->dest))
	  {
	    site.exit_src = loop->latch;
	    site.exit_dest = e->dest;
	  }
      /* AND WHERE THE LATCH HAS NONE, THE LATEST EXIT IN BODY ORDER.

	 A common shape has the back edge come from a latch that only jumps
	 back, so the latch has no out-of-loop successor, while the exit test
	 sits earlier in the body:

	     bb31 HDR  *ccbsi -> {35 in, 32 in}
	     bb32      *ccbsi -> {33 in, 34 in}
	     bb34      *cbdi  -> {35 in, 36 OUT}   <- the only exit
	     bb35 LATCH  adddi3; *goto -> {31 in}  <- no exit edge

	 The criterion itself is right -- the drain does need the edge the
	 kernel leaves by -- but asking only the latch for it declines such a
	 loop with its whole pipeline already computed.  So where the latch
	 offers none, take the exit whose source is LATEST in SEQ, the body
	 order the schedule is built in: among the exits that exist, that is
	 the one the kernel reaches last, which is what "falls out" means in a
	 body with no bottom test.

	 SEQ order rather than block order, because the body is a DAG here and
	 not the chain the unfold cost model assumes -- bb31 and bb32 both
	 branch two ways inside the loop -- so there is no layout order to
	 appeal to, while SEQ is exactly what the slots and the plan were
	 built from.  */
      /* TRIED AND MEASURED: taking that exit instead of declining recovered
	 ZERO loops of the population it was built for, every one of them
	 failing later for another reason, and rotating the header so the
	 latch carries the exit solved the same population instead.  So the
	 criterion stays as it is -- the drain needs the edge the kernel
	 leaves by, and asks the latch for it.  */
      if (site.preheader && site.exit_dest)
	{
	  /* BUILD HERE, with the loop structures still live.  Deferring this to
	     after loop_optimizer_finalize loses the latch's exit edge while the
	     block indices and the preheader edge survive: LOOPS_NORMAL
	     restructures the CFG to give every loop a preheader and a simple
	     latch, and what that leaves is what reorg_loops' cleanup cannot
	     remove.  AVOID_CFG_MODIFICATIONS is kept, which costs nothing here
	     because none of this uses a loop helper -- create_basic_block,
	     make_edge and redirect_edge_and_branch are raw CFG calls and do not
	     consult the flag.  */
	  /* THE SKELETON IS BUILT LAST, AFTER EVERY CHECK HAS PASSED.

	     lms_make_nodes CREATES BASIC BLOCKS and redirects edges.  Were it
	     to run before the colouring, the linearisation and the rename dry
	     run, each of which can refuse, a refusal would leave the blocks
	     behind -- a refusal that has already mutated the CFG, and a
	     half-built pipeline that returns a wrong answer.

	     Nothing between creating the skeleton and emitting into it reads
	     it -- the checks want SEQ, PLSLOTS and CGLR, and CGBLOCKS appears
	     only in make_nodes' own dump line and in emit_pipeline's
	     arguments.  So the mutation sits at the last point before
	     emission, and every refusal above it is non-mutating by
	     construction rather than by review.

	     WITHOUT -mlms-pipeline it runs here: -mlms-codegen alone exists to
	     build the block skeleton and emit nothing, so there the skeleton IS
	     the product and there is no later point to defer it to.  */
	  const char *nwhy = NULL;
	  auto_vec<basic_block> cgblocks;
	  bool built = true;

	  if (!lms_pipeline)
	    {
	      built = lms_make_nodes (&site, &plnodes, &cgblocks,
					  &nwhy);
	      lms_dump (";; lvx cms: fn=%s loop %d make_nodes %s blocks=%u"
			    " nodes=%u\n", current_function_name (),
			    loop->num, built ? "built" : nwhy,
			    cgblocks.length (), plnodes.length ());
	    }

	  /* PHASE TWO.  -mlms-pipeline emits the pipeline itself; without it
	     the body is only put into schedule order.  Two flags rather than
	     one so that a broken pipeline cannot regress the reordering.  */
	  if (built && lms_pipeline)
	    {
	      const char *iwhy = NULL;
	      int nemit = 0;
	      bool emitted = false;
	      struct lms_hwkernel hk;
	      memset (&hk, 0, sizeof (hk));

	      /* THE LIVE RANGE PATH IS WHAT EMITS.  The class model's gates have
		 no counterpart here:

		   - `two classes share an original register': an operand belongs
		     to one live range, so there is nothing to disambiguate,
		   - `a class live out of the loop would be renamed': EXIT_LIVE is
		     a field on the live range,
		   - `the class assignment puts two live names in one register':
		     the occupancy is checked over live ranges,
		   - the anti-dependence pin, which forced degree 1 and was
		     unsound.

		 What remains is the substitution actually recognising, which is
		 asked of the live range assignment itself.  */
	      {
		auto_vec<lms_lrange_part *> cglr;
		HARD_REG_SET cgresv;
		unsigned HOST_WIDE_INT cgavail = 0, cgentry = 0;
		int nn = 0, nst = 0, mx = -1, kun = 1, pin = 0, pinf = 0;
		int wide = 0, nr = 0, orph = 0, dupl = 0, nol = 0;
		int subst = 0, refused = 0;
		int cgloopback = -1;
		int nconf = 0, ca = -1, cb = -1, creg = -1, ccyc = -1;
		/* Kept apart, because they mean different things.  */
		int cnheld = 0, cninv = 0, cnocc = 0;
		int pool = 0;
		bool cok, vok, rok2, aok = true, lok = true;
		int hol = 0;
		/* LOSOK is the LIVE-OUT SPLIT's own verdict, kept apart from AOK:
		   two unrelated commitments under one name make two failure modes
		   read as one.  */
		bool losok = true;

		for (unsigned z = 0; z < seq.length (); z++)
		  if (JUMP_P (seq[z]))
		    cgloopback = (int) z;

		/* The exit liveness from before make_nodes.  */
		lms_build_lranges (seq, cglr, NULL, NULL, NULL,
				       &xlcap, &prop);
		lms_set_lrange_dates (seq, cglr, sigma, found, liveout);
		vok = lms_verify_lranges (seq, cglr, &nr, &orph, &dupl,
					      &nol, &hol);
		lms_lrange_reserved (seq, cglr,
					 df_get_live_in (loop->header),
					 &cgresv, &pool);
		cgavail = lms_avail_mask (cgresv);
		/* THE BORROW, AT THE AUTHORITATIVE COLOURING.
		   Try the pool as it stands; only on failure lend live-through
		   registers the body never mentions, fewest first, bounded by the
		   frame area reserved for them.  The set comes back here and is
		   emitted BELOW, after the pipeline itself is emitted -- so a
		   pipeline declined for any other reason leaves the loop with no
		   spill code, which is the condition that keeps the loan safe and
		   the reason it is returned rather than acted on inside the
		   colouring.  */
		HARD_REG_SET cgborrowable, cgborrowed;
		int cgnborrow = 0;

		lms_borrowable_regs (seq, df_get_live_in (loop->header),
					 &cgborrowable);
		/* THE HARDWARE LOOP'S COUNTER IS RESERVED BEFORE THE COLOURING.
		   hwkern needs a register no live range holds; asking for it AFTER
		   the colouring, from what the colouring left, occasionally finds
		   nothing and demotes the hardware loop to a counted kernel.  So one
		   register is withheld from the pool here, when the loop is a mapped
		   doloop, and handed to the emitter as the counter.  If the
		   colouring fails WITH it withheld it is run again on the full pool
		   and the loop is exactly what it would otherwise be -- so this is
		   never worse, and costs nothing where the pool has slack, which is
		   nearly always.  The highest free register is taken, since the
		   colouring's first-fit scan starts from the lowest.

		   The alternative, a pre-RA reservation through doloop_begin and an
		   extra operand on doloop_end, is worse: the register allocator can
		   satisfy "one more value live across the loop" by spilling
		   something else or by reloading the value before every doloop_end,
		   in every doloop whether pipelined or not, and exactly in the loops
		   that are short of a register.  */
		int cghwres = -1;
		unsigned HOST_WIDE_INT cgavail_full = cgavail;

		if (lms_hwkern && lms_loop_is_hwloop && cgavail != 0)
		  {
		    cghwres = floor_log2 (cgavail);
		    cgavail &= ~((unsigned HOST_WIDE_INT) 1 << cghwres);
		  }
		/* The unfold's guard scratch needs no reservation of its own:
		   it is the hardware loop's counter, dead in every block a guard
		   goes to (see the emitter).  Withholding a second register for it
		   can hand the guard's last free register away and make the
		   emission refuse.  */
		cok = lms_colour_borrowing (seq, cglr, found, lo, cgavail,
						cgborrowable, &nn, &nst, &mx,
						&kun, &pin, &pinf, &wide, 0,
						NULL, cgentry, &cgavail,
						&cgborrowed, &cgnborrow);
		if (!cok && cghwres >= 0)
		  {
		    lms_dump (";; lvx cms: fn=%s loop %d colouring failed"
				  " with r%d reserved for the hardware loop,"
				  " retried on the full pool\n",
				  current_function_name (), loop->num, cghwres);
		    cghwres = -1;
		    cgavail = cgavail_full;
		    cok = lms_colour_borrowing (seq, cglr, found, lo,
						    cgavail, cgborrowable, &nn,
						    &nst, &mx, &kun, &pin, &pinf,
						    &wide, 0, NULL, cgentry,
						    &cgavail, &cgborrowed,
						    &cgnborrow);
		  }
		/* AND WHEN THE POOL HAD NOTHING TO WITHHOLD, BORROW THE COUNTER.
		   The borrow area (-mlms-borrow-livethrough, -mlms-borrow-slots)
		   lends a register that is live across the loop and never
		   referenced inside it, parked in the frame before the pipeline and
		   restored after.  The hardware loop's counter is exactly such a
		   value's shape -- used from SETUP to the loop's end, dead after --
		   so when the colouring succeeded only on the full pool, and the
		   kernel will be a hardware loop (KUNROLL above one, or an unfolded
		   loop whose guard needs the exit-free copy), one more borrowable
		   register becomes the counter.  Added to AVAIL so the emitter sees
		   it as free; no range holds it, since no colouring ever saw it.
		   The save and restore are emitted with the other borrows, after
		   the pipeline, by lms_emit_borrow_saves.  */
		if (cok && cghwres < 0 && lms_hwkern
		    && lms_loop_is_hwloop
		    && lms_borrow_livethrough && lms_borrow_allowed
		    && cgnborrow < lms_borrow_slots
		    && (kun > 1
			|| (lms_unfold_did && lms_unfold_rem != 0)))
		  for (int r = 63; r >= 0; r--)
		    if (TEST_HARD_REG_BIT (cgborrowable, r)
			&& !TEST_HARD_REG_BIT (cgborrowed, r)
			&& !((cgavail >> r) & 1))
		      {
			cghwres = r;
			SET_HARD_REG_BIT (cgborrowed, r);
			cgnborrow++;
			/* NOT added to CGAVAIL here: the claimed redo below
			   colours again, and a register this loop may still
			   hand to a live range is not a counter.  The one
			   re-admission is after the last colouring.  */
			lms_dump (";; lvx cms: fn=%s loop %d r%d BORROWED"
				      " for the hardware loop's counter\n",
				      current_function_name (), loop->num, r);
			break;
		      }
		/* AND NO ASSIGNED REGISTER MAY LIE OUTSIDE AVAIL.  The colouring is
		   handed AVAIL and picks within it by construction --
		   `(busy & want) || (~avail & want)' -- so this can only fail if a
		   name was filled from somewhere other than the first-fit scan.
		   Asked because an assignment handing out a register that is not
		   free is the one way a wrong register can reach the kernel.  */
		if (dump_file)
		  for (unsigned g = 0; g < cglr.length (); g++)
		    for (int x = 0;
			 x < cglr[g]->p2unroll && x < LMS_MAX_KUNROLL; x++)
		      {
			int rg = cglr[g]->reg[x];

			if (rg < 0 || cglr[g]->effects.is_empty ()
			    || lms_lrange_root (cglr, (int) g) != (int) g
			    || !cglr[g]->renamed)
			  continue;
			for (int w = 0; w < MAX (cglr[g]->nregs, 1); w++)
			  if (rg + w >= 64
			      || !((cgavail >> (rg + w)) & 1))
			    lms_dump (";; lvx cms:   REGNOTAVAIL lr%u"
					  " name%d r%d (+%d) OUTSIDE"
					  " AVAIL\n", g, x, rg, w);
		      }

		/* NO ASSIGNED REGISTER MAY BE LIVE ACROSS THE LOOP WITHOUT THE BODY
		   REFERENCING IT.

		   lms_lrange_reserved is supposed to make this impossible
		   twice over -- a live-in register goes into HARD and HARD is
		   re-applied after the freeing, and the freeing itself needs
		   `nrange[r] > 0' so a register with no range on it is never
		   freed.  Asserted here rather than trusted, because both
		   arguments rest on df_get_live_in being accurate at this
		   point and everything here turns on which registers are really
		   free.  */
		if (dump_file)
		  {
		    bitmap li = df_get_live_in (loop->header);
		    HARD_REG_SET refd;

		    CLEAR_HARD_REG_SET (refd);
		    for (unsigned z = 0; z < seq.length (); z++)
		      {
			df_ref rr;
			FOR_EACH_INSN_DEF (rr, seq[z])
			  if (DF_REF_REGNO (rr) < FIRST_PSEUDO_REGISTER)
			    SET_HARD_REG_BIT (refd, DF_REF_REGNO (rr));
			FOR_EACH_INSN_USE (rr, seq[z])
			  if (DF_REF_REGNO (rr) < FIRST_PSEUDO_REGISTER)
			    SET_HARD_REG_BIT (refd, DF_REF_REGNO (rr));
		      }
		    for (unsigned g = 0; g < cglr.length (); g++)
		      for (int x = 0;
			   x < cglr[g]->p2unroll && x < LMS_MAX_KUNROLL;
			   x++)
			{
			  int rg = cglr[g]->reg[x];

			  /* Only the names that EXIST: reg[] beyond p2unroll
			     is never assigned.  */
			  if (rg < 0 || rg >= 64
			      || cglr[g]->effects.is_empty ()
			      || lms_lrange_root (cglr, (int) g) != (int) g
			      || !cglr[g]->renamed)
			    continue;
			  for (int w = 0; w < MAX (cglr[g]->nregs, 1); w++)
			    {
			      int rr2 = rg + w;

			      if (rr2 >= 64)
				break;
			      if (li && bitmap_bit_p (li, rr2))
				{
				  lms_dump (";; lvx cms:   REGLIVEIN lr%u"
						" name%d r%d LIVE-IN%s\n", g,
						x, rr2,
						TEST_HARD_REG_BIT (refd, rr2)
						? "" : " AND UNREFERENCED");
				  /* Under the pin this is correct: name 0 of a
				     use-headed range IS the live-in register,
				     which is what the pin says.  With the
				     preheader copy it must never happen --
				     name 0 is a free register and the copy
				     puts the incoming value there -- so it is
				     a refusal only there, where a hit means
				     the colouring handed out a register that
				     is not free and the entry copy would
				     destroy a live value.  */
				}
			    }
			}
		  }
		lms_dump (";; lvx cms: fn=%s loop %d ENTRYBUSY avail=%d"
			      " entry=%d first8=%c%c%c%c%c%c%c%c\n",
			      current_function_name (), loop->num,
			      (int) popcount_hwi (cgavail),
			      (int) popcount_hwi (cgentry),
			      (cgentry >> 0) & 1 ? '1' : '0',
			      (cgentry >> 1) & 1 ? '1' : '0',
			      (cgentry >> 2) & 1 ? '1' : '0',
			      (cgentry >> 3) & 1 ? '1' : '0',
			      (cgentry >> 4) & 1 ? '1' : '0',
			      (cgentry >> 5) & 1 ? '1' : '0',
			      (cgentry >> 6) & 1 ? '1' : '0',
			      (cgentry >> 7) & 1 ? '1' : '0');

		/* THE CLAIM IS DECIDED, NOT RE-DECIDED.  The
		   negotiation before the plan already settled whether the
		   claimed interval model is needed, and the plan was built
		   from that kunroll; retrying here would change the kunroll
		   under a plan that cannot follow.  So the colouring above is
		   redone with the flag it chose, and the order is asked only
		   to confirm.  */
		if (plclaimed)
		  {
		    /* No flag for "the redo ran": it is exactly PLCLAIMED being
		       non-zero, which is what the dump prints as `claimed='.  */
		    cok = lms_colour_lranges (seq, cglr, found, lo,
						  cgavail, &nn, &nst, &mx,
						  &kun, &pin, &pinf, &wide,
						  plclaimed, NULL, cgentry);
		    /* The redo is a stricter colouring, and it too may
		       fail only because of the withheld counter.  The same
		       answer: give the register back and colour again.  */
		    if (!cok && cghwres >= 0)
		      {
			lms_dump (";; lvx cms: fn=%s loop %d claimed"
				      " colouring failed with r%d reserved for"
				      " the hardware loop, retried on the full"
				      " pool\n", current_function_name (),
				      loop->num, cghwres);
			cghwres = -1;
			cgavail = cgavail_full;
			cok = lms_colour_lranges (seq, cglr, found, lo,
						      cgavail, &nn, &nst, &mx,
						      &kun, &pin, &pinf, &wide,
						      plclaimed, NULL, cgentry);
		      }
		  }
		/* AVAIL CHANGES MEANING HERE, AND THE COUNTER MUST CROSS WITH IT.

		   Going into a colouring, CGAVAIL is what the colouring may
		   HAND OUT; coming out of the last one it is what the emitter
		   may still USE.  The counter is withheld from the first sense
		   and belongs to the second -- no live range holds it, by
		   construction in both cases: the reservation above took it
		   out of the pool before any colouring saw it, and a borrowed
		   register was never in the pool at all.

		   Without this the reservation DEFEATS ITSELF.  lms_construct
		   looks for the counter as `free_regs = avail' minus every
		   range's registers and then tests `(free_regs >> hwres) & 1'
		   -- the very bit the reservation cleared -- so the reserved
		   register is the one register it cannot find.  It then falls
		   back to scanning for any other free one, which succeeds
		   wherever the pool has slack and fails exactly where the
		   reservation was supposed to help: 30 of the 31
		   `no free register for the trip count' demotions over the
		   six-suite corpus had hwres = 63 with maxreg < 63, a register
		   that was free, reserved for this, and invisible.  That is
		   also why reserving measured as having no effect at all.

		   AFTER the claimed redo, not before: the redo is a second
		   colouring, and re-admitting earlier would let it assign the
		   counter to a range -- which degrades to the same demotion by
		   a longer route.  */
		if (cghwres >= 0)
		  cgavail |= (unsigned HOST_WIDE_INT) 1 << cghwres;
		{
		  auto_vec<int> probe_order;

		  lok = lms_slot_order (seq, plslots, cglr, cgloopback,
					    probe_order, NULL, plnodes);
		}
		rok2 = lms_rename_lr_dryrun (seq, plslots, cglr, &subst,
						 &refused);
		aok = lms_verify_lr_antidep (cglr, found, lo,
						 kun > 0 ? kun : 1, &nconf,
						 &ca, &cb, &creg, &ccyc,
						 &cnheld, &cninv, &cnocc);
		/* And the commitment the dropped CTRL_LIVEOUT arcs were
		   made on, verified before emission with the rest.  */
		if (lms_liveout_split
		    && (losplit_applied || !lms_liveout_verify_applied))
		  {
		    int losbad = 0;

		    if (!lms_verify_liveout_split (cglr, &losbad))
		      {
			lms_dump (";; lvx cms: fn=%s loop %d liveout"
				      " split BAD, %d range(s) kept the"
				      " architected register\n",
				      current_function_name (), loop->num,
				      losbad);
			losok = false;
		      }
		  }
		if (!aok && lms_probe && dump_file)
		  {
		    /* The two live ranges as the CODEGEN assignment left them,
		       which is not what the probe's dump shows.  */
		    lms_dump (";; lvx cms:   conflict at r%d cycle %d"
				  " between:\n", creg, ccyc);
		    for (int z = 0; z < 2; z++)
		      {
			int kk = z ? cb : ca;
			lms_lrange_part *g;

			if (kk < 0 || kk >= (int) cglr.length ())
			  continue;
			g = cglr[kk];
			lms_dump (";; lvx cms:     lr%d r%u+%d p2=%d"
				      " uf=%d ren=%d ec=%d [%d,%d] regs=",
				      kk, g->regno, g->nregs, g->p2unroll,
				      g->use_first ? 1 : 0,
				      g->renamed ? 1 : 0,
				      g->effects.is_empty () ? -1
				      : (lvx_insn_dest_earlyclobber_p
					   (seq[g->effects[0].insn]) ? 1 : 0),
				      g->first_date, g->last_date);
			for (int j = 0; j < g->p2unroll
					&& j < LMS_MAX_KUNROLL; j++)
			  lms_dump ("%sr%d", j ? "," : "", g->reg[j]);
			lms_dump (" eff=");
			for (unsigned e = 0; e < g->effects.length (); e++)
			  lms_dump ("%s%u/%d%s%s", e ? "," : "",
					g->effects[e].insn,
					g->effects[e].slot,
					g->effects[e].is_def ? "D" : "U",
					g->effects[e].delayed ? "~" : "");
			lms_dump ("\n");
		      }
		  }

		int ugbad = 0;
		const char *dwhy = NULL, *rwhy = NULL;
		int nrelaxq = 0, nmovedq = 0;
		if (kun != plkun)
		  /* The kernel was built for a different number of
		     copies than the names rotate through.  */
		  iwhy = "the plan and the renaming disagree about kunroll";
		else if (pl.steady_bad)
		  /* The kernel is not a steady state: see the long note at
		     STEADYBAD's computation.  A block missing one instance of
		     one instruction is missing it on every trip.  */
		  iwhy = "the kernel is not a steady state";
		else if (!vok)
		  /* NAME THE COUNTER THAT FAILED.  The three are different
		     defects and the message used to report the first one for
		     all of them, so a `dup' refusal -- an operand on TWO live
		     ranges -- was announced as an operand on none, which is
		     the opposite of the truth and sent the 2026-12-28 s124
		     diagnosis looking for a missing range.  */
		  iwhy = hol ? "a tie joins two live ranges of one register"
			       " around a third"
			     : dupl ? "an operand belongs to two live ranges"
			     : "an operand belongs to no live range";
		/* THERE IS NO REFUSAL HERE ANY MORE, and the note is kept
		   because the gate that stood here was wrong in an
		   instructive way.  d4bbac221ab refused a loop whose renaming
		   verification left names unassigned (`classocc BAD ...
		   unass=N'), as containment for TSVC's s122; 73a8f6b3d57
		   narrowed it to `unass' alone.  It was never pointing at the
		   defect.  `unass' on that loop is the CENSUS colouring
		   running out of registers -- it is handed avail=32 while the
		   codegen colouring gets 41, ten of them lent by the borrow
		   area, and lms_colour has no borrow retry -- which is why
		   four of the five loops it refused on tsvc.c emitted correct
		   code.  The real cause was the live-range span (see
		   lms_set_lrange_dates), and with it fixed this gate cost 5
		   pipelines on tsvc.c and bought nothing.

		   The verification itself STAYS: it still runs and still
		   dumps, which is how the discrepancy between the two
		   colourings is visible at all.  What went is reading its
		   verdict as a refusal.  */
		else if (!cok)
		  iwhy = "the live ranges do not colour";
		else if (!lok)
		  iwhy = "a cycle's reads and writes cannot be linearised";
		else if (!aok)
		  iwhy = "a dropped anti-dependence is not separated";
		else if (!losok)
		  /* The live-out split's own commitment is that every
		     dropped CTRL_LIVEOUT arc's range got a name of its own.
		     A range that kept the architected register did not, and
		     the drop promised it would.  */
		  iwhy = "a live-out split range kept the architected register";
		else if (!rok2)
		  iwhy = "a slot's insn refuses the rename substitution";
		else if (!lms_unfold_guard_precheck (seq, plslots, plnodes, cglr,
						    &ugbad))
		  {
		    lms_dump (";; lvx cms: fn=%s loop %d unfold guard: %d"
				  " instance(s) with no live base\n",
				  current_function_name (), loop->num, ugbad);
		    iwhy = "the unfold's guard has no live instance of the base";
		  }
		else if (!lms_relax_precheck (seq, plslots, plnodes, cglr,
					      &nrelaxq, &nmovedq, &rwhy))
		  iwhy = rwhy;
		else if (lms_unfold_did
			 && !lms_emit_pipeline_dry (&site, seq, plslots,
						    plnodes, cglr, cgavail,
						    cghwres, &dwhy))
		  iwhy = dwhy;
		else
		  {
		    /* Every check has passed: now the CFG may be touched.  */
		    built = lms_make_nodes (&site, &plnodes,
						&cgblocks, &nwhy);
		    lms_dump (";; lvx cms: fn=%s loop %d make_nodes %s"
				  " blocks=%u nodes=%u\n",
				  current_function_name (), loop->num,
				  built ? "built" : nwhy, cgblocks.length (),
				  plnodes.length ());
		    if (built && nrelaxq > 0)
		      lms_dump (";; lvx cms: fn=%s loop %d RELAXED %d read"
				    " instance(s) of an induction, %d"
				    " displacement(s) moved\n",
				    current_function_name (), loop->num,
				    nrelaxq, nmovedq);
		    if (!built)
		      iwhy = nwhy;
		    else
		      emitted = lms_emit_pipeline (&site, seq, plslots,
						       plnodes, cgblocks,
						       cglr, cgavail, &nemit,
						       &iwhy, &hk, cghwres);
		    /* The unfolded body has its pipeline, or the caller
		       rolls it back.  */
		    if (emitted && lms_unfold_did)
		      lms_unfold_pipelined = true;
		      /* THE LOAN IS MATERIALISED ONLY NOW.
			 The pipeline is emitted, so the registers it was
			 lent are genuinely in use and must be preserved
			 around the loop.  Had the emission refused, this is
			 not reached and the loop keeps the registers it
			 always had -- which is the whole reason the borrow
			 is carried as a set from the colouring to here
			 rather than spilled at the point it was decided.  */
		      if (emitted && cgnborrow > 0)
			{
			  int nsv = lms_emit_borrow_saves (&site, plnodes,
							       cgblocks,
							       cgborrowed);

			  /* The escalation bounds the loan by the reserved
			     area, so a short area here is a bug and not a
			     configuration.  Refusing the loop would leave
			     emitted code using unsaved registers, so this
			     must be loud.  */
			  gcc_assert (nsv == cgnborrow);
			  lms_dump (";; lvx cms: fn=%s loop %d BORROW"
					" %d register(s) spilled around the"
					" pipeline, %d slot(s) reserved\n",
					current_function_name (), loop->num,
					nsv, lms_borrow_slots);
			}
		  }
		lms_dump (";; lvx cms: fn=%s loop %d cgcolour %s nodes=%d"
			      " maxreg=%d kunroll=%d subst=%d refused=%d"
			      " linear=%d claimed=%d lrantidep=%s losplit=%s"
			      " conf=%d"
			      " held=%d inv=%d occ=%d"
			      " pair=%d/%d/r%d@%d avail=%d savepool=%d"
			      " hwres=%d\n",
			      current_function_name (), loop->num,
			      cok ? "ok" : "no", nn, mx, kun, subst, refused,
			      lok ? 1 : 0, plclaimed,
			      aok ? "ok" : "BAD",
			      losok ? "ok" : "BAD", nconf,
			      cnheld, cninv, cnocc, ca, cb, creg, ccyc,
			      (int) popcount_hwi (cgavail), pool, cghwres);
		/* THE CODEGEN SET, TAGGED.  The probe set and this one are
		   built at different points from different schedules, and
		   reading one as if it were the other misdiagnoses.  */
		if (lms_probe && dump_file)
		  lms_dump_lranges (seq, cglr, "cg");
		for (unsigned k = 0; k < cglr.length (); k++)
		  delete cglr[k];
	      }
	      /* THE INHERITED LOOPDO: RELINKED ONTO THE KERNEL, OR DROPPED.
		 A mapped loop arrives with an lvx_loopdo in its preheader
		 describing the loop the pipeline has just replaced -- count,
		 end marker and position all stale.  Deleting it and running
		 reorg_loops again does not work: that pass declines a kernel
		 whose counter is live into the epilogue, so every pipelined
		 hardware loop would become a branch loop.

		 For KUNROLL = 1 the LOOPDO is moved instead: at the
		 fall-through into the kernel it reads the right count by
		 position, the marker moves to the kernel's closing copy, and
		 the counter is zeroed on exit so the epilogue reads what the
		 software loop would have left.  For KUNROLL > 1 the K - 1
		 counted exits are software decrements the hardware does not
		 make, so the kernel stays a branch loop -- and the closing
		 copy must then be REWRITTEN as one, because an unmapped
		 doloop_end emits nothing.  */
	      if (emitted && site.loopdo != NULL)
		{
		  bool relinked = false;

		  if (lms_hwrelink && hk.closing && hk.kernel_exits == 0)
		    relinked = lvx_hwloop_relink (site.loopdo, hk.closing,
						  hk.before, hk.entry, hk.exit,
						  hk.bytes);
		  if (relinked)
		    lms_dump (";; lvx cms: fn=%s loop %d LOOPDORELINK"
				  " uid=%d -> kernel bb%d, %ld bytes\n",
				  current_function_name (), loop->num,
				  INSN_UID (hk.closing), hk.entry->index,
				  hk.bytes);
		  else
		    {
		      lms_dump (";; lvx cms: fn=%s loop %d LOOPDODROP"
				    " uid=%d kernelexits=%d closing=%d, the"
				    " kernel is a branch loop\n",
				    current_function_name (), loop->num,
				    INSN_UID (site.loopdo), hk.kernel_exits,
				    hk.closing ? INSN_UID (hk.closing) : -1);
		      delete_insn (site.loopdo);
		      lvx_hwloop_unmap_end (hk.closing);
		    }
		  site.loopdo = NULL;
		}
	      /* The drains of counted exits that cannot fire, and the
		 leftover copy past its cut, are left as blocks with no
		 predecessor.  Deleted after the relink, so that the LOOPDO's
		 geometry is taken on the blocks it was built with.  */
	      if (emitted && hk.const_trip)
		{
		  int nbb = n_basic_blocks_for_fn (cfun);

		  delete_unreachable_blocks ();
		  lms_dump (";; lvx cms: fn=%s loop %d const trip: %d"
				" unreachable blocks deleted\n",
				current_function_name (), loop->num,
				nbb - n_basic_blocks_for_fn (cfun));
		}
	      /* The reason the unfolded body got no pipeline, for the
		 rollback's report.  */
	      if (lms_unfold_did && !emitted)
		lms_unfold_nopipe_why = iwhy ? iwhy : "no reason given";
	      lms_dump (";; lvx cms: fn=%s loop %d pipeline %s emitted=%d"
			    " slots=%u\n", current_function_name (),
			    loop->num, emitted ? "built" : iwhy, nemit,
			    plslots.length ());
	      	    }

	}
      else
	{
	  if (lms_unfold_did)
	    lms_unfold_nopipe_why = (!site.preheader ? "no preheader"
					 : "latch has no exit edge");
	  lms_dump (";; lvx cms: fn=%s loop %d codegen declined, %s\n",
			current_function_name (), loop->num,
			!site.preheader ? "no preheader"
			: "latch has no exit edge");
	}
    }

  return true;
}

static bool
lms_pipeline_loop_stats (lms_loop_ctx &ctx)
{
  auto &seq = ctx.seq;
  auto &arcs = ctx.arcs;
  auto &height = ctx.height;
  auto &sigma = ctx.sigma;
  auto &found = ctx.found;
  auto &span = ctx.span;
  auto &igspill = ctx.igspill;
  auto &dem = ctx.dem;
  auto &nlin = ctx.nlin;
  auto &nseq = ctx.nseq;
  auto &linnodes = ctx.linnodes;
  auto &linedges = ctx.linedges;
  auto &linsq = ctx.linsq;
  auto &linspill = ctx.linspill;
  auto &splitok = ctx.splitok;
  auto &spillok = ctx.spillok;
  auto &cand = ctx.cand;
  auto &nsplit = ctx.nsplit;
  auto &spl_after = ctx.spl_after;
  auto &spl_nodes = ctx.spl_nodes;
  auto &spl_before = ctx.spl_before;
  auto &nspill = ctx.nspill;
  auto &sp_after = ctx.sp_after;
  auto &sp_why = ctx.sp_why;
  auto &winempty = ctx.winempty;
  auto &winfirst = ctx.winfirst;
  auto &winmake = ctx.winmake;
  auto &mcrl = ctx.mcrl;
  auto &mcrlbad = ctx.mcrlbad;
  auto &mcrldep = ctx.mcrldep;
  auto &mcrlmake = ctx.mcrlmake;
  auto &mcrl2 = ctx.mcrl2;
  auto &mcrlmake2 = ctx.mcrlmake2;
  auto &mcrlnn = ctx.mcrlnn;
  auto &mcrlne = ctx.mcrlne;
  auto &mcrllife = ctx.mcrllife;
  auto &mcrllife2 = ctx.mcrllife2;
  auto &mcrlsigma = ctx.mcrlsigma;
  auto &pfxops = ctx.pfxops;
  auto &pfxshared = ctx.pfxshared;

  /* LINEAGES over the omega = 0 subgraph, and the interference graph they give
     instead of the one over individual values.  */
  {
    auto_vec<bool> defines;
    defines.safe_grow_cleared (seq.length ());
    for (unsigned i = 0; i < seq.length (); i++)
      defines[i] = false;
    for (unsigned a = 0; a < arcs.length (); a++)
      if (arcs[a].kind == LVX_ARC_REG_RAW)
	defines[arcs[a].src] = true;

    auto_vec<int> lin;
    lms_lineages (arcs, seq.length (), defines, lin, &nlin, &nseq);

    /* A lineage's live range runs from the definition of its head to the last
       use of its tail -- the concatenation of its members' ranges, which is
       the point of forming it.  Its class is the widest member's, since one
       register must hold them all.  */
    if (nlin > 0)
      {
	auto_vec<int> ldef, llast, lnr;
	ldef.safe_grow_cleared (nlin);
	llast.safe_grow_cleared (nlin);
	lnr.safe_grow_cleared (nlin);
	for (int k = 0; k < nlin; k++)
	  ldef[k] = INT_MAX, llast[k] = -1, lnr[k] = 1;

	for (unsigned i = 0; i < seq.length (); i++)
	  {
	    if (lin[i] < 0)
	      continue;
	    int k = lin[i];
	    if (sigma[i] < ldef[k])
	      ldef[k] = sigma[i];
	    int last = lms_last_read_date (arcs, sigma, found, i);
	    int nr = lms_def_nregs (seq[i]);

	    if (last > llast[k])
	      llast[k] = last;
	    if (nr > lnr[k])
	      lnr[k] = nr;
	  }

	auto_vec<int> cdef, clast, cdeg, cnr, cec;
	for (int k = 0; k < nlin; k++)
	  {
	    if (ldef[k] == INT_MAX || llast[k] <= ldef[k])
	      continue;
	    cdef.safe_push (ldef[k]);
	    clast.safe_push (llast[k]);
	    cdeg.safe_push ((llast[k] - ldef[k] + found - 1) / found);
	    cnr.safe_push (lnr[k]);
	    cec.safe_push (0);
	  }
	int per, kun;
	lms_colour (cdef, clast, cdeg, cnr, cec, found,
			lms_sigma_min (sigma), &linnodes, &linedges,
			&linsq, &linspill, &per, &kun);
      }
  }

  /* How many expanded values admit a repair that keeps MinII?
     SPLITOK counts those a splitting COPYD could serve (one extra TINY per
     register, latency 1); SPILLOK those a store/reload could (two extra
     instructions, and the reload's latency, which under -mlms-load-latency is
     the uncached figure).  */
  {
    /* DEM is computed above, before emission; after emission it could not
       be taken.  */
    /* A spill reload is a CACHED load whatever the data loads are: the slot
       is in the frame, which is hot, so it is priced at the description's
       cached figure of 3 and NOT at -mlms-load-latency's uncached one.  That
       option models the loop's data stream, which may be streamed and not
       reused; the frame is neither.  The distinction matters because 15
       cycles of reload latency inside a recurrence could almost never fit
       the current II, which would make spilling look useless for exactly
       the loops where the uncached regime makes it necessary.  */
    int rl = 3;
    for (unsigned i = 0; i < seq.length (); i++)
      {
	/* Only values that are expanded at all are candidates: a range inside
	   one stage has nothing to split.  */
	int last = lms_last_read_date (arcs, sigma, found, i);
	if (last < 0 || last - sigma[i] <= found)
	  continue;
	cand++;
	int nr = lms_def_nregs (seq[i]);
	if (lms_repair_fits_ii_p (seq, arcs, &dem, i, found, 1, nr))
	  splitok++;
	if (lms_repair_fits_ii_p (seq, arcs, &dem, i, found, rl, 2 * nr))
	  spillok++;
      }

    /* And does splitting actually make the kernel colourable?  Only asked when
       it was not, since otherwise there is nothing to repair.  */
    if (igspill > 0)
      {
	nsplit = lms_split_until_colourable (seq, arcs, sigma, &dem, found,
						 lms_sigma_min (sigma),
						 &spl_after, &spl_nodes,
						 &spl_before);
	int dummy;
	nspill = lms_spill_until_colourable (seq, arcs, sigma, &dem, found,
						 lms_sigma_min (sigma),
						 &sp_after, &sp_why, &dummy);
      }
  }

  /* The window invariant.  Checked on the WINDOW, not on SIGMA: a
     resource-feasible schedule may sit outside a dependence-only window and
     usually does, so the thing worth asserting here is that the window is
     non-empty at this II -- Estart (i) <= Lstart (i) everywhere, within the
     graph's own makespan bound.  */
  /* MCRL at this II, with the makespan feedback.  Two solves: one in the
     dependence-only window, one in the window the achieved SPAN widens to.
     MCRLBAD counts dates outside the window -- which must be zero, the window
     arcs being part of the network -- and MCRLDEP counts violated dependences,
     which must be zero by complementary slackness.  Both are assertions
     written as counters so a failure is reported rather than silent.  */
  {
    auto_vec<int> ts, sl, nodates;
    lms_path_metrics (seq, arcs, height, ts, sl);
    for (int round = 0; round < 2; round++)
      {
	auto_vec<int> es, ls;
	int floor_ = round ? span : 0;
	int wempty = 0, wfirst = -1, wmake = 0;
	lms_dates_in_window (seq, arcs, nodates, ts, found,
				 &wfirst, &wmake, &wempty, &es, &ls, floor_);
	if (round == 0)
	  {
	    winempty = wempty;
	    winfirst = wfirst;
	    winmake = wmake;
	    mcrlmake = wmake;
	  }
	else
	  mcrlmake2 = wmake;
	if (wempty || es.length () != seq.length ())
	  continue;

	auto_vec<int> md;
	HOST_WIDE_INT mcost;
	unsigned nn, ne;
	enum lms_network_result r
	  = lms_mcrl_dates (seq, arcs, es, ls, found, md, &mcost, &nn, &ne);
	if (round == 0)
	  {
	    mcrl = (int) r;
	    mcrlnn = nn;
	    mcrlne = ne;
	  }
	else
	  mcrl2 = (int) r;
	if (r != LMS_NETWORK_SOLVED)
	  continue;

	HOST_WIDE_INT life
	  = lms_cumulative_lifetime (seq, arcs, md, found);
	if (round == 0)
	  {
	    mcrllife = life;
	    /* The two checks.  */
	    int bad = 0;
	    for (unsigned i = 0; i < seq.length (); i++)
	      if (md[i] < es[i] || md[i] > ls[i])
		bad++;
	    mcrlbad = bad;
	    int dep = 0;
	    for (unsigned a = 0; a < arcs.length (); a++)
	      if (md[arcs[a].dst] - md[arcs[a].src]
		  < arcs[a].theta - (HOST_WIDE_INT) found * arcs[a].omega)
		dep++;
	    mcrldep = dep;
	    /* What the achieved schedule costs on the same objective.  */
	    auto_vec<int> sg;
	    int slo = lms_sigma_min (sigma);
	    for (unsigned i = 0; i < sigma.length (); i++)
	      sg.safe_push (sigma[i] - slo);
	    mcrlsigma = lms_cumulative_lifetime (seq, arcs, sg, found);
	  }
	else
	  mcrllife2 = life;
      }
  }

  /* THE PREFIX SHARING THE KERNEL GOT.  PFXOPS is the
     kernel's guarded or masked ops, PFXSHARED how many of them ride a prefix
     another op in their cycle already pays for -- each one a BCU_BRRP the
     one-per-op charge would have taken.  Rebuilt from the final sigma with
     the same lms_resources_add the verify uses, so it is what the
     resource model actually credited and not an estimate of it.  */
  if (found > 0 && sigma.length () == seq.length ())
    {
      auto_vec<struct lvx_sched_resources> prow;
      struct lvx_sched_resources empty;

      memset (&empty, 0, sizeof (empty));
      for (int r = 0; r < found; r++)
	prow.safe_push (empty);
      for (unsigned i = 0; i < seq.length (); i++)
	lms_resources_add (&prow[(unsigned) (((sigma[i] % found) + found)
						 % found)],
			       seq[i], sigma[i]);
      for (int r = 0; r < found; r++)
	{
	  for (int s = 0; s < LMS_NPREFIX; s++)
	    if (prow[r].prefix[s].key != NULL_RTX)
	      {
		pfxops += prow[r].prefix[s].count;
		pfxshared += prow[r].prefix[s].count - 1;
	      }
	  pfxops += (int) prow[r].prefix_extra;
	}
    }

  return true;
}

static bool
lms_pipeline_loop_report (lms_loop_ctx &ctx)
{
  auto &loop = ctx.loop;
  auto &body = ctx.body;
  auto &seq = ctx.seq;
  auto &arcs = ctx.arcs;
  auto &dropped_safelen = ctx.dropped_safelen;
  auto &m = ctx.m;
  auto &r = ctx.r;
  auto &k = ctx.k;
  auto &crit = ctx.crit;
  auto &delta = ctx.delta;
  auto &lower = ctx.lower;
  auto &rdem = ctx.rdem;
  auto &tight_name = ctx.tight_name;
  auto &tight_dem = ctx.tight_dem;
  auto &tight_cap = ctx.tight_cap;
  auto &uroll = ctx.uroll;
  auto &ugain = ctx.ugain;
  auto &ucoal = ctx.ucoal;
  auto &uwide = ctx.uwide;
  auto &ufits = ctx.ufits;
  auto &ufitsno = ctx.ufitsno;
  auto &ufitsunk = ctx.ufitsunk;
  auto &ufwhy_nomem = ctx.ufwhy_nomem;
  auto &ufwhy_two = ctx.ufwhy_two;
  auto &ufwhy_size = ctx.ufwhy_size;
  auto &ufwhy_base = ctx.ufwhy_base;
  auto &ufwhy_addr = ctx.ufwhy_addr;
  auto &ufwhy_addr_plus = ctx.ufwhy_addr_plus;
  auto &ufwhy_base_scaled = ctx.ufwhy_base_scaled;
  auto &umins = ctx.umins;
  auto &umdels = ctx.umdels;
  auto &umwhy = ctx.umwhy;
  auto &ulimstep = ctx.ulimstep;
  auto &ulimwhy = ctx.ulimwhy;
  auto &uroundwhy = ctx.uroundwhy;
  auto &ubasereg = ctx.ubasereg;
  auto &ubndreg = ctx.ubndreg;
  auto &ufbasecodes = ctx.ufbasecodes;
  auto &ufbuild = ctx.ufbuild;
  auto &ufbcoll = ctx.ufbcoll;
  auto &ufbforeign = ctx.ufbforeign;
  auto &ufbwhy = ctx.ufbwhy;
  auto &ubind_name = ctx.ubind_name;
  auto &found = ctx.found;
  auto &passes = ctx.passes;
  auto &blamed = ctx.blamed;
  auto &blamed_cost = ctx.blamed_cost;
  auto &hw = ctx.hw;
  auto &loopdo = ctx.loopdo;
  auto &ltunref = ctx.ltunref;
  auto &uladu = ctx.uladu;
  auto &uladii = ctx.uladii;
  auto &ulad1 = ctx.ulad1;
  auto &ulad2 = ctx.ulad2;
  auto &ulad4 = ctx.ulad4;
  auto &uladwhy = ctx.uladwhy;
  auto &ufactor = ctx.ufactor;
  auto &uremneed = ctx.uremneed;
  auto &ufactorwhy = ctx.ufactorwhy;
  auto &uplanok = ctx.uplanok;
  auto &uplanwhy = ctx.uplanwhy;
  auto &uplanslots = ctx.uplanslots;
  auto &uplanblocks = ctx.uplanblocks;
  auto &uplanexep = ctx.uplanexep;
  auto &utripn = ctx.utripn;
  auto &utripcode = ctx.utripcode;
  auto &utrip = ctx.utrip;
  auto &uexits = ctx.uexits;
  auto &utripdiv = ctx.utripdiv;
  auto &utwas = ctx.utwas;
  auto &utnow = ctx.utnow;
  auto &utdivwhy = ctx.utdivwhy;
  auto &unodes = ctx.unodes;
  auto &uguardregs = ctx.uguardregs;
  auto &span = ctx.span;
  auto &spanlat = ctx.spanlat;
  auto &nstages = ctx.nstages;
  auto &drop_ok = ctx.drop_ok;
  auto &emptycyc = ctx.emptycyc;
  auto &bs = ctx.bs;
  auto &preps = ctx.preps;
  auto &mvemax = ctx.mvemax;
  auto &mvep2 = ctx.mvep2;
  auto &mven = ctx.mven;
  auto &mvetop = ctx.mvetop;
  auto &mve2nd = ctx.mve2nd;
  auto &mveregs = ctx.mveregs;
  auto &mvelcm = ctx.mvelcm;
  auto &mvelcm_overflow = ctx.mvelcm_overflow;
  auto &spec = ctx.spec;
  auto &staged = ctx.staged;
  auto &mvepress = ctx.mvepress;
  auto &mvesplit0 = ctx.mvesplit0;
  auto &mvesplit = ctx.mvesplit;
  auto &mvesplitr = ctx.mvesplitr;
  auto &mvesplitx = ctx.mvesplitx;
  auto &mvenospl = ctx.mvenospl;
  auto &mvewide = ctx.mvewide;
  auto &mvewidemax = ctx.mvewidemax;
  auto &mvecatdq = ctx.mvecatdq;
  auto &mveregsx = ctx.mveregsx;
  auto &ignodes = ctx.ignodes;
  auto &igedges = ctx.igedges;
  auto &igmaxsq = ctx.igmaxsq;
  auto &igspill = ctx.igspill;
  auto &igperiod = ctx.igperiod;
  auto &igkunroll = ctx.igkunroll;
  auto &igec = ctx.igec;
  auto &igmaxreg = ctx.igmaxreg;
  auto &igassigned = ctx.igassigned;
  auto &igpinned = ctx.igpinned;
  auto &igpinfail = ctx.igpinfail;
  auto &igfreeregs = ctx.igfreeregs;
  auto &pl = ctx.pl;
  auto &nlin = ctx.nlin;
  auto &nseq = ctx.nseq;
  auto &linnodes = ctx.linnodes;
  auto &linedges = ctx.linedges;
  auto &linsq = ctx.linsq;
  auto &linspill = ctx.linspill;
  auto &splitok = ctx.splitok;
  auto &spillok = ctx.spillok;
  auto &cand = ctx.cand;
  auto &nsplit = ctx.nsplit;
  auto &spl_after = ctx.spl_after;
  auto &spl_before = ctx.spl_before;
  auto &nspill = ctx.nspill;
  auto &sp_after = ctx.sp_after;
  auto &sp_why = ctx.sp_why;
  auto &winempty = ctx.winempty;
  auto &winmake = ctx.winmake;
  auto &mcrl = ctx.mcrl;
  auto &mcrlbad = ctx.mcrlbad;
  auto &mcrldep = ctx.mcrldep;
  auto &mcrlmake = ctx.mcrlmake;
  auto &mcrl2 = ctx.mcrl2;
  auto &mcrlmake2 = ctx.mcrlmake2;
  auto &mcrlnn = ctx.mcrlnn;
  auto &mcrlne = ctx.mcrlne;
  auto &mcrllife = ctx.mcrllife;
  auto &mcrllife2 = ctx.mcrllife2;
  auto &mcrlsigma = ctx.mcrlsigma;
  auto &pfxops = ctx.pfxops;
  auto &pfxshared = ctx.pfxshared;

  /* THE FACTOR THE EMITTER WOULD ACTUALLY USE, with every eligibility
     condition in ONE place rather than spread between the gain test (is there
     a rounding), the ladder (does a schedule exist and does it clear the
     safelen window), the body formation (can the body be formed) and the trip
     classifier (is there a count to divide) -- four places, none of which is
     the one an emitter would read.  A transformation whose preconditions live
     in four functions acquires a fifth copy the first time someone emits from
     it.

     THE ORDER IS FIRST-FAILURE-WINS and the reasons are not interchangeable:

       no-factor      the ladder chose u = 1, or did not run.  Everything below
		      is moot;
       body           the copies could not be formed or verified -- `notrun'
		      lands here too, which is correct: an emitter must not
		      proceed on a body nobody built;
       not-mapped     a doloop reorg_loops did NOT map, so it kept a real
		      decrement-and-branch.  This matters to the round-up:
		      rounding the trip count up leaves the counter holding a
		      different value after the loop than the original program
		      would, which is observable if anything reads it.  For a
		      MAPPED loop nothing can -- hw-doloop's scan_loop sets
		      iter_reg_used_outside when the counter is live at the
		      successor, and lvx_hwloop_* refuses to map on it, so a
		      mapped loop's counter is provably dead there.  An unmapped
		      one carries no such guarantee.

		      AN ASSERTION, NOT A RESTRICTION: on a five-suite corpus
		      every eligible loop is mapped, so this removes nothing.
		      It is here anyway because nothing in the eligibility
		      test REQUIRES mapping -- lvx_hwloop_pattern_reg finds a
		      doloop_end whether mapped or not -- so the set is
		      all-mapped by measurement rather than by construction,
		      which is exactly the kind of fact that silently stops
		      being true;
       nocounter      no trip count to divide;

     AND ONE CONDITION IS MISSING, deliberately recorded rather than quietly
     absent: nothing here refuses a loop with an EARLY EXIT.  `nocounter' is a
     loop with no trip count at all, which is not the same as a loop that has a
     doloop counter AND a data exit, and the second kind reaches `ok'.  UEXITS
     beside this counts the loop's exit EDGES -- not jump instances, which
     `plexep' counts and which include the loopback's prologue copies -- and
     on a five-suite corpus every loop this gate admits has one, so the emitter
     does not need the per-exit epilogue construction to fire on them.  The
     condition belongs with the emitter, because it must not be assumed.

       trip-below-u   the count is an immediate BELOW u, so the unfolded body
		      would never run.  The one arithmetic refusal: decline
		      rather than emit a kernel the loop cannot reach.

     AND THE REST ARE ELIGIBLE, differing in what codegen OWES rather than in
     whether it applies.  "The emitter does not do this yet" is a statement
     about the compiler while "this loop cannot be unfolded" is one about the
     loop, and only the second belongs in a gate.  The three eligible
     verdicts:

       ok       a constant count, at least u, and an exact multiple of it.  The
		quotient folds at compile time, there is no remainder loop at
		all and no short-trip guard;
       ok-rem   a constant count, at least u, not a multiple.  The quotient and
		the remainder both fold; a remainder loop runs utripn % u
		iterations, a compile-time constant;
       ok-dyn   the count arrives in a register, or is computed in the entry
		block from loop-invariant values, or comes from further back.
		All one case, because the doloop counter holds "iterations still
		to start" at loop entry WHATEVER computed it: the
		preheader gets `quotient = cnt >> log2 (u)' and
		`remainder = cnt & (u - 1)', one shift and one AND, outside the
		loop -- plus a runtime short-trip guard, since `count < u' is
		the one thing a constant decides and a register does not.

     UREMNEED says which of the three a loop is, as an obligation rather than a
     verdict: 0 nothing extra, 1 a constant remainder, 2 a runtime remainder and
     a guard.  */


  lms_dump (";; lvx cms: fn=%s loop %d II=%d lower=%d excess=%d cpl=%d"
		" ResMII=%d RecMII=%d span=%d spanlat=%d makespan=%d"
		" nstages=%d BS=%d preps=%d"
		" mvemax=%d mvep2=%d mvelcm=%d mven=%d mvetop=%d mve2nd=%d"
		" mvesplit0=%d mvesplit=%d mvesplitr=%d mvesplitx=%d"
		" mvenospl=%d mvewide=%d mvewidemax=%d mvecatdq=%d"
		" mveregs=%d mveregsx=%d mvepress=%d"
		" ig=%d/%d kunroll=%d period=%d sq=%d spill=%d ec=%d"
		" igassigned=%d igmaxreg=%d igfree=%d igpinned=%d igpinfail=%d"
		" plan=%d plpro=%d plker=%d plreuse=%d plalloc=%d plexep=%d"
		" lin=%d seqe=%d linig=%d/%d linsq=%d linspill=%d"
		" cand=%d splitok=%d spillok=%d staged=%d nsplit=%d before=%d after=%d"
		" nspill=%d spafter=%d spwhy=%d winempty=%d winmake=%d"
		" mcrl=%d mcrlbad=%d mcrldep=%d mcrlmake=%d mcrlnn=%u mcrlne=%u"
		" mcrllife=" HOST_WIDE_INT_PRINT_DEC " mcrlsigma=" HOST_WIDE_INT_PRINT_DEC
		" mcrl2=%d mcrlmake2=%d mcrllife2=" HOST_WIDE_INT_PRINT_DEC
		" emptycyc=%d pfxops=%d pfxshared=%d"
		" unroll=%d ugain=%d ubind=%s ucoal=%d uwide=%d"
		" ufits=%d ufitsno=%d ufitsunk=%d"
		" ufwhy=nomem:%d,two:%d,size:%d,base:%d,addr:%d,addrplus:%d,basescaled:%d"
		" ufbasecodes=%s"
		" ufbuild=%d ufbcoll=%d ufbforeign=%d ufbwhy=%s"
		" uladu=%d uladii=%d ulad1=%d ulad2=%d ulad4=%d uladwhy=%s"
		" utrip=%s utripn=" HOST_WIDE_INT_PRINT_DEC " utripcode=%d"
		" uremain=%d utripdiv=%d uexits=%d ufactor=%d ufactorwhy=%s"
		" uremneed=%d unodes=%d ubndreg=%d uguardregs=%d"
		" umat=%s umins=%d umdels=%d ulim=%s ulimstep=%d uround=%s ubase=%d"
		" utdiv=%s utwas=" HOST_WIDE_INT_PRINT_DEC
		" utnow=" HOST_WIDE_INT_PRINT_DEC
		" uplan=%s uplanslots=%d uplanblocks=%d uplanexep=%d"
		" ltunref=%d"
		" delta=%d safelen=%d dropsl=%d"
		" passes=%d tight=%s:%d/%d blamed=%s:%d, %u nodes %u arcs,"
		" %d loads %s .s%s -- %s\n",
		current_function_name (), loop->num, found, lower, found - lower, m,
		r, k, span, spanlat, spanlat + 1,
		nstages, bs, preps, mvemax, mvep2,
		mvelcm_overflow ? 0 : (int) mvelcm,
		mven, mvetop, mve2nd, mvesplit0, mvesplit, mvesplitr, mvesplitx,
		mvenospl, mvewide, mvewidemax, mvecatdq, mveregs, mveregsx,
		mvepress, ignodes, igedges, igkunroll, igperiod, igmaxsq, igspill,
		igec, igassigned, igmaxreg, igfreeregs, igpinned, igpinfail,
		pl.ok ? pl.slots : -1, pl.prologue, pl.kernel, pl.blocks_reused,
		pl.blocks_allocated, pl.exit_epilogues, nlin, nseq, linnodes, linedges, linsq, linspill,
		cand, splitok, spillok, staged, nsplit, spl_before, spl_after,
		nspill, sp_after, sp_why, winempty, winmake,
		mcrl, mcrlbad, mcrldep, mcrlmake, mcrlnn, mcrlne,
		mcrllife, mcrlsigma, mcrl2, mcrlmake2, mcrllife2,
		emptycyc, pfxops, pfxshared,
		uroll, ugain, ubind_name, ucoal, uwide,
		ufits, ufitsno, ufitsunk,
		ufwhy_nomem, ufwhy_two, ufwhy_size, ufwhy_base, ufwhy_addr,
		ufwhy_addr_plus, ufwhy_base_scaled, ufbasecodes,
		ufbuild, ufbcoll, ufbforeign, ufbwhy,
		uladu, uladii, ulad1, ulad2, ulad4, uladwhy,
		utrip, utripn, utripcode,
		(utripn > 0 && uladu > 1) ? (int) (utripn % uladu) : -1,
		/* UTRIPDIV: a counter exists at loop entry, so the count can be
		   divided whatever computed it.  The verdict the shape above is
		   only a refinement of.  */
		utripdiv, uexits, ufactor, ufactorwhy, uremneed,
		unodes, ubndreg, uguardregs,
		umwhy, umins, umdels, ulimwhy, ulimstep, uroundwhy, ubasereg,
		utdivwhy, utwas, utnow,
		uplanok ? "ok" : uplanwhy, uplanslots, uplanblocks, uplanexep,
		ltunref,
		delta, (int) loop->safelen, dropped_safelen,
		passes, tight_name, tight_dem, tight_cap,
		blamed, blamed_cost, seq.length (), arcs.length (),
		spec < 0 ? -spec : spec, spec < 0 ? "forced to" : "need",
		hw ? (loopdo ? " hwloop mapped" : " hwloop") : "",
		!drop_ok ? "UNSOUND: dropped safelen below nstages"
		: nstages > 1 ? "PIPELINES" : "no gain");

  /* THE LOOP'S SHAPE AND ITS RESOURCE DEMAND, for the II-factor report.
     Which bound sets the interval is only half
     the question; the other half is what kind of loop pays it.  So, for
     every scheduled loop and under the probe only: the latch jump's pattern
     and whether it is a doloop_end (a counted loop against a while loop), how
     many jumps the body holds, how many exit edges leave it and how many of
     those leave from a block other than the latch's (early exits), whether
     the header itself exits (a top-tested loop), the constant trip count when
     the preheader states one, the loads and stores, and the demand on every
     resource counter -- the per-resource half of ResMII, which the `tight='
     field above gives for one resource only.  One line each, keyed like the
     II line, so the two can be joined.  */
  if (dump_file && lms_probe)
    {
      int shp_jumps = 0, shp_lb = -1, shp_exits = 0, shp_early = 0;
      int shp_hdrexit = 0, shp_loads = 0, shp_stores = 0;
      basic_block shp_lbb = NULL;

      for (unsigned z = 0; z < seq.length (); z++)
	{
	  if (JUMP_P (seq[z]))
	    {
	      shp_jumps++;
	      shp_lb = (int) z;
	    }
	  rtx set = single_set (seq[z]);
	  if (set)
	    {
	      if (MEM_P (SET_SRC (set)))
		shp_loads++;
	      if (MEM_P (SET_DEST (set)))
		shp_stores++;
	    }
	}
      if (shp_lb >= 0)
	shp_lbb = BLOCK_FOR_INSN (seq[shp_lb]);
      for (unsigned b = 0; b < loop->num_nodes; b++)
	{
	  edge e;
	  edge_iterator ei;

	  FOR_EACH_EDGE (e, ei, body[b]->succs)
	    if (!flow_bb_inside_loop_p (loop, e->dest))
	      {
		shp_exits++;
		if (body[b] != shp_lbb)
		  shp_early++;
		if (body[b] == loop->header)
		  shp_hdrexit = 1;
	      }
	}
      lms_dump (";; lvx cms: fn=%s loop %d SHAPE latch=%s doloop=%d"
		    " jumps=%d exits=%d early=%d hdrexit=%d trip="
		    HOST_WIDE_INT_PRINT_DEC " loads=%d stores=%d ninsns=%u"
		    " blocks=%u\n",
		    current_function_name (), loop->num,
		    shp_lb >= 0 && INSN_CODE (seq[shp_lb]) >= 0
		    ? get_insn_name (INSN_CODE (seq[shp_lb])) : "none",
		    shp_lb >= 0 && lvx_doloop_end_p (seq[shp_lb]) ? 1 : 0,
		    shp_jumps, shp_exits, shp_early, shp_hdrexit,
		    lms_doloop_trip_count (loop, body),
		    shp_loads, shp_stores, seq.length (), loop->num_nodes);
      lms_dump (";; lvx cms: fn=%s loop %d RESDEM",
		    current_function_name (), loop->num);
#define LMS_RESDEM(R) \
      lms_dump (" " #R "=%d/%u", (int) rdem.R##_count, \
		    (unsigned) lvx_issue_availability.R);
      LVX_ISSUE_RESOURCES (LMS_RESDEM)
#undef LMS_RESDEM
      lms_dump (" ninsns=%d\n", (int) rdem.ninsns_count);
    }

  /* Name the circuit that set K.  Measuring RecMII says how deep the pipeline
     can be; naming its circuit says what to do about it.  A recurrence through
     a chain of reg-raw arcs is the program's own arithmetic, and only algebra
     -- reassociation, or more accumulators -- will shorten it.  One that runs
     through mem-cross is a dependence the compiler could not disprove, and
     restrict or ivdep may remove it outright.  One through ctrl-* is the exit
     structure rather than the computation, and is what control speculation and
     the loopback's own treatment address.

     Printed with the sum of theta and of omega along the circuit, because K is
     their ratio and the ratio is what says whether the circuit is long or
     merely near.  */
  if (!crit.is_empty ())
    {
      HOST_WIDE_INT st = 0, sw = 0;
      unsigned nreal = 0;
      for (unsigned i = 0; i < crit.length (); i++)
	if (crit[i] >= 0)
	  {
	    st += arcs[crit[i]].theta;
	    sw += arcs[crit[i]].omega;
	    nreal++;
	  }
      lms_dump (";; lvx cms: fn=%s loop %d RecMII circuit, %u arcs,"
		    " sum theta=" HOST_WIDE_INT_PRINT_DEC
		    " sum omega=" HOST_WIDE_INT_PRINT_DEC ":",
		    current_function_name (), loop->num, nreal, st, sw);
      for (unsigned i = 0; i < crit.length (); i++)
	if (crit[i] >= 0)
	  {
	    const lms_arc &a = arcs[crit[i]];
	    lms_dump (" %s(%d->%d,%d,%d)",
			  lms_arc_kind_name[(int) a.kind],
			  INSN_UID (seq[a.src]), INSN_UID (seq[a.dst]),
			  (int) a.theta, (int) a.omega);
	  }
      /* WHICH OF THE CIRCUIT'S NODES ARE REGISTER COPIES.
	 A copy on a critical circuit contributes its own latency to the
	 recurrence, and a reader can be rewritten to take the copy's SOURCE
	 instead -- `p -> c -> u' becoming `p -> u' with the thetas of the
	 first arc and the omegas added, which is legal across iterations and
	 drops the copy's theta from the circuit.  Dumped rather than
	 implemented: the number that decides whether it is worth implementing
	 is how many critical circuits contain such a node.  */
      {
	int ncopy = 0, ntied = 0;

	for (unsigned i = 0; i < crit.length (); i++)
	  if (crit[i] >= 0)
	    {
	      rtx_insn *ci = seq[arcs[crit[i]].src];
	      rtx set = single_set (ci);

	      if (set == NULL_RTX || !REG_P (SET_DEST (set))
		  || !REG_P (SET_SRC (set)))
		continue;
	      ncopy++;
	      /* AND WHETHER THE TIE FORBIDS IT.  These are
		 POST-RA copies, and the allocator inserts many of them
		 precisely so that an instruction can have an input and its
		 output in one register.  Rewriting that input to the copy's
		 source while the output stays put breaks the match and
		 produces an insn that does not recognise.  So a copy whose
		 reader carries a tied operand is not a candidate, and
		 counting those apart is what turns the opportunity from an
		 upper bound into a figure.  */
	      if (lvx_insn_has_tied_operand_p (seq[arcs[crit[i]].dst]))
		ntied++;
	    }
	lms_dump (" copies=%d tied=%d", ncopy, ntied);
      }
      lms_dump ("\n");
    }
  return true;
}

static void
lms_pipeline_loop (class loop *loop, basic_block *body)
{
  /* BISECTING A WRONG ANSWER DOWN TO ONE LOOP.  Scoping LMS to one
     translation unit is as fine as the flags go, and a function with
     several pipelined loops then gives one verdict for all of them.
     Numbered by loop->num, which is what every dump line already prints,
     so a dump and a bisect arm name the same loop.  */
  if (lms_only_loop != 0 && loop->num != (int) lms_only_loop)
    {
      lms_dump (";; lvx cms: fn=%s loop %d skipped by -mlms-only-loop\n",
		    current_function_name (), loop->num);
      return;
    }
  lms_loop_ctx c;

  /* The relaxed reads are recorded per loop by every graph build.  */
  lms_relax_reset ();
  c.loop = loop;
  c.body = body;
  if (!lms_pipeline_loop_graph (c))
    return;
  if (!lms_pipeline_loop_bounds (c))
    return;
  if (!lms_pipeline_loop_unfold_gain (c))
    return;
  if (!lms_pipeline_loop_ladder (c))
    return;
  if (!lms_pipeline_loop_unfold (c))
    return;
  if (!lms_pipeline_loop_shape (c))
    return;
  if (!lms_pipeline_loop_pressure (c))
    return;
  if (!lms_pipeline_loop_colour (c))
    return;
  if (!lms_pipeline_loop_plan (c))
    return;
  if (!lms_pipeline_loop_rename (c))
    return;
  if (!lms_pipeline_loop_emit (c))
    return;
  if (!lms_pipeline_loop_stats (c))
    return;
  lms_pipeline_loop_report (c);
}

/* Run the convergent scheduler over SMS's OWN dependence graph, so the two
   schedulers can be compared from identical input.  R is what this target just
   answered for ResMII, and is reused rather than recomputed: the point of
   feeding one graph to both is that the bounds are the same by construction,
   and recomputing R from the ddg with the LMS resource model would reintroduce
   the one difference worth eliminating.

   The conversion is mechanical because a ddg node IS an insn and a ddg edge
   already carries exactly (latency, distance):

     seq[i]  = g->nodes[i].insn,  and cuid == i (create_ddg sets it so)
     arc     = (src->cuid, dest->cuid, e->latency, e->distance)

   Single copy, not the base/twin pair kvx-unfold.cc built from this same graph.
   Two copies cannot represent a distance above one, and here they need not: the
   distance is carried on the arc.  It happens that a ddg never has one anyway --
   add_inter_loop_mem_dep hard-codes 1 and the register paths use 0 or 1, which
   is what kvx-unfold.cc's `gcc_assert (latency >= 0 && distance <= 1)' relies
   on -- but the single-copy form does not depend on that holding.

   On classifying the arcs: dep_data_type has FOUR values, not two
   (REG_OR_MEM_DEP, REG_DEP, MEM_DEP, REG_AND_MEM_DEP), so a bare `== REG_DEP'
   test silently lumps three of them together.  Anything not purely REG_DEP
   is treated as memory here.

   What this does NOT equalise, and must be said rather than discovered: SMS
   builds this graph BEFORE register allocation, so its register arcs are true
   dataflow over pseudos, while lms_build_graph reconstructs them after
   allocation from reaching definitions.  Comparing the two K values for one
   loop is therefore a test of that reconstruction against ground truth, which
   is the most valuable thing this arrangement buys.  */

void
lms_probe_ddg (struct ddg *g, int r)
{
  auto_vec<rtx_insn *> seq;
  auto_vec<lms_arc> arcs;
  auto_vec<int> height;
  unsigned n = (unsigned) g->num_nodes;

  if (n == 0)
    return;

  for (unsigned i = 0; i < n; i++)
    seq.safe_push (g->nodes[i].insn);
  height.safe_grow_cleared (n);

  for (unsigned i = 0; i < n; i++)
    for (ddg_edge_ptr e = g->nodes[i].out; e != NULL; e = e->next_out)
      {
	unsigned src = (unsigned) g->nodes[i].cuid;
	unsigned dst = (unsigned) e->dest->cuid;
	enum lms_arc_kind kind;

	if (e->data_type == REG_DEP)
	  kind = (e->type == TRUE_DEP ? LVX_ARC_REG_RAW
		  : e->type == ANTI_DEP ? LVX_ARC_REG_WAR
		  : LVX_ARC_REG_WAW);
	else
	  kind = e->distance ? LVX_ARC_MEM_CROSS : LVX_ARC_MEM_INTRA;

	lms_push_arc (arcs, src, dst, e->latency, e->distance, kind);

	/* The dependence height, relaxed forward.  An intra-iteration edge runs
	   forward in program order -- create_ddg asserts src->cuid <
	   dest->cuid -- so ascending order settles it in one sweep.  */
	if (e->distance == 0 && height[dst] < height[src] + e->latency)
	  height[dst] = height[src] + e->latency;
      }

  /* K, by the same parametric solve the loop path uses: node 0 is the solver's
     root and node i + 1 is seq[i], with a root arc to each so every node is
     reachable.  */
  lms_plc plc;
  for (unsigned i = 0; i <= n; i++)
    plc.add_node ();
  for (unsigned i = 0; i < n; i++)
    plc.add_arc (0, i + 1, 0, 0);
  for (unsigned i = 0; i < arcs.length (); i++)
    plc.add_arc (arcs[i].src + 1, arcs[i].dst + 1, arcs[i].theta,
		 arcs[i].omega);
  if (plc.solve (1) != LMS_PLC_SOLVED)
    {
      lms_dump (";; lvx cms-on-ddg: recurrence bound did not solve\n");
      return;
    }
  int k = (int) plc.period ();

  int m = lms_critical_path (seq, height);

  int delta = lms_delta (arcs);
  int lower = MAX (k, r);
  auto_vec<int> sigma;
  int passes = 0, found = 0;
  const char *last_bad = NULL;
  int budget = MAX (1, lms_cms_swo_budget);

  for (int try_ii = lower; try_ii <= lower + 8 && !found; try_ii++)
    if (lms_cms_swo_at_ii (seq, arcs, height, try_ii, delta, sigma,
			   budget, &passes, &last_bad,
			   lms_cms_branch_stage == 3 ? 1
			   : lms_cms_branch_stage))
      found = try_ii;

  if (!found)
    {
      lms_dump (";; lvx cms-on-ddg: NO schedule through II=%d"
		    " lower=%d ResMII=%d RecMII=%d cpl=%d passes=%d,"
		    " %u nodes %u arcs%s%s\n", lower + 8, lower, r, k, m, passes,
		    n, arcs.length (),
		    last_bad ? " -- converged but unverified: " : "",
		    last_bad ? last_bad : "");
      return;
    }

  /* The cyclic makespan: last ISSUE, not last completion.  See the long note
     at the main dump site.  */
  int span = lms_sigma_span (sigma);
  int nstages = (span + found - 1) / found;

  lms_dump (";; lvx cms-on-ddg: II=%d lower=%d excess=%d ResMII=%d"
		" RecMII=%d cpl=%d span=%d nstages=%d delta=%d passes=%d,"
		" %u nodes %u arcs\n", found, lower, found - lower, r, k, m, span,
		nstages, delta, passes, n, arcs.length ());
}

/* Whether LMS may consider LOOP at all.  This is NOT a code-duplication
   gate: such a gate asks for things a modulo schedule does not need, while
   missing nothing LMS does need.  The differences, each deliberate:

   - No `can_duplicate_loop_p'.  An unroller duplicates the body through the
     CFG; LMS replicates the KERNEL by its stage count during modulo
     expansion, which is a different operation on a different object.

   - No block-count bound.  Duplication doubles the blocks; LMS linearises
     the chain and schedules instructions, so what bounds it is instruction
     count, not block count.

   - Its own instruction bound, -mlms-max-insns, because the cost of a LMS
     attempt is the convergence loop over DELTA + 4 copies of the body, not a
     doubling of code size.

   - Hardware loops are ALLOWED.  An unroller must peel to halve a trip
     count; a pipeliner has to adjust the trip count anyway, and an implicit
     loopback branch is a help.  lms_pipeline_loop reports which loops
     have one so the measurement can separate them.

   What LMS genuinely requires, and this gate establishes: a single latch, so
   the chain walk has one back edge to measure distance against; no call,
   volatile reference or asm, none of which can be moved across an iteration
   boundary or priced; and no computed jump or complex edge, which the chain
   walk cannot follow.  The chain property itself is left to
   lms_build_graph, which is the code that needs it and so is the code that
   should report it.

   Note the ORDER: the call scan comes before the edge counting, so a loop
   that is both multi-block and call-holding is named for the call.  A gate
   that tests per block and reports whichever test that block fails first
   names a loop "not a chain" when what disqualifies it is a call to a
   printing routine.  A diagnostic should name the disqualifier a reader can
   act on.  */

static bool
lms_eligible_loop_p (class loop *loop, basic_block *body, unsigned insns,
			 const char **why)
{
  *why = "multiple latches";
  if (loop->latch == NULL)
    return false;
  *why = "too many insns";
  if (insns > (unsigned) lms_max_insns)
    return false;

  /* The contents of every block before the shape of any, so the reason
     reported is the one a reader can act on.  Interleaving the two -- testing
     each block's shape and then its contents -- makes the answer depend on
     which block happens to come first in the body
     array, and a loop that holds a call is then liable to be reported for its
     control flow.  */
  for (unsigned i = 0; i < loop->num_nodes; i++)
    {
      rtx_insn *insn, *end = BB_END (body[i]);

      for (insn = BB_HEAD (body[i]); insn != NEXT_INSN (end);
	   insn = NEXT_INSN (insn))
	if (NONDEBUG_INSN_P (insn))
	  {
	    *why = "holds a call";
	    if (CALL_P (insn))
	      return false;
	    *why = "holds a volatile reference";
	    if (volatile_refs_p (PATTERN (insn)))
	      return false;
	    *why = "holds an asm";
	    if (asm_noperands (PATTERN (insn)) >= 0)
	      return false;
	  }
    }

  for (unsigned i = 0; i < loop->num_nodes; i++)
    {
      basic_block bb = body[i];
      edge e;
      edge_iterator ei;

      *why = "block not schedulable";
      if ((bb->flags & BB_DISABLE_SCHEDULE) != 0
	  || computed_jump_p (BB_END (bb)))
	return false;

      FOR_EACH_EDGE (e, ei, bb->succs)
	{
	  *why = "complex edge";
	  if (e->flags & EDGE_COMPLEX)
	    return false;
	}

      /* THE BODY MUST BE A TRACE.

	 A superblock is single-entry and multiple-exit, so a body block with
	 two IN-LOOP predecessors is a side entry and the body is not one.
	 Rotation cannot remove a side entry -- the masked-store hammock is
	 the typical case -- so such a loop is not pipelineable by this
	 emission at all.

	 Tested explicitly rather than left to "latch has no exit edge", which
	 refuses most such loops for an unrelated reason: an invariant held by
	 accident is one that breaks when the accident is fixed, which is
	 exactly what relaxing the latch test would do.

	 The header is excluded: its second predecessor is the back edge by
	 construction.  */
      {
	unsigned inpred = 0;

	if (bb != loop->header)
	  {
	    FOR_EACH_EDGE (e, ei, bb->preds)
	      if (flow_bb_inside_loop_p (loop, e->src))
		inpred++;
	    *why = "a body block has two in-loop predecessors";
	    if (inpred > 1)
	      return false;
	  }
      }
    }
  *why = NULL;
  return true;
}

/* CAN THE PIPELINE'S NODE STRUCTURE BE BUILT FOR THIS LOOP?

   This is deliberately NOT part of lms_eligible_loop_p.  A single gate
   that interleaves three concerns -- transformation legality, analysis
   feasibility, and PIPELINE CODEGEN feasibility -- refuses loops the analysis
   could have taken.  So this answers only the codegen question (can this
   loop's node structure be built?), and the analysis gate answers only its
   own.

   What the structure requires:

     - EXACTLY TWO SUCCESSORS per block.  `unfold_codegen_make_nodes' assigns
       `node->body_edge' and `node->exit_edge' from the two, and every later
       phase consumes that quadruple -- make_insns redirects through it and the
       per-exit epilogues are built from it.  A block with one successor has no
       exit_edge, so the node model cannot represent it.  This is
       CODEGEN's requirement, not the analysis's, which is the whole reason the
       two predicates differ.
     - BODY_EDGE IS NOT A LOOP EXIT AND EXIT_EDGE IS.  Without the distinction
       the quadruple is assignable but wrong, and the kernel's back edge would
       be some other iteration's exit test.
     - LAYOUT CONTIGUITY.  `schedule_ebbs' walks `bb->next_bb', not the
       edges, and `make_nodes' reuses source blocks in that order, so the
       body must fall through in next_bb order to one of its successors.
     - THE HEADER FOLLOWS THE PREHEADER, and the post block is the latch's
       next_bb.  Both are layout tails, checked last.

   Reports WHICH condition failed: a diagnostic naming only a symptom
   invites misdiagnosis.  */

static bool
lms_codegen_feasible_p (class loop *loop, basic_block *body,
			    const char **why)
{
  *why = "no preheader";
  if (loop->header->preds == NULL || EDGE_COUNT (loop->header->preds) != 2)
    return false;
  {
    edge pre = NULL;
    edge e;
    edge_iterator ei;
    FOR_EACH_EDGE (e, ei, loop->header->preds)
      if (e->src != loop->latch)
	pre = e;
    if (!pre)
      return false;
    *why = "header does not follow the preheader";
    if (pre->src->next_bb != loop->header)
      return false;
  }

  *why = "no post block after the latch";
  if (loop->latch->next_bb == NULL
      || loop->latch->next_bb == EXIT_BLOCK_PTR_FOR_FN (cfun))
    return false;

  int backedges = 0;
  for (unsigned i = 0; i < loop->num_nodes; i++)
    {
      basic_block bb = body[i];
      edge e, body_e = NULL, exit_e = NULL;
      edge_iterator ei;

      *why = "block does not have exactly two successors";
      if (EDGE_COUNT (bb->succs) != 2)
	return false;

      FOR_EACH_EDGE (e, ei, bb->succs)
	{
	  if (flow_bb_inside_loop_p (loop, e->dest))
	    {
	      if (body_e)
		{
		  /* Both successors inside the loop: a diamond, not a chain.
		     The analysis gate rejects this too, but for its own
		     reason -- the profitability walk needs a path.  */
		  *why = "both successors are in the loop";
		  return false;
		}
	      body_e = e;
	    }
	  else
	    exit_e = e;
	}

      *why = "no in-loop successor";
      if (!body_e)
	return false;
      *why = "no exit successor";
      if (!exit_e)
	return false;
      *why = "the in-loop edge is marked a loop exit";
      if (body_e->flags & EDGE_LOOP_EXIT)
	return false;

      /* A BACK EDGE IS ONE WHOSE DESTINATION IS THE HEADER, derived rather
	 than read off EDGE_DFS_BACK.  That flag is set by
	 `mark_dfs_back_edges', which nothing in the LVX path calls, so what
	 it holds at machine_reorg is whatever an earlier pass happened to
	 leave -- stale enough to report "not exactly one back edge" on loops
	 for which the eligibility gate has already established a single
	 latch.  */
      if (body_e->dest == loop->header)
	backedges++;

      *why = "neither successor falls through";
      if (!(body_e->flags & EDGE_FALLTHRU)
	  && !(exit_e->flags & EDGE_FALLTHRU))
	return false;
      *why = "the fall-through successor is not the next block";
      if (bb->next_bb != body_e->dest && bb->next_bb != exit_e->dest)
	return false;
    }

  *why = "not exactly one back edge";
  if (backedges != 1)
    return false;

  *why = NULL;
  return true;
}

/* LMS's own walk over the innermost loops, with its own eligibility gate:
   measuring one transformation through another's gate inherits limits sized
   for the other.  */
/* LMS_PIPELINE_LOOP, searched again from a higher interval while the
   last attempt found none it could emit.  The relaxation
   counters are reset for each attempt, since each re-analyses the loop from
   its graph.  */
static void
lms_pipeline_loop_floored (class loop *loop, basic_block *body)
{
  lms_ii_floor = 0;
  for (int k = 0; ; k++)
    {
      lms_linear_retry_ii = 0;
      lms_unfold_did = false;
      lms_unfold_reset_state ();
      /* Cleared per loop, so a stale tag cannot be read as a fresh one.  */
      lms_unfold_copyof.truncate (0);
      lms_pipeline_loop (loop, body);
      /* The unfold transformed the body and abandoned its attempt; everything
	 that attempt analysed described the body it replaced, so the loop is
	 re-entered from scratch.  Once only: lms_unfold_did stays set
	 across the re-entry, and the apply site tests it, so a loop cannot be
	 unfolded twice however the gain test reads the new body.  */
      if (lms_unfold_did)
	{
	  lms_unfold_pipelined = false;
	  lms_unfold_nopipe_why = "no reason recorded";
	  lms_pipeline_loop (loop, body);
	  /* A body whose last trip is partial is correct only under the
	     pipeline that suppresses the surplus.  Without one it goes back,
	     and the loop is pipelined as it was -- the ladder's "try a
	     smaller u", which register allocation is the only legitimate
	     cause of; the rollback names the cause so that any other shows
	     in the dump as the defect it is.  An exact constant multiple
	     (rem = 0) is correct unpipelined and stays.  */
	  if (lms_unfold_rem != 0 && !lms_unfold_pipelined)
	    {
	      lms_unfold_rollback (loop, body);
	      lms_pipeline_loop (loop, body);
	    }
	  break;
	}
      if (lms_linear_retry_ii <= 0 || k >= LMS_MAX_LINEAR_RETRIES)
	break;
      lms_ii_floor = lms_linear_retry_ii;
      lms_delayed_war_drops = 0;
      lms_wide_inside_releases = 0;
      lms_retry_wanted = false;
    }
  lms_ii_floor = 0;
  lms_linear_retry_ii = 0;
}

void
lms_pipeline_loops (void)
{
  /* The dump is one consumer and codegen is the other, so the walk runs for
     either.  Reporting below goes through lms_dump, which is null-safe:
     on the codegen path there is no dump file at all.  */
  if (!dump_file && !lms_codegen)
    return;

  /* Self-contained, so the probe does not depend on -msuperblock-loops having
     run and set up loops for its own phases.  It modifies nothing: the stride
     test does its own address recognition rather than calling iv_analyze, which
     would have wanted preheaders and a DF rebuild per loop.  */
  calculate_dominance_info (CDI_DOMINATORS);
  /* AVOID_CFG_MODIFICATIONS, FOR CODEGEN TOO.  Loop information is
     finalized before any transformation, so every later phase works on the
     raw CFG, which is why the edge manipulation is hand-rolled rather than
     using the loop helpers.

     LOOPS_NORMAL instead is an ICE even when no loop is transformed: it
     restructures the CFG to give every loop a preheader and a simple latch,
     and what that leaves behind is what the later cleanup_cfg under
     reorg_loops cannot remove -- it aborts in remove_insn.  */
  loop_optimizer_init (AVOID_CFG_MODIFICATIONS);
  /* lms_build_graph reads df_get_live_in to find what a branch implicitly
     uses on its exit edge, so the liveness problem has to be solved first.  */
  df_analyze ();
  /* The arc latencies come from the DFA, which needs the insn-code cache the
     scheduler would otherwise own.  */
  dfa_start ();

  for (auto loop : loops_list (cfun, LI_ONLY_INNERMOST))
    {
      basic_block *body;
      unsigned insns = 0;
      const char *why = "";

      if (loop->latch == NULL)
	continue;

      /* The per-function companion to -mlms-only-loop, for bisecting a
	 wrong answer down to the function that produces it.

	 A COMMA-SEPARATED LIST, NOT ONE SUBSTRING.  A fault can need two
	 functions pipelined at once, and their names need not share a
	 prefix, so one pattern cannot express the set a bisection step has
	 to keep.  Any of the listed substrings matching is enough, which
	 makes an arbitrary union expressible and the bisection ordinary.  */
      if (lms_only_fn && lms_only_fn[0])
	{
	  const char *fname = current_function_name ();
	  const char *p = lms_only_fn;
	  bool hit = false;

	  while (*p && !hit)
	    {
	      const char *comma = strchr (p, ',');
	      size_t len = comma ? (size_t) (comma - p) : strlen (p);

	      if (len > 0)
		{
		  char *pat = XNEWVEC (char, len + 1);

		  memcpy (pat, p, len);
		  pat[len] = '\0';
		  hit = strstr (fname, pat) != NULL;
		  XDELETEVEC (pat);
		}
	      p = comma ? comma + 1 : p + len;
	    }
	  if (!hit)
	    continue;
	}

      body = get_loop_body (loop);
      for (unsigned i = 0; i < loop->num_nodes; i++)
	{
	  rtx_insn *insn;
	  FOR_BB_INSNS (body[i], insn)
	    if (NONDEBUG_INSN_P (insn))
	      insns++;
	}

      if (!lms_eligible_loop_p (loop, body, insns, &why))
	lms_dump (";; lvx cms: fn=%s loop %d declined, %s\n",
		      current_function_name (), loop->num, why);
      else
	{
	  /* Can code be emitted for this loop, as against analysed?  Reported
	     rather than gated: the two predicates answer different questions,
	     and a loop LMS can schedule but not yet emit for is a codegen
	     limit to size, not an analysis failure to hide.  */
	  const char *cwhy = NULL;
	  bool cfeas = lms_codegen_feasible_p (loop, body, &cwhy);
	  lms_dump (";; lvx cms: fn=%s loop %d codegen %s\n",
			current_function_name (), loop->num,
			cfeas ? "feasible" : cwhy);
	  lms_delayed_war_drops = 0;
	  lms_wide_inside_releases = 0;
	  lms_retry_wanted = false;
	  lms_pipeline_loop_floored (loop, body);
	  /* Retry with the relaxations withdrawn, newest first.  */
	  if (lms_retry_wanted && lms_wide_inside_releases > 0)
	    {
	      lms_dump (";; lvx cms: fn=%s loop %d retry holding the %d"
			    " wide range(s) referenced in parts\n",
			    current_function_name (), loop->num,
			    lms_wide_inside_releases);
	      lms_wide_inside_on = false;
	      lms_delayed_war_drops = 0;
	      lms_retry_wanted = false;
	      lms_pipeline_loop_floored (loop, body);
	    }
	  if (lms_retry_wanted && lms_delayed_war_drops > 0)
	    {
	      lms_dump (";; lvx cms: fn=%s loop %d retry without the %d"
			    " delayed-read WAR drop(s)\n",
			    current_function_name (), loop->num,
			    lms_delayed_war_drops);
	      lms_delayed_war_drop_on = false;
	      lms_wide_inside_on = false;
	      lms_pipeline_loop_floored (loop, body);
	    }
	  lms_delayed_war_drop_on = true;
	  lms_wide_inside_on = true;
	}

      free (body);
    }

  dfa_finish ();
  loop_optimizer_finalize ();

  /* THE TIDY-UP.

     LMS's emission creates blocks and redirects edges, leaving a stale
     dominator tree and -- the part that actually bites -- blocks no longer
     reachable.  LMS runs after reorg_loops, so no later pass's cleanup_cfg
     sweeps either: left alone, verify_dominators fails and calc_dfs_tree
     asserts on the unreachable blocks.

     After loop_optimizer_finalize, not before: it verifies the loop structure
     under checking and reads the tree, so the tree must still exist -- stale
     is survivable there, absent is not.  */
  {
    basic_block bb;

      /* AND THE BRANCH PROBABILITIES, RECONCILED.  The surgery redirects
	 edges, and an edge created or retargeted here has no probability while
	 the jump that controls it still carries its REG_BR_PROB note -- which
	 verify_flow_info rejects outright, "REG_BR_PROB is set but cfg
	 probability is not".  The note is the stale half: LMS sets the
	 edges it creates to `even', so the profile is
	 already approximate, and dropping a note it cannot honour says so
	 rather than inventing a figure.  */
      FOR_EACH_BB_FN (bb, cfun)
	{
	  rtx_insn *j = BB_END (bb);
	  bool unknown = false;
	  edge e;
	  edge_iterator ei;

	  if (j == NULL || !JUMP_P (j)
	      || find_reg_note (j, REG_BR_PROB, NULL_RTX) == NULL_RTX)
	    continue;
	  FOR_EACH_EDGE (e, ei, bb->succs)
	    if (!e->probability.initialized_p ())
	      unknown = true;
	  if (unknown)
	    remove_note (j, find_reg_note (j, REG_BR_PROB, NULL_RTX));
	}

      free_dominance_info (CDI_DOMINATORS);
      cleanup_cfg (0);
    }

}

/* GIVE THE MAPPED LOOPS BACK THEIR SINGLE ENTRY.

   `lvx_superblock_inner_loops' Phase A straightens every innermost loop to
   a single-entry preheader -- roughly one innermost loop in fourteen has a
   header with two or more out-of-loop predecessors and is refused outright
   by the pipeliner for it -- but it runs BEFORE reorg_loops, whose CFG work
   undoes it whether or not it maps anything.  Without this, LMS declines
   such a loop as "no preheader" and the function runs slower while emitting
   LESS code.

   NO cfg_layout_initialize HERE, deliberately, unlike Phase A.  Entering
   cfglayout after reorg_loops is what its own comment warns against -- the
   merge on finalisation displaces the LOOPDO end label -- and splitting an
   entry edge needs none of it: `create_preheader' only inserts a block
   ahead of the header, leaving the body's layout and so LOOPDO's 17-bit
   end-address range untouched.  */

void
lms_restore_preheaders (void)
{
  int made = 0;

  if (crtl->has_bb_partition)
    return;

  loop_optimizer_init (AVOID_CFG_MODIFICATIONS);
  for (auto loop : loops_list (cfun, LI_ONLY_INNERMOST))
    /* create_preheader needs loop->latch, which a loop with several latches
       has not got -- and such a loop is refused anyway, for the back edges.  */
    if (loop->latch != NULL
	&& create_preheader (loop, CP_SIMPLE_PREHEADERS) != NULL)
      made++;
  loop_optimizer_finalize ();

  if (made)
    df_analyze ();
  if (dump_file && lms_probe)
    lms_dump (";; lvx cms: restored %d single-entry preheader%s after"
		  " reorg_loops\n", made, made == 1 ? "" : "s");
}
