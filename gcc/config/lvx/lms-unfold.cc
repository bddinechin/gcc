/* Late Modulo Scheduling: the unfold.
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

/* UNROLLING A LOOP BEFORE IT IS MODULO SCHEDULED, so that the copies share
   one interval and the rounding waste of ResMII is divided by the factor.
   The driver's two unfold phases live here with everything they call that
   nothing else does: the trip arithmetic, the factor choice, the body
   builder, the guards for the last trip's surplus copies, the
   materialisation and its rollback.  The framework's side of the exchange is
   declared in lms-int.h.  */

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

/* WHAT SHAPE THE TRIP COUNT IS IN, for the unfold's trip arithmetic.

   lms_doloop_trip_count answers "how many iterations, if that is a compile
   time constant", which is what the dependence rule needs: a distance at or
   beyond the trip count cannot bind.  It returns -1 for every other shape,
   and deliberately so -- a wrong trip count there is a miscompile while a
   missing one costs an optimisation.

   The unfold needs a different answer from the same place.  The shape does
   NOT decide whether the division is possible: on a five-suite corpus about
   half of the loops the unfold moves initialise the counter from an `expr',
   a few percent from a `reg', and every `expr' is ordinary invariant
   arithmetic -- PLUS, MINUS, NEG, IF_THEN_ELSE.

   WHAT ACTUALLY MATTERS is that the doloop counter holds "iterations still to
   start" AT LOOP ENTRY whatever computed it.  So wherever a counter exists,
   the unfold inserts `quotient = cnt >> log2 (u)' and
   `remainder = cnt & (u - 1)' at the end of the entry block and never has to
   understand the expression.  const, reg, expr and noinit are all that case.
   The shape therefore decides only whether the REMAINDER IS KNOWN AT COMPILE
   TIME, which is a question about how much code to emit and not about whether
   the transformation applies:

     const    the count is an immediate, so `count / u' and `count % u' fold.
	      A remainder of zero needs no remainder loop AT ALL, and a count
	      below u means the unfolded body would never run -- the unfold
	      must then decline rather than emit a kernel the loop cannot reach;
     reg      the count arrives in a register already;
     expr     computed in the entry block from loop-invariant values.  The code
	      is recorded, not because it has to be understood, but because a
	      shape that is NOT invariant would have to be excluded and this is
	      how one would be noticed;
     noinit   not initialised in the entry block -- the value comes from
	      further back.  Still in the register on entry, so still divisible;
     nocounter  NO DOLOOP COUNTER AT ALL, and this is the one shape that is
	      genuinely excluded: a loop counted only by a data exit has no trip
	      count to divide, because there is nothing to divide;
     multientry / noentry / clobbered
	      the entry is not single, or the counter is written again between
	      its initialisation and the end of the block, so no single
	      initialisation describes the count.

   Read-only: it walks the entry block and allocates nothing, which is why it
   runs for every loop rather than only for a payer -- the eligibility question
   is about every loop, and the factor ladder cannot be the thing that
   discovers a loop was never countable.  */

static const char *
lms_unfold_trip (class loop *loop, basic_block *body,
		     HOST_WIDE_INT *count_out, int *code_out)
{
  rtx cnt = NULL_RTX;
  basic_block entry = NULL;

  *count_out = -1;
  *code_out = 0;

  /* The same callback reorg_loops uses, for the same reason as
     lms_doloop_trip_count: so that which register counts is one decision
     and not two that can drift.  */
  for (unsigned i = 0; i < loop->num_nodes && cnt == NULL_RTX; i++)
    cnt = lvx_hwloop_pattern_reg (BB_END (body[i]));
  if (cnt == NULL_RTX)
    return "nocounter";

  entry = lms_loop_entry_block (loop);
  if (!entry)
    return "noentry";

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
	  if (reg_set_p (cnt, insn))
	    return "clobbered";
	  continue;
	}
      if (CONST_INT_P (SET_SRC (set)))
	{
	  *count_out = INTVAL (SET_SRC (set));
	  return INTVAL (SET_SRC (set)) > 0 ? "const" : "const-nonpos";
	}
      if (REG_P (SET_SRC (set)))
	return "reg";
      *code_out = (int) GET_CODE (SET_SRC (set));
      return "expr";
    }
  return "noinit";
}

/* Occurrences of REGNO in X, counting only exact matches.  Overlap by a wider
   mode is NOT counted here and must be tested separately -- see the caller.  */

static int
lms_count_regno (rtx x, unsigned regno)
{
  subrtx_iterator::array_type array;
  int c = 0;

  FOR_EACH_SUBRTX (iter, array, x, NONCONST)
    if (REG_P (*iter) && REGNO (*iter) == regno)
      c++;
  return c;
}

/* THE INDUCTION VARIABLE THE UNFOLD'S GUARD TESTS.

   A register whose every definition in the body is an increment by a
   constant, which appears in at least one memory address, and whose total
   step per iteration is positive.  That is wider than "a collapsed base":
   a static array indexed by the counter -- `b[$r0]', the address
   `(plus (reg) (symbol_ref))' -- is not an affine reference to
   lms_collect_mem_ivs (MEM_IV_ADDR_SHAPE), so its index is never
   collapsed and is replicated in every copy instead, and the guard can test
   it all the same: at the start of iteration t it holds iv0 + t * step
   whichever way the copies advance it.  A collapsed base is preferred when
   there is one, since its bump is the one definition and its name is what
   every reference reads; the step returned is the TOTAL over the body, which
   for a collapsed base is the one increment and for a replicated index the
   sum.  Asked of the ORIGINAL body, where that total is the per-iteration
   step the bound `iv0 + n * step' needs.  */

static int
lms_unfold_guard_iv (const auto_vec<rtx_insn *> &seq,
			 const auto_vec<lvx_mem_iv> &ivs,
			 HOST_WIDE_INT *step_out)
{
  unsigned n = seq.length ();
  int best = -1;
  HOST_WIDE_INT beststep = 0;
  bool bestaffine = false;

  *step_out = 0;
  for (int r = 0; r < 64 && r < FIRST_PSEUDO_REGISTER; r++)
    {
      HOST_WIDE_INT total = 0;
      bool defd = false, bad = false, inaddr = false, affine = false;

      for (unsigned i = 0; i < n && !bad; i++)
	{
	  HOST_WIDE_INT c;
	  subrtx_iterator::array_type array;

	  if (!NONDEBUG_INSN_P (seq[i]))
	    continue;
	  if (lms_regno_increment_p (seq[i], (unsigned) r, &c))
	    { total += c; defd = true; continue; }
	  if (reg_set_p (regno_reg_rtx[r], seq[i]))
	    { bad = true; break; }
	  FOR_EACH_SUBRTX (iter, array, PATTERN (seq[i]), NONCONST)
	    if (MEM_P (*iter)
		&& refers_to_regno_p ((unsigned) r, (unsigned) r + 1,
				      XEXP (*iter, 0), NULL))
	      {
		inaddr = true;
		if (i < ivs.length () && ivs[i].valid
		    && ivs[i].sym != NULL_RTX && REG_P (ivs[i].sym)
		    && REGNO (ivs[i].sym) == (unsigned) r)
		  affine = true;
	      }
	}
      if (bad || !defd || !inaddr || total <= 0)
	continue;
      if (best < 0 || (affine && !bestaffine))
	best = r, beststep = total, bestaffine = affine;
    }
  *step_out = beststep;
  return best;
}

/* THE MATERIALISED UNFOLD'S STATE, for the re-analysis that pipelines it and
   for the rollback that undoes it.  Reset per loop by
   lms_pipeline_loop_floored; meaningful only while lms_unfold_did.

   FACTOR is u.  REM says what the LAST TRIP needs: 0 when the count was a
   constant multiple of u, so every copy of every trip is real; 1 when it was
   a constant with a remainder, so copies 0 . R-1 of the last trip are real
   and the rest are surplus, which the emission resolves STATICALLY; 2 when
   it is a run-time count, so the surplus is decided by the guard
   `iv + j * step < limit' on
   each instance that can belong to the last trip.

   LIMITREG holds `limit = iv0 + n * step', written in the preheader and read
   by NOTHING in the body: the guards that read it are emitted with the
   pipeline.  No liveness problem can therefore see a use of it, which is why
   both reserved-set builders hold it by hand -- a pool that does not know
   about it hands it to the colouring, and the first drain guard then tests
   against a rotating name.  BASEREG and STEP are the collapsed induction
   variable the guard tests, chosen by lms_unfold_emit_limit so that the
   bound and the test agree on which register advances.  */
int lms_unfold_factor;
int lms_unfold_rem;
int lms_unfold_r;
int lms_unfold_limitreg = -1;
int lms_unfold_basereg = -1;
HOST_WIDE_INT lms_unfold_step;
/* Set by the emission when the unfolded loop's pipeline was built.  A body
   whose last trip is partial (REM != 0) is wrong code without one, and is
   rolled back by lms_unfold_rollback.  */
bool lms_unfold_pipelined;
/* WHY the re-analysis did not emit, kept for the rollback's report: the only
   acceptable reason is register allocation, and the dump has to be able to
   say whether any other occurs.  */
const char *lms_unfold_nopipe_why = "";
/* THE ROLLBACK RECORD: the original body's patterns in order, the counter's
   initialisation and what it set before the rewrite, and every insn the
   unfold put in the preheader.  */
auto_vec<rtx> lms_unfold_saved;
rtx_insn *lms_unfold_init_insn;
rtx lms_unfold_init_src;
auto_vec<rtx_insn *> lms_unfold_pre;

void
lms_unfold_reset_state (void)
{
  lms_unfold_factor = 0;
  lms_unfold_rem = 0;
  lms_unfold_r = 0;
  lms_unfold_limitreg = -1;
  lms_unfold_basereg = -1;
  lms_unfold_step = 0;
  lms_unfold_pipelined = false;
  lms_unfold_nopipe_why = "";
  lms_unfold_saved.truncate (0);
  lms_unfold_init_insn = NULL;
  lms_unfold_init_src = NULL_RTX;
  lms_unfold_pre.truncate (0);
}

/* Rewrite the displacement of the single MEM in PAT to BASE + DISP.  False if
   PAT does not hold exactly one MEM, which the caller has already established
   for the original but which copy_rtx cannot be assumed to preserve.  */

static bool
lms_unfold_set_disp (rtx pat, rtx base, HOST_WIDE_INT disp)
{
  subrtx_ptr_iterator::array_type array;
  rtx *memloc = NULL;

  FOR_EACH_SUBRTX_PTR (iter, array, &pat, NONCONST)
    if (MEM_P (**iter))
      {
	if (memloc != NULL)
	  return false;
	memloc = *iter;
      }
  if (memloc == NULL)
    return false;
  XEXP (*memloc, 0) = (disp == 0
		       ? base
		       : gen_rtx_PLUS (Pmode, base, GEN_INT (disp)));
  return true;
}

/* EMIT THE GUARD'S INVARIANT BOUND, `limit = iv0 + n * step', into REG.

   This is the preheader half of the construction.  The drain's guards test
   each instance's own induction value against this one value, so it is the
   only thing the guard needs carried through the loop.

   ONE INSTRUCTION.  `n * step + base' with STEP a power of two is exactly a
   SCALED ADD -- LVX has addx2 through addx256, each an ALU_TINY -- so the
   whole computation is `addx<step>d limit = n, base'.

   READ THE COUNT BEFORE IT IS ROUNDED.  The round-up rewrites what the counter
   holds; this must see the original n, so it is emitted immediately after the
   counter's initialisation and the round-up follows it rather than replacing
   it.  Getting that order wrong computes the bound from the rounded count,
   which is wrong by up to u - 1 iterations and wrong silently.

   APPLY=false answers whether it could be emitted without emitting it.  Unlike
   the round-up, this is sound on its own: an unread bound is a dead
   computation, not wrong code.  */

static bool
lms_unfold_emit_limit (class loop *loop, basic_block *body,
			   const auto_vec<rtx_insn *> &seq,
			   const auto_vec<lvx_mem_iv> &ivs, int reg,
			   bool apply, int *step_out, const char **why,
			   int *base_out = NULL, rtx_insn **insn_out = NULL)
{
  rtx cnt = NULL_RTX, base = NULL_RTX;
  basic_block entry = NULL;
  HOST_WIDE_INT step = 0;
  int k = -1;

  *step_out = 0;
  *why = "ok";
  if (base_out)
    *base_out = -1;
  if (insn_out)
    *insn_out = NULL;
  if (reg < 0)
    { *why = "no-register"; return false; }

  /* The induction variable and its step: a collapsed base when there is
     one, a replicated index otherwise (lms_unfold_guard_iv).  */
  {
    int b = lms_unfold_guard_iv (seq, ivs, &step);

    if (b < 0)
      { *why = "no-base"; return false; }
    base = gen_rtx_REG (Pmode, (unsigned) b);
  }
  if (step <= 0)
    { *why = "step-not-positive"; return false; }
  for (int q = 1; q <= 8; q++)
    if (step == ((HOST_WIDE_INT) 1 << q))
      { k = q; break; }
  /* K < 0 -- a step that is not a scale -- refuses only the run-time form
     below; a constant count folds `n * step' into an immediate.  */
  *step_out = (int) step;
  if (base_out)
    *base_out = (int) REGNO (base);

  for (unsigned i = 0; i < loop->num_nodes && cnt == NULL_RTX; i++)
    cnt = lvx_hwloop_pattern_reg (BB_END (body[i]));
  if (cnt == NULL_RTX)
    { *why = "nocounter"; return false; }

  entry = lms_loop_entry_block (loop);
  if (!entry)
    { *why = "noentry"; return false; }

  for (rtx_insn *insn = BB_END (entry);
       insn && insn != PREV_INSN (BB_HEAD (entry));
       insn = PREV_INSN (insn))
    {
      rtx set = NONDEBUG_INSN_P (insn) ? single_set (insn) : NULL_RTX;
      rtx pat;
      rtx_insn *ni;

      if (!set || !REG_P (SET_DEST (set))
	  || REGNO (SET_DEST (set)) != REGNO (cnt))
	continue;

      if (CONST_INT_P (SET_SRC (set)))
	{
	  /* A CONSTANT COUNT: `limit = base + n * step', one add with an
	     immediate, and the step need not be a scale.  Read from the
	     initialisation BEFORE lms_unfold_divide_trip rewrites it,
	     which the apply order guarantees.  */
	  HOST_WIDE_INT n = INTVAL (SET_SRC (set));

	  if (n <= 0 || n > HOST_WIDE_INT_MAX / step)
	    { *why = "count-overflow"; return false; }
	  pat = gen_rtx_SET (gen_rtx_REG (Pmode, (unsigned) reg),
			     gen_rtx_PLUS (Pmode, gen_rtx_REG (Pmode, REGNO (base)),
					   GEN_INT (n * step)));
	}
      else
	{
	  if (k < 0)
	    { *why = "step-not-a-scale"; return false; }	/* addx2 . addx256 */
	  pat = gen_rtx_SET (gen_rtx_REG (Pmode, (unsigned) reg),
			     gen_rtx_PLUS (Pmode,
					   gen_rtx_ASHIFT (Pmode,
							   gen_rtx_REG (Pmode,
									REGNO (cnt)),
							   GEN_INT (k)),
					   gen_rtx_REG (Pmode, REGNO (base))));
	}
      if (!apply)
	{
	  /* Recognise it without keeping it: a pattern the target cannot
	     express is a refusal to report, not a thing to discover at
	     apply time.  */
	  start_sequence ();
	  ni = emit_insn (pat);
	  if (recog_memoized (ni) < 0)
	    { end_sequence (); *why = "unrecognised"; return false; }
	  end_sequence ();
	  return true;
	}
      ni = emit_insn_after_noloc (pat, insn, entry);
      if (recog_memoized (ni) < 0)
	{ delete_insn (ni); *why = "unrecognised"; return false; }
      if (insn_out)
	*insn_out = ni;
      return true;
    }
  *why = "noinit";
  return false;
}

