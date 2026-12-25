/* Meld scheduling for LVX: the latency a scheduling region inherits from the
   region that ran before it.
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

#define IN_TARGET_CODE 1

#include "config.h"
#include "system.h"
#include "coretypes.h"
#include "backend.h"
#include "target.h"
#include "rtl.h"
#include "tree.h"
#include "memmodel.h"
#include "tm_p.h"
#include "basic-block.h"
#include "cfgrtl.h"
#include "df.h"
#include "dumpfile.h"
#include "emit-rtl.h"
#include "insn-config.h"
#include "insn-attr.h"
#include "recog.h"
#include "regs.h"
#include "sched-int.h"
#include "config/lvx/lvx-meld.h"

/* NO lms.h HERE, deliberately.  This module is not part of the pipeliner and
   must not depend on its headers -- the only thing it wanted from lms.h was
   the probe flag, which is a target option and comes from options.h like any
   other.  Including lms.h would pull in the plc and network headers and tie a
   general mechanism to one of its producers.  */

/* See lvx-meld.h for what meld scheduling is and why this is a target module
   rather than a part of the software pipeliner.  What follows is how the
   constraint is CARRIED, which is the part with the history.

   One insn at the head of the block, `lvx_dangle': a PARALLEL of
   UNSPECV_DANGLE elements, one per register still owed, each a pass-through
   definition of that register carrying its own residual --

     (parallel [
       (set (reg:DI 1 r1) (unspec_volatile:DI [(reg:DI 1 r1) (const_int 13)]
					      UNSPECV_DANGLE))
       (set (reg:DI 7 r7) (unspec_volatile:DI [(reg:DI 7 r7) (const_int  9)]
					      UNSPECV_DANGLE))
     ])

   ONE insn rather than one per register, so the graph gains a single node and
   the scheduler issues it once at cycle zero.  SELF-DESCRIBING, so the
   residual is read off the insn and nothing has to be remembered between the
   producer and the scheduler.

   Three things about it were got wrong in turn, and each is the reason for a
   clause of the current shape:

   NOT A CLOBBER.  A clobber would be the obvious way to name a register
   without computing anything, and a read after a clobber is even built as a
   true dependence (sched-deps.cc).  But a clobber ENDS the incoming value's
   live range, so the producer that is still in flight looks dead to anything
   running between here and the scheduler -- a miscompile, not a pessimisation.
   Reading the register and defining it keeps the value alive and still gives
   every later reader the dependence the residual is priced on.

   NOT A BARE PARALLEL.  A pattern that computes nothing does not survive
   scheduling, which drops it.  The UNSPEC_VOLATILE is what makes this a
   recognised insn, and it buys the ordering as well: an UNSPEC_VOLATILE is
   kept in place relative to every hard-register effect, so the anchor is
   issued first and the residuals are measured from the block's own cycle 0.

   AND NOT EMITTED WHILE THE PRODUCER IS STILL WORKING.  Being a definition is
   what makes the anchor safe for liveness and what makes it dangerous for the
   producer: a pipeliner emitting a drain reads definitions to decide whether
   the block needs reconciliation copies, so an anchor already sitting at the
   head made the incoming induction variable look redefined and the
   reconciliation rebuilt it -- `addd $r4 = $r4, $r23' once per epilogue
   stage.  Hence record-then-materialise: lvx_meld_record stores, and nothing
   reaches the insn stream until lvx_meld_materialise, after every producer
   has finished.  */

/* One block's worth of what it is owed.  */

struct lvx_meld_site
{
  basic_block bb;
  auto_vec<int, 8> regs;
  auto_vec<int, 8> waits;
};

/* Recorded but not yet emitted.  Cleared per function by lvx_meld_reset.  */
static vec<lvx_meld_site *> lvx_meld_sites;

/* The anchors emitted into the current function, in emission order.  */
static vec<rtx_insn *> lvx_meld_carriers;