/* ROUND THE TRIP COUNT UP: counter = (counter + u - 1) >> log2 u.

   The other half of trip arithmetic.  Emitted as instructions
   after the counter's initialisation rather than folded into it, which is
   uniform across a constant and a run-time count and costs one instruction in a
   block that runs once.

   THE ORDER IS INIT, LIMIT, ROUND-UP, LOOPDO, and three of those constraints
   are load-bearing:

     - the round-up must FOLLOW lms_unfold_emit_limit, because the bound is
       `iv0 + n * step' for the ORIGINAL n and this overwrites n;
     - the round-up must PRECEDE the LOOPDO, because reorg_loops put the LOOPDO
       in this same block and it READS the counter -- which is the only reason
       rewriting the counter does anything.  Appending at the end of the block
       would put the division after its only consumer and change nothing, while
       looking exactly like a correct transformation;
     - nothing else may read the counter in between, which holds because the
       span between the initialisation and the LOOPDO is the preheader.

   NOT SOUND ON ITS OWN.  A rounded-up count with unguarded copies runs up to
   u - 1 iterations too many, so this is emitted only together with the drain
   guard and never alone.  */

static bool
lms_unfold_round_up (class loop *loop, basic_block *body, int u,
			 bool apply, const char **why,
			 rtx_insn **a_out = NULL, rtx_insn **b_out = NULL)
{
  rtx cnt = NULL_RTX;
  rtx_insn *loopdo;
  int k = -1;

  *why = "ok";
  if (a_out)
    *a_out = NULL;
  if (b_out)
    *b_out = NULL;
  if (u < 2)
    { *why = "no-factor"; return false; }
  for (int q = 1; q <= 8; q++)
    if (u == (1 << q))
      { k = q; break; }
  if (k < 0)
    { *why = "factor-not-a-power-of-two"; return false; }

  for (unsigned i = 0; i < loop->num_nodes && cnt == NULL_RTX; i++)
    cnt = lvx_hwloop_pattern_reg (BB_END (body[i]));
  if (cnt == NULL_RTX)
    { *why = "nocounter"; return false; }

  /* THE INSERTION POINT.  The add and the shift go BEFORE the LOOPDO, so the
     CALL is necessary -- the function needs the insn, which a boolean from the
     gate could not supply -- but the null TEST is not: the gate set
     lms_loop_is_hwloop from this same callback before the bounds, the
     factor's verdict requires it, and nothing between removes the LOOPDO (the
     materialiser touches only the body block, the bound emission only inserts).

     So this is an ASSERTION, and is written as one rather than as a refusal:
     a redundant check written as a silent refusal returns a reason string
     indistinguishable from an eligibility verdict, so if the gate were later
     relaxed to admit an unmapped software doloop this would refuse while the
     gate said ok, reading as "cannot be unfolded" rather than "not
     implemented".  An assertion fails loudly instead, which is what a violated
     precondition deserves.  */
  loopdo = lms_find_loopdo (loop);
  /* The dry run may find none -- it is also asked by the measurement block
     of every analysis, including one after a refused emission -- and then
     answers no; the apply is the assertion (see above).  */
  if (!apply && loopdo == NULL)
    { *why = "no-loopdo"; return false; }
  gcc_assert (loopdo != NULL);

  if (!apply)
    {
      rtx_insn *a, *b;
      bool ok;

      start_sequence ();
      a = emit_insn (gen_rtx_SET (cnt, gen_rtx_PLUS (GET_MODE (cnt), cnt,
						     GEN_INT (u - 1))));
      b = emit_insn (gen_rtx_SET (cnt, gen_rtx_LSHIFTRT (GET_MODE (cnt), cnt,
							 GEN_INT (k))));
      ok = (recog_memoized (a) >= 0 && recog_memoized (b) >= 0);
      end_sequence ();
      if (!ok)
	{ *why = "unrecognised"; return false; }
      return true;
    }

  {
    basic_block bb = BLOCK_FOR_INSN (loopdo);
    rtx_insn *a, *b;

    a = emit_insn_before_noloc (gen_rtx_SET (cnt,
					     gen_rtx_PLUS (GET_MODE (cnt), cnt,
							   GEN_INT (u - 1))),
				loopdo, bb);
    b = emit_insn_before_noloc (gen_rtx_SET (cnt,
					     gen_rtx_LSHIFTRT (GET_MODE (cnt),
							       cnt, GEN_INT (k))),
				loopdo, bb);
    if (recog_memoized (a) < 0 || recog_memoized (b) < 0)
      {
	delete_insn (a);
	delete_insn (b);
	*why = "unrecognised";
	return false;
      }
    if (a_out)
      *a_out = a;
    if (b_out)
      *b_out = b;
  }
  return true;
}

/* DIVIDE THE TRIP COUNT BY U, which is half the unfold's trip arithmetic -- the
   other half is dropping copies 0 . u-2's latch test, and on LVX that is the
   same thing seen from the body rather than from the count, because doloop_end
   tests and decrements in one insn.

   What is rewritten is the INITIALISATION of the doloop counter, not the LOOPDO
   insn: reorg_loops emits `loopdo $rN,.Lend' with the count in a register, so
   the count is whatever set that register in the entry block.  The counter
   holds "iterations still to start" at loop entry whatever computed it, which
   is why this needs no knowledge of the computation -- for a constant it
   rewrites the constant, and for a runtime count the caller inserts a shift
   instead.

   APPLY=false makes it a question rather than a change, so the probe can
   report what WOULD be rewritten before anything is.

   Only the constant case is rewritten here.  A runtime count is rounded up
   and shifted by lms_unfold_round_up and guarded in the drain -- a
   different edit at the same place.

   HOW THIS COMPOSES WITH hwkern's OWN DIVISION: sequentially, and that is the
   whole of it.  They do not divide the same count: the second divides the
   OUTPUT of the first.  The nesting is what settles it -- u replicates the
   BODY, so one
   unfolded iteration is u original ones, while KUNROLL replicates the KERNEL
   for modulo variable expansion, so one LOOPDO trip is kunroll unfolded
   iterations.  The count wanted is original / (u * kunroll), and no product
   has to be formed anywhere: this divides by u when the body is materialised,
   from which moment the unfolded loop IS the loop, and hwkern then divides that
   count by kunroll exactly as it does for any other loop.  Neither mechanism
   needs to know about the other.

   WHAT IS REQUIRED IS THE ORDERING, and the pass already implies it: kunroll
   does not exist until the unfolded body has been scheduled, so the division by
   u must happen at materialisation, before scheduling.  That is the same
   ordering this function needs for an unrelated reason --
   lvx_hwloop_pattern_reg only answers while the source body is still the
   body.  */

static bool
lms_unfold_divide_trip (class loop *loop, basic_block *body, int u,
			    bool apply, HOST_WIDE_INT *was, HOST_WIDE_INT *now,
			    const char **why)
{
  rtx cnt = NULL_RTX;
  basic_block entry = NULL;

  *was = *now = -1;
  *why = "ok";
  if (u < 2)
    { *why = "no-factor"; return false; }

  for (unsigned i = 0; i < loop->num_nodes && cnt == NULL_RTX; i++)
    cnt = lvx_hwloop_pattern_reg (BB_END (body[i]));
  if (cnt == NULL_RTX)
    { *why = "nocounter"; return false; }

  entry = lms_loop_entry_block (loop);
  if (!entry)
    { *why = "noentry"; return false; }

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
	  if (reg_set_p (cnt, insn))
	    { *why = "clobbered"; return false; }
	  continue;
	}
      if (!CONST_INT_P (SET_SRC (set)))
	{ *why = "runtime-trip"; return false; }

      *was = INTVAL (SET_SRC (set));
      if (*was <= 0)
	{ *why = "trip-nonpositive"; return false; }
      /* ROUNDED UP, NOT DOWN: ceil (was / u) trips, of which
	 the last may be partial -- its copies from `was - (now - 1) * u' on
	 are surplus, and the emission suppresses them statically because
	 the count is a constant (lms_unfold_r).  A count below u is one
	 trip whose first WAS copies are real.  The two shapes are named
	 apart so the dump can tell them apart; neither refuses.  */
      *now = (*was + u - 1) / u;
      *why = (*was < u ? "ok-below-u" : (*was % u) != 0 ? "ok-rem" : "ok");
      if (!apply)
	return true;

      /* validate_change / apply_change_group, as everywhere else in this pass:
	 the counter's mode has to accept the smaller constant and the insn has
	 to still recognise, and a refusal must leave the insn alone rather
	 than half-rewritten.  The rewritten insn and its old source are kept
	 for lms_unfold_rollback.  */
      lms_unfold_init_insn = insn;
      lms_unfold_init_src = SET_SRC (set);
      validate_change (insn, &SET_SRC (set), GEN_INT (*now), 1);
      if (!apply_change_group ())
	{ *why = "rewrite-refused"; return false; }
      return true;
    }
  *why = "noinit";
  return false;
}

/* BUILD THE UNFOLD'S COPIES, instead of predicting them.

   The eligibility test asks whether copy c's displacement `off + c * step'
   fits the signed-10-bit field, which is arithmetic over the description
   lms_collect_mem_ivs produced.  This builds the instructions.  The two
   can disagree and only one of them is the compiler: a displacement in range
   still has to reach a pattern alternative that accepts it at that mode, and
   an address rewritten from `(reg)' to `(plus (reg) (const_int))' changes the
   operand's SHAPE even when the number is in range -- post-reload, a predicate
   that was satisfied by a bare register need not be satisfied by a sum.

   WHAT A COPY IS.  Copy c holds every instruction of the body, with two
   changes against the original:

     - a reference whose base register R is COLLAPSED has its displacement
       replaced by `off + c * step', OFF being the effective offset pass 2
       computed -- the MEM's own displacement plus the increments of R that
       PRECEDE the reference in chain order, which is what makes a load before
       the pointer bump and a store after it come out at the same address;
     - R's own increments are dropped from every copy, and a single increment
       of `u * step' is appended after the last copy.

   The two are inseparable.  Advancing the displacement without dropping the
   increment advances
   the address twice; dropping the increment without advancing the displacement
   makes all u copies read copy 0's address.

   WHAT COLLAPSING NEEDS, and it is not what the gain test needs.  R may be
   collapsed only if its every use in the body is either a reference this
   rewrites or one of R's own increments.  A body that also compares R against
   a bound, stores it, or passes it reads a value the collapse has not produced
   yet -- the increments are gone and the compensating displacement lives in
   the MEM, where nothing else can see it.  Such a base is LEFT ALONE: its
   increments stay replicated in all u copies, which reaches the same addresses
   by arithmetic instead of by displacement, at the cost of the u - 1
   instructions the factor was not chosen with.  So collapsing is an
   optimisation per base and not a condition on the loop, and a base that fails
   it is counted rather than refusing the unfold.

   NOTHING IS INSERTED here.  The sequence is built and checked.  The trip
   arithmetic that makes an unfolded loop correct -- the count divided by u,
   the remainder -- is the materialiser's, and a body without it is wrong
   code.  What this answers is whether the body the materialiser needs can be
   FORMED, and the answer comes from recog and constrain_operands rather than
   from a count.

   Verified three ways, because a builder that produces garbage recog happens
   to accept is worse than one that fails:

     - every built instruction passes recog_memoized and constrain_operands,
       which is what says the rewritten address reaches a real alternative;
     - the built body is handed back to lms_collect_mem_ivs and each
       reference's RECOMPUTED offset must equal the predicted
       `off + c * step', and its recomputed step `u * step'.  This is the
       check that catches a displacement written into the wrong MEM, or an
       increment dropped from a base that still has one;
     - the instruction count must be u copies less the collapsed increments
       plus one bump per collapsed base.

   WHY STEP IS READ PER REFERENCE AND NOT PER BASE: pass 2 totals the
   increments of the base, so every reference on one base carries the same
   STEP, and reading it from the reference keeps this in step with whatever
   pass 2 accepts without a second derivation of the same number.  */

static bool
lms_unfold_build_body (const auto_vec<rtx_insn *> &seq,
			   const auto_vec<lvx_mem_iv> &ivs, int u,
			   auto_vec<rtx_insn *> *out, int *ncoll,
			   int *nforeign, const char **why, int level,
			   auto_vec<int> *ocopy_out = NULL)
{
  unsigned n = seq.length ();
  auto_vec<unsigned> bases;	/* base regnos that CAN be collapsed */
  auto_vec<HOST_WIDE_INT> bsteps;
  auto_vec<int> cbase;		/* per insn: collapsed base regno, or -1 */
  auto_vec<bool> isincr;	/* per insn: increment of a collapsed base */
  auto_vec<int> ocopy, oidx;	/* per built insn: which copy, which original */
  unsigned q;
  int expect;

  *ncoll = *nforeign = 0;
  *why = "ok";
  if (u < 2 || n == 0)
    { *why = "nothing-to-build"; return false; }
  /* The same ceiling the probe uses, for the same reason: this allocates RTL
     per copy and the answer is a measurement, not an optimisation.  */
  if (n * (unsigned) u > 4096)
    { *why = "body-too-large"; return false; }

  /* The candidate bases: every affine reference's base, once.  */
  for (unsigned i = 0; i < n && i < ivs.length (); i++)
    {
      unsigned regno;
      bool seen = false;

      if (!ivs[i].valid || ivs[i].sym == NULL_RTX || !REG_P (ivs[i].sym))
	continue;
      regno = REGNO (ivs[i].sym);
      for (unsigned b = 0; b < bases.length (); b++)
	if (bases[b] == regno)
	  { seen = true; break; }
      if (!seen)
	bases.safe_push (regno), bsteps.safe_push (ivs[i].step);
    }

  /* Which of them may be collapsed.  A use of the base that this does not
     rewrite reads a value the collapse never materialises.  */
  for (unsigned b = 0; b < bases.length (); )
    {
      unsigned regno = bases[b];
      bool foreign = false;

      for (unsigned i = 0; i < n && !foreign; i++)
	{
	  HOST_WIDE_INT c;
	  int all, inaddr;
	  rtx mem;

	  if (!NONDEBUG_INSN_P (seq[i]))
	    continue;
	  if (lms_regno_increment_p (seq[i], regno, &c))
	    continue;
	  /* An overlapping wider-mode reference is a use this cannot see
	     exactly, so treat any such insn as foreign rather than guess.  */
	  if (!refers_to_regno_p (regno, regno + 1, PATTERN (seq[i]), NULL))
	    continue;
	  all = lms_count_regno (PATTERN (seq[i]), regno);
	  if (all == 0)
	    { foreign = true; break; }	/* reached only through a wider mode */
	  if (!(i < ivs.length () && ivs[i].valid
		&& ivs[i].sym != NULL_RTX && REG_P (ivs[i].sym)
		&& REGNO (ivs[i].sym) == regno))
	    { foreign = true; break; }
	  mem = NULL_RTX;
	  {
	    subrtx_iterator::array_type array;
	    FOR_EACH_SUBRTX (iter, array, PATTERN (seq[i]), NONCONST)
	      if (MEM_P (*iter))
		mem = const_cast<rtx> (*iter);
	  }
	  if (mem == NULL_RTX)
	    { foreign = true; break; }
	  inaddr = lms_count_regno (XEXP (mem, 0), regno);
	  /* Exactly the address use, and nothing besides it.  */
	  if (inaddr != 1 || all != 1)
	    foreign = true;
	}
      if (foreign)
	{
	  (*nforeign)++;
	  bases.ordered_remove (b);
	  bsteps.ordered_remove (b);
	}
      else
	b++;
    }
  *ncoll = (int) bases.length ();

  /* Mark the instructions: which reference is rewritten against which base,
     and which increments go away.  */
  cbase.safe_grow_cleared (n);
  isincr.safe_grow_cleared (n);
  for (unsigned i = 0; i < n; i++)
    {
      cbase[i] = -1;
      for (unsigned b = 0; b < bases.length (); b++)
	{
	  HOST_WIDE_INT c;

	  if (lms_regno_increment_p (seq[i], bases[b], &c))
	    { isincr[i] = true; break; }
	  if (i < ivs.length () && ivs[i].valid
	      && ivs[i].sym != NULL_RTX && REG_P (ivs[i].sym)
	      && REGNO (ivs[i].sym) == bases[b])
	    { cbase[i] = (int) bases[b]; break; }
	}
    }

  /* Build.  A call would lose CALL_INSN_FUNCTION_USAGE through copy_rtx of
     the pattern alone, and a body holding one is not a pipelining candidate
     anyway, so decline rather than build something subtly incomplete.  */
  for (unsigned i = 0; i < n; i++)
    if (CALL_P (seq[i]))
      { *why = "call-in-body"; return false; }

  start_sequence ();
  for (int c = 0; c < u; c++)
    for (unsigned i = 0; i < n; i++)
      {
	rtx pat;
	rtx_insn *ni;

	if (!NONDEBUG_INSN_P (seq[i]) || isincr[i])
	  continue;
	/* The surplus latch test, as in lms_unfold_at and for the same
	   reason: one test per unfolded iteration, and on LVX that drops the
	   surplus DECREMENTS with it.  */
	if (c < u - 1 && lvx_doloop_end_p (seq[i]))
	  continue;
	pat = copy_rtx (PATTERN (seq[i]));
	if (cbase[i] >= 0
	    && !lms_unfold_set_disp (pat, regno_reg_rtx[cbase[i]],
					 ivs[i].off
					 + (HOST_WIDE_INT) c * ivs[i].step))
	  {
	    end_sequence ();
	    *why = "address-not-rewritable";
	    return false;
	  }
	ni = (JUMP_P (seq[i]) ? emit_jump_insn (pat) : emit_insn (pat));
	out->safe_push (ni);
	ocopy.safe_push (c), oidx.safe_push ((int) i);
      }
  /* The one bump per collapsed base, after the last copy.  */
  for (unsigned b = 0; b < bases.length (); b++)
    {
      rtx r = regno_reg_rtx[bases[b]];
      rtx_insn *ni = emit_insn (gen_rtx_SET (r,
					     gen_rtx_PLUS (GET_MODE (r), r,
							   GEN_INT ((HOST_WIDE_INT) u
								    * bsteps[b]))));
      out->safe_push (ni);
      ocopy.safe_push (-1), oidx.safe_push (-1);
    }
  end_sequence ();

  /* Check 1: every built instruction is a real instruction.

     AND THE RECOGNISER'S STATE IS SAVED AND RESTORED ACROSS IT.  extract_insn
     fills the global `recog_data' and constrain_operands sets the global
     `which_alternative'; both describe whichever insn was looked at last, and
     generated attribute code -- insn_current_length among it -- reads
     `which_alternative' without extracting anything itself.  Leaving those
     globals describing an insn that is not in the function makes the next
     consumer read a length off the wrong alternative, and the symptom is not
     a crash but a moved bundle boundary, with every cycle, register and
     instruction identical.  */
  if (level >= 2)
    {
      /* get_enabled_alternatives walks the alternatives with the global
	 `which_alternative' as its loop variable and leaves it on the last one
	 tried, so that global is restored along with `recog_data'.

	 memcpy because recog_data_d deletes its copy constructor -- it is
	 large and GCC does not want it copied by accident.  Copying it
	 deliberately is what this needs, and the struct holds no object with
	 an invariant: its pointers go into each insn's own pattern.  */
      unsigned char saved_rd[sizeof (recog_data)];
      int saved_alt = which_alternative;

      memcpy (saved_rd, &recog_data, sizeof (recog_data));

      for (q = 0; q < out->length (); q++)
	{
	  rtx_insn *ni = (*out)[q];

	  if (!NONDEBUG_INSN_P (ni))
	    continue;
	  if (recog_memoized (ni) < 0)
	    { *why = "recog"; break; }
	  extract_insn (ni);
	  if (!constrain_operands (1, get_enabled_alternatives (ni)))
	    { *why = "constrain"; break; }
	}
      memcpy (&recog_data, saved_rd, sizeof (recog_data));
      which_alternative = saved_alt;
      if (strcmp (*why, "ok") != 0)
	return false;
    }

  /* Check 2: read the built addresses back OUT of the RTL and compare them
     with what the copy was built to carry.  This goes through
     lvx_split_plus_const, the same decomposition pass 1 of
     lms_collect_mem_ivs uses, so it is a genuine round trip and not a
     restatement of the arithmetic that produced the displacement.  It catches
     the failure the other two cannot see: a displacement written into the
     wrong MEM, or into none, which recog accepts because the result is still
     a legal instruction -- just one addressing the wrong bytes.

     NOT lms_collect_mem_ivs itself, and the reason is worth stating.  Its
     pass 2 calls lvx_insn_defs_regno_p, which walks FOR_EACH_INSN_DEF, which
     reads the insn's DF info -- and a sequence built here is not in the
     function, so it has none and the walk segfaults.  Handing a freshly built
     body to anything DF-backed is the standing trap in this file.  */
  for (q = 0; level >= 3 && q < out->length (); q++)
    {
      subrtx_iterator::array_type array;
      rtx mem = NULL_RTX, addr;
      HOST_WIDE_INT want, got = 0;
      int i = oidx[q];

      if (i < 0 || cbase[i] < 0)
	continue;
      FOR_EACH_SUBRTX (iter, array, PATTERN ((*out)[q]), NONCONST)
	if (MEM_P (*iter))
	  mem = const_cast<rtx> (*iter);
      if (mem == NULL_RTX)
	{ *why = "read-back-no-mem"; return false; }
      want = ivs[i].off + (HOST_WIDE_INT) ocopy[q] * ivs[i].step;
      addr = lvx_split_plus_const (XEXP (mem, 0), &got);
      if (!REG_P (addr)
	  || REGNO (addr) != (unsigned) cbase[i]
	  || got != want)
	{ *why = "read-back"; return false; }
    }

  if (ocopy_out != NULL)
    ocopy_out->safe_splice (ocopy);

  /* Check 3: the count is u copies less the collapsed increments, plus one
     bump per collapsed base.  */
  expect = 0;
  for (unsigned i = 0; level >= 3 && i < n; i++)
    if (NONDEBUG_INSN_P (seq[i]) && !isincr[i])
      /* u copies, less the u-1 the surplus latch test does not get.  */
      expect += lvx_doloop_end_p (seq[i]) ? 1 : u;
  if (level >= 3)
    {
      expect += (int) bases.length ();
      if ((int) out->length () != expect)
	{ *why = "count"; return false; }
    }

  return true;
}

/* Set when the unfold has transformed the loop, so the caller re-analyses it
   instead of continuing on an analysis of a body that no longer exists.  */
bool lms_unfold_did;

/* WHICH UNFOLD COPY EACH MATERIALISED INSN CAME FROM, indexed by INSN_UID, and
   -1 for everything else.  The guard of the last trip cannot be written without
   it: it predicates the DRAIN's instances of the last trip, and deciding which
   predicate an instance takes means knowing which copy j its insn belongs to.

   THE RE-ANALYSIS IS WHY THIS HAS TO EXIST.  The materialiser deletes the
   original body, inserts u copies and abandons the attempt so the loop is
   analysed again; the second analysis sees one larger body and nothing that
   says where its instructions came from.  The schedule's own bookkeeping does
   not help -- lms_slot carries insn, iter, date and node, which tells a
   drain instance from a kernel one but says nothing about the unfold.

   A table rather than a REG_NOTE because a note kind is a change to generic
   GCC's reg-notes.def for one target's transformation.  Keyed by uid because
   the insns persist across the re-entry, which is within one
   lms_pipeline_loop_floored call; cleared per loop so a stale entry cannot
   be read as a fresh one.  */
auto_vec<int> lms_unfold_copyof;

static void
lms_unfold_tag_copy (rtx_insn *insn, int copy)
{
  unsigned uid = INSN_UID (insn);

  if (uid >= lms_unfold_copyof.length ())
    {
      unsigned was = lms_unfold_copyof.length ();

      lms_unfold_copyof.safe_grow (uid + 64);
      for (unsigned q = was; q < lms_unfold_copyof.length (); q++)
	lms_unfold_copyof[q] = -1;
    }
  lms_unfold_copyof[uid] = copy;
}

/* The copy INSN belongs to, or -1 if it is not a materialised unfold copy.  */

int
lms_unfold_copy_of (rtx_insn *insn)
{
  unsigned uid;

  if (insn == NULL)
    return -1;
  uid = INSN_UID (insn);
  return uid < lms_unfold_copyof.length () ? lms_unfold_copyof[uid] : -1;
}

/* CAN THE LAST TRIP'S SURPLUS COPIES BE SUPPRESSED?

   The construction predicates, in the prologue, the leftover copy and the
   drains, every instance of a copy j >= 1 that cannot be speculated -- a
   store, a load that is not dismissible, a flag-raising FP operation under
   -ftrapping-math, anything volatile -- and lets everything else of a surplus
   copy execute on whatever its registers hold.  A surplus copy is an
   iteration that does not exist: its loads read past the data (dismissibly,
   or guarded), so every value it computes from them is garbage, and the
   construction is sound exactly when NO VALUE COMPUTED IN THE LOOP IS READ
   OUTSIDE IT.  Within the loop nothing is at risk: the copies after a
   surplus one are surplus too, there is no iteration after the last trip,
   and a store is guarded -- so even a value carried from copy to copy (a
   recurrence feeding only stores) is harmless, because no real instance ever
   reads what a surplus one wrote.  Across the exit everything is: a live-out
   value is the one the LAST REAL iteration left, and that is copy R - 1 of
   the last trip for an R the compiler does not know (or knows per loop, in
   the static form), while the register after the loop holds copy u - 1's --
   for a reduction `s += a[i]' that is garbage folded in, for a live-out
   pointer or index, including the loop's own induction variable, it is the
   value past the end.  So the condition is that the body define no register
   live at the loop's exit, the doloop counter excepted (the hardware-loop
   gate already guarantees it dead, lvx_hwloop_optimize's ITER_REG_USED).  A
   predicated surplus copy can suppress effects, not produce the right value.

   Liveness at the exit is the whole of it.  Taint-propagating from the
   guarded instructions and refusing a carried value would be both too weak
   (a reduction whose load is dismissible has nothing non-speculatable to
   propagate from, so it passes) and too strong (a carried value nothing
   reads after the loop is fine).

   Two more conditions come from the prefix: every instruction the guard
   would take must RECOGNISE under a GUARD cond_exec, and the body must
   carry no predication of its own, because the emission puts one prefix
   beside a cycle's instances without re-checking the BCU budget the schedule
   met without it.  TAGGED says whether only copies j >= 1 are candidates
   (the materialised body) or every instruction is (the original, at the
   gate).  Decided here, once, so the emission never discovers any of it
   mid-way.  */