void
lvx_meld_reset (void)
{
  for (unsigned i = 0; i < lvx_meld_sites.length (); i++)
    delete lvx_meld_sites[i];
  lvx_meld_sites.truncate (0);
  lvx_meld_carriers.truncate (0);
}

void
lvx_meld_record (basic_block bb, const vec<int> &regs, const vec<int> &waits)
{
  lvx_meld_site *s;

  gcc_checking_assert (regs.length () == waits.length ());
  if (bb == NULL || regs.is_empty ())
    return;

  s = new lvx_meld_site;
  s->bb = bb;
  for (unsigned i = 0; i < regs.length (); i++)
    {
      /* A non-positive residual is not worth an anchor: the consumer is ready
	 by the time the block can issue anything, and saying so would only
	 cost the scheduler a node.  */
      if (waits[i] <= 0)
	continue;
      s->regs.safe_push (regs[i]);
      s->waits.safe_push (waits[i]);
    }
  if (s->regs.is_empty ())
    {
      delete s;
      return;
    }
  lvx_meld_sites.safe_push (s);
}

void
lvx_meld_materialise (void)
{
  for (unsigned i = 0; i < lvx_meld_sites.length (); i++)
    {
      lvx_meld_site *s = lvx_meld_sites[i];
      rtx_insn *at, *anchor;
      rtvec v;

      /* The block may have been removed or merged away between the record and
	 here; a stale one is dropped rather than asserted on, the record being
	 advisory.  */
      if (s->bb == NULL || s->bb->index < 0
	  || BB_HEAD (s->bb) == NULL
	  || BLOCK_FOR_INSN (BB_HEAD (s->bb)) != s->bb)
	continue;

      v = rtvec_alloc (s->regs.length ());
      for (unsigned k = 0; k < s->regs.length (); k++)
	{
	  machine_mode m = reg_raw_mode[s->regs[k]];
	  rtx r = gen_rtx_REG (m, s->regs[k]);

	  RTVEC_ELT (v, k)
	    = gen_rtx_SET (r,
			   gen_rtx_UNSPEC_VOLATILE (m,
						    gen_rtvec (2, r,
							       GEN_INT (s->waits[k])),
						    UNSPECV_DANGLE));
	}

      /* Ahead of the block's first real insn, past its label and notes.  */
      at = BB_HEAD (s->bb);
      while (at != BB_END (s->bb) && !INSN_P (NEXT_INSN (at)))
	at = NEXT_INSN (at);
      anchor = emit_insn_after_noloc (gen_rtx_PARALLEL (VOIDmode, v), at,
				      s->bb);
      lvx_meld_carriers.safe_push (anchor);

      if (dump_file && lms_probe)
	{
	  fprintf (dump_file, ";; lvx cms: MELD anchor %d bb%d:",
		   INSN_UID (anchor), s->bb->index);
	  for (unsigned k = 0; k < s->regs.length (); k++)
	    fprintf (dump_file, " r%d+%d", s->regs[k], s->waits[k]);
	  fprintf (dump_file, "\n");
	}
    }
  lvx_meld_sites.truncate (0);
}

bool
lvx_meld_carrier_p (rtx_insn *insn)
{
  rtx pat;

  if (!NONDEBUG_INSN_P (insn))
    return false;
  pat = PATTERN (insn);
  return (GET_CODE (pat) == PARALLEL
	  && XVECLEN (pat, 0) > 0
	  && GET_CODE (XVECEXP (pat, 0, 0)) == SET
	  && GET_CODE (SET_SRC (XVECEXP (pat, 0, 0))) == UNSPEC_VOLATILE
	  && XINT (SET_SRC (XVECEXP (pat, 0, 0)), 1) == UNSPECV_DANGLE);
}

/* THE DEPENDENCES, PRICED ONCE PER REGION rather than per query.  Called with
   the region's graph built and before priorities are set (sched-ebb.cc), which
   is where a cost written onto a dependence stands for the whole scheduling of
   that region: dep_cost_1 caches it and returns early.  The alternative,
   TARGET_SCHED_ADJUST_COST, is asked for every dependence in the function and
   would have to recover the register by intersecting the anchor's registers
   with the consumer's reads on that path.  */