bool
lms_unfold_guard_feasible_p (const auto_vec<rtx_insn *> &seq,
				 const auto_vec<bool> &exitlive, bool tagged,
				 const char **why, int *nguard_out)
{
  unsigned n = seq.length ();
  int nguard = 0;

  *why = "ok";
  *nguard_out = 0;
  for (unsigned i = 0; i < n; i++)
    {
      rtx_insn *insn = seq[i];

      if (!NONDEBUG_INSN_P (insn) || JUMP_P (insn))
	continue;
      if (GET_CODE (PATTERN (insn)) == COND_EXEC)
	{ *why = "predicated-body"; return false; }
      if (i < exitlive.length () && exitlive[i])
	{ *why = "exit-live"; return false; }
      if (tagged && lms_unfold_copy_of (insn) < 1)
	continue;
      if (lvx_speculatable_p (insn))
	continue;
      {
	/* The prefix must be accepted: a GUARD on a register tested against
	   zero, as control.md's define_cond_exec takes it.  The register
	   used here is a stand-in; recog does not care which GPR.  */
	rtx cond = gen_rtx_LT (VOIDmode, gen_rtx_REG (Pmode, 1), const0_rtx);
	rtx_insn *t;
	bool ok;

	start_sequence ();
	t = emit_insn (gen_rtx_COND_EXEC (VOIDmode, cond,
					  copy_rtx (PATTERN (insn))));
	ok = recog_memoized (t) >= 0;
	end_sequence ();
	if (!ok)
	  { *why = "unguardable-insn"; return false; }
      }
      nguard++;
    }
  *nguard_out = nguard;
  return true;
}

/* The cyclic makespan of a schedule: first issue to last issue inclusive.  The
   latency of the last instruction is NOT part of it.  */
int
lms_sigma_span (const auto_vec<int> &sigma)
{
  if (sigma.is_empty ())
    return 0;
  int lo = sigma[0], hi = sigma[0];
  for (unsigned i = 1; i < sigma.length (); i++)
    {
      if (sigma[i] < lo)
	lo = sigma[i];
      if (sigma[i] > hi)
	hi = sigma[i];
    }
  return hi - lo + 1;
}

/* MATERIALISE THE UNFOLDED BODY IN THE LOOP: the unfold's builder emitting
   into the block instead of into a sequence it throws away.

   Only a SINGLE-BLOCK body is handled, which in practice is every loop the
   unfold admits.  This pass runs loop_optimizer_init with
   AVOID_CFG_MODIFICATIONS -- LOOPS_NORMAL ICEs here -- so GCC's loop helpers
   are unavailable and every edge manipulation here is hand-rolled by design.
   A multi-block body would need the CFG duplication that is therefore out of
   reach; a single block ending in its doloop_end latch needs only insertion
   before that latch, which lms_emit_at_block_end already does correctly
   for a block that ends in a jump.

   THE BUILT SEQUENCE IS REUSED RATHER THAN THE LOGIC REPEATED.
   lms_unfold_build_body already produces the u copies with their
   displacements rewritten, the induction variables collapsed to one bump and
   the surplus latch tests dropped, and already verifies every one of them
   against recog, constrain_operands and an address read-back.  Duplicating
   that here would be a second implementation of the same transformation,
   which is how the two halves of a transformation come to disagree.  So this
   builds, then inserts, then deletes the originals -- copy 0 of the built
   sequence REPLACES them, which is why the originals go rather than being
   rewritten in place: their displacements would need the same `off + 0 * step'
   adjustment anyway, since collapsing the increments moves the base.

   APPLY=false counts what would be inserted and changes nothing.  */

static bool
lms_unfold_materialise (class loop *loop, basic_block *body,
			    const auto_vec<rtx_insn *> &seq,
			    const auto_vec<lvx_mem_iv> &ivs, int u,
			    bool apply, int *nins, int *ndel,
			    const char **why)
{
  auto_vec<rtx_insn *> built;
  auto_vec<int> ocopy;
  int ncoll = 0, nforeign = 0, njump = 0;
  const char *bwhy = "ok";
  basic_block bb;
  rtx_insn *latch;

  *nins = *ndel = 0;
  *why = "ok";
  if (u < 2)
    { *why = "no-factor"; return false; }
  if (loop->num_nodes != 1)
    { *why = "multiblock"; return false; }

  bb = body[0];
  latch = BB_END (bb);
  if (latch == NULL || !JUMP_P (latch) || !lvx_doloop_end_p (latch))
    { *why = "no-doloop-latch"; return false; }

  if (!lms_unfold_build_body (seq, ivs, u, &built, &ncoll, &nforeign,
				  &bwhy, 3, &ocopy))
    { *why = bwhy; return false; }

  /* Count first, so a refusal after this point cannot leave the block half
     rewritten: everything below either happens or the function has already
     returned.  */
  for (unsigned q = 0; q < built.length (); q++)
    if (NONDEBUG_INSN_P (built[q]) && !JUMP_P (built[q]))
      (*nins)++;
  for (rtx_insn *i = BB_HEAD (bb); i != NULL; i = NEXT_INSN (i))
    {
      if (NONDEBUG_INSN_P (i) && i != latch)
	(*ndel)++;
      if (i == latch)
	break;
    }
  if (!apply)
    return true;

  /* THE LATCH IS NOT RE-EMITTED: emit_insn_before_noloc builds a plain INSN
     from a jump PATTERN (see the note beside lms_emit_pipeline), so
     inserting the built sequence's copy of the doloop_end would leave the
     block with no terminator.  It does not need inserting: the ORIGINAL
     latch is already at BB_END and is excluded from the deletion below, so
     the last copy's test is the one that was always there.  Everything else
     in BUILT is a straight-line insn and emits as one.  */
  /* THE ORIGINALS ARE IDENTIFIED BEFORE ANYTHING IS INSERTED, and that order is
     the whole correctness of this function.  The copies go in BEFORE the latch,
     which puts them inside the BB_HEAD .. latch range -- so a deletion list
     built after the insertion would contain the copies too, and deleting it
     would leave an EMPTY LOOP BODY.  Collecting the list before delete_insn
     avoids unlinking while walking, a different hazard, and says nothing
     about insertion.  */
  {
    auto_vec<rtx_insn *> dead;

    for (rtx_insn *i = BB_HEAD (bb); i != NULL; i = NEXT_INSN (i))
      {
	if (i == latch)
	  break;
	if (NONDEBUG_INSN_P (i))
	  dead.safe_push (i);
      }
    /* THE ORIGINALS ARE KEPT, as patterns, for lms_unfold_rollback: the
       body is wrong code until the pipeline that guards its last trip is
       emitted, and the emission may yet refuse.  */
    lms_unfold_saved.truncate (0);
    for (unsigned q = 0; q < dead.length (); q++)
      lms_unfold_saved.safe_push (copy_rtx (PATTERN (dead[q])));

    for (unsigned q = 0; q < built.length (); q++)
      {
	if (!NONDEBUG_INSN_P (built[q]))
	  continue;
	if (JUMP_P (built[q]))
	  {
	    njump++;
	    continue;
	  }
	{
	  rtx_insn *ni = lms_emit_at_block_end (copy_rtx (PATTERN (built[q])),
						    bb);

	  /* OCOPY[q] is which copy this instruction came from, which the guard
	     needs and nothing downstream could otherwise recover.  */
	  if (ni != NULL)
	    lms_unfold_tag_copy (ni, ocopy[q]);
	}
      }
    if (njump != 1)
      { *why = "unexpected-jumps"; return false; }
    for (unsigned q = 0; q < dead.length (); q++)
      delete_insn (dead[q]);
  }
  return true;
}

/* UNDO THE UNFOLD'S PREHEADER HALF: the count back to what it was, the bound
   and the round-up gone.  Shared by the rollback and by the apply path, for
   the case where a dry run passed and the apply did not.  */

static void
lms_unfold_restore_preheader (void)
{
  if (lms_unfold_init_insn != NULL && lms_unfold_init_src != NULL_RTX)
    {
      rtx set = single_set (lms_unfold_init_insn);
      bool ok;

      gcc_assert (set != NULL_RTX);
      validate_change (lms_unfold_init_insn, &SET_SRC (set),
		       lms_unfold_init_src, 1);
      ok = apply_change_group ();
      gcc_assert (ok);
    }
  for (unsigned q = 0; q < lms_unfold_pre.length (); q++)
    if (lms_unfold_pre[q] != NULL)
      delete_insn (lms_unfold_pre[q]);
  lms_unfold_pre.truncate (0);
  lms_unfold_init_insn = NULL;
  lms_unfold_init_src = NULL_RTX;
}

/* UNDO THE UNFOLD.

   A body unfolded with a rounded-up count is wrong code until the pipeline
   that suppresses its last trip's surplus is emitted, so the materialisation
   is a TRANSACTION: when the re-analysis emits no pipeline the body goes back
   to what it was and the loop is pipelined again at u = 1.  That is the
   ladder's "not allocatable at u, try a smaller u" in the one
   place it can be acted on -- register allocation is the only reason the
   emission is entitled to refuse here, and lms_pipeline_loop_floored
   reports every other one by name, because any other is a defect to fix and
   not a fallback to rely on.

   The inverse of lms_unfold_materialise is the same operation with the
   roles swapped -- delete what is before the latch, emit the saved originals
   there -- then the preheader half.  The latch itself was never touched.  */

void
lms_unfold_rollback (class loop *loop, basic_block *body)
{
  basic_block bb = body[0];
  rtx_insn *latch = BB_END (bb);
  auto_vec<rtx_insn *> dead;

  gcc_assert (loop->num_nodes == 1 && latch != NULL && JUMP_P (latch));
  for (rtx_insn *i = BB_HEAD (bb); i != NULL && i != latch; i = NEXT_INSN (i))
    if (NONDEBUG_INSN_P (i))
      dead.safe_push (i);
  for (unsigned q = 0; q < dead.length (); q++)
    delete_insn (dead[q]);
  for (unsigned q = 0; q < lms_unfold_saved.length (); q++)
    {
      rtx_insn *ni = emit_insn_before_noloc (lms_unfold_saved[q], latch,
					     bb);
      gcc_assert (recog_memoized (ni) >= 0);
    }
  lms_unfold_restore_preheader ();
  lms_dump (";; lvx cms: fn=%s loop %d UNFOLD ROLLED BACK u=%d rem=%d:"
		" %d insns deleted, %u restored, because %s\n",
		current_function_name (), loop->num, lms_unfold_factor,
		lms_unfold_rem, (int) dead.length (),
		lms_unfold_saved.length (), lms_unfold_nopipe_why);
  lms_unfold_reset_state ();
  lms_unfold_copyof.truncate (0);
}

/* Schedule the body unfolded U times and report the interval the engine
   reaches.  Shared by the probe and the ASCENDING LADDER, which ask the same
   question at different factors: the probe asks it once, at the factor the
   gain test predicted, while the ladder asks it at 2 and then at 4 and keeps
   whichever rung costs least per original iteration.

   The unfolded graph is the original one RETIMED, and nothing is re-analysed.
   An arc from copy c with distance omega lands on copy `(c + omega) % u' at
   distance `(c + omega) / u' -- the collision distance divided by u.  That is
   complete because no new pairs exist to test: reference a in copy i IS a (k)
   for some k, so a dependence absent before unfolding is absent between the
   instances, and one present at omega comes back at the divided distance.  In
   particular NO memory disambiguation runs here; lms_mem_independent_p is
   called once, when the original graph is built.

   RENAME drops exactly the register anti-arcs the retiming made intra-body --
   the ones a second name would remove -- which measures what unfolding would
   achieve if modulo variable expansion renamed across copies too.  It is a
   measurement only: emitting that schedule would let copy c+1 clobber a value
   copy c still wants.  The LADDER therefore uses the no-rename arm, since that
   is the one codegen can have.

   *LOWER_OUT is the unfolded bound, which the caller needs to tell
   "reached its bound" from "above it": only the resource half of the bound
   can improve with u -- RecMII scales with u by construction -- so the
   ladder's whole premise is that the rung below was resource-bound and
   rounding up.  Returns the II, or 0 if no rung of the search found one,
   with *WHY_OUT the last refusal.  */

static int
lms_unfold_at (class loop *loop,
		   const auto_vec<rtx_insn *> &seq,
		   const auto_vec<lms_arc> &arcs,
		   const auto_vec<bool> &exitlive,
		   const struct lms_problem &prob,
		   const struct lms_engine *eng,
		   int k, int u, bool rename, int rungs,
		   int *lower_out, int *span_out, const char **why_out,
		   bool report, auto_vec<rtx_insn *> *useq_out = NULL,
		   auto_vec<int> *sigma_out = NULL,
		   bool *undecided_out = NULL, int *ndrop_out = NULL,
		   auto_vec<lms_arc> *uarcs_out = NULL)
{
  unsigned n = seq.length ();
  auto_vec<rtx_insn *> useq;
  auto_vec<lms_arc> uarcs;
  auto_vec<int> uheight, ucrit;
  auto_vec<bool> uexit;
  auto_vec<int> usigma;
  struct lms_problem uprob;
  struct lvx_sched_resources udem;
  const char *ubad = NULL;
  int upasses = 0, ufound = 0, ulower;
  void *ust;

  /* THE SURPLUS LATCH TESTS ARE DROPPED, not carried.  An unfolded iteration
     tests the loop ONCE, so copies 0 . u-2 have no latch test -- and on LVX
     that is more than a deletion, because doloop_end TESTS AND DECREMENTS in
     one insn.  Dropping the surplus copies therefore removes u-1 decrements as
     well, which is exactly "the counter decrements once per unfolded
     iteration": this IS the hardware-loop half of the trip arithmetic, with
     dividing the initial count by u as its other half.

     Carrying them would manufacture u-1 early exits per stage out of a
     single-exit loop, and would charge the surplus tests to ResMII and to the
     rolling MRT.  The resource model separately charges a MAPPED doloop_end
     nothing at all; this is the half that is about the body rather than the
     charge, and both are needed -- an unmapped loop's surplus tests are real
     instructions and still must not be emitted u times.

     NEWIDX exists because dropping instances shifts the `c * n + i'
     indexing the arc remapping is written in.  An arc incident on a
     dropped instance is dropped with it, which is sound for the same
     reason the instance is: the test does not execute, so nothing depends
     on it.  */
  auto_vec<int> newidx;
  int nkept = 0;

  newidx.safe_grow_cleared ((unsigned) u * n);
  for (int c = 0; c < u; c++)
    for (unsigned i = 0; i < n; i++)
      {
	bool drop = (c < u - 1 && lvx_doloop_end_p (seq[i]));

	newidx[(unsigned) c * n + i] = drop ? -1 : nkept++;
	if (drop)
	  {
	    if (ndrop_out != NULL)
	      (*ndrop_out)++;
	    continue;
	  }
	useq.safe_push (seq[i]);
	uheight.safe_push (0);
	uexit.safe_push (c == u - 1 ? exitlive[i] : false);
      }
  for (unsigned a = 0; a < arcs.length (); a++)
    for (int c = 0; c < u; c++)
      {
	struct lms_arc e = arcs[a];
	HOST_WIDE_INT t = (HOST_WIDE_INT) c + e.omega;
	HOST_WIDE_INT dc, dw;
	int s, d;

	if (e.src >= n || e.dst >= n || e.omega < 0)
	  continue;
	dc = t % u, dw = t / u;
	if (rename && dw == 0 && dc != c
	    && (e.kind == LVX_ARC_REG_WAR || e.kind == LVX_ARC_REG_WAW))
	  continue;
	s = newidx[(unsigned) c * n + e.src];
	d = newidx[(unsigned) dc * n + e.dst];
	if (s < 0 || d < 0)
	  continue;
	e.src = (unsigned) s;
	e.dst = (unsigned) d;
	e.omega = dw;
	uarcs.safe_push (e);
      }

  /* THE HEIGHTS MUST BE RECOMPUTED ON THE UNFOLDED GRAPH.  Copying the
     original body's heights into every copy makes all u copies equally
     urgent to the priority function, which for a zero-slack packing is
     fatal: the retiming has just turned the loop-carried arcs into
     INTRA-body arcs from copy c to copy c + 1, so copy 3's work genuinely
     sits a chain behind copy 0's, and a priority that cannot see that
     orders them arbitrarily -- and then fails at an interval where u
     copies of the u = 1 schedule prove one exists.  A heuristic failing
     where a solution is exhibitable is a defect in what it was handed, not
     a hard instance.  */
  lms_recompute_heights (uarcs, uheight);

  memset (&udem, 0, sizeof (udem));
  for (unsigned i = 0; i < useq.length (); i++)
    lms_resources_add (&udem, useq[i]);
  ulower = MAX (u * k, (int) lvx_sched_resources_full_bundles (&udem));

  memset (&uprob, 0, sizeof (uprob));
  uprob.seq = &useq, uprob.arcs = &uarcs, uprob.height = &uheight;
  uprob.crit = &ucrit, uprob.livein = prob.livein;
  uprob.delta = lms_delta (uarcs);
  uprob.lower = ulower;
  uprob.exitlive = &uexit;
  uprob.pool = prob.pool;

  ust = eng->prepare (&uprob);
  /* Raising II is what ordinarily relieves a modulo schedule's register
     pressure -- fewer iterations in flight, so fewer names per value -- so a
     refusal that SURVIVES the whole search is evidence about which constraint
     binds, which is why each refused rung can be reported.  */
  for (int t = ulower; t <= ulower + rungs && !ufound; t++)
    {
      if (eng->schedule_at_ii (ust, t, usigma, &ubad, &upasses))
	ufound = t;
      else if (ubad != NULL && strstr (ubad, "unknown") != NULL
	       && undecided_out != NULL)
	/* UNDECIDED IS NOT INFEASIBLE, and keeping them apart is the whole
	   point of lms-rcms.cc's own `undecided' counter: "Only the first lets
	   the ladder's step up be read as a fact about the loop."  Feasibility
	   at a fixed interval is NP-complete, so past -mlms-rcms-seconds the
	   answer is UNKNOWN; a ladder that reads that as a refusal reports a
	   factor that is a LOWER BOUND wearing a decision's name.  Recorded
	   per rung and not per search, because a later rung can be decidable
	   when an earlier one was not.  */
	*undecided_out = true;
      if (!ufound && report)
	lms_dump (";; lvx cms:   UNFOLDII fn=%s loop %d u=%d"
		      " ii=%d (%.2f/iter) refused: %s\n",
		      current_function_name (), loop->num, u, t,
		      (double) t / u, ubad ? ubad : "?");
    }
  eng->finish (ust);

  if (lower_out != NULL)
    *lower_out = ulower;
  if (span_out != NULL)
    *span_out = ufound ? lms_sigma_span (usigma) : 0;
  if (why_out != NULL)
    *why_out = ubad;
  /* The schedule itself, for the caller that wants to PLAN it.  USEQ holds
     u copies of the original insn pointers, which is all
     lms_build_plan reads -- it looks for JUMP_P and otherwise works
     off the dates.  Emission needs real copies, which
     lms_unfold_build_body makes.  */
  /* safe_splice, NOT splice: splice assumes the destination already has
     room and reaches through its storage to find out, which on an empty
     auto_vec segfaults in vec::space.  */
  if (useq_out != NULL)
    useq_out->safe_splice (useq);
  if (sigma_out != NULL && ufound)
    sigma_out->safe_splice (usigma);
  /* The retimed arcs, for a caller that wants to COLOUR the unfolded schedule
     rather than only read its interval.  */
  if (uarcs_out != NULL)
    uarcs_out->safe_splice (uarcs);
  return ufound;
}