void
lvx_meld_price_dependences (rtx_insn *head, rtx_insn *tail)
{
  rtx_insn *insn;

  for (insn = head; insn != NEXT_INSN (tail); insn = NEXT_INSN (insn))
    {
      sd_iterator_def sd_it;
      rtx pat;
      dep_t dep;

      if (!lvx_meld_carrier_p (insn))
	continue;
      pat = PATTERN (insn);
      FOR_EACH_DEP (insn, SD_LIST_FORW, sd_it, dep)
	{
	  rtx_insn *con = DEP_CON (dep);
	  int cost = 0;
	  df_ref use;

	  /* EVERY dependence leaving the anchor is priced, not only a
	     reader's: an UNSPEC_VOLATILE is kept in order against every
	     hard-register effect, so the whole region depends on it and a
	     dependence left at its default would delay an insn that is owed
	     nothing.  That default is the anchor's own latency, which is why
	     its pattern is typed `ghost' -- latency 0, so an unpriced
	     dependence is no constraint at all.  */
	  if (!NONDEBUG_INSN_P (con))
	    continue;
	  FOR_EACH_INSN_USE (use, con)
	    for (int i = 0; i < XVECLEN (pat, 0); i++)
	      {
		rtx e = XVECEXP (pat, 0, i);
		int w = INTVAL (XVECEXP (SET_SRC (e), 0, 1));

		if (DF_REF_REGNO (use) == REGNO (SET_DEST (e)) && w > cost)
		  cost = w;
	      }
	  DEP_COST (dep) = cost;
	}
    }
}

void
lvx_meld_drop_carriers (void)
{
  auto_vec<rtx_insn *> present;
  rtx_insn *insn;
  int gone = 0;

  /* Walk the stream rather than trusting the emission list: the scheduler may
     have moved an anchor, and anything that ran since may have deleted one.  */
  for (insn = get_insns (); insn; insn = NEXT_INSN (insn))
    if (lvx_meld_carrier_p (insn))
      present.safe_push (insn);

  for (unsigned i = 0; i < lvx_meld_carriers.length (); i++)
    if (lvx_meld_carriers[i]->deleted ())
      {
	gone++;
	if (dump_file && lms_probe && gone == 1)
	  fprintf (dump_file, ";; lvx cms: MELD anchor %d gone, code=%d\n",
		   INSN_UID (lvx_meld_carriers[i]),
		   INSN_CODE (lvx_meld_carriers[i]));
      }

  for (unsigned i = 0; i < present.length (); i++)
    {
      /* THE BUNDLE MARK MUST NOT GO WITH IT.  The scheduler puts TImode on the
	 first insn of each cycle, and an UNSPEC_VOLATILE is kept ahead of
	 every hard-register effect, so the anchor is the insn holding the
	 region's opening bundle boundary.  Deleting it would merge that bundle
	 into what precedes it -- a boundary lost with the insn that carried
	 it -- so it is handed on first.  */
      if (GET_MODE (present[i]) == TImode)
	{
	  rtx_insn *nx = NEXT_INSN (present[i]);

	  while (nx != NULL && !NONDEBUG_INSN_P (nx) && !JUMP_P (nx)
		 && !CALL_P (nx))
	    nx = NEXT_INSN (nx);
	  if (nx != NULL && BLOCK_FOR_INSN (nx) != NULL)
	    PUT_MODE (nx, TImode);
	}
      delete_insn (present[i]);
    }

  if (gone && dump_file && lms_probe)
    fprintf (dump_file, ";; lvx cms: MELD %d of %u anchor(s) were removed by"
	     " the scheduler\n", gone, lvx_meld_carriers.length ());
  lvx_meld_carriers.truncate (0);
}