bool
lms_pipeline_loop_unfold_gain (lms_loop_ctx &ctx)
{
  auto &loop = ctx.loop;
  auto &body = ctx.body;
  auto &seq = ctx.seq;
  auto &k = ctx.k;
  auto &lower = ctx.lower;
  auto &rdem = ctx.rdem;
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
  auto &ufbasecode = ctx.ufbasecode;
  auto &ufbasecodes = ctx.ufbasecodes;
  auto &ufbuild = ctx.ufbuild;
  auto &ufbcoll = ctx.ufbcoll;
  auto &ufbforeign = ctx.ufbforeign;
  auto &ufbwhy = ctx.ufbwhy;
  auto &ubind_name = ctx.ubind_name;
  auto &ulsu = ctx.ulsu;

  /* WOULD UNROLLING LOWER THE II PER ITERATION?
     MEASUREMENT ONLY: this decides nothing, it sizes the opportunity.

     THE ONE REASON UNROLLING CAN HELP A MODULO SCHEDULE is that ResMII is a
     CEILING.  A resource with demand d and availability a bounds II at
     ceil (d / a), and when a does not divide d that ceiling wastes
     a * ceil (d/a) - d slots in every single cycle of every iteration,
     for ever.  Unrolling u times amortises the one rounding over u
     iterations: the bound becomes ceil (u*d / a) and the cost per iteration
     ceil (u*d / a) / u, which falls towards d / a.  A loop demanding 3 LSU
     of 2 pays 2 cycles per iteration and 3 per two iterations, so unrolling
     by two buys a cycle in four -- 25%, from nothing but arithmetic.

     AND THE ONE REASON IT CANNOT is that RecMII is NOT a ceiling of that
     kind.  Unrolling u times multiplies a recurrence circuit's latency by u
     and its distance in unrolled iterations stays 1, so RecMII (u) = u *
     RecMII and the cost per iteration is unchanged.  Nothing is amortised
     because nothing was rounded.

     Both facts fall out of ONE comparison and need no special case, which is
     why it is written this way:

         gain (u) = u * MII (1) - MII (u),   MII (u) = max (u*k, ResMII (u))

     A recurrence-bound loop has MII (1) = k, so u * MII (1) = u*k <= MII (u)
     and the gain is never positive -- the test refuses it without being told
     to.  A resource-bound loop with no rounding waste has ResMII (u) = u*r
     exactly, and again no gain.  So a positive gain IS "ResMII-bound with a
     demand that is not a multiple of the availability", stated once.

     FACTORS 2 AND 4 ONLY.  Beyond that the residual peel, the
     register pressure and the code growth are paid in full while the
     amortisation is already most of the way to its limit: the sequence
     ceil (u*d/a) / u is dominated by its first step, and u = 4 reaches
     within a quarter of the d/a floor for every a this machine has (a <= 4).
     The factor must also stay a power of two for the existing kernel to
     work at all -- the preheader peels count % kunroll with a mask and takes
     count / kunroll trips with a shift, and the interference
     graph's name counts must divide it.

     THE WIDER-ACCESS CASE IS DIFFERENT IN KIND and is reported separately.
     If a unit-stride access steps by exactly its own width, then u
     consecutive iterations touch u CONTIGUOUS elements, and the unrolled
     body can issue one access of u * width instead of u accesses: 2 x 64 ->
     128 (ld/sd -> lq/sq), 2 x 128 -> 256 (lq/sq -> lo/so).  That removes
     u - 1 LSU slots per access per u iterations, which is a second,
     multiplicative reduction on top of the rounding one -- but only where
     the LSU class is what binds ResMII, since removing demand from a counter
     that is not the maximum buys nothing.  So UCOAL is reported beside the
     binding resource, and UWIDE is what the coalescing alone would take off
     the binding counter.

     WHAT THIS DELIBERATELY DOES NOT CLAIM.  Alignment: the peel aligns the
     TRIP COUNT, not the address, so a 2 x 64 -> 128 coalesce needs the base
     to be 16-byte aligned and this does not know that.  So UCOAL counts
     accesses whose STRIDE permits coalescing and says nothing about whether
     the wider form is legal on the actual pointer.  It is an upper bound on
     the opportunity, which is the honest direction for a figure that exists
     to decide whether to build the transformation.  */
  /* CAN THE COPIES BE FORMED AT ALL?  The first question codegen asks
     that the gain does not: copy j of an unrolled body reads its
     addresses at off + j * step, and that displacement has to fit the
     signed-10-bit field or the copy costs an IMMX syllable the factor
     was not chosen with.  UFITS counts the references whose every copy
     fits; UFITSNO the ones where some copy does not; UFITSUNK the
     references with no affine address to judge, which codegen would have
     to leave to a base-register adjustment instead.  */
  /* WHAT THE MATERIALISER WOULD DO.  Asked inside the gain-test block, where
     the memory IVs it needs already exist and where the loop's single block
     and doloop latch still answer -- both stop answering once the pipeline is
     emitted.  apply=false: this counts and changes nothing.  */
  /* Whether the guard's invariant bound could be emitted, and the step it would
     scale by.  Asked here with apply=false, where the loop's blocks and its
     counter still answer.  */
  /* A HARD REGISTER FOR THE GUARD'S INVARIANT BOUND, asked of the loop rather
     than inferred from a colouring.  A colouring says the kernel leaves
     registers free; an emitter needs the stronger answer -- WHICH register --
     and lms_free_hard_reg already gives it, accounting for live-in and
     live-out across every block of the loop, every def and use in it, the
     fixed and global registers, mode validity and multi-register clashes.

     ONE is enough.  `limit = iv_start + count * step' is loop-invariant
     and must survive the schedule, so it is chosen here; the per-trip
     difference `t = limit - iv', which the per-copy compares test against
     the constants j * step, is an ordinary body value the scheduler
     allocates like any other.  Captured with the rest: the walk reads the
     loop's blocks, which stop being the loop's blocks once the pipeline is
     emitted.

     AND THE ENTRY BLOCK TOO.  The bound is written in the loop's entry
     block, right after the counter's initialisation (lms_unfold_emit_limit),
     not at its end -- so a register free in the loop can still be live
     across that point, defined above it and read below it.  bicg's inlined
     init_array is the case: r9 held `i * 8' for the store of r[i] that
     follows the counter set, the bound took r9, the slld became dead and
     r[i] went to a wild address.  Every register the entry block mentions,
     and its live-out, is therefore taken as well.

     READ FROM THE RTL, NOT FROM DF.  The entry block can be one this pass
     created (lms_loop_entry_block walks up past empty blocks), which has no
     dataflow record: df_get_live_out on it was a null bitmap and an ICE in
     symm's init_array, and its insns may have no df_insn_info either.  The
     insns are walked for hard registers directly; a live-out that is not
     available declines the register rather than guessing -- the unfold then
     reports no-register and does not apply.  */
  {
    HARD_REG_SET etaken;
    basic_block eb = lms_loop_entry_block (loop);
    bool known = (eb != NULL);

    CLEAR_HARD_REG_SET (etaken);
    if (eb)
      {
	rtx_insn *insn;
	unsigned idx = (unsigned) eb->index;
	bool have = (df_live
		     ? df_live_get_bb_info (idx) != NULL
		     : df_lr_get_bb_info (idx) != NULL);
	bitmap lo = have ? df_get_live_out (eb) : NULL;

	if (lo == NULL)
	  known = false;
	else
	  {
	    bitmap_iterator bi;
	    unsigned r;

	    EXECUTE_IF_SET_IN_BITMAP (lo, 0, r, bi)
	      if (r < FIRST_PSEUDO_REGISTER)
		SET_HARD_REG_BIT (etaken, r);
	  }
	FOR_BB_INSNS (eb, insn)
	  if (INSN_P (insn))
	    {
	      subrtx_iterator::array_type array;

	      FOR_EACH_SUBRTX (iter, array, PATTERN (insn), NONCONST)
		if (REG_P (*iter) && HARD_REGISTER_P (*iter))
		  add_to_hard_reg_set (&etaken, GET_MODE (*iter),
				       REGNO (*iter));
	      /* A call below the bound would clobber it.  */
	      if (CALL_P (insn))
		etaken |= insn_callee_abi (insn).full_reg_clobbers ();
	    }
      }
    ubndreg = known ? lms_free_hard_reg (loop, body, Pmode, &etaken) : -1;
  }
  /* WHAT the non-IV bases actually are, by RTL code.  Whether the
     offending sub-expression is a scaled add leaves most of them
     unidentified; the code is already recorded per reference, so naming
     them costs a histogram and not another analysis.  */
  memset (ufbasecode, 0, sizeof (ufbasecode));
  strcpy (ufbasecodes, "none");
  /* The copies BUILT, not predicted.  UFBUILD is the instruction
     count of the built body, UFBCOLL the base registers whose increments were
     collapsed into one, UFBFOREIGN the bases left replicated because something
     other than a rewritten reference reads them, and UFBWHY the first check
     that failed.  */
  {
    unsigned rate = (unsigned) lvx_sched_issue_rate ();

    /* Which counter attains ResMII at u = 1.  The issue rate takes part: it
       bounds the bundle the same way and rounds the same way, and a body of
       9 instructions against a rate of 8 is exactly the 2-for-1 case.  */
    const char *bind = "none";
    unsigned bindmax = 0;
    if (rate > 0 && rdem.ninsns_count > 0)
      {
	bindmax = (rdem.ninsns_count + rate - 1) / rate;
	bind = "issue";
      }
#define LMS_UBIND(R)						\
    {									\
      unsigned avail = lvx_issue_availability.R;			\
      if (avail > 0 && rdem.R##_count > 0)				\
	{								\
	  unsigned need = (rdem.R##_count + avail - 1) / avail;	\
	  if (need > bindmax)						\
	    bindmax = need, bind = #R;					\
	}								\
    }
    LVX_ISSUE_RESOURCES (LMS_UBIND)
#undef LMS_UBIND
    ulsu = (!strcmp (bind, "lsu") || !strcmp (bind, "memw"));
    ubind_name = bind;

    /* gain (u) = u * MII (1) - MII (u), over the two admissible factors. */
    int best_mii = 0;
    for (int u = 2; u <= 4; u <<= 1)
      {
	/* ONE SPELLING OF THE SCALED CEILING:
	   lvx_sched_resources_full_bundles_at does the rounding, rather
	   than a second copy of its macro loop here -- the whole
	   comparison IS the rounding.  */
	unsigned resmii = lvx_sched_resources_full_bundles_at (&rdem,
							       (unsigned) u);
	int mii_u = MAX (u * k, (int) resmii);
	int gain = u * lower - mii_u;

	/* COMPARED PER ITERATION, not per unrolled trip.  MII(u)/u is the
	   throughput, and a factor of 4 saving two cycles per four
	   iterations is worth exactly what a factor of 2 saving one per
	   two is -- while costing twice the code, twice the live ranges
	   and a longer residual peel.  Comparing the absolute gain instead
	   would make 4 win every such tie.  Cross-multiplied to stay in
	   integers: MII(a)/a < MII(b)/b is MII(a) * b < MII(b) * a.  Ties
	   go to the SMALLER factor, so the comparison is strict and 2 is
	   tried first.  */
	if (gain > 0
	    && (uroll == 1 || mii_u * uroll < best_mii * u))
	  ugain = gain, uroll = u, best_mii = mii_u;
      }

    /* -mlms-unfold-force NAMES THE FACTOR HERE TOO, and not only at the
       ladder.  UROLL is the gain test's prediction, and the body build below
       runs only for `uroll > 1' -- so forcing the ladder alone leaves the
       body unbuilt, ufbwhy at `notrun', and the apply refusing with
       ufactorwhy=body.  That is a profitability gate reached through a
       different door, and an experiment forcing past the first has to pass
       this one as well or it measures nothing.  UGAIN is deliberately left
       alone: it is the measurement, and a forced run should still report
       that the gain was zero.  */
    if (lms_unfold_force && uroll == 1)
      uroll = (int) lms_unfold_force;

    /* The accesses a unit stride would let the unrolled body widen, and what
       that takes off the LSU counter at the chosen factor.  Only meaningful
       when the LSU class binds, which is why it is reported with ULSU.  */
    if (uroll > 1 || ulsu)
      {
	auto_vec<lvx_mem_iv> uivs;
	lms_collect_mem_ivs (loop, seq, uivs);
	for (unsigned i = 0; i < seq.length () && i < uivs.length (); i++)
	  {
	    const struct lvx_mem_iv *iv = &uivs[i];
	    int u = MAX (uroll, 2);

	    if (!iv->valid || iv->size <= 0)
	      continue;
	    /* Unit stride in units of the access itself: u iterations then
	       touch u * size CONTIGUOUS bytes.  A negative step is the same
	       run walked downwards and coalesces identically.  */
	    if (iv->step != iv->size && iv->step != -iv->size)
	      continue;
	    /* The wider form has to exist: 128- and 256-bit accesses do,
	       anything else does not.  */
	    HOST_WIDE_INT wide = iv->size * u;
	    if (wide != 16 && wide != 32)
	      continue;
	    ucoal++;
	    uwide += u - 1;	/* LSU slots removed per u iterations */
	  }

	/* The displacement question, over the same references.  Asked for
	   every memory reference and not only the coalescable ones, because
	   codegen has to form EVERY copy and not just the ones that merge.  */
	for (unsigned i = 0; i < seq.length () && i < uivs.length (); i++)
	  {
	    const struct lvx_mem_iv *iv = &uivs[i];
	    int u = MAX (uroll, 2);
	    bool fits = true;

	    if (!lvx_mem_read_insn_p (seq[i])
		&& !lvx_mem_write_insn_p (seq[i]))
	      continue;
	    if (!iv->valid)
	      {
		ufitsunk++;
		continue;
	      }
	    for (int c = 1; c < u; c++)
	      {
		HOST_WIDE_INT d = iv->off + (HOST_WIDE_INT) c * iv->step;
		if (d < -512 || d > 511)
		  { fits = false; break; }
	      }
	    if (fits)
	      ufits++;
	    else
	      ufitsno++;
	  }

	/* WHY the unresolved ones are unresolved.  The address-shape bucket
	   carries the RTL code, because `(plus (reg) (reg))' is reachable by
	   adjusting the base register per copy while a SYMBOL_REF or an
	   auto-increment is not, and the two want different codegen.  */
	for (unsigned i = 0; i < seq.length () && i < uivs.length (); i++)
	  {
	    if (!lvx_mem_read_insn_p (seq[i])
		&& !lvx_mem_write_insn_p (seq[i]))
	      continue;
	    if (uivs[i].valid)
	      continue;
	    switch (uivs[i].why)
	      {
	      case lvx_mem_iv::MEM_IV_NO_MEM:        ufwhy_nomem++; break;
	      case lvx_mem_iv::MEM_IV_TWO_MEMS:      ufwhy_two++; break;
	      case lvx_mem_iv::MEM_IV_SIZE_UNKNOWN:  ufwhy_size++; break;
	      case lvx_mem_iv::MEM_IV_BASE_NOT_IV:
		ufwhy_base++;
		if (uivs[i].addr_code == (int) MULT
		    || uivs[i].addr_code == (int) ASHIFT)
		  ufwhy_base_scaled++;
		if (IN_RANGE (uivs[i].addr_code, 0, NUM_RTX_CODE - 1))
		  ufbasecode[uivs[i].addr_code]++;
		break;
	      case lvx_mem_iv::MEM_IV_ADDR_SHAPE:
		ufwhy_addr++;
		if (uivs[i].addr_code == (int) PLUS)
		  ufwhy_addr_plus++;
		break;
	      default: break;
	      }
	  }

	{
	  size_t off = 0;

	  for (int c = 0; c < NUM_RTX_CODE; c++)
	    if (ufbasecode[c] > 0 && off + 32 < sizeof (ufbasecodes))
	      off += snprintf (ufbasecodes + off, sizeof (ufbasecodes) - off,
			       "%s%s:%d", off ? "," : "",
			       GET_RTX_NAME ((enum rtx_code) c), ufbasecode[c]);
	  if (off == 0)
	    strcpy (ufbasecodes, "none");
	}

	if (uroll > 1)
	  {
	    lms_unfold_materialise (loop, body, seq, uivs, uroll, false,
					&umins, &umdels, &umwhy);
	    lms_unfold_emit_limit (loop, body, seq, uivs, ubndreg, false,
				       &ulimstep, &ulimwhy);
	    lms_unfold_round_up (loop, body, uroll, false, &uroundwhy);
	    /* WHICH register the collapsed base IS, so the question of whether
	       modulo expansion renames it can be answered against the rename
	       map rather than reasoned about.  */
	    for (unsigned z = 0; z < uivs.length (); z++)
	      if (uivs[z].valid && uivs[z].sym != NULL_RTX
		  && REG_P (uivs[z].sym))
		{ ubasereg = (int) REGNO (uivs[z].sym); break; }
	  }

	/* BUILD THE COPIES.  Only for a payer: a loop the gain test declined
	   has no factor to build at, and building u copies of a body the
	   unfold will never touch costs RTL for nothing.  ON by default, with
	   -mno-lms-unfold-build as the control: this is the only part of the
	   unfold's analysis that ALLOCATES RTL rather than reading it, so
	   `assembly identical with and without' has to be checkable from one
	   compiler rather than argued from the fact that nothing is inserted.  */
	if (lms_unfold_build && uroll > 1)
	  {
	    auto_vec<rtx_insn *> ubody;

	    if (lms_unfold_build_body (seq, uivs, uroll, &ubody,
					   &ufbcoll, &ufbforeign, &ufbwhy,
					   lms_unfold_build))
	      ufbuild = (int) ubody.length ();
	  }
      }
  }

  return true;
}

bool
lms_pipeline_loop_unfold (lms_loop_ctx &ctx)
{
  auto &loop = ctx.loop;
  auto &body = ctx.body;
  auto &seq = ctx.seq;
  auto &arcs = ctx.arcs;
  auto &dropped_safelen = ctx.dropped_safelen;
  auto &r = ctx.r;
  auto &k = ctx.k;
  auto &uroll = ctx.uroll;
  auto &ugain = ctx.ugain;
  auto &ubndreg = ctx.ubndreg;
  auto &ufbwhy = ctx.ufbwhy;
  auto &found = ctx.found;
  auto &eng = ctx.eng;
  auto &prob = ctx.prob;
  auto &exitlive = ctx.exitlive;
  auto &uguardwhy = ctx.uguardwhy;
  auto &uguardok = ctx.uguardok;
  auto &ltunref = ctx.ltunref;
  auto &ufii = ctx.ufii;
  auto &ufiir = ctx.ufiir;
  auto &ufu = ctx.ufu;
  auto &ufspan = ctx.ufspan;
  auto &ufrspan = ctx.ufrspan;
  auto &ufiiwhy = ctx.ufiiwhy;
  auto &ufiirwhy = ctx.ufiirwhy;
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
  auto &uplankun = ctx.uplankun;
  auto &uladundec = ctx.uladundec;
  auto &ufreeu = ctx.ufreeu;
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

  /* WHAT WOULD UNFOLDING ACTUALLY BUY?  MEASUREMENT ONLY -- it schedules a
     graph it never emits.

     `unroll=' above predicts from the BOUND: it says MII(u)/u < MII(1), and a
     bound is not a schedule.  This answers the question the bound cannot, by
     handing the REAL engine a graph over u iterations and reading back the
     interval it reaches.  The comparison is II(u)/u against the II this loop
     actually got, both from the same scheduler.

     THE UNFOLD.  Node (i, c) is instruction i of copy c, 0 <= c < u.  An arc i
     -> j at distance w becomes, out of copy c, an arc to copy (c + w) mod u at
     distance (c + w) / u -- the standard retiming of a cyclic graph by u, and
     the reason u must divide nothing in particular: every arc lands somewhere.
     A distance of one becomes an INTRA-BODY arc for u - 1 of the u copies and
     keeps distance one only where it wraps, which is exactly the freedom
     unfolding exists to create.

     WHY IT IS MEASURED TWICE, and this is the whole difficulty of doing this
     AFTER register allocation.  Post-RA the u copies name the same hard
     registers, so copy c + 1's write to r5 collides with copy c's read of it.
     Those collisions are already in the graph as REG_WAR and REG_WAW arcs at
     distance one, and the retiming above faithfully turns them into
     distance-zero arcs BETWEEN copies -- which serialises the copies and makes
     the unfold buy nothing at all.  That is not a modelling artefact, it is
     what the hardware would do to un-renamed code.  So:

       ufii   keeps them: what unfolding alone achieves, with no renaming.
       ufiir  drops the inter-copy ones: what unfolding achieves if modulo
              variable expansion renames across copies as well as across
              stages, which is the transformation the codegen would need.

     The pair brackets the answer, and the gap between them IS the cost of the
     renaming work.  Dropping an arc is sound only as a measurement: an engine
     handed ufiir's graph and asked to EMIT would produce code in which copy c
     + 1 clobbers a value copy c still wants.  Hence no emission here.

     THE REGISTER POOL IS MODELLED.  schedule_at_ii colours the kernel's live
     ranges against the real 64 hard registers less the reserved ones
     (lms_lrange_reserved over livein) and refuses the II outright when
     they do not fit -- and it builds those ranges by POSITION in the sequence,
     so the u copies each open their own range on the same hard register, which
     is exactly the post-RA truth.  So ufii/ufiir are not optimistic about
     pressure: they are intervals at which the unfolded kernel was actually
     coloured.

     In practice the anti-dependences this probe measures seldom bind, and
     a refused unfold comes back "kernel not colourable" rather than
     "ladder exhausted": REGISTER-limited, not packing-limited and not
     anti-dependence-limited.  */
  /* THE REGISTERS RESERVED ONLY BECAUSE THEY PASS THROUGH.  MEASUREMENT ONLY.

     lms_lrange_reserved excludes from the pool, besides the fixed ones and
     the call-saved ones this function never touches, EVERY register live into
     the loop header -- unconditionally, with no test for whether the body
     mentions it.  Such a register holds a value some consumer after the loop
     still wants, so the kernel may not use it as scratch, and nothing saves it
     anywhere: it is simply unavailable.

     But a register the body NEVER REFERENCES could be made available for one
     store and one load OUTSIDE the loop -- spill it in the preheader, reload
     it in the epilogue -- which a pipelined loop amortises over its whole trip
     count.  LTUNREF counts exactly those: live into the header, not fixed, and
     not mentioned by any instruction of the body.  It is the headroom that
     save-and-restore would hand the colouring, and it is reported because
     `kernel not colourable' is the commonest refusal and the pool it is
     measured against can be little over half the file.

     Not implemented, only sized.  Doing it means emitting the save and the
     restore, and proving the restore dominates every exit -- a loop with
     an early exit has more than one place to put it.  */
  {
    HARD_REG_SET touched;

    CLEAR_HARD_REG_SET (touched);
    for (unsigned i = 0; i < seq.length (); i++)
      {
	df_ref r;
	FOR_EACH_INSN_DEF (r, seq[i])
	  if (DF_REF_REGNO (r) < FIRST_PSEUDO_REGISTER)
	    SET_HARD_REG_BIT (touched, DF_REF_REGNO (r));
	FOR_EACH_INSN_USE (r, seq[i])
	  if (DF_REF_REGNO (r) < FIRST_PSEUDO_REGISTER)
	    SET_HARD_REG_BIT (touched, DF_REF_REGNO (r));
      }
    if (prob.livein)
      {
	bitmap_iterator bi;
	unsigned r;

	EXECUTE_IF_SET_IN_BITMAP (prob.livein, 0, r, bi)
	  if (r < FIRST_PSEUDO_REGISTER
	      && !TEST_HARD_REG_BIT (fixed_reg_set, r)
	      && !TEST_HARD_REG_BIT (touched, r))
	    ltunref++;
      }
  }

  /* THE UNFOLDED SCHEDULE'S SPAN, the code-growth half of the question.
     The interval alone says what unfolding BUYS; the span says what it
     COSTS, because modulo variable expansion replicates the kernel once
     per name and a value needs ceil (span / II) of them.  Unfolding moves
     both terms -- II up by about u, span up by the stagger between copies
     -- so the stage count cannot be inferred from either one.  */
  /* WHY a ladder came back empty.  Without this the probe reports a bare
     zero, which is indistinguishable between a hard packing, a pressure
     refusal and a bug in the unfold itself.  */
  /* THE ASCENDING LADDER.  ULADU is the factor it would choose and ULADII the
     interval reached there; ULAD1/2/4 are the intervals each rung reached, 0
     where a rung was not tried or was refused; ULADWHY says why it stopped
     climbing.  */
  /* Whether the chosen schedule can be turned into a plan -- the emitter's
     input, so a refusal here is a refusal to emit.  */
  /* THE FACTOR, declared with the ladder's state and ASSIGNED AS SOON AS THE
     LADDER HAS CHOSEN -- not at the stats line, which runs after emission,
     while the transformation that uses the factor must run before it.  */
  /* Whether the climb stopped on an interval the solver could not DECIDE, as
     against one it refused.  Only reachable under -mlms-engine=2.  */
  /* Registers the UNFOLDED kernel's colouring leaves free, at the factor the
     ladder chose -- the figure an IV-relative guard's affordability rests on.
     Optimistic (all-ones AVAIL), so read it as an upper bound.  */
  /* The trip count's SHAPE, which is what decides whether the trip-count
     rewrite can divide it and what the division costs.  Read-only, so it
     runs for every loop.  */
  utrip = lms_unfold_trip (loop, body, &utripn, &utripcode);
  /* THE LOOP'S EXIT EDGES, counted exactly.  PLEXEP cannot stand in for
     this: it counts non-loopback jump INSTANCES across the iterations in
     flight -- the loopback's own prologue instances among them -- so it
     cannot tell one source exit from several.  This counts edges leaving
     the loop, which is the thing the per-exit epilogue construction is
     sized by: exactly one means a counted loop whose only way out is its
     own test, and more than one means an EARLY EXIT, which a
     predicate-only unfold cannot take and this one must.  */
  for (unsigned i = 0; i < loop->num_nodes; i++)
    {
      edge xe;
      edge_iterator xei;

      FOR_EACH_EDGE (xe, xei, body[i]->succs)
	if (!flow_bb_inside_loop_p (loop, xe->dest))
	  uexits++;
    }
  /* A counter exists at loop entry, so the count can be divided whatever
     computed it -- the verdict the shape is only a refinement of.  */
  utripdiv = (strcmp (utrip, "const") == 0 || strcmp (utrip, "reg") == 0 || strcmp (utrip, "expr") == 0 || strcmp (utrip, "noinit") == 0);
  /* WHAT THE TRIP-COUNT REWRITE WOULD DO, ASKED HERE AND NOT AT THE DUMP.  By
     the dump the PIPELINE HAS BEEN EMITTED and has taken over the source
     body's blocks (plan.blocks_reused), so a walk there no longer finds the
     latch it is looking for and answers `nocounter' or `noentry' where the
     gate says `ok'.  Both this and lms_unfold_trip read the loop through
     lvx_hwloop_pattern_reg, which only answers while the source body is still
     the body.

     The consequence for the emitter is the useful half: THE REWRITE MUST
     RUN BEFORE EMISSION.  It is asked with apply=false, so this is still a
     measurement.  */
  /* THE BODY'S BLOCK COUNT, CAPTURED HERE FOR THE SAME REASON.  Read at
     the dump it comes back 0 on most loops: by then the pipeline has been
     emitted and the loop structure is gone.  The rule is general -- THE
     STATS LINE RUNS AFTER EMISSION, so anything it prints about the loop
     as a loop has to be captured before, and only values that are still
     meaningful afterwards may be read there.  */
  unodes = (int) loop->num_nodes;
  /* HOW MANY OF THE GUARD'S u + 1 REGISTERS ARE ACTUALLY AVAILABLE.  Only
     the bound is loop-invariant, but the per-trip difference and the
     per-copy predicates are values too, and post-reload a value needs a
     hard register at the moment it is created -- the pipeliner RENAMES
     values into the pool, it does not conjure registers for new ones.  So
     the guard costs u + 1: three at u = 2, five at u = 4.  */
  {
    HARD_REG_SET got;
    int want = (uroll > 1 ? uroll + 1 : 0);

    CLEAR_HARD_REG_SET (got);
    for (int q = 0; q < want; q++)
      {
	int r = lms_free_hard_reg (loop, body, Pmode, &got);

	if (r < 0)
	  break;
	SET_HARD_REG_BIT (got, r);
	uguardregs++;
      }
  }

  if (lms_unfold_ladder)
    lms_unfold_divide_trip (loop, body, 2, false, &utwas, &utnow,
				&utdivwhy);
  /* THE MODELLED PROBE IS GONE.  It scheduled a graph over `unroll'
     iterations and reported the interval and stage count it reached, which
     is how the unfold was shown to be worth building (11.5 per cent of
     interval on the corpus) and how its code growth was measured.  The
     ladder answers the same question for real, by scheduling each rung and
     keeping the one that pays, so the estimate has nothing left to
     estimate.  */
  /* THE ASCENDING LADDER.  The gain test predicts a factor from BOUNDS --
     `gain (u) = u * MII (1) - MII (u)' -- and the probe then asks the engine
     what it reaches at that one factor.  This asks the engine at each factor
     in turn and keeps the cheapest, which is a different thing in three ways
     that matter.

     IT CLIMBS RATHER THAN PREDICTS.  u = 1 is scheduled and allocated anyway,
     so the first rung is free; 2 is tried only if 1 reached its bound and
     there is a rounding to divide, and 4 only if 2 did as well.  A rung above
     its own bound says the PACKING binds rather than the rounding, and
     dividing a rounding that is no longer what costs buys nothing.  That gate
     prunes little -- nearly every payer reaches the bound at u = 1 -- so it is
     worth having because it is free, not because it filters.

     IT CANNOT END WITH NOTHING.  Climbing keeps the last rung that worked, so
     the pressure fallback -- not colourable at u even after borrowing, try a
     smaller u -- needs no backtracking and has no path that runs out of rungs
     holding no schedule.  A descending ladder needs that path; this cannot
     reach it.  Pressure is what binds in practice (a refusal reads `kernel not
     colourable', not `ladder exhausted'), so this is the fallback that
     matters.

     IT SELECTS ON ACHIEVED COST PER ORIGINAL ITERATION, `II (u) / u', not on
     the largest u that fits -- the same per-iteration comparison the gain test
     makes, moved from bounds onto schedules.  That also makes the predictive
     model's accuracy stop mattering: it underestimates for a loop whose
     induction variables collapse, since MII (u) is computed on u times the
     original demand while the built body carries fewer instructions than that,
     and a ladder that re-measures does not care.  The gain test is demoted
     from a gate to the thing that says a rounding exists at all.

     The ladder only chooses: the factor is reported here and applied
     below, once the gate on the trip count and the guard admits it.  */
  if (lms_unfold_ladder && found > 0)
    {
      double best = (double) found;
      /* THE GATE IS THE BOUNDS, NOT THE ENGINE.  Whether unfolding can help is
	 a property of the bounds alone.  ResMII = max_r ceil (d_r / a_r) is a
	 CEILING, and unrolling amortises it (ceil (u d_r / a_r) / u -> d_r /
	 a_r), while RecMII (u) is exactly u RecMII -- so the opportunity
	 exists iff ResMII > RecMII and that ceiling has slack, both read off
	 the demand vector before any scheduler runs.

	 Gating on whether the engine reached the bound at u = 1 would make
	 WHICH LOOPS GET UNFOLDED depend on the heuristic: a cycle the engine
	 leaves on the table at u = 1 is the engine's defect, not the loop's,
	 and the rounding may still be there to divide.  It would also make the
	 gate engine-specific, since two engines reach the bound on different
	 sets of loops.

	 So: THE GATE IS BOUNDS-ONLY and the SELECTION is achieved II (u) /
	 u.  Scheduling each rung still earns its place -- it makes the
	 chosen factor a measurement rather than a prediction, and it is
	 what supplies the register-pressure fallback -- but it does not
	 decide whether to look.  UGAIN > 0 is `u * MII (1) > MII (u)',
	 which already implies ResMII > RecMII (a recurrence-bound loop has
	 MII (u) = u MII (1) and so gain 0); R > K is kept beside it
	 because the implication is worth stating where the gate is read
	 rather than inferred from it.  */
      /* -mlms-unfold-force CLIMBS PAST THE PROFITABILITY GATE AND NOTHING
	 ELSE.  The gain test is what makes a multi-exit loop unreachable
	 here: the branch-ordering rule gives a body with J jumps a circuit of
	 J arcs at theta 1 closing with omega 1, so RecMII >= J, and a
	 recurrence-bound loop has MII (u) = u * MII (1) and gain 0.  Measured
	 on 470 loops, 27 of 27 with a data exit were recurrence-bound and not
	 one could climb.  So the combination `unfolded body with an early
	 exit' cannot arise by default, and an experiment that wants to
	 exercise it has to say so.  Every correctness gate below is left
	 standing -- the surplus guard, the safelen window, the body build and
	 the plan -- because forcing past one of those would not test the
	 combination, it would only miscompile.  */
      bool climb = (lms_unfold_force ? true : (ugain > 0 && r > k));
      /* THE BEST RUNG THE TRIP COUNT ADMITS.  A rung needs the surplus
	 guard unless a constant trip is a multiple of it, and the guard can
	 be refused outright (a value live at the exit, an instruction with
	 no GUARD form) -- decided on this body before the ladder, as
	 UGUARDOK.  Selecting on II (u) / u alone chose u = 4 for trips of
	 22, 42 and 30 (PolyBench 2mm, atax, gramschmidt), the apply then
	 declined it for the guard, and the loop ran at u = 1 although u = 2
	 divides every one of them and needs no guard at all.  So the
	 admissible rung is tracked beside the best one and preferred; when
	 none is, the best stands, and the apply's refusal names why.  */
      bool uconstl = (strcmp (utrip, "const") == 0);
      double abest = (double) found;
      int aladu = 1, aladii = found;

      uladu = 1, uladii = found, ulad1 = found;
      uladwhy = (ugain <= 0 ? "no-rounding"
		 : r <= k ? "recurrence-bound" : "climbed");
      for (int u = 2; u <= 4 && climb; u *= 2)
	{
	  int ulower = 0, uspan = 0, ii;
	  const char *why = NULL;
	  bool rung_undecided = false;

	  if (seq.length () * (unsigned) u > 4096)
	    { uladwhy = "body-too-large"; break; }
	  rung_undecided = false;
	  ii = lms_unfold_at (loop, seq, arcs, exitlive, prob, eng, k, u,
				  false, 8, &ulower, &uspan, &why, false,
				  NULL, NULL, &rung_undecided);
	  if (u == 2)
	    ulad2 = ii;
	  else
	    ulad4 = ii;
	  if (ii == 0)
	    {
	      /* A rung the solver could not decide is not a rung that refused.
		 The climb still stops -- there is no schedule to select -- but
		 the factor reported is then a LOWER BOUND on what the unfold
		 could choose, and the dump has to be able to tell the two
		 apart or the figure is an upper bound wearing a minimum's
		 name.  */
	      uladundec = rung_undecided;
	      uladwhy = (rung_undecided ? "solver-undecided"
			 : why ? why : "refused");
	      break;
	    }
	  /* THE DROPPED SAFELEN IS IN ORIGINAL ITERATIONS, AND UNFOLDING
	     WIDENS THE WINDOW IN THOSE UNITS.  Acceptance carries a dropped
	     safelen when the original scan proved independence only out to
	     LMS_MAX_DELTA, and clears the schedule on `dropped_safelen >=
	     nstageslat' -- nstages of the UNFOLDED schedule is ceil (uspan /
	     ii) UNFOLDED iterations, each of them u original ones, so the
	     window to clear is u * ufns and not ufns.  Getting this wrong is
	     unsound in the quiet direction: the schedule would overlap
	     iterations further apart than anything proved they may be.

	     AND IT IS LIVE, not latent: this check does refuse rungs.  The
	     dump's `safelen=' field is loop->safelen, the ivdep
	     annotation, which is NOT this quantity; `dropsl=' is, because
	     a soundness condition that nothing prints is a soundness
	     condition nobody can check.  */
	  if (dropped_safelen > 0)
	    {
	      int ufns = (uspan + ii - 1) / ii;

	      if (dropped_safelen < (HOST_WIDE_INT) u * ufns)
		{ uladwhy = "safelen-window"; break; }
	    }
	  if ((double) ii / u < best)
	    best = (double) ii / u, uladu = u, uladii = ii;
	  if ((uguardok || (uconstl && utripn > 0 && utripn % u == 0))
	      && ((double) ii / u < abest
		  /* Forced: take the requested rung on the strength of its
		     having scheduled at all.  Selecting on cost would leave
		     u = 1 for exactly the loops this exists to reach, since
		     ii (u) / u is ii (1) for a recurrence-bound one.  */
		  || (lms_unfold_force && u == (int) lms_unfold_force)))
	    abest = (double) ii / u, aladu = u, aladii = ii;
	  /* AND THE NEXT RUNG IS GATED THE SAME WAY, for the same reason: that
	     this rung's schedule sat above its own bound is a fact about the
	     engine at this factor, not about whether a larger factor still has
	     a ceiling to amortise.  The bound-side question is whether the gain
	     test still shows slack at 2u, which is what it was asked for 2 and
	     4 before the climb began.  */
	  climb = (u < 4);
	}
      if (aladu > 1 && aladu != uladu)
	{
	  lms_dump (";; lvx cms: fn=%s loop %d LADDER u=%d needs the guard"
			" (%s) and trip " HOST_WIDE_INT_PRINT_DEC
			" leaves a surplus: u=%d instead\n",
			current_function_name (), loop->num, uladu,
			uguardwhy, utripn, aladu);
	  uladu = aladu, uladii = aladii, best = abest;
	}
      /* CAN THE CHOSEN SCHEDULE BE PLANNED?  The question
	 lms_unfold_build_body asks of the BODY, asked of the SCHEDULE, and
	 it is the emitter's actual input: lms_emit_pipeline consumes the
	 slots and nodes lms_build_plan produces, and build_plan is pure
	 data -- seq, sigma, ii, kunroll, nstages -- with no CFG in it, so the
	 unfolded schedule can be planned without any surgery.  If it cannot be
	 planned there is nothing to emit however well the body builds.

	 KUNROLL IS A MODEL HERE AND NOT A MEASUREMENT, which bounds what this
	 answers.  The unfolded kernel's modulo-variable-expansion factor would
	 have to come from running MVE on the unfolded graph; next_pow2 of the
	 unfolded stage count is a stand-in whose direction of error is
	 unknown.  So read a refusal as real and an acceptance as "at this
	 factor".

	 THE SURPLUS LATCH TESTS MUST BE GONE FIRST.  A correct unfold
	 tests the loop ONCE per unfolded iteration, so copies 0 . u-2 have
	 their latch test DELETED rather than retargeted -- which
	 lms_unfold_at does.  Were USEQ u copies of the whole body it
	 would hold u copies of the LATCH JUMP, build_plan would take the
	 last as the loopback and treat the other u - 1 as early exits --
	 once per stage each -- and a single-exit loop would report a dozen
	 exit epilogues, inflating the slot and block counts with tests
	 that do not exist.  */
      if (uladu > 1)
	{
	  auto_vec<rtx_insn *> pseq;
	  auto_vec<int> psigma;
	  auto_vec<lms_arc> parcs;
	  int plower = 0, pspan = 0;
	  const char *pwhy = NULL;
	  int pii = lms_unfold_at (loop, seq, arcs, exitlive, prob, eng, k,
				       uladu, false, 8, &plower, &pspan, &pwhy,
				       false, &pseq, &psigma, NULL, NULL,
				       &parcs);

	  if (pii > 0 && !psigma.is_empty ())
	    {
	      struct lms_plan upl;
	      int uns = (pspan + pii - 1) / pii;
	      int ukun = 1;

	      while (ukun < uns)
		ukun *= 2;
	      lms_build_plan (pseq, psigma, pii, ukun, uns,
				  loop->num_nodes, &upl);

	      /* AND COLOUR IT, because the headroom question is about the
		 UNFOLDED kernel and nothing else answers it.  The post-unfold
		 re-analysis reports igfree only for loops the emitter actually
		 unfolds, so measuring there asks the question of exactly the
		 loops that do not pose it: a loop that would USE an
		 IV-relative guard cannot afford the guard until it exists and
		 cannot have it until it is afforded.  Colouring the ladder's
		 own unfolded schedule breaks that circle -- it is built for
		 every payer whatever the emitter later does with it.

		 The same sequence as the kernel assignment below:
		 collect_values then colour, with AVAIL all-ones as the II
		 search's own call passes it.  That makes UFREE the
		 OPTIMISTIC headroom -- an upper bound on what is spare,
		 which is the right direction for a refusal and the wrong
		 one for a promise.  */
	      {
		auto_vec<int> ud, ul, ug, un, ue, uo, ur, uuf;
		auto_vec<int> uav, uan, uar;
		int unn, une, umsq, uspill, uper, ukun2, umaxreg = -1;
		int upin, upinfail;

		/* The UNFOLDED schedule's own low date, not the u = 1 one --
		   which is not in scope here anyway, being computed after this
		   block.  */
		int ulo = psigma[0];

		for (unsigned q = 1; q < psigma.length (); q++)
		  if (psigma[q] < ulo)
		    ulo = psigma[q];
		lms_collect_values (pseq, parcs, psigma, pii, ud, ul, ug,
					un, ue, &uo, &ur, &uuf);
		lms_colour (ud, ul, ug, un, ue, pii, ulo,
				&unn, &une, &umsq, &uspill, &uper, &ukun2,
				NULL, &uav, &uan, &uar, &umaxreg,
				~(unsigned HOST_WIDE_INT) 0, &ur, &uuf,
				&upin, &upinfail,
				NULL, NULL, 0, &ufreeu);
	      }
	      uplanok = upl.ok;
	      uplanwhy = upl.why ? upl.why : "?";
	      uplanslots = upl.slots;
	      uplanblocks = upl.blocks_allocated;
	      uplanexep = upl.exit_epilogues;
	      uplankun = ukun;
	    }
	  else
	    uplanwhy = "no-schedule";
	}

      lms_dump (";; lvx cms: fn=%s loop %d LADDER u=%d ii=%d"
		    " (%.2f/iter vs %.2f at u=1) rungs=%d/%d/%d why=%s"
		    " plan=%s slots=%d newblocks=%d exep=%d kun=%d undec=%d"
		    " ufree=%d\n",
		    current_function_name (), loop->num, uladu, uladii,
		    best, (double) found, ulad1, ulad2, ulad4, uladwhy,
		    uplanok ? "ok" : uplanwhy, uplanslots, uplanblocks,
		    uplanexep, uplankun, uladundec, ufreeu);
    }

  {
    bool uconst = (strcmp (utrip, "const") == 0);

    /* THE GUARD'S OWN CONDITIONS ARE ASKED ONLY WHEN A GUARD IS NEEDED: a
       constant count that is a multiple of the factor has no surplus, and
       a reduction loop with such a count unfolds without one.  */
    bool uneedguard = !uconst || (utripn % uladu) != 0;

    ufactorwhy
      = (uladu <= 1 ? "no-factor"
	 : strcmp (ufbwhy, "ok") != 0 ? "body"
	 : !lms_loop_is_hwloop ? "not-mapped"
	 : !utripdiv ? "nocounter"
	 : (uneedguard && !uguardok) ? uguardwhy
	 : (uconst && utripn < uladu) ? "ok-below-u"
	 : !uconst ? "ok-dyn"
	 : (utripn % uladu) != 0 ? "ok-rem"
	 : "ok");
    if (strncmp (ufactorwhy, "ok", 2) == 0)
      {
	ufactor = uladu;
	uremneed = (strcmp (ufactorwhy, "ok-dyn") == 0 ? 2
		    : strcmp (ufactorwhy, "ok") == 0 ? 0 : 1);
      }
  }

  /* APPLY IT.  The first point in this pass where the unfold changes the
     program rather than describing it.

     EVERY SHAPE THE GATE ADMITS, not only the exact constant multiple: the
     count is rounded UP -- a constant rewritten to ceil (n / u), a run-time
     one shifted after `limit = iv0 + n * step' has read it -- and the body is
     replaced by its u copies with NOTHING ADDED TO IT.  The surplus copies of
     the last trip are suppressed by the pipeline's emission, in the prologue,
     the leftover copy and the drains, never in the kernel the hardware loop
     runs (lms_emit_pipeline, "the unfold's guards").  So the body that
     is scheduled is exactly the unfolded body, and the kernel carries no
     guard code and no predicate computation.

     IT IS A TRANSACTION.  The unfolded body is correct only under that
     pipeline, so the dry runs come first -- all of them, so nothing is
     changed unless every step will succeed -- the apply follows in the
     preheader's order (bound, then count, then body), and if the re-analysis
     emits no pipeline the caller rolls the whole thing back and pipelines the
     original at u = 1 (lms_unfold_rollback).

     AND THEN THIS ATTEMPT IS ABANDONED, not continued.  Everything analysed
     above -- seq, the arcs, the schedule, the plan -- describes the body that
     has just been deleted.  The caller re-runs the loop from scratch, where
     the gain test will see a body with no rounding left to divide and choose
     u = 1, so there is no recursion; lms_unfold_did guards that reasoning
     rather than trusting it.  */
  if (lms_unfold_emit && ufactor > 1 && !lms_unfold_did)
    {
      HOST_WIDE_INT dwas = -1, dnow = -1;
      const char *dwhy = "notrun", *mwhy = "notrun", *lwhy = "notrun";
      const char *rwhy = "notrun";
      int mins = 0, mdels = 0, lstep = 0, lbase = -1;
      bool uconst2 = (strcmp (utrip, "const") == 0);
      bool needlimit = false, ok;
      /* Collected here rather than carried from the gain-test block: SEQ is
	 still the source body at this point, so this is the same answer, and
	 a fresh call cannot go stale against an edit in between.  */
      auto_vec<lvx_mem_iv> amivs;

      lms_collect_mem_ivs (loop, seq, amivs);
      lms_unfold_reset_state ();

      /* DRY RUNS.  */
      ok = lms_unfold_materialise (loop, body, seq, amivs, ufactor, false,
				       &mins, &mdels, &mwhy);
      if (ok)
	ok = (uconst2
	      ? lms_unfold_divide_trip (loop, body, ufactor, false, &dwas,
					    &dnow, &dwhy)
	      : lms_unfold_round_up (loop, body, ufactor, false, &rwhy));
      /* The bound is needed whenever the last trip can be partial: always
	 for a run-time count, for a constant one unless it is a multiple.
	 For the constant case it is kept even where the emission will
	 resolve the surplus statically, because that resolution can be
	 declined and the dynamic form is then what remains.  */
      needlimit = ok && (!uconst2 || (dwas % ufactor) != 0);
      if (ok && needlimit)
	ok = lms_unfold_emit_limit (loop, body, seq, amivs, ubndreg, false,
					&lstep, &lwhy, &lbase);

      /* APPLY, in the order the preheader needs: the bound reads the count
	 BEFORE the round-up rewrites it.  */
      if (ok)
	{
	  rtx_insn *li = NULL, *ra = NULL, *rb = NULL;

	  if (needlimit)
	    {
	      ok = lms_unfold_emit_limit (loop, body, seq, amivs, ubndreg,
					      true, &lstep, &lwhy, &lbase, &li);
	      if (li)
		lms_unfold_pre.safe_push (li);
	    }
	  if (ok)
	    ok = (uconst2
		  ? lms_unfold_divide_trip (loop, body, ufactor, true,
						&dwas, &dnow, &dwhy)
		  : lms_unfold_round_up (loop, body, ufactor, true, &rwhy,
					     &ra, &rb));
	  if (ra)
	    lms_unfold_pre.safe_push (ra);
	  if (rb)
	    lms_unfold_pre.safe_push (rb);
	  if (ok)
	    ok = lms_unfold_materialise (loop, body, seq, amivs, ufactor,
					     true, &mins, &mdels, &mwhy);
	  if (!ok)
	    {
	      /* A dry run passed and the apply did not.  The body is either
		 untouched (the materialiser refuses before inserting) or
		 fully rewritten, never half; the preheader is put back.  */
	      lms_unfold_restore_preheader ();
	      lms_unfold_saved.truncate (0);
	    }
	}
      if (ok)
	{
	  /* How many insns carry a copy index, which is what the guard will
	     read.  Counted from the table rather than assumed from MINS: the
	     tag is applied at insertion and a miscount here would be the
	     guard silently predicating the wrong instances.  */
	  int ntagged = 0;

	  for (unsigned q = 0; q < lms_unfold_copyof.length (); q++)
	    if (lms_unfold_copyof[q] >= 0)
	      ntagged++;
	  lms_unfold_factor = ufactor;
	  lms_unfold_rem = (!uconst2 ? 2 : (dwas % ufactor) != 0 ? 1 : 0);
	  lms_unfold_r = (uconst2
			      ? (int) (dwas - (dnow - 1) * (HOST_WIDE_INT) ufactor)
			      : 0);
	  lms_unfold_limitreg = needlimit ? ubndreg : -1;
	  lms_unfold_basereg = lbase;
	  lms_unfold_step = lstep;
	  lms_unfold_did = true;
	  lms_dump (";; lvx cms: fn=%s loop %d UNFOLDED u=%d trip %s "
			HOST_WIDE_INT_PRINT_DEC " -> " HOST_WIDE_INT_PRINT_DEC
			" rem=%d R=%d limit=r%d base=r%d step=%d body %d -> %d"
			" insns (%d tagged) -- re-analysing\n",
			current_function_name (), loop->num, ufactor,
			uconst2 ? "const" : "runtime", dwas, dnow,
			lms_unfold_rem, lms_unfold_r,
			lms_unfold_limitreg, lbase, lstep, mdels, mins,
			ntagged);
	  return false;
	}
      lms_dump (";; lvx cms: fn=%s loop %d unfold NOT applied:"
		    " body=%s trip=%s roundup=%s limit=%s\n",
		    current_function_name (), loop->num, mwhy, dwhy, rwhy,
		    lwhy);
    }

  /* The telling figure is not II against its lower bound but II against ONE
     ITERATION'S span: nstages = ceil (span / II) is how many iterations are
     in flight, and nstages <= 1 means pipelining buys nothing however tight
     the II.  */
  return true;
}
