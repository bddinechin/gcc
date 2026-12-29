/* Late Modulo Scheduling: live ranges and registers.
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

/* THE REGISTERS: pressure (the value-level colouring and MCRL), the live
   ranges with their effects, parts, unions and ties, the live-out arcs and
   the exit liveness, the register assignment over the borrowable and
   reserved pools, and the renaming that rewrites the instances from the
   coloured ranges.  */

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

/* The values a schedule creates, as the colouring and the split analysis both
   want them: for each instruction defining a register that something reads,
   its definition date, the date of its last reader (in absolute cycles, so a
   cross-iteration read counts OMEGA periods later), the expansion degree, the
   width in registers, and whether the destination is earlyclobber.  */
void
lms_collect_values (const auto_vec<rtx_insn *> &seq,
			const auto_vec<lms_arc> &arcs,
			const auto_vec<int> &sigma, int ii,
			auto_vec<int> &def_, auto_vec<int> &last_,
			auto_vec<int> &deg, auto_vec<int> &nregs_,
			auto_vec<int> &ec_, auto_vec<int> *owner,
			auto_vec<int> *regno_,
			auto_vec<int> *usefirst_)
{
  for (unsigned i = 0; i < seq.length (); i++)
    {
      int last = -1;
      for (unsigned a = 0; a < arcs.length (); a++)
	if (arcs[a].src == i && arcs[a].kind == LVX_ARC_REG_RAW)
	  {
	    int when = sigma[arcs[a].dst] + (int) arcs[a].omega * ii;
	    if (when > last)
	      last = when;
	  }
      if (last < 0)
	continue;
      int life = last - sigma[i];
      if (life <= 0)
	continue;
      def_.safe_push (sigma[i]);
      last_.safe_push (last);
      deg.safe_push ((life + ii - 1) / ii);
      rtx ds = single_set (seq[i]);
      int nr = (ds && REG_P (SET_DEST (ds))) ? REG_NREGS (SET_DEST (ds)) : 1;
      nregs_.safe_push (MAX (nr, 1));
      /* PER INSTRUCTION HERE, AND THAT IS RIGHT.  This model is
	 keyed by instruction, not by live range, so the flag of the
	 instruction in hand is exactly the right one -- do not "unify" it with
	 lms_lrange_ec_p, which answers a different question about a
	 different object.  */
      ec_.safe_push (lvx_insn_dest_earlyclobber_p (seq[i]) ? 1 : 0);
      if (owner)
	owner->safe_push ((int) i);

      /* THE ORIGINAL REGISTER, which the assignment needs twice over.  To rewrite
         an operand codegen must know which register it is replacing, and USE_FIRST
         normalisation needs it to pin a loop-carried value to the register the
         preheader wrote.  -1 where the destination is not a plain REG, which an
         assignment must then decline rather than guess at.  */
      if (regno_)
	regno_->safe_push (ds && REG_P (SET_DEST (ds))
			   ? (int) REGNO (SET_DEST (ds)) : -1);

      /* USE_FIRST: the value crosses the back edge AND is read earlier in the
         body than it is written, so within one kernel body the use precedes
         the def and is holding the PREVIOUS iteration's value.  kvx-unfold.cc
         finds this by merging the last range at a regno into the first; here it
         falls out of the graph, since a RAW arc at omega >= 1 to a consumer
         positioned before the producer is exactly that shape.  Such a value's
         name 0 comes from outside the kernel, so it must keep the original
         register rather than be renamed.  */
      if (usefirst_)
	{
	  int uf = 0;
	  for (unsigned a = 0; a < arcs.length (); a++)
	    if (arcs[a].src == i && arcs[a].kind == LVX_ARC_REG_RAW
		&& arcs[a].omega >= 1 && arcs[a].dst < i)
	      {
		uf = 1;
		break;
	      }
	  usefirst_->safe_push (uf);
	}
    }
}

/* Build the interference graph over the kernel unrolled KUNROLL times and
   colour it with the squeeze, reporting the counts and how many nodes could
   not be removed.  Shared by the II search, where it is the feasibility test,
   and by the report.

   WHEN ASKED, IT ALSO PRODUCES THE ASSIGNMENT.  The II search needs only `is
   the kernel colourable'; codegen needs a register per name, because modulo
   expansion IS the renaming -- a post-RA pipeliner that cannot rename cannot
   pipeline.  The simplify phase computes the removal order, and recording it
   gives select its stack.

   ANODE_VALUE, ANODE_NAME and ANODE_REGNO, when non-null, come back parallel:
   one entry per interference node, naming the value it belongs to, which of
   that value's expansion names it is, and the register it was given -- or -1
   where the node could not be coloured, which is the same set STUCK reports.

   AVAIL is the allocatable register set as a bitmap over r0.r63, so a caller
   that knows what the function has left free can say so.  Defaulting it to all
   ones gives the architectural feasibility answer and makes MAXREG -- the
   highest register the assignment needed -- the actionable number: if it
   exceeds what is free, the II must rise.  Colouring with the architectural
   class size rather than the allocatable one is OPTIMISTIC, so a failure is
   meaningful and a success is not a guarantee; that is why AVAIL exists rather
   than being assumed.  */

void
lms_colour (const auto_vec<int> &def_, const auto_vec<int> &last_,
		const auto_vec<int> &deg, const auto_vec<int> &nregs_,
		const auto_vec<int> &ec_, int ii, int lo0,
		int *nn_out, int *ne_out, int *msq_out, int *spl_out,
		int *per_out, int *kun_out, auto_vec<int> *stuck,
		auto_vec<int> *anode_value,
		auto_vec<int> *anode_name,
		auto_vec<int> *anode_regno,
		int *maxreg_out,
		unsigned HOST_WIDE_INT avail,
		const auto_vec<int> *vregno,
		const auto_vec<int> *vusefirst,
		int *pinned_out, int *pinfail_out,
		const auto_vec<int> *vnotown,
		const auto_vec<int> *vprefer,
		unsigned HOST_WIDE_INT entrybusy,
		/* HOW MANY REGISTERS OF THE POOL THE COLOURING LEFT UNASSIGNED.
		   Not derivable from what is already reported: MAXREG is an INDEX
		   (`r + nr - 1') while AVAIL is a COUNT (the mask's popcount), so
		   their difference is a number with no meaning.  LAST in the list on
		   purpose: every caller passes positionally, so a parameter inserted
		   mid-list would shift them all.  */
		int *freeregs_out)
{
  int nn = 0, ne = 0, msq = 0, spl = 0, per = 0, kun = 1, maxreg = -1;
  /* The union of every register the colouring took, accumulated at each of
     the three assignment sites -- pinned, preferred and general -- so the
     pool's remainder is COUNTED rather than inferred.  */
  unsigned HOST_WIDE_INT regs_used = 0;
  int pinned = 0, pinfail = 0;

    /* KUNROLL IS THE LCM OF THE PER-VALUE DEGREES, and the unrolled period is
       KUNROLL * II.  Written as the lcm because that is the requirement --
       every value's name count must DIVIDE the unroll factor, since name J
       carries the iterations congruent to J modulo that count and the
       kernel's J-th copy must always be the same name.  kvx-unfold.cc states
       it as the MAXIMUM power-of-two degree and is right, because the lcm of
       a set of powers of two is the largest of them; the lcm form says why.

       Code generation also needs KUNROLL to be a power of two -- the
       preheader peels `count % kunroll' with a mask and takes
       `count / kunroll' trips with a shift, and on LVX that count feeds
       LOOPDO -- and every degree is rounded to one, so this lcm equals the
       maximum; it is here to state the invariant, not to widen it.

       Colouring with unrounded degrees would measure nothing useful: a value's
       name count is not a register requirement -- names of different values
       share a register wherever their lifetimes do not overlap -- so it does
       not predict colourability, where register pressure (MaxLive) does; and
       no power of two is divisible by three, so such a colouring could never
       reach code generation.  */
    for (unsigned v = 0; v < deg.length (); v++)
      {
	int p2 = 1;
	while (p2 < deg[v])
	  p2 <<= 1;
	/* lcm (kun, p2), by gcd.  Both are small and positive.  */
	int a = kun, b = p2;
	while (b)
	  {
	    int t = a % b;
	    a = b;
	    b = t;
	  }
	kun = kun / a * p2;
	/* An lcm can run away where a maximum cannot -- degrees 3, 4 and 5
	   give 60 -- so it is bounded here and the period test below then
	   declines the loop, rather than letting a 60-fold unroll be built.  */
	if (kun > LMS_IG_MAX_PERIOD)
	  break;
      }
    per = kun * ii;

    if (per > 0 && per <= LMS_IG_MAX_PERIOD)
      {
	auto_vec<unsigned HOST_WIDE_INT *> occ;
	auto_vec<int> ncls, nval, nname, nnreg;
	int words = (per + 63) / 64;

	for (unsigned v = 0;
	     v < deg.length () && nn < LMS_IG_MAX_NODES; v++)
	  {
	    /* The range starts one cycle AFTER a normal definition and AT an
	       earlyclobber one.  kvx-unfold.cc computes the equivalent
	       UNFOLD_RANGE_FLAG_DEF_FIRST, dumps it, and has both consumers
	       commented out.  */
	    int ec = ec_[v];
	    int d = def_[v] - lo0 + (ec ? 0 : 1);
	    /* THE RANGE INCLUDES THE READER'S CYCLE: the interval is
	       [def + !earlyclobber, last].

	       The START says when the write LANDS: at the end of the defining
	       cycle, so that cycle is not occupied -- unless the destination is
	       earlyclobber, where it is claimed at issue.  The END must include the
	       reader's cycle.  A VLIW's read-before-write makes the final cycle
	       free only WITHIN A BUNDLE; a write in a DIFFERENT, earlier cycle has
	       no such protection, and that is exactly what modulo expansion
	       creates: name 1's write lands II cycles after name 0's, which can be
	       one cycle BEFORE name 0's reader, leaving the register holding the
	       new value during cycle last.  A range ending at last - 1 would let
	       two such names look disjoint, share a register, and the second copy
	       destroy the first before its read.

	       So the length is last - def + (ec ? 1 : 0).  Another value may start
	       at last + 1, which is its_def + 1 with its_def == last -- a write
	       issued in the same cycle as the read, which read-before-write does
	       cover.  With the reader's cycle included, a zero-life value gets
	       l = 1 naturally.  */
	    int l = last_[v] - def_[v] + (ec ? 1 : 0);
	    int nr = nregs_[v];
	    /* One name per stage the value spans.  Rounded up to a power of two
	       because that is what kvx-unfold.cc allocates -- but the rounding is
	       not neutral when ranges are COMBINED, since p2 (a + b) can exceed
	       p2 (a) + p2 (b) even though ceil ((a+b)/II) <= ceil (a/II) + ceil (b/II)
	       always holds.  */
	    int p2 = 1;
	    while (p2 < deg[v])
	      p2 <<= 1;
	    /* A VALUE WHOSE ADJUSTED LIFE COLLAPSES TO ZERO IS STILL A VALUE.  It is
	       read in the cycle after it is written, so the range the model computes
	       is empty and it looks as if it needed no register.  It does -- it
	       needs its register through the cycle its reader occupies, and in a
	       pipelined kernel two such values coexist where in the original loop
	       they were sequential: register allocation may have given both the
	       same register, and once neither is renamed, instance i of one lands in
	       the same kernel cycle as instance i-1 of the other -- two writes to
	       one register in one bundle, each with its own reader.  Clamping the
	       range to one cycle puts them in the graph, where they interfere and
	       are given separate registers.  The degree stays 1, so this adds a node
	       and a register but no expansion copy.

	       The MaxLive computation's own `l <= 0' test is a different quantity
	       -- the raw life, not the adjusted one -- and is left alone: what
	       MaxLive counts is a separate question from what the renaming needs.  */
	    l = MAX (l, 1);

	    /* One node per NAME of this value.  Name J carries the instances
	       of iterations congruent to J modulo P2, which is every P2-th
	       kernel copy -- exact because P2 divides KUNROLL.  */
	    for (int j = 0; j < p2 && nn < LMS_IG_MAX_NODES; j++)
	      {
		unsigned HOST_WIDE_INT *b = XCNEWVEC (unsigned HOST_WIDE_INT,
						      words);
		for (int k = j; k < kun; k += p2)
		  for (int t = 0; t < l; t++)
		    {
		      int c = (d + k * ii + t) % per;
		      b[c / 64] |= (unsigned HOST_WIDE_INT) 1 << (c % 64);
		    }
		occ.safe_push (b);
		ncls.safe_push ((int) lms_rclass_of (nr));
		nval.safe_push ((int) v);
		nname.safe_push (j);
		nnreg.safe_push (nr);
		nn++;
	      }
	  }

	/* Interference: two nodes meet iff their occupancies share a cycle.
	   Per-class neighbour counts are what the squeeze consumes.  */
	auto_vec<int> degc;
	degc.safe_grow_cleared (nn * LVX_RC_N);
	for (int a = 0; a < nn; a++)
	  for (int b2 = a + 1; b2 < nn; b2++)
	    {
	      bool meet = false;
	      for (int w = 0; w < words && !meet; w++)
		if (occ[a][w] & occ[b2][w])
		  meet = true;
	      if (!meet)
		continue;
	      ne++;
	      degc[a * LVX_RC_N + ncls[b2]]++;
	      degc[b2 * LVX_RC_N + ncls[a]]++;
	    }

	/* SIMPLIFY: repeatedly remove a node whose squeeze is below its class
	   size, which is Smith's trivially-colourable test in place of
	   Chaitin's degree one.  Whatever cannot be removed would have to be
	   spilled or the II raised -- which is the feasibility answer the II
	   search wants.  */
	auto_vec<bool> gone;
	gone.safe_grow_cleared (nn);
	/* The removal order IS the colouring order, reversed.  Recording it is
	   all select needs.  */
	auto_vec<int> order;
	int removed = 0;
	bool progress = true;
	while (progress)
	  {
	    progress = false;
	    for (int a = 0; a < nn; a++)
	      {
		if (gone[a])
		  continue;
		int deg[LVX_RC_N];
		for (int c = 0; c < LVX_RC_N; c++)
		  deg[c] = degc[a * LVX_RC_N + c];
		int sq = lms_squeeze ((enum lms_rclass) ncls[a], deg);
		if (sq > msq)
		  msq = sq;
		if (sq < lms_rclass_size[ncls[a]])
		  {
		    gone[a] = true;
		    order.safe_push (a);
		    removed++;
		    progress = true;
		    for (int b2 = 0; b2 < nn; b2++)
		      {
			if (gone[b2] || b2 == a)
			  continue;
			bool meet = false;
			for (int w = 0; w < words && !meet; w++)
			  if (occ[a][w] & occ[b2][w])
			    meet = true;
			if (meet)
			  degc[b2 * LVX_RC_N + ncls[a]]--;
		      }
		  }
	      }
	  }
	spl = nn - removed;
	if (stuck)
	  for (int a = 0; a < nn; a++)
	    if (!gone[a])
	      stuck->safe_push (nval[a]);

	/* SELECT.  Pop the simplify stack and give each node the lowest
	   register its neighbours leave free.  Three things make this more than
	   a graph-colouring exercise on LVX:

	   ALIGNMENT IS THE WHOLE DIFFICULTY, and it is why Chaitin's degree is
	   not enough.  A pair must be even-aligned and a quad 4-aligned --
	   `lvx_hard_regno_mode_ok' enforces it and
	   `lvx_pgr_reg_name'/`lvx_qgr_reg_name' assert it -- so a candidate must
	   satisfy `regno % nregs == 0' and have all NREGS registers free.  A
	   single placed mid-run denying every aligned quad is exactly the
	   fragmentation `squeeze' predicts and a plain degree cannot, and here it
	   is the thing that can actually fail.

	   A NEIGHBOUR BLOCKS ITS WHOLE TUPLE, not one register: the alias
	   relation is a laminar family because the tuples are aligned, so a pair
	   at r4 denies r4 and r5 and nothing else.

	   AND A NODE LEFT IN THE GRAPH GETS -1 rather than a guess.  Those are
	   the STUCK nodes above; inventing a register for one would turn a
	   feasibility failure the II search knows how to act on into a
	   miscompile it does not.  */
	auto_vec<int> reg;
	reg.safe_grow_cleared (nn);
	for (int a = 0; a < nn; a++)
	  reg[a] = -1;

	/* THE USE_FIRST PIN, applied BEFORE select so the free choices work
	   around it rather than having to be undone.  A value whose use precedes
	   its def across the back edge gets its name 0 from OUTSIDE the kernel --
	   the preheader wrote the original register -- so name 0 must be that
	   register and cannot be renamed.  The other names of the same value are
	   ordinary and stay free.

	   A pin that collides is COUNTED, not forced: two USE_FIRST values
	   that interfere and arrived in the same register would be a
	   contradiction in the input, so reporting it is the honest response
	   where overwriting one of them silently is not.  */
	if (vregno && vusefirst)
	  for (int a = 0; a < nn; a++)
	    {
	      int v = nval[a];
	      if (nname[a] != 0
		  || v >= (int) vregno->length () || (*vregno)[v] < 0)
		continue;
	      /* ONLY USE_FIRST IS PRE-COLOURED.  A USE_FIRST value's name 0 comes
	         from outside the kernel -- the preheader wrote that register -- so
	         pinning it expresses an external constraint.

	         The unexpanded values are NOT pinned, although a value of degree 1
	         has no expansion copy and so nothing to rename: REGISTER ALLOCATION'S
	         ASSIGNMENT IS NOT VALID FOR THE UNROLLED KERNEL.  Two values that
	         never interfere in the original loop can interfere once the kernel is
	         unrolled KUNROLL times with iterations overlapping, because their
	         occupancies meet modulo the unrolled period; RA solved a different
	         problem, and pinning every degree-1 value to its register leaves
	         roughly a third of the pins unsatisfiable where the USE_FIRST pins
	         alone are all satisfiable.  So the kernel's allocation is a fresh one
	         and every value is renameable, including those whose lifetime fits in
	         one stage -- which is also why reconciliation moves exist on the exit
	         side, and why the entry side gets a copy rather than a pin.  */
	      /* With the preheader copy there is no external constraint left to
	         express -- the copy puts the incoming value into whatever register
	         name 0 is given, so name 0 is an ordinary free choice like names
	         1.p2-1.  A pinned range gets reg[0] == regno and so no entry
	         copy, the emission keying on exactly that.  */
	      if (v >= (int) vusefirst->length () || !(*vusefirst)[v])
		continue;
	      int r = (*vregno)[v];
	      int nr = nnreg[a];
	      if (r < 0 || r + nr > 64 || r % nr != 0)
		{
		  pinfail++;			/* unalignable, so unpinnable */
		  continue;
		}
	      bool clash = false;
	      for (int b2 = 0; b2 < nn && !clash; b2++)
		{
		  if (b2 == a || reg[b2] < 0)
		    continue;
		  bool meet = false;
		  for (int w = 0; w < words && !meet; w++)
		    if (occ[a][w] & occ[b2][w])
		      meet = true;
		  if (meet && r < reg[b2] + nnreg[b2] && reg[b2] < r + nr)
		    clash = true;
		}
	      if (clash)
		{
		  pinfail++;
		  continue;
		}
	      reg[a] = r;
	      for (int t = 0; t < nr; t++)
	        regs_used |= (unsigned HOST_WIDE_INT) 1 << (reg[a] + t);
	      if (r + nr - 1 > maxreg)
		maxreg = r + nr - 1;
	      pinned++;
	    }

	for (int k = (int) order.length () - 1; k >= 0; k--)
	  {
	    int a = order[k];
	    if (reg[a] >= 0)
	      continue;			/* pinned above */
	    int nr = nnreg[a];
	    unsigned HOST_WIDE_INT busy = 0;
	    for (int b2 = 0; b2 < nn; b2++)
	      {
		if (b2 == a || reg[b2] < 0)
		  continue;
		bool meet = false;
		for (int w = 0; w < words && !meet; w++)
		  if (occ[a][w] & occ[b2][w])
		    meet = true;
		if (!meet)
		  continue;
		for (int t = 0; t < nnreg[b2] && reg[b2] + t < 64; t++)
		  busy |= (unsigned HOST_WIDE_INT) 1 << (reg[b2] + t);
	      }
	    /* AND NAME 0 OF A USE-HEADED RANGE MUST NOT TAKE A REGISTER WHOSE
	       INCOMING VALUE THE PIPELINE STILL READS.

	       AVAIL is what the colouring may use in the KERNEL, where the values
	       the preheader left behind are dead.  The entry copy runs BEFORE the
	       prologue, where they are not: were name 0 of a range carried in r9
	       given r3, the entry copy `r3 <- r9' would destroy an incoming r3 that
	       the prologue's next instruction still reads.

	       A pin avoids this by construction -- name 0 IS the architected
	       register, so it never lands on another value's -- which is why
	       freeing name 0 needs this constraint in its place rather than simply
	       one constraint fewer.  ENTRYBUSY is the live-in set at the loop
	       header, and it binds only the name the entry copy writes: names
	       1.p2-1 are written inside the kernel, after those values have been
	       read for the last time.  */
	    if (entrybusy && nname[a] == 0 && vusefirst
		&& nval[a] < (int) vusefirst->length ()
		&& (*vusefirst)[nval[a]])
	      busy |= entrybusy;

	    /* MUST NOT KEEP ITS OWN REGISTER.

	       A live-out range whose CTRL_LIVEOUT arc was dropped promised that the
	       body writes a name of its OWN and the drain copies it back -- so the
	       one register it may not be given is the architected one it would
	       otherwise still be writing.  Expressed as an exclusion here, where the
	       selection already knows which registers are unavailable, rather than
	       verified afterwards, where the only remedy is to refuse the loop: a
	       constraint the allocator can satisfy beats a condition it can only
	       fail.  */
	    if (vnotown && nval[a] < (int) vnotown->length ()
		&& (*vnotown)[nval[a]] >= 0)
	      {
		int own = (*vnotown)[nval[a]];

		for (int t = 0; t < nr && own + t < 64; t++)
		  busy |= (unsigned HOST_WIDE_INT) 1 << (own + t);
	      }
	    /* THE CHEAPEST COPY IS THE ONE THE NAME MAKES UNNECESSARY, after Moon &
	       Ebcioglu 1992.

	       The live-out copy deletes itself when the name it would read is the
	       architected register --

	         if (nm < 0 || nm == (int) q->regno) continue;

	       -- so the selection arranges that where it can.  The LOWEST free
	       aligned register is as good as any other for pressure and worse than
	       one particular choice for code size: the range's own REGNO, where it
	       is free, costs the same register and removes a copy from the drain.

	       Moon & Ebcioglu state it as a preference and not a constraint --
	       "the program prefers a destination register d' equal to the
	       original destination register d .. since this will eliminate
	       the need for leaving a copy operation d:= d'" -- and a
	       preference is what it has to be: taking REGNO when it is busy
	       would be a pin, and a pin that cannot be satisfied is a colouring
	       failure.  So it is tried first and the first-fit scan follows if it
	       is not available.

	       VPREFER is populated only where the colouring can KNOW the copy
	       would be deleted, which is degree one: the drain reads
	       `lms_lrange_reg (q, best, delayed)' with a BEST decided at
	       emission, and at one name every BEST gives the same register.
	       At a higher degree the preference would be a guess at which name
	       the drain reads, and guessing the wrong one spends a
	       higher-numbered register to delete nothing.  */
	    if (vprefer && a < nn && nval[a] < (int) vprefer->length ()
		&& (*vprefer)[nval[a]] >= 0)
	      {
		int p = (*vprefer)[nval[a]];
		unsigned HOST_WIDE_INT want = 0;

		if (p >= 0 && p + nr <= 64 && p % nr == 0)
		  {
		    for (int t = 0; t < nr; t++)
		      want |= (unsigned HOST_WIDE_INT) 1 << (p + t);
		    if (!(busy & want) && !(~avail & want))
		      {
			reg[a] = p;
			for (int t = 0; t < nr; t++)
			  regs_used |= (unsigned HOST_WIDE_INT) 1 << (reg[a] + t);
			if (p + nr - 1 > maxreg)
			  maxreg = p + nr - 1;
		      }
		  }
	      }
	    if (reg[a] >= 0)
	      continue;			/* took the copy-deleting register */
	    for (int r = 0; r + nr <= 64; r += nr)	/* aligned by construction */
	      {
		unsigned HOST_WIDE_INT want = 0;
		for (int t = 0; t < nr; t++)
		  want |= (unsigned HOST_WIDE_INT) 1 << (r + t);
		if ((busy & want) || (~avail & want))
		  continue;
		reg[a] = r;
		for (int t = 0; t < nr; t++)
		  regs_used |= (unsigned HOST_WIDE_INT) 1 << (reg[a] + t);
		if (r + nr - 1 > maxreg)
		  maxreg = r + nr - 1;
		break;
	      }
	  }

	/* SELECT CAN FAIL WHERE SIMPLIFY SUCCEEDED.

	   The loop above leaves REG[A] at -1 when no aligned register in AVAIL
	   is free, while STUCK is filled from the SIMPLIFY phase only -- the
	   nodes it could not remove -- and SPL is `nn - removed', so a node
	   removed cleanly and then left uncoloured would appear in neither.
	   The verify block below skips `reg[a] < 0', so it cannot catch this
	   either.

	   It is not a corner case.  The II search's feasibility test reads SPL
	   and passes ANODE_REGNO as null, so the verify block does not even run
	   there: an II would be accepted whenever SIMPLIFY succeeded while
	   SELECT ran out of registers at that II.  And because
	   lms_colour_lranges seeds REG[] with the original regno -- right
	   for a held live range -- every name of such a range reads back as the
	   same register: an expanded live range with no expansion at all, whose
	   span then self-overlaps.  The occupancy check reports that as a
	   conflict with another live range's name, which looks like a dropped
	   anti-dependence and is not one.

	   Reported through STUCK as well as SPL: STUCK's meaning is the set of
	   nodes that could not be coloured, the simplify phase is only one way
	   to get there, and the search's blame loop needs the unit to attribute
	   pressure to.  */
	{
	  int unassigned = 0;

	  for (int a = 0; a < nn; a++)
	    if (reg[a] < 0 && gone[a])
	      {
		unassigned++;
		if (stuck)
		  stuck->safe_push (nval[a]);
	      }
	  spl += unassigned;
	}

	/* VERIFY, because an assignment is checkable where a feasibility answer
	   is not.  Two interfering nodes may not share a register, and every
	   tuple must be aligned.  Reported through SPL -- the same channel a
	   colouring failure uses -- so a broken assignment cannot be mistaken
	   for a working one by a caller that only reads the counts.  */
	if (anode_regno)
	  {
	    int bad = 0;
	    for (int a = 0; a < nn; a++)
	      {
		if (reg[a] < 0)
		  continue;
		if (reg[a] % nnreg[a] != 0)
		  bad++;
		for (int b2 = a + 1; b2 < nn; b2++)
		  {
		    if (reg[b2] < 0)
		      continue;
		    bool meet = false;
		    for (int w = 0; w < words && !meet; w++)
		      if (occ[a][w] & occ[b2][w])
			meet = true;
		    if (meet
			&& reg[a] < reg[b2] + nnreg[b2]
			&& reg[b2] < reg[a] + nnreg[a])
		      bad++;
		  }
	      }
	    if (bad)
	      spl += bad;			/* loud, not silent */
	  }

	if (anode_value)
	  for (int a = 0; a < nn; a++)
	    anode_value->safe_push (nval[a]);
	if (anode_name)
	  for (int a = 0; a < nn; a++)
	    anode_name->safe_push (nname[a]);
	if (anode_regno)
	  for (int a = 0; a < nn; a++)
	    anode_regno->safe_push (reg[a]);

	for (int a = 0; a < nn; a++)
	  XDELETEVEC (occ[a]);
      }
  
  *nn_out = nn; *ne_out = ne; *msq_out = msq; *spl_out = spl;
  *per_out = per; *kun_out = kun;
  if (freeregs_out)
    *freeregs_out = (int) popcount_hwi (avail & ~regs_used);
  if (maxreg_out)
    *maxreg_out = maxreg;
  if (pinned_out)
    *pinned_out = pinned;
  if (pinfail_out)
    *pinfail_out = pinfail;
}

/* Declared in lms.h.  */

/* Is every date within its Estart/Lstart window at this II?

   The invariant: a date handed to a scheduler -- an MCRL date, or any other
   -- must satisfy

       Estart (i)  <=  date (i)  <=  Lstart (i)

   at the II in force.  It is the right check because both bounds are
   properties of the graph and the period alone, so a date outside them
   cannot be realised by any feasible schedule: the formulation that produced
   it is wrong, not merely unlucky.

   Estart is taken from lms_plc, which is exact and parametric -- the earliest
   potentials at the period, over arc lengths theta - lambda * omega, so the
   cross-iteration arcs are accounted for rather than ignored.

   Lstart needs a makespan, and THE MAKESPAN MUST BE BOUNDED BY THE GRAPH, not
   read off the schedule.  Using the achieved span would make the test
   self-referential -- the schedule would define the window it is then judged
   against, and could not violate it.  Huff's bound is the one to use:

       Lstart (Stop) = ceil (Estart (Stop) / II) * II

   the critical path rounded up to a whole number of stages, which is a
   function of the graph and the period alone.  Huff sets it deliberately loose
   in exactly this way to buy slack and reduce backtracking.

   WHAT THIS MUST AND MUST NOT BE APPLIED TO.  The window is a DEPENDENCE-ONLY
   object.  A resource-feasible schedule may legitimately sit outside it,
   because resources stretch a schedule past the dependence critical path --
   a converged SIGMA lies outside the window in roughly a quarter of the loops
   of a five-suite corpus, and none of those is an error.  So the invariant
   belongs to the dates the SCHEDULER STARTS FROM -- Bellman-Ford's at the
   current II, and the MCRL dates that refine them -- not to the schedule it
   ends with.

   Two things are therefore checkable.  EMPTY tells whether the window itself
   is non-empty, Estart (i) <= Lstart (i) for every node, which is a property of
   the graph, the period and the makespan bound; an empty window means the II
   cannot carry the dependence graph within the bound.  And BAD counts the
   given dates that fall outside, which is the gate an MCRL date must pass.

   Returns BAD, with the first offender through FIRST, the bound through
   MAKESPAN, and the empty-window count through EMPTY.  */

int
lms_dates_in_window (const auto_vec<rtx_insn *> &seq,
			 const auto_vec<lms_arc> &arcs,
			 const auto_vec<int> &dates,
			 const auto_vec<int> &tosink,
			 int ii, int *first_out, int *makespan_out,
			 int *empty_out, auto_vec<int> *estart_out,
			 auto_vec<int> *lstart_out,
			 int makespan_floor)
{
  unsigned n = seq.length ();
  *first_out = -1;

  /* Estart at this II, from the parametric potentials.  */
  lms_plc plc;
  for (unsigned k = 0; k <= n; k++)
    plc.add_node ();
  for (unsigned k = 0; k < n; k++)
    plc.add_arc (0, k + 1, 0, 0);
  for (unsigned a = 0; a < arcs.length (); a++)
    plc.add_arc (arcs[a].src + 1, arcs[a].dst + 1, arcs[a].theta,
		 arcs[a].omega);
  if (plc.solve (ii) != LMS_PLC_SOLVED)
    return -1;				/* cannot judge */

  int lo = dates.is_empty () ? 0 : dates[0];
  for (unsigned i = 1; i < dates.length (); i++)
    if (dates[i] < lo)
      lo = dates[i];

  int root = (int) plc.date (0);

  /* Estart (Stop): the earliest the sink can go, over every node's own
     processing time.  Then round it up to whole stages.  */
  int estop = 1;
  for (unsigned i = 0; i < n; i++)
    {
      int e = (int) plc.date (i + 1) - root + lms_latency (seq[i]);
      if (e > estop)
	estop = e;
    }
  int makespan = ((estop + ii - 1) / ii) * ii;
  /* The dependence-only bound can sit BELOW the span list scheduling achieves,
     and solving inside such a window asks for dates the resources have already
     disproved.  MAKESPAN_FLOOR carries the achieved span back in, rounded up
     to whole stages like the bound itself.  Zero on the first solve, which is
     where the iteration starts.  */
  if (makespan_floor > makespan)
    makespan = ((makespan_floor + ii - 1) / ii) * ii;
  *makespan_out = makespan;

  int bad = 0, empty = 0;
  for (unsigned i = 0; i < n; i++)
    {
      int estart = (int) plc.date (i + 1) - root;
      int lstart = makespan - tosink[i];
      if (estart_out)
	estart_out->safe_push (estart);
      if (lstart_out)
	lstart_out->safe_push (lstart);
      if (estart > lstart)
	empty++;
      if (dates.length () != n)
	continue;			/* nothing to judge */
      int d = dates[i] - lo;
      if (d < estart || d > lstart)
	{
	  if (*first_out < 0)
	    *first_out = (int) i;
	  bad++;
	}
    }
  *empty_out = empty;
  return bad;
}

/* MCRL: minimum cumulative register lifetime dates, by min-cost flow.
   Dupont de Dinechin, LCPC 1996 -- the half of it lms-plc.cc does not
   implement.

   THE PRIMAL.  With DATE the dates, LIFE the lifetimes and NREGS the width in
   registers of the value a node produces, at period II:

       min   sum over i of  NREGS (i) * LIFE (i)
       s.t.  date (j) - date (i)  >=  theta - II * omega        (D, every arc)
             life (i) - date (j) + date (i)  >=  II * omega     (L, RAW arcs)

   (L) is the lifetime of i's value as seen by consumer j: the value i writes
   in iteration k is read by j in iteration k + omega, so the span is
   date (j) + II * omega - date (i).  The objective is therefore a sum of
   MAXIMA, which is what makes this an LP rather than a longest path, and the
   dual of that LP is a flow.

   THE DUAL, derived rather than asserted, because every sign here is a place
   to be wrong.  Let y_a >= 0 be the multiplier of (D) on arc a and z_a >= 0
   that of (L).  Then

     per LIFE (i):  sum of z over the RAW arcs out of i  =  NREGS (i)
     per DATE (i):  sum_in y + sum_{z of i} z  =  sum_out y + sum_{z into i} z

   The second is flow conservation ONCE z is carried on the REVERSED arc: z_a
   for a = (i, j) leaves the CONSUMER j and arrives at the PRODUCER i.  The
   first is not a conservation law but a fixed total, so the producer is split
   in two: a date node D_i carrying the y-flow, and a collector C_i that the
   z-arcs enter.  Requiring D_i to SUPPLY nregs (i) and C_i to CONSUME it makes
   the two equations hold together -- which is the essential requirement: THE
   FLOW LEAVING A PRODUCER NODE IS THE NUMBER OF REGISTERS IN THE PRODUCED
   TUPLE.  It is a requirement on a node, not a cost on an arc, so nothing in
   the objective is rescaled and the tuple widths enter by conservation.

   The dual maximises sum y (theta - II omega) + sum z (II omega), so as a
   MINIMISATION the arc costs are the negatives:

       y-arc  D_i -> D_j   cost  II * omega - theta      capacity unbounded
       z-arc  D_j -> C_i   cost  -II * omega             capacity unbounded

   READING THE DATES BACK.  This solver keeps shortest-path potentials,
   pi (head) <= pi (tail) + cost on every residual arc.  On the y-arc that is
   pi (D_j) - pi (D_i) <= II omega - theta, so with

       date (i)  =  -pi (D_i)

   we get date (j) - date (i) >= theta - II * omega: the dependences hold BY
   CONSTRUCTION, for every arc, because every capacity is unbounded and so no
   arc can saturate.  Where an arc carries flow its reverse residual gives the
   opposite inequality too, hence equality -- complementary slackness putting
   the tight dependences exactly on the critical arcs.

   WHY THE WINDOW ARCS.  Unbounded dates would let a node with no consumer
   float anywhere feasible.  A virtual node D_0 and the two arcs

       D_0 -> D_i  cost -estart (i)        (date (i) >= estart (i))
       D_i -> D_0  cost  lstart (i)        (date (i) <= lstart (i))

   pin every date into the window at this II, bounding the makespan by the
   graph exactly as the Lstart dates are.  Their round trip costs
   lstart (i) - estart (i) >= 0 exactly when the window is non-empty, and a
   y-cycle costs II * Omega - Theta >= 0 exactly when II >= RecMII, so at a
   feasible II with a non-empty window the network has no negative circuit and
   the solve is bounded.  C_i has no outgoing arc, so no z-arc lies on a cycle.

   Returns the network status.  On LMS_NETWORK_SOLVED, DATES holds one date per
   node, normalised so the smallest is zero.  */

enum lms_network_result
lms_mcrl_dates (const auto_vec<rtx_insn *> &seq,
		    const auto_vec<lms_arc> &arcs,
		    const auto_vec<int> &estart,
		    const auto_vec<int> &lstart,
		    int ii, auto_vec<int> &dates,
		    HOST_WIDE_INT *cost_out, unsigned *nn_out,
		    unsigned *ne_out, bool *binding_out)
{
  unsigned n = seq.length ();
  *cost_out = 0;
  *nn_out = *ne_out = 0;
  if (n == 0 || estart.length () != n || lstart.length () != n)
    return LMS_NETWORK_INFEASIBLE;

  lms_network net;

  /* D_0, then one date node per instruction, then the collectors.  */
  unsigned d0 = net.add_node (0);
  auto_vec<unsigned> dnode, cnode;
  for (unsigned i = 0; i < n; i++)
    dnode.safe_push (net.add_node (0));
  for (unsigned i = 0; i < n; i++)
    cnode.safe_push (net.add_node (0));

  /* NREGS per producer, counted only where the value is actually read: a
     definition nothing consumes has no lifetime and must not demand flow,
     which would make the instance infeasible rather than free.  This is the
     same criterion lms_collect_values applies.  */
  auto_vec<int> nregs;
  for (unsigned i = 0; i < n; i++)
    {
      bool consumed = false;
      for (unsigned a = 0; a < arcs.length (); a++)
	if (arcs[a].src == i && arcs[a].kind == LVX_ARC_REG_RAW)
	  {
	    consumed = true;
	    break;
	  }
      int nr = 0;
      if (consumed)
	{
	  rtx ds = single_set (seq[i]);
	  nr = (ds && REG_P (SET_DEST (ds))) ? REG_NREGS (SET_DEST (ds)) : 1;
	  nr = MAX (nr, 1);
	}
      nregs.safe_push (nr);
      if (nr)
	{
	  net.set_requirement (dnode[i], nr);
	  net.set_requirement (cnode[i], -nr);
	}
    }

  /* The dependence arcs, every kind: they all constrain the dates.  */
  for (unsigned a = 0; a < arcs.length (); a++)
    net.add_arc (dnode[arcs[a].src], dnode[arcs[a].dst], -1,
		 (HOST_WIDE_INT) ii * arcs[a].omega - arcs[a].theta);

  /* The lifetime arcs, RAW only, and reversed: consumer to producer.  */
  for (unsigned a = 0; a < arcs.length (); a++)
    if (arcs[a].kind == LVX_ARC_REG_RAW && nregs[arcs[a].src])
      net.add_arc (dnode[arcs[a].dst], cnode[arcs[a].src], -1,
		   -(HOST_WIDE_INT) ii * arcs[a].omega);

  /* The window.  The RETURN arcs are kept, because whether any of them
     carries flow is what says the Lstart bounds bind at all.  */
  auto_vec<unsigned> larc;
  for (unsigned i = 0; i < n; i++)
    {
      net.add_arc (d0, dnode[i], -1, -estart[i]);
      larc.safe_push (net.add_arc (dnode[i], d0, -1, lstart[i]));
    }

  *nn_out = net.node_count ();
  *ne_out = net.arc_count ();

  enum lms_network_result r = net.solve ();
  if (r != LMS_NETWORK_SOLVED)
    return r;

  *cost_out = net.cost ();

  /* DOES THE UPPER HALF OF THE WINDOW BIND?  A `D_i -> D_0' arc carrying no
     flow is a Lstart bound the optimum does not touch, and raising its cost --
     which is what a larger makespan does, uniformly, to every one of them --
     only makes its reduced cost MORE non-negative.  So when none of them
     carries flow the current potentials stay optimal under any increase of the
     makespan, and the dates cannot change: the caller may skip the whole
     re-solve.  */
  if (binding_out)
    {
      *binding_out = false;
      for (unsigned i = 0; i < larc.length (); i++)
	if (net.flow (larc[i]) != 0)
	  {
	    *binding_out = true;
	    break;
	  }
    }

  int lo = 0;
  for (unsigned i = 0; i < n; i++)
    {
      int d = -(int) net.potential (dnode[i]);
      dates.safe_push (d);
      if (i == 0 || d < lo)
	lo = d;
    }
  for (unsigned i = 0; i < n; i++)
    dates[i] -= lo;

  return LMS_NETWORK_SOLVED;
}

/* The cumulative register lifetime of DATES, weighted by tuple width, which
   is the quantity MCRL minimises and the only honest way to say whether it
   did better than the alternative.  */

HOST_WIDE_INT
lms_cumulative_lifetime (const auto_vec<rtx_insn *> &seq,
			     const auto_vec<lms_arc> &arcs,
			     const auto_vec<int> &dates, int ii)
{
  HOST_WIDE_INT total = 0;
  for (unsigned i = 0; i < seq.length (); i++)
    {
      int life = 0;
      for (unsigned a = 0; a < arcs.length (); a++)
	if (arcs[a].src == i && arcs[a].kind == LVX_ARC_REG_RAW)
	  {
	    int span = dates[arcs[a].dst] + (int) arcs[a].omega * ii - dates[i];
	    if (span > life)
	      life = span;
	  }
      if (life <= 0)
	continue;
      rtx ds = single_set (seq[i]);
      int nr = (ds && REG_P (SET_DEST (ds))) ? REG_NREGS (SET_DEST (ds)) : 1;
      total += (HOST_WIDE_INT) MAX (nr, 1) * life;
    }
  return total;
}

/* WHY A PART CANNOT TAKE A STACK OF NAMES.  The three sites that set
   `noname' run BEFORE `renamed' is optimistically reset, so they leave their
   answer on the part rather than the root, and they record the cause with
   the bit because they are not interchangeable: a widening fallback is a
   representation limit that an out-of-tree rebase would lift, a partial or
   predicated write breaks the expansion's own assumption and cannot be
   lifted at all, and a different-bases union is held only because the case
   has never been shown to occur.  */

enum lms_noname_cause
{
  LVX_NONAME_NONE = 0,
  /* A reference CONTAINS an already-open range rather than sitting inside
     it; widening mid-walk would move every offset already recorded against
     it.  */
  LVX_NONAME_WIDEN,
  /* A DF_REF_PARTIAL or COND_EXEC write: expansion assumes each name is
     wholly produced each iteration, and the unwritten bytes (or the whole
     value under a false guard) would belong to instance I - p2unroll rather
     than I - 1.  */
  LVX_NONAME_PARTIAL,
  /* A union of parts whose bases differ: the members' offsets are measured
     from the wrong base, so a substitution would write the wrong register.  */
  LVX_NONAME_REBASE
};

static const char *const lms_noname_cause_name[] = {
  "none", "widen", "partial", "rebase"
};

/* THE EARLY CLOBBER OF A RANGE, NOT OF AN INSTRUCTION.

   `ec' decides whether the range's register is busy from its definition's
   issue cycle or from the cycle after, so it lengthens LIFE by one and moves
   the occupancy start back by one.  The property belongs to one instruction;
   the decision belongs to the range, which spans many.  So it is computed
   once, here, and STORED on the range, so that the site that sets p2unroll,
   the colouring and the verifier cannot each derive a different value.

   Two policies are possible:

     conservative -- assume it for every range, safe for every member
     exact -- the first DEF of the range, which is the instruction that
        actually governs when the register becomes busy

   The exact policy is used.  It is correct only because a range whose
   `effects[0]' is not a definition is marked `renamed = false' and never
   reaches an allocation decision; were that to change, the loop below still
   finds the first real definition rather than trusting position zero.  */

static bool
lms_lrange_ec_p (const auto_vec<rtx_insn *> &seq, const lms_lrange_part *g)
{
  if (g->effects.is_empty ())
    return false;
  /* THE RANGE'S OWN FIRST DEFINITION, and nothing else.  A range whose first
     def is not an early clobber is NOT affected by one elsewhere in the loop:
     the flag decides when THIS register becomes busy.  The alternative --
     assuming it for every range -- is expensive, costing about one built
     pipeline in twenty with the sum of IIs unchanged, so the loss is entirely
     ranges pushed to a larger P2UNROLL by one needless cycle of occupancy.  */
  for (unsigned e = 0; e < g->effects.length (); e++)
    if (g->effects[e].is_def)
      return (g->effects[e].insn < seq.length ()
	      && lvx_insn_dest_earlyclobber_p (seq[g->effects[e].insn]));
  /* No definition in the body: the cyclic normalisation leaves these
     unrenameable, and their occupancy does not depend on the flag.  */
  return false;
}

/* The representative of a range's tie union, with path compression.  */

int
lms_lrange_root (const auto_vec<lms_lrange_part *> &lr, int k)
{
  while (lr[k]->parent != k)
    {
      lr[k]->parent = lr[lr[k]->parent]->parent;
      k = lr[k]->parent;
    }
  return k;
}

/* Put two ranges in one live range.  Returns true if they were not already.

   THE ROOT IS CHOSEN BY PROGRAM ORDER, NOT BY ARGUMENT ORDER.

   Union-find carries no order, and the parts of a live range are ordered:
   LR is appended to as the walk meets each opening reference, so a part's
   index IS its position in program order.  Most consumers do not care,
   because what they read off the root is a commutative merge -- FIRST_DATE is
   a MIN, LAST_DATE a MAX, EXIT_LIVE and USE_FIRST an OR, NREGS a MAX.  Three
   do care, and they read `effects[0]' off the root as *the definition that
   heads this live range*: the colouring's VNOTOWN exclusion, the live-out
   split verification, and the live-out copy placement, which takes the
   instruction to copy after from `q->effects[0].insn'.

   For those three the root must be the LAST part of the union, because the
   value that leaves the iteration is the one the last definition produced.
   Relying on the call sites to pass the newer part as GA would let a third
   call site passing its arguments the other way move the live-out copy with
   no diagnostic.  So the rule is stated here instead: the root is the member
   with the greatest index, which is the latest in program order, and
   lms_set_lrange_dates asserts it.  */

static bool
lms_lrange_union (const auto_vec<lms_lrange_part *> &lr,
		      lms_lrange_part *ga, lms_lrange_part *gb)
{
  int a, b;

  if (!ga || !gb || ga == gb)
    return false;
  a = lms_lrange_root (lr, ga->self);
  b = lms_lrange_root (lr, gb->self);
  if (a == b)
    return false;
  if (a < b)
    std::swap (a, b);
  lr[b]->parent = a;
  return true;
}

/* Build the live ranges of SEQ.  One per definition of a hard register, in
   body order, with every reference to that register attached to the range
   the reaching definition opened.  */

/* IS THE OPERAND AT USEIDX TIED TO A DESTINATION?

   Per operand, not per instruction.  lvx_insn_has_tied_operand_p answers
   "does this insn carry any tie", which for copy propagation rejects far too
   much: an instruction may have a tied accumulator and separately read an
   untied value through a copy, and only the first is a reason to refuse.

   USEIDX indexes the arc builder's sub-rtx walk, not recog_data.operand[], so
   the two are joined by POINTER IDENTITY: lms_reg_at gives the location
   inside the pattern, and recog_data.operand_loc[] holds those same
   locations.  A register number is not a key -- one instruction can mention
   one regno for two different values.

   Answers TRUE when it cannot tell, which is the direction that refuses the
   transformation rather than performing it unsoundly.  */

bool
lms_operand_tied_p (rtx_insn *insn, int useidx)
{
  const operand_alternative *alt;
  rtx *loc;

  if (useidx < 0)
    return true;
  loc = lms_reg_at (&PATTERN (insn), useidx);
  if (loc == NULL)
    return true;
  if (recog_memoized (insn) < 0)
    return true;
  extract_insn (insn);
  /* PREPROCESS_CONSTRAINTS, OR WHICH_OP_ALT READS ANOTHER INSN'S TABLE.

     `recog_op_alt' is filled per insn CODE by preprocess_constraints, and
     which_op_alt indexes it as `which_alternative * recog_data.n_operands'.
     extract_insn and constrain_operands fill `recog_data' and choose the
     alternative but leave that table alone -- recog.h says so beside the
     declaration: "Only valid after calling preprocess_constraints and
     constrain_operands."

     Without this call the predicate reads whatever insn was preprocessed
     last, with this insn's operand count and alternative index: a segfault
     when that table is shorter, and a silently wrong answer otherwise, which
     is the worse half.  */
  preprocess_constraints (insn);
  if (!constrain_operands (1, get_enabled_alternatives (insn)))
    return true;
  if (which_alternative < 0)
    return true;
  if (which_alternative >= recog_data.n_alternatives)
    return true;
  alt = which_op_alt ();
  if (alt == NULL)
    return true;
  for (int i = 0; i < recog_data.n_operands; i++)
    if (recog_data.operand_loc[i] == loc)
      return alt[i].matches >= 0 || alt[i].matched >= 0;
  /* The arc names a register the constrained operand list does not: a
     hard-coded operand or one inside a sub-expression.  Not rewritable.  */
  return true;
}

/* IS THIS LIVE-OUT ARC'S RANGE ONE THE COLOURING CANNOT FREE?

   The drop promises the body writes a name of its own.  A value carried across
   the back edge cannot promise it: name 0 comes from the preheader, which wrote
   the architected register, so the pin holds that register and the body does
   write it.  Ranges do not exist when the arcs are built, so the test is on the
   instruction -- does it define a register live on entry to the loop header.  */

/* WILL THE DRAIN RECONCILE WHAT THIS ARC PROTECTS?

   The drop and the reconciliation must be decided from ONE set.  Asking
   only whether the defining instruction writes a register live-in at the
   loop HEADER finds the values carried across the back edge, which are
   pinned and keep their arcs; dropping everything else on the expectation
   that the drain copies it back is a drop wider than its promise.

   The drain's copy loop and lms_verify_liveout_split both iterate
   EXIT_LIVE ranges that are def-headed and not use-headed, which is a
   strictly smaller set.  A definition outside it would lose its arc and gain
   no copy: the scheduler is then free to hoist the next iteration's write of
   a live-out register above the exit branch, and the exit returns a value
   one iteration too far -- exactly the unsoundness -mlms-drop-liveout-arcs
   is documented to have and is refused with codegen for, here reached with
   a wild store from a register holding the next iteration's data.

   So the predicate is the drain's own: an arc is droppable only where the
   range its definition HEADS is one the drain will copy back.  The
   colouring's names cannot be asked here -- it has not run -- which is what
   lms_verify_liveout_split checks afterwards, so drop and verification
   are bound over ONE set.  */

bool
lms_liveout_arc_reconciled_p (const auto_vec<lms_lrange_part *> &lr,
				  unsigned q)
{
  bool found = false;

  for (unsigned k = 0; k < lr.length (); k++)
    {
      lms_lrange_part *g = lr[k];

      if (g->effects.is_empty ()
	  || lms_lrange_root (lr, (int) k) != (int) k
	  || g->effects[0].insn != q)
	continue;
      /* A range this instruction heads but the drain will not copy: the arc
	 is real and must stay.  */
      if (!g->exit_live || !g->effects[0].is_def)
	return false;
      /* The PIN is real: name 0 of a use-headed range is the architected
	 register the preheader wrote, so the arc into its next definition
	 cannot be dropped.  Freeing it by a preheader copy was built, measured
	 and withdrawn -- the drain then identifies its iteration wrongly --
	 and the kernel copy attacks the arc instead.  */
      if (g->use_first)
	return false;

      /* AND WILL THE RENAMING GIVE IT A NAME?  The colouring assigns the
	 NAMES, which is what lms_verify_liveout_split's second test reads;
	 RENAMED is set by the hold guards and the noname paths, all of which live
	 in lms_build_lranges -- a function taking neither sigma nor II, whose
	 result the drop site has already built and is passing in here.  So that
	 answer IS available at the decision, and withholding it makes the drop
	 wider than the promise: nearly every loop refused at emission for this
	 reason has a finished schedule and a range with RENAMED clear.  Only a
	 name colliding with the architected register needs the colouring and
	 stays unpredictable here.

	 Keeping the arc is the whole remedy: the loop then schedules WITH the
	 constraint, which is what it would have done had the drop never promised
	 anything, instead of discarding a finished schedule.  */
      if (lms_liveout_renamed_only && !g->renamed)
        return false;
      found = true;
    }
  return found;
}

bool
lms_liveout_arc_pinned_p (class loop *loop,
			      const auto_vec<rtx_insn *> &seq, unsigned q)
{
  df_ref def;

  if (q >= seq.length ())
    return true;
  FOR_EACH_INSN_DEF (def, seq[q])
    if (DF_REF_REGNO (def) < FIRST_PSEUDO_REGISTER
	&& bitmap_bit_p (df_get_live_in (loop->header), DF_REF_REGNO (def)))
      return true;
  return false;
}

/* DID THE SPLIT ACTUALLY HAPPEN?

   -mlms-liveout-split drops the CTRL_LIVEOUT arcs on the expectation that the
   renaming writes a name of its own and the drain reconciles it.  That is
   decided after scheduling, so it is a commitment to be checked, not a fact to
   be assumed: a range that came out holding its architected register has a
   body instruction writing what the exit edge reads, with the arc that said so
   removed.  The loop is refused rather than emitted.

   Checked over the whole set rather than a recorded subset, because the arcs
   were dropped for all of them: every exit-live range with a body definition
   must be renamed, and no name of it may be its own regno.  */

bool
lms_verify_liveout_split (const auto_vec<lms_lrange_part *> &lr,
			      int *nbad_out)
{
  int nbad = 0;

  *nbad_out = 0;
  for (unsigned k = 0; k < lr.length (); k++)
    {
      lms_lrange_part *g = lr[k];

      if (g->effects.is_empty () || !g->exit_live
	  || lms_lrange_root (lr, (int) k) != (int) k
	  || !g->effects[0].is_def)
	continue;
      /* THE CHECK MUST MATCH THE DROP.  A USE_FIRST range keeps its arc -- its
	 name 0 is pinned to the register the preheader wrote, so it does write
	 the architected register in the body -- and demanding the promise of it
	 anyway refuses ranges whose arcs were correctly kept.  A verifier
	 stricter than the transformation it guards reports the transformation's
	 successes as failures.  */
      if (g->use_first)
	continue;
      if (!g->renamed)
	{
	  nbad++;
	  continue;
	}
      for (int j = 0; j < g->p2unroll && j < LMS_MAX_KUNROLL; j++)
	if (g->reg[j] == (int) g->regno)
	  {
	    nbad++;
	    break;
	  }
    }
  *nbad_out = nbad;
  return nbad == 0;
}

/* The entry for SLOT of insn I, or NULL if that operand was not propagated.  */

const lms_prop *
lms_prop_lookup (const auto_vec<lms_prop> *prop, unsigned i, int slot)
{
  if (prop == NULL || slot < 0)
    return NULL;
  for (unsigned k = 0; k < prop->length (); k++)
    if ((*prop)[k].insn == i && (*prop)[k].slot == slot)
      return &(*prop)[k];
  return NULL;
}

/* THE EXIT LIVENESS OF EACH BRANCH, CAPTURED BEFORE ANY MUTATION.

   For every jump in SEQ, the registers live on its out-of-loop successors.
   lms_build_lranges needs this to decide which ranges are live out, and
   cannot compute it from `jbb->succs' at the point of use: that is correct
   on the probe path and a NULL dereference on the codegen one, where
   lms_make_nodes has already created blocks and redirected edges, so a
   successor can be a block DF has never seen and `df_get_live_in' returns
   nothing at all.

   A null check there would be the wrong repair: a branch whose exit liveness
   silently read as empty leaves every range it should have marked `exit_live'
   unmarked, and the renaming then rewrites a value the exit path reads --
   a miscompile in place of a crash.  The liveness wanted is the ORIGINAL
   loop's, so it is taken while that is still what the CFG holds and threaded
   in.

   A HARD_REG_SET rather than a bitmap because the consumer only ever asks
   about hard registers, and because a value type needs no freeing on the
   paths that bail out early.  */

void
lms_capture_exit_live (const auto_vec<rtx_insn *> &seq,
			   auto_vec<HARD_REG_SET> &xl)
{
  xl.safe_grow_cleared (seq.length ());
  for (unsigned i = 0; i < seq.length (); i++)
    {
      basic_block jbb;
      edge e;
      edge_iterator ei;

      CLEAR_HARD_REG_SET (xl[i]);
      if (!JUMP_P (seq[i]) || (jbb = BLOCK_FOR_INSN (seq[i])) == NULL)
	continue;
      FOR_EACH_EDGE (e, ei, jbb->succs)
	{
	  bitmap lin;
	  bool inbody = false;

	  for (unsigned z = 0; z < seq.length (); z++)
	    if (BLOCK_FOR_INSN (seq[z]) == e->dest)
	      {
		inbody = true;
		break;
	      }
	  if (inbody || (lin = df_get_live_in (e->dest)) == NULL)
	    continue;
	  for (int r = 0; r < FIRST_PSEUDO_REGISTER; r++)
	    if (bitmap_bit_p (lin, r))
	      SET_HARD_REG_BIT (xl[i], r);
	}
      if (dump_file && lms_probe && JUMP_P (seq[i]))
	{
	  fprintf (dump_file, ";; lvx cms:   XLIVE body %u uid=%d bb=%d:",
		   i, INSN_UID (seq[i]), jbb->index);
	  for (int r = 0; r < FIRST_PSEUDO_REGISTER; r++)
	    if (TEST_HARD_REG_BIT (xl[i], r))
	      fprintf (dump_file, " r%d", r);
	  fprintf (dump_file, "\n");
	}
    }
}

/* A LOOP-INVARIANT RANGE: every reference is a read, so the body never writes
   it and its value comes from outside the loop.  */

bool
lms_lrange_invariant_p (const auto_vec<lms_lrange_part *> &lr,
			    int root)
{
  bool any = false;

  for (unsigned k = 0; k < lr.length (); k++)
    {
      if (lr[k]->effects.is_empty ()
	  || lms_lrange_root (lr, (int) k) != root)
	continue;
      for (unsigned e = 0; e < lr[k]->effects.length (); e++)
	{
	  if (lr[k]->effects[e].is_def)
	    return false;
	  any = true;
	}
    }
  if (!any)
    return false;

  /* AND NO WIDE DEFINITION MAY REACH THIS SPAN.

     "No definition among its own effects" is not "not written in the body":
     DF reports a tuple reference once at its BASE register, so the other
     words of a wide definition are accounted NOWHERE.  A range sitting on one
     of those words sees no definition of its own and looks invariant while
     its value is produced by that write, and relocating it to a preheader
     copy would feed it the INCOMING value while its real producer is inside
     the loop.  So the predicate has to ask, and in practice every range it
     would otherwise call invariant is reached by a wide DEF, which leaves it
     with no population until the non-base words of a wide reference are
     accounted somewhere -- a structural fix that neither a copy nor an
     exemption substitutes for.  */
  {
    unsigned rlo = lr[root]->regno;
    unsigned rhi = rlo + MAX (lr[root]->nregs, 1);

    for (unsigned k = 0; k < lr.length (); k++)
      {
	if (lr[k]->effects.is_empty ()
	    || lms_lrange_root (lr, (int) k) == root)
	  continue;
	for (unsigned e = 0; e < lr[k]->effects.length (); e++)
	  {
	    unsigned base, top;

	    if (!lr[k]->effects[e].is_def
		|| lr[k]->effects[e].slot < 0
		|| MAX (lr[k]->effects[e].nregs, 1) <= 1)
	      continue;
	    base = lr[k]->regno + lr[k]->effects[e].offset;
	    top = base + MAX (lr[k]->effects[e].nregs, 1);
	    if (rlo < top && base < rhi)
	      return false;
	  }
      }
  }
  return true;
}

/* PROBE: clear RENAMED and say which guard did it, for the
   ranges whose holding is under investigation.  Every guard between the
   optimistic reset and the colouring is silent, so a range that comes out
   held names no reason; this makes the first one that clears it say so.  */

/* Mark a PART unrenameable and record why, first cause winning.  */

static void
lms_set_noname (lms_lrange_part *p, enum lms_noname_cause why)
{
  if (p->noname_why == LVX_NONAME_NONE)
    p->noname_why = (unsigned char) why;
  p->noname = true;
}

/* Body order over a part's effects, for the merge a re-rooting performs.
   Stable within one instruction on the slot, so a read-modify-write operand
   keeps the position the build gave it.  */

static int
lms_effect_insn_cmp (const void *pa, const void *pb)
{
  const lms_effect *a = (const lms_effect *) pa;
  const lms_effect *b = (const lms_effect *) pb;

  /* A DELAYED REFERENCE IS NOT IN THIS INSTANCE'S ORDER, so it sorts LAST and
     not by its instruction.  It reads instance I - 1, which is why the cyclic
     normalisation APPENDS it rather than inserting it where the body has it;
     body order would put it before the definition that heads the range, and
     `effects[0].is_def' -- the test for "the body never writes this register"
     -- would then be false for every loop-carried value.

     That is not hypothetical: it is what sorting by instruction alone did to
     s255's two carried scalars, holding both, keeping the WAR arcs renaming
     would have removed and taking RecMII from 1 to 27.  */
  if (a->delayed != b->delayed)
    return a->delayed ? 1 : -1;
  if (a->insn != b->insn)
    return a->insn < b->insn ? -1 : 1;
  if (a->slot != b->slot)
    return a->slot < b->slot ? -1 : 1;
  return 0;
}

/* ------------------------------------------------------------------ *
   CARVING EXTENDED LIVE RANGES.  docs/lms-liverange-carving.md states the
   algorithm and the reasoning; this is its implementation.

   The incremental scan below keeps, per hard register, the range open on it,
   and stores on each range a BASE with every reference's offset measured from
   it.  A reference wider than the range found under its base then has no home,
   because widening mid-walk moves every offset already recorded.  Carving
   removes the obstacle rather than repairing it: an effect keeps its own
   ABSOLUTE register, the span is the union of the references' spans, and the
   offsets are computed once at the end.  Nothing is ever revised, so merging
   two classes is a concatenation of effect vectors and no arithmetic at all.

   THE ONE RULE is that a reference spanning several registers forces their
   current classes to be ONE class, because one reference cannot be rewritten
   two ways.  Everything the scan needs re-rooting, a clash guard and a widen
   hold for follows from that rule plus deriving the span.  */

/* DO TWO SPANS OVERLAP IN A WAY THAT IS A DEFECT?

   Intersecting is not the question.  Three relations are sound and one is not:

     DISJOINT   nothing to decide.
     EQUAL      two generations of one value, which share their storage
		legitimately and are separated in TIME, not in registers.
     NESTED     a sub-span carved out of a wider value -- the quad [8,12) and
		the pair [10,12) killed inside it.  Sound in all four
		renamed/held combinations, because carving unions a class with
		any later reference that spans both: a reference able to see
		the two as one value puts them in one class, so a nesting that
		survives to here is one no reference spans.
     STRADDLING  neither contains the other.  The defect: renamed apart, one
		moves to a fresh aligned tuple and the other elsewhere, and
		they stop naming the same storage while a reference still
		treats them as one.

   NESTED IS SOUND ONLY UNDER CARVING, and the reason is the carving rule and
   not a property of nesting.  What makes a surviving nesting safe is that any
   reference able to see the two as ONE value has already put them in one
   class -- which is CARVE's line 10, a reference unioning the classes of every
   register it spans.  The scan does not do that: a reference wider than the
   class found under its base is HELD or RE-ROOTED, never unioned, so under the
   scan a nesting can survive WITH a reference spanning both, and renaming them
   apart makes that reference read half of one value and half of another.

   Measured, and the reason this says `only': admitting nesting under the scan
   miscompiles validation's `mullane' on lvx-1 -- x86 789880 against lvx 600298
   -- where a 128-bit pair is packed byte by byte.  It was committed as an
   independent correction on lvx-2 evidence alone, which is what running one
   core rather than both buys.

   STRADDLING cannot arise on LVX at all, sub-tuples being aligned, which is why
   it is counted rather than assumed.  */

static inline bool
lms_span_straddle_p (unsigned alo, unsigned ahi, unsigned blo, unsigned bhi)
{
  if (ahi <= blo || bhi <= alo)
    return false;				/* disjoint */
  if (alo == blo && ahi == bhi)
    return false;				/* two generations of one value */
  if (!lms_carve)
    return true;	/* NESTING IS A DEFECT UNDER THE SCAN: see above */
  if (alo >= blo && ahi <= bhi)
    return false;				/* a inside b */
  if (blo >= alo && bhi <= ahi)
    return false;				/* b inside a */
  return true;
}

static int
lms_carve_fresh (auto_vec<lms_lrange_part *> &lr, unsigned r, int nr)
{
  lms_lrange_part *n = new lms_lrange_part ();

  n->regno = r;
  n->nregs = nr;
  n->use_first = false;
  n->exit_live = false;
  n->renamed = false;
  n->noname = false;
  n->noname_why = LVX_NONAME_NONE;
  n->p2unroll = 1;
  n->ec = false;
  n->capped = false;
  n->tiedroot = false;
  n->self = n->parent = (int) lr.length ();
  n->first_date = n->last_date = 0;
  lr.safe_push (n);
  return (int) lr.length () - 1;
}

/* Merge class B into class A and return the survivor, which is the LOWER
   index -- so a class's index stays its position in program order, which is
   what lms_lrange_union documents three consumers as relying on.  The effects
   move verbatim: they carry absolute registers, so there is nothing to
   shift.  */

static int
lms_carve_merge (auto_vec<lms_lrange_part *> &lr, int *gen, int a, int b)
{
  unsigned lo, hi;

  if (a == b || a < 0 || b < 0)
    return a < 0 ? b : a;
  if (b < a)
    std::swap (a, b);
  for (unsigned q = 0; q < lr[b]->effects.length (); q++)
    lr[a]->effects.safe_push (lr[b]->effects[q]);
  lr[b]->effects.truncate (0);
  lr[a]->exit_live |= lr[b]->exit_live;
  lr[a]->use_first |= lr[b]->use_first;
  if (lr[b]->noname)
    lms_set_noname (lr[a], (enum lms_noname_cause) lr[b]->noname_why);
  lo = MIN (lr[a]->regno, lr[b]->regno);
  hi = MAX (lr[a]->regno + (unsigned) MAX (lr[a]->nregs, 1),
	    lr[b]->regno + (unsigned) MAX (lr[b]->nregs, 1));
  lr[a]->regno = lo;
  lr[a]->nregs = (int) (hi - lo);
  for (int x = 0; x < FIRST_PSEUDO_REGISTER; x++)
    if (gen[x] == b)
      gen[x] = a;
  return a;
}

/* ------------------------------------------------------------------ *
   CARVE OVER TWO REPLICAS, WITH KILLING DEFINITIONS AS THE ONLY ROOTS.

   The single-replica form of this file needed a cyclic normalisation to
   handle a register read before it is written -- a read of the previous
   iteration's value -- and that normalisation is where the algorithm kept
   going wrong: it folds "the earliest use-headed class of register R into the
   latest def-headed one", which is a statement about ONE class per register
   and stops being well defined as soon as carving produces several.

   SCANNING TWO REPLICAS OF THE BODY REMOVES THE PASS RATHER THAN FIXING IT.
   A use in the second replica that precedes its definition there finds its
   reaching definition in the first, so the wrap is an ordinary reaching-
   definition question and `delayed' is a POSITION -- the reference was
   collected in replica two -- rather than a flag some later pass applies.

   TWO REPLICAS ARE EXACTLY ENOUGH, and that is a property of registers and not
   a budget.  A register dependence carries omega 0 or 1 and nothing else: a
   read sees either a definition earlier in this copy or the last one in the
   previous copy.  (Only the MEMORY arcs take a larger omega, from the
   dependence distance.)  So no third replica can collect anything.

   THE SECOND REPLICA OPENS NO ROOTS.  The twin of a replica-one root would
   collect a translate of what that root already collects, so it is discarded
   -- implemented by not creating it, and by stopping collection of a register
   at its re-definition so the forward references are not gathered twice.

   TWO SCANS, AND WHAT EACH IS FOR:

     scan 1  grows a tree from every KILLING definition.  A use whose every
	     register is reached by a root joins it; a reference that spans
	     several roots MERGES them, because a reference able to see them
	     as one value is what makes them one value -- that is the
	     assembled tuple, a pair written as two halves and read as a pair.
	     Everything else -- a use no root reaches, a partial or predicated
	     definition, a tied one -- is SKIPPED, not held: it is simply not
	     yet known whether it belongs to a tree.

     scan 2  takes the skipped references.  One whose span lies inside a tree
	     assembled by scan 1 joins that tree and holds it; one that lies
	     inside none gets a range of its own, held.  A loop-invariant
	     register -- read in the body, never written -- is the second case
	     and lands there structurally rather than by a guard.

   WHY RENAMABILITY STOPS BEING A PREDICATE.  A tree exists because a killing
   definition rooted it, so `effects[0]' IS that definition by construction and
   the span is wholly produced each iteration by construction.  The
   single-replica form built a class for every reference and then tested
   whether it happened to satisfy those properties, which is the same answer
   arrived at from the wrong side -- and getting that test wrong is silent
   three different ways.  */

/* THE INPUT A DEFINITION IS TIED TO, or -1.

   Per OPERAND and not per instruction, which is the distinction that matters
   here: lvx_insn_has_tied_operand_p answers "does this insn carry any tie",
   and using it to disqualify a destination disqualifies every destination on
   an instruction that happens to tie something else.

   Same care as the tie unification below -- the non-aborting constrain, and
   the alternative's range tested before which_op_alt asserts it.  */

static int
lms_def_tied_source (rtx_insn *insn)
{
  rtx set = single_set (insn);
  const operand_alternative *op_alt;
  int nop, d = -1, m;
  rtx u;

  if (!set || !REG_P (SET_DEST (set))
      || REGNO (SET_DEST (set)) >= FIRST_PSEUDO_REGISTER)
    return -1;
  if (!INSN_P (insn) || INSN_CODE (insn) < 0)
    return -1;
  extract_insn (insn);
  if (!constrain_operands (1, get_enabled_alternatives (insn)))
    return -1;
  preprocess_constraints (insn);
  if (!IN_RANGE (which_alternative, 0, recog_data.n_alternatives - 1))
    return -1;
  nop = recog_data.n_operands;
  op_alt = which_op_alt ();
  for (int o = 0; o < nop; o++)
    if (recog_data.operand[o] == SET_DEST (set))
      {
	d = o;
	break;
      }
  if (d < 0 || (m = op_alt[d].matched) < 0 || m >= nop)
    return -1;
  u = recog_data.operand[m];
  if (!u || !REG_P (u) || REGNO (u) >= FIRST_PSEUDO_REGISTER)
    return -1;
  return (int) REGNO (u);
}

struct lms_carve_ref
{
  unsigned insn;
  int slot;
  unsigned regno;		/* absolute base of THIS reference */
  int nregs;
  bool is_def;
  bool kill;			/* a definition that writes every byte */
  bool relaxed;
  bool indirect;		/* a branch's read of its exit edge */
  bool prop_delayed;		/* a propagated operand reading the previous
				   instance, from lms_prop_lookup */
  bool vcopy;			/* rooted on the model of a copy inserted in
				   front of it, because its input is tied */
  bool vcopy_self;		/* and the tied input is this same register --
				   an accumulator, where removing the copy is
				   the easy coalescing case */
  bool vcopy_unaligned;		/* a tied definition the copy could NOT root,
				   because its span is not an expressible
				   tuple */
  int cls;			/* the class it joined, or -1 */
};

/* Enumerate every reference of SEQ in body order, uses before definitions
   within an instruction and a branch's indirect reads between them, exactly as
   the scan does -- one effect per OPERAND and not per register word.  */

static void
lms_carve_collect (const auto_vec<rtx_insn *> &seq,
		       const auto_vec<HARD_REG_SET> *pre_xlive,
		       const auto_vec<lms_prop> *prop, bitmap touched,
		       auto_vec<lms_carve_ref> &refs)
{
  for (unsigned i = 0; i < seq.length (); i++)
    {
      df_ref ref;
      auto_vec<int> seenuse, seendef;

      FOR_EACH_INSN_USE (ref, seq[i])
	{
	  rtx *uloc = DF_REF_LOC (ref);
	  rtx ureg = (uloc && *uloc && REG_P (*uloc)) ? *uloc
						     : DF_REF_REG (ref);
	  int nr = ureg && REG_P (ureg) ? REG_NREGS (ureg) : 1;
	  unsigned r = (ureg && REG_P (ureg)) ? REGNO (ureg)
					      : DF_REF_REGNO (ref);
	  lms_carve_ref cr;

	  if (r >= FIRST_PSEUDO_REGISTER)
	    continue;
	  cr.insn = i;
	  cr.slot = lms_reg_index (PATTERN (seq[i]), DF_REF_LOC (ref));
	  cr.nregs = nr;
	  cr.is_def = false;
	  cr.kill = false;
	  cr.indirect = false;
	  cr.prop_delayed = false;
	  cr.vcopy = cr.vcopy_self = cr.vcopy_unaligned = false;
	  cr.cls = -1;
	  cr.relaxed = (lms_relax_lookup (seq[i], cr.slot) != NULL);
	  {
	    const lms_prop *pe = lms_prop_lookup (prop, i, cr.slot);

	    if (pe)
	      r = pe->regno, cr.prop_delayed = pe->delayed;
	  }
	  cr.regno = r;
	  if (cr.slot >= 0)
	    {
	      if (seenuse.contains (cr.slot))
		continue;
	      seenuse.safe_push (cr.slot);
	    }
	  refs.safe_push (cr);
	}

      if (JUMP_P (seq[i]) && BLOCK_FOR_INSN (seq[i]) != NULL)
	{
	  basic_block jbb = BLOCK_FOR_INSN (seq[i]);
	  HARD_REG_SET xlive;
	  edge e;
	  edge_iterator ei;

	  if (pre_xlive && i < pre_xlive->length ())
	    xlive = (*pre_xlive)[i];
	  else
	    {
	      CLEAR_HARD_REG_SET (xlive);
	      FOR_EACH_EDGE (e, ei, jbb->succs)
		{
		  bitmap lin;
		  bool inbody = false;

		  for (unsigned z = 0; z < seq.length (); z++)
		    if (BLOCK_FOR_INSN (seq[z]) == e->dest)
		      {
			inbody = true;
			break;
		      }
		  if (inbody || (lin = df_get_live_in (e->dest)) == NULL)
		    continue;
		  for (int r = 0; r < FIRST_PSEUDO_REGISTER; r++)
		    if (bitmap_bit_p (lin, r))
		      SET_HARD_REG_BIT (xlive, r);
		}
	    }
	  for (int r = 0; r < FIRST_PSEUDO_REGISTER; r++)
	    {
	      lms_carve_ref cr;

	      if (!TEST_HARD_REG_BIT (xlive, r) || !bitmap_bit_p (touched, r))
		continue;
	      cr.insn = i;
	      cr.slot = LMS_SLOT_INDIRECT;
	      cr.regno = (unsigned) r;
	      cr.nregs = 1;
	      cr.is_def = false;
	      cr.kill = false;
	      cr.relaxed = false;
	      cr.indirect = true;
	      cr.prop_delayed = false;
	      cr.vcopy = cr.vcopy_self = cr.vcopy_unaligned = false;
	      cr.cls = -1;
	      refs.safe_push (cr);
	    }
	}

      FOR_EACH_INSN_DEF (ref, seq[i])
	{
	  rtx *dloc = DF_REF_LOC (ref);
	  rtx reg = (dloc && *dloc && REG_P (*dloc)) ? *dloc
						    : DF_REF_REG (ref);
	  int nr = reg && REG_P (reg) ? REG_NREGS (reg) : 1;
	  unsigned r = (reg && REG_P (reg)) ? REGNO (reg)
					    : DF_REF_REGNO (ref);
	  lms_carve_ref cr;

	  if (r >= FIRST_PSEUDO_REGISTER)
	    continue;
	  cr.insn = i;
	  cr.slot = lms_reg_index (PATTERN (seq[i]), DF_REF_LOC (ref));
	  cr.regno = r;
	  cr.nregs = nr;
	  cr.is_def = true;
	  cr.relaxed = false;
	  cr.indirect = false;
	  cr.prop_delayed = false;
	  cr.cls = -1;
	  /* A KILLING definition writes every byte, unconditionally, and is
	     not read by the instruction that writes it.  The three exclusions
	     are the three hazards: a partial write leaves bytes belonging to
	     instance I - P2UNROLL, a predicated one leaves the whole value
	     there, and a tied one needs source and destination in the same
	     register, which expansion is exactly what refuses.  */
	  cr.vcopy = cr.vcopy_self = cr.vcopy_unaligned = false;
	  {
	    bool whole = ((DF_REF_FLAGS (ref) & DF_REF_PARTIAL) == 0
			  && GET_CODE (PATTERN (seq[i])) != COND_EXEC);
	    int tsrc = whole ? lms_def_tied_source (seq[i]) : -1;

	    /* A TIED DEFINITION CAN STILL ROOT A RENAMABLE RANGE, on the model
	       of a COPY inserted in front of it.  The copy is then the root --
	       a full unconditional write of the whole span -- and the tied
	       operand is an interior read-modify-write, so expansion's
	       precondition holds.  Removing the copies again is a coalescing
	       problem, and the easy case is marked: where the tied input is
	       this same register the instruction is an accumulator and the
	       copy runs between two names of ONE live range.

	       Counted, not emitted.  */
	    bool copyable = false;

	    /* THE COPY MUST DEFINE THE WHOLE TUPLE, and that is the condition
	       the whole construction rests on: the copy is the ROOT, so if it
	       wrote only part of [R, R + NR) the root would not be a killing
	       definition of its own span and the bytes it left alone would
	       belong to instance I - P2UNROLL -- the partial-write hazard
	       again, arrived at silently through a transformation meant to
	       remove a hold.

	       So NR comes from the destination REG as written, whose mode
	       carries the real width, and the base must be ALIGNED for that
	       width or the tuple copy is not expressible on this target at
	       all: a pair at an odd register and a quad off a multiple of four
	       have no register name.  Refusals are counted rather than
	       silently falling back to a narrower copy.  */
	    if (tsrc >= 0 && lms_carve_tiedcopy)
	      copyable = (nr >= 1 && nr <= 4 && pow2p_hwi (nr)
			  && (r % (unsigned) nr) == 0
			  && r + (unsigned) nr <= FIRST_PSEUDO_REGISTER);
	    cr.kill = whole && (tsrc < 0 || copyable);
	    if (whole && tsrc >= 0)
	      {
		cr.vcopy = copyable;
		cr.vcopy_self = copyable && ((unsigned) tsrc == r);
		cr.vcopy_unaligned = (lms_carve_tiedcopy && !copyable);
	      }
	  }
	  if (cr.slot >= 0)
	    {
	      if (seendef.contains (cr.slot))
		continue;
	      seendef.safe_push (cr.slot);
	    }
	  refs.safe_push (cr);
	}
    }
}

/* Push one reference onto class C as an effect.  */

static void
lms_carve_push (auto_vec<lms_lrange_part *> &lr, int c,
		    const lms_carve_ref &cr, bool delayed)
{
  lms_effect e;

  e.insn = cr.insn;
  e.slot = cr.slot;
  e.nregs = cr.nregs;
  e.is_def = cr.is_def;
  e.delayed = delayed || cr.prop_delayed;
  e.offset = 0;				/* derived by lms_carve_finish */
  e.relaxed = cr.relaxed;
  e.regno = cr.regno;
  /* ONE EFFECT PER OPERAND PER CLASS, and a DEFINITION wins.

     For LMS_SLOT_INDIRECT this is one read per class rather than one per
     register: every register of a tuple resolves to the same class, and the
     per-register enumeration of a branch's exit-live set would otherwise push
     the same effect once per word.

     For a real operand slot it is the READ-MODIFY-WRITE rule.  DF reports
     such an operand twice, as a use and as a definition at one location, and
     it is ONE reference: source and destination are the same register by
     construction.  Two effects would DATE IT TWICE -- the read at its read
     cycle and the write at its write cycle -- and the range's interval would
     then cover the latency between them although no value is live across it.

     That is not cosmetic.  tsvc.c's s343 loop 3 reads and writes r5 at body
     insn 2 and the operand reached scan 2 as two references, so the range
     came out [31,48] where the scan has [33,48] -- a life of 17 at II=15.
     One name for a life longer than the interval is a range colliding with
     ITSELF at the next iteration's offset, which lms_verify_lr_antidep
     reports as `conf=1 held=1 pair=7/7/r5@18' and the emission refuses with
     "a dropped anti-dependence is not separated".  Same loop, same two
     effects, under `main' loop 25.

     The rule lives here rather than at the call sites because every path --
     scan 1's three branches, replica two's wrap and scan 2's placement --
     needs it, and scan 2 is the one that was missing it.  */
  for (unsigned q = 0; q < lr[c]->effects.length (); q++)
    if (lr[c]->effects[q].insn == cr.insn
	&& lr[c]->effects[q].slot == cr.slot)
      {
	if (cr.is_def)
	  lr[c]->effects[q].is_def = true;
	if (cr.indirect)
	  lr[c]->exit_live = true;
	if (e.delayed)
	  lr[c]->use_first = true;
	return;
      }
  lr[c]->effects.safe_push (e);
  if (cr.indirect)
    lr[c]->exit_live = true;
  if (e.delayed)
    lr[c]->use_first = true;
}

/* Every register of [R, R+NR) reached by a root, and the roots merged into
   one?  Returns the class, or -1 when some register is unreached.  */

static int
lms_carve_reach (auto_vec<lms_lrange_part *> &lr, int *root, unsigned r,
		     int nr, int *nmerge)
{
  unsigned lim = MIN (r + (unsigned) nr, (unsigned) FIRST_PSEUDO_REGISTER);
  int c = -1;
  unsigned x;

  for (x = r; x < lim; x++)
    if (root[x] < 0)
      return -1;
  for (x = r; x < lim; x++)
    {
      if (c < 0)
	c = root[x];
      else if (root[x] != c)
	{
	  c = lms_carve_merge (lr, root, c, root[x]);
	  if (nmerge)
	    (*nmerge)++;
	}
    }
  if (c >= 0)
    {
      unsigned lo = MIN (lr[c]->regno, r);
      unsigned hi = MAX (lr[c]->regno + (unsigned) MAX (lr[c]->nregs, 1), lim);

      lr[c]->regno = lo;
      lr[c]->nregs = (int) (hi - lo);
      for (x = r; x < lim; x++)
	root[x] = c;
    }
  return c;
}

/* The two-replica, two-scan carving.  */

static void
lms_carve_build (const auto_vec<rtx_insn *> &seq,
		     auto_vec<lms_lrange_part *> &lr,
		     const auto_vec<HARD_REG_SET> *pre_xlive,
		     const auto_vec<lms_prop> *prop, bitmap touched,
		     int *nroot_out, int *ndefer_out, int *nmerge_out,
		     int *nwrap_out)
{
  auto_vec<lms_carve_ref> refs;
  int root[FIRST_PSEUDO_REGISTER];
  bool stopped[FIRST_PSEUDO_REGISTER];
  int nroot = 0, ndefer = 0, nmerge = 0, nwrap = 0;
  int nvcopy = 0, nvcopy_self = 0, nvcopy_bad = 0, npartial = 0;
  int nlatewrap = 0;
  unsigned k;

  lms_carve_collect (seq, pre_xlive, prop, touched, refs);
  for (int x = 0; x < FIRST_PSEUDO_REGISTER; x++)
    root[x] = -1, stopped[x] = false;

  /* SCAN 1, REPLICA ONE: grow a tree from every killing definition.  */
  for (k = 0; k < refs.length (); k++)
    {
      lms_carve_ref &cr = refs[k];

      if (cr.is_def && cr.kill)
	{
	  unsigned lim = MIN (cr.regno + (unsigned) cr.nregs,
			      (unsigned) FIRST_PSEUDO_REGISTER);
	  int c = lms_carve_fresh (lr, cr.regno, cr.nregs);

	  for (unsigned x = cr.regno; x < lim; x++)
	    root[x] = c;
	  lms_carve_push (lr, c, cr, false);
	  cr.cls = c;
	  nroot++;
	  if (cr.vcopy)
	    {
	      nvcopy++, nvcopy_self += cr.vcopy_self ? 1 : 0;
	      lr[c]->tiedroot = true;
	    }
	}
      else if (!cr.is_def)
	{
	  int c = lms_carve_reach (lr, root, cr.regno, cr.nregs, &nmerge);

	  if (c < 0)
	    continue;			/* no root reaches it: scan 2 */
	  lms_carve_push (lr, c, cr, false);
	  cr.cls = c;
	}
      else
	{
	  /* A NON-KILLING DEFINITION MODIFIES THE VALUE IN PLACE, so it
	     belongs to the live range of the value it modifies -- the class
	     its register is already open in -- and it must NOT re-root,
	     because the bytes it leaves alone still hold instance
	     I - P2UNROLL's.  Attaching it HERE rather than leaving it to
	     scan 2 is what keeps it together with its own read.

	     Scan 2's rule is "the last tree whose span contains the
	     reference", and for a read-modify-write operand that is
	     routinely a class rooted LATER in the body, which splits one
	     operand across two roots: tsvc.c's s124 wrote r1 partially at
	     body insn 6, between two killing definitions of r1 at insns 5
	     and 11, and scan 2 put that write in insn 11's class while its
	     own read stayed in insn 5's.  The verifier counted the operand
	     twice (`dup', once on the DF def and once on the DF use) and
	     the loop was refused.  Worse than the refusal: the reads at
	     insns 10 and 11 were attributed to what insn 5 wrote, although
	     insn 6 had overwritten part of it, so the partition said the
	     wrong thing about the values as well.

	     The incremental scan has neither problem, and for a reason
	     worth stating: its `open[r]' advances on EVERY definition,
	     killing or not, so a partial write is interior to the part it
	     modifies by construction.  Carving derives its roots from the
	     killing definitions alone, so the non-killing ones have to be
	     placed, and this is where.

	     It is held either way -- a partial write cannot be renamed, and
	     a tied one needs source and destination in one register, which
	     is what expansion refuses -- so the hold scan 2 applied is
	     applied here instead, unchanged.  */
	  int c = lms_carve_reach (lr, root, cr.regno, cr.nregs, &nmerge);

	  if (c < 0)
	    continue;			/* no root reaches it: scan 2 */
	  /* A read-modify-write operand's use is already an effect of this
	     very class -- the uses of an instruction are collected before its
	     definitions -- and lms_carve_push folds the definition onto it.  */
	  lms_carve_push (lr, c, cr, false);
	  cr.cls = c;
	  lms_set_noname (lr[c], LVX_NONAME_PARTIAL);
	  npartial++;
	}
    }

  /* REPLICA TWO: collect only the WRAP.  No roots are opened -- the twin of a
     replica-one root collects a translate of what that root already has -- and
     a register's collection stops at its re-definition so the references after
     it are not gathered a second time.  */
  for (k = 0; k < refs.length (); k++)
    {
      const lms_carve_ref &cr = refs[k];
      unsigned lim = MIN (cr.regno + (unsigned) cr.nregs,
			  (unsigned) FIRST_PSEUDO_REGISTER);

      if (cr.is_def)
	{
	  for (unsigned x = cr.regno; x < lim; x++)
	    stopped[x] = true;
	  continue;
	}
      {
	bool halted = false;
	int c;

	for (unsigned x = cr.regno; x < lim; x++)
	  if (stopped[x])
	    halted = true;
	if (halted || cr.cls >= 0)
	  continue;			/* already collected, or past its def */
	c = lms_carve_reach (lr, root, cr.regno, cr.nregs, &nmerge);
	if (c < 0)
	  continue;
	lms_carve_push (lr, c, cr, true);
	refs[k].cls = c;
	nwrap++;
      }
    }

  /* SCAN 2: the references no tree collected.  One whose span lies inside a
     tree joins it and holds it; one that lies inside none gets a range of its
     own, also held.  */
  for (k = 0; k < refs.length (); k++)
    {
      lms_carve_ref &cr = refs[k];
      unsigned chi = cr.regno + (unsigned) MAX (cr.nregs, 1);
      int best = -1;

      if (cr.cls >= 0)
	continue;
      ndefer++;
      if (cr.vcopy_unaligned)
	nvcopy_bad++;
      /* THE CONTAINING TREE, and the simplest rule is the one that measures
	 best.  Three were tried on tsvc.c: this one (the last tree whose span
	 contains the reference) builds 108 pipelines; restricting it to the
	 tree whose ROOT reaches the reference's position builds 80; giving a
	 deferred USE its own range -- on the argument that no killing
	 definition reaches it, so its value comes from outside the loop --
	 builds 77.  Both refinements create about four hundred extra classes
	 on this file, and the class count is what the register pressure and
	 therefore the decline count follow.

	 So the rule stays crude deliberately, and §8 of
	 docs/lms-liverange-carving.md carries it as the open question rather
	 than this comment pretending it is settled.  */
      for (unsigned j = 0; j < lr.length (); j++)
	{
	  unsigned jlo, jhi;

	  if (lr[j]->effects.is_empty ())
	    continue;
	  jlo = lr[j]->regno;
	  jhi = jlo + (unsigned) MAX (lr[j]->nregs, 1);
	  if (cr.regno >= jlo && chi <= jhi)
	    best = (int) j;
	}
      if (best < 0)
	best = lms_carve_fresh (lr, cr.regno, cr.nregs);

      lms_carve_push (lr, best, cr, false);
      cr.cls = best;
      lms_set_noname (lr[best],
			  cr.is_def ? LVX_NONAME_PARTIAL : LVX_NONAME_REBASE);
    }

  /* A READ ITS CLASS DEFINES ONLY AFTERWARDS IS A READ OF THE PREVIOUS
     ITERATION, and it has to say so.

     Nothing reaches such a reference -- that is why scan 2 had it -- so if
     every definition in the class it joined lies AFTER it in body order, the
     value it reads was produced by the previous iteration and the reference
     is DELAYED.  Replica two exists to collect exactly these wrap reads with
     the flag set, and it skips anything already placed, so a reference that
     falls through to scan 2 was getting the flag from nowhere: the
     incremental scan's cyclic normalisation does this work and carving was
     silently dropping it.

     A PASS OVER THE FINISHED CLASSES, not a test inside scan 2.  Scan 2
     places references in BODY ORDER, so when a read is placed its class may
     not yet hold the definition that makes it a wrap -- fpquant16d16's read
     of r6 at body insn 1 CREATES its class, and the only definition of r6, at
     insn 4, joins it eight pushes later.  Testing at placement time sees an
     empty class and fires on nothing, which is what the first version of this
     did.

     What it costs is not the flag but the INTERVAL.  `use_first' shifts the
     name index by one, and without it the range's first date is the READ's
     rather than the definition's.  turbopfor's bitutil.c is where that bites:
     fpquant16d16's r6 range came out [17,32] -- a life of 15 -- where the
     scan has [32,33], a life of 1.  A HELD range whose life exceeds II
     collides with ITSELF at the next iteration's offset, which
     lms_verify_lr_antidep reports as `conf=2 held=2 pair=4/4/r6@18', and the
     loop is refused although its colouring, its register assignment, its node
     count and its kept anti-dependences are byte-identical to the scan's.
     Twenty of that file's loops, every one of them pipelining at the optimum
     II=2 under the scan.

     A class with NO definition is loop-invariant and is left alone: there is
     no previous instance to read, and its single name makes the index shift
     immaterial anyway.  */
  for (unsigned c = 0; c < lr.length (); c++)
    {
      unsigned firstdef = ~0u;

      if (lr[c]->effects.is_empty ())
	continue;
      for (unsigned q = 0; q < lr[c]->effects.length (); q++)
	if (lr[c]->effects[q].is_def)
	  firstdef = MIN (firstdef, lr[c]->effects[q].insn);
      if (firstdef == ~0u)
	continue;
      for (unsigned q = 0; q < lr[c]->effects.length (); q++)
	if (!lr[c]->effects[q].is_def
	    && !lr[c]->effects[q].delayed
	    && lr[c]->effects[q].insn < firstdef)
	  {
	    lr[c]->effects[q].delayed = true;
	    lr[c]->use_first = true;
	    nlatewrap++;
	  }
    }

  if (dump_file && lms_probe)
    lms_dump (";; lvx cms:   CARVE roots=%d defer=%d merge=%d wrap=%d"
		  " partial=%d latewrap=%d vcopy=%d vcopyself=%d"
		  " vcopybad=%d refs=%u classes=%u\n",
		  nroot, ndefer, nmerge, nwrap, npartial, nlatewrap, nvcopy,
		  nvcopy_self, nvcopy_bad, refs.length (), lr.length ());
  if (nroot_out)
    *nroot_out = nroot;
  if (ndefer_out)
    *ndefer_out = ndefer;
  if (nmerge_out)
    *nmerge_out = nmerge;
  if (nwrap_out)
    *nwrap_out = nwrap;
}

/* CARVE lines 14-17: derive each class's span from its references and turn
   their absolute registers into offsets.  Body order is restored because
   `effects[0]' is read as the definition that heads the range.  */

static void
lms_carve_finish (auto_vec<lms_lrange_part *> &lr)
{
  for (unsigned k = 0; k < lr.length (); k++)
    {
      unsigned lo = ~0u, hi = 0;

      if (lr[k]->effects.is_empty ())
	continue;
      for (unsigned q = 0; q < lr[k]->effects.length (); q++)
	{
	  const lms_effect &e = lr[k]->effects[q];

	  lo = MIN (lo, e.regno);
	  hi = MAX (hi, e.regno + (unsigned) MAX (e.nregs, 1));
	}
      lr[k]->regno = lo;
      lr[k]->nregs = (int) (hi - lo);
      for (unsigned q = 0; q < lr[k]->effects.length (); q++)
	lr[k]->effects[q].offset = (int) (lr[k]->effects[q].regno - lo);
      lr[k]->effects.qsort (lms_effect_insn_cmp);
    }
}

static void
lms_hold_range (const auto_vec<lms_lrange_part *> &lr, int root,
		    int guard)
{
  if (root < 0 || root >= (int) lr.length ())
    return;
  /* REPORT EVERY HOLD, not only the invariant ones.  Gating the report on
     invariance -- the relocation candidates -- has the side effect that a
     range with a definition, which is most of them and every range that
     appears in an antidep refusal, is held silently; the HELDBY lines present
     in a loop then belong to a different range than the conflict and invite a
     wrong attribution.  INV keeps the distinction without suppressing
     anything.  */
  if (lr[root]->renamed && dump_file && lms_probe)
    lms_dump (";; lvx cms:   HELDBY guard=%d lr%d r%u+%d inv=%d\n", guard,
		  root, lr[root]->regno, lr[root]->nregs,
		  lms_lrange_invariant_p (lr, root) ? 1 : 0);
  lr[root]->renamed = false;
}

/* THE RELAXATIONS A LOOP CAN BE ANALYSED AGAIN WITHOUT.

   Each removes a constraint the graph would otherwise carry -- an arc, or a
   range held in its register -- and each can make a loop worse as well as
   better: a lower RecMII starts the II ladder where no kernel colours, and a
   renamed range needs a register per instance in flight.  So each is
   counted per loop (only where it changed the answer), and a loop that
   fails BEFORE emission while one of them was in effect is analysed again
   without it, newest first, until it is the graph it had before.  A
   relaxation can then only help a loop, never cost it one.  */
bool lms_delayed_war_drop_on = true;

int lms_delayed_war_drops;

bool lms_wide_inside_on = true;

int lms_wide_inside_releases;

/* THE COMPOSITE IS A RELAXATION TOO, and it is the newest of them.  It looks
   like a pure structural tidy -- the same references, partitioned better --
   but the arc rules READ the partition: lms_antidep_real_p compares the two
   references' live-range ROOTS, and the GRAPH asks it, so composing changes
   which anti-dependences are dropped and therefore the schedule.  Measured on
   tsvc.c: 100 more arcs dropped and the sum of RecMII down 38.  A loop that
   fails while it is in effect is therefore analysed again without it, like
   every other relaxation, or the composite could cost a pipeline it cannot
   give back.  */
bool lms_composite_on = true;

int lms_composite_uses;

bool lms_retry_wanted;

/* AN INTERVAL NO EMITTABLE MODEL EXISTS AT, SEARCHED PAST.
   The claim negotiation runs after the II search has settled, and when no
   colouring model at that interval both linearises and survives the rename
   dry-run, the emission is certain to refuse the loop ("a cycle's reads and
   writes cannot be linearised") and the pipeline is lost.  Acceptance cannot
   simply colour with the claim instead: that raises the interval on many
   loops that emit fine at the lower one, for almost nothing gained.  So the
   decision is taken only where the loss is certain: the loop is analysed
   again with the search starting one interval above the one that failed.
   LINEAR_RETRY_II is the interval the pass asks for, II_FLOOR the one the
   search starts at; both are zero outside a retry.  */
int lms_ii_floor;

int lms_linear_retry_ii;

bool
lms_relaxed_p (void)
{
  return ((lms_delayed_war_drop_on && lms_delayed_war_drops > 0)
	  || (lms_wide_inside_on && lms_wide_inside_releases > 0)
	  || (lms_composite_on && lms_composite_uses > 0));
}

/* THE COMPOSITE SPANS: a wide value assembled from narrower writes.

   Post-RA a 128-bit value need not be written by one instruction -- two
   `copyd' can fill the halves of a pair, four can fill a quad -- and the walk
   keys every reference on its BASE register, so each write opens a range of
   its own and a later reference to the whole span finds only the first of
   them.  Today that is repaired when the containing reference arrives
   (re-rooting, retired 2026-12-28): the open part was re-keyed at the wider span and its
   siblings absorbed.  The repair refuses where it cannot re-key -- a piece
   already in a union, an earlier generation still claiming part of the span
   (`clash') -- and each refusal holds the range.

   THE CONSTRUCTIVE FORM, which this is.  Recognise the tiling BEFORE the
   walk, and let the first contributing write open ONE range of the whole
   span; the rest then meet an open range that contains them and attach as
   PARTIAL DEFINITIONS at their offsets, which is a path the walk already has
   and which holds nothing.  The composite is a renaming unit by construction
   rather than by repair.

   WHAT IT DOES NOT DO.  It adds no reference and moves none, so it cannot
   change any range's dates: FIRST_DATE is still the minimum over the actual
   definitions and LAST_DATE the maximum over the actual references.  The
   analysis is syntactic -- which writes cover which words, in program order --
   so it reads neither the schedule nor the colouring, and it leaves the
   dependence graph alone: the arcs a contributor keeps are the arcs it keeps
   today.  A composite that then fails to colour is DISSOLVED back to its
   parts, which is exactly the outcome a re-rooting refusal gives, so the
   technique wins or ties and cannot regress.

   THE FOUR CONDITIONS, from docs/lms-composite-virtual-definition.md section
   2.2, over the window between the first contributor and the last:

     1. COMPLETE TILING.  The contributors cover every word of the span, with
	no overlap.  A word left unwritten is not a new composite value, it is
	an old value partly overwritten -- and the write that leaves it is a
	partial definition in the sense the walk already holds for.
     2. NO INTERVENING READ of a word the group has not yet written.  Such a
	read takes the PREVIOUS generation of that word, and the composite
	would capture it into this one.
     3. NO INTERVENING FOREIGN WRITE to a covered word, which would start a
	different generation.
     4. ALIGNED SPAN.  `base mod width == 0', which on LVX is architectural
	and is what makes spans a laminar family.

   WHICH SPANS ARE CANDIDATES.  Only a span some reference in the body names
   as a whole.  A set of writes that merely happens to tile an aligned range
   of registers is not a value: fusing them would cost an aligned tuple where
   independent ranges could take independent registers, for nothing.  That is
   a profitability rule and not a soundness one -- a composite with only
   narrow references is perfectly well formed -- but it is the right default,
   and the same signal re-rooting already uses.  */

struct lms_composite_at
{
  unsigned insn;		/* body index of the FIRST contributing write */
  int slot;			/* its operand slot */
  unsigned base;		/* the span it heads */
  int nregs;
};

/* Filled per walk by lms_find_composites, read by the definition path.  */
static auto_vec<lms_composite_at> lms_comp_at;

/* Composites recognised, groups abandoned for one of conditions 2-3, and
   composites the walk actually opened (a recognised one whose first
   contributor turns out to be an interior write of an already-open range is
   left alone).  */
static int lms_comp_found, lms_comp_abort, lms_comp_opened;

/* The span of one reference, as the walk computes it: the REG as written,
   not the df_ref, so that a tuple is one reference of N words rather than N.  */

static void
lms_ref_span (df_ref ref, unsigned *rlo, int *rn, int *slot, rtx_insn *insn)
{
  rtx *loc = DF_REF_LOC (ref);
  rtx reg = (loc && *loc && REG_P (*loc)) ? *loc : DF_REF_REG (ref);

  *rn = (reg && REG_P (reg)) ? REG_NREGS (reg) : 1;
  *rlo = (reg && REG_P (reg)) ? REGNO (reg) : DF_REF_REGNO (ref);
  if (slot)
    *slot = lms_reg_index (PATTERN (insn), DF_REF_LOC (ref));
}

static void
lms_find_composites (const auto_vec<rtx_insn *> &seq)
{
  auto_vec<unsigned> sbase;
  auto_vec<int> sregs;

  lms_comp_at.truncate (0);
  lms_comp_found = lms_comp_abort = lms_comp_opened = 0;
  if (!lms_composite || !lms_composite_on)
    return;

  /* The candidate spans, smallest first: a pair composes before the quad that
     contains it, which is the bottom-up order of the span tree and keeps the
     composite the smallest one that explains the tiling.  */
  for (int want = 2; want <= 4; want <<= 1)
    for (unsigned i = 0; i < seq.length (); i++)
      {
	df_ref ref;

	if (!NONDEBUG_INSN_P (seq[i]))
	  continue;
	FOR_EACH_INSN_DEF (ref, seq[i])
	  {
	    unsigned r; int nr;
	    lms_ref_span (ref, &r, &nr, NULL, seq[i]);
	    if (nr != want || r % (unsigned) nr != 0
		|| r + nr > FIRST_PSEUDO_REGISTER)
	      continue;
	    {
	      bool seen = false;
	      for (unsigned q = 0; q < sbase.length (); q++)
		if (sbase[q] == r && sregs[q] == nr)
		  seen = true;
	      if (!seen)
		sbase.safe_push (r), sregs.safe_push (nr);
	    }
	  }
	FOR_EACH_INSN_USE (ref, seq[i])
	  {
	    unsigned r; int nr;
	    lms_ref_span (ref, &r, &nr, NULL, seq[i]);
	    if (nr != want || r % (unsigned) nr != 0
		|| r + nr > FIRST_PSEUDO_REGISTER)
	      continue;
	    {
	      bool seen = false;
	      for (unsigned q = 0; q < sbase.length (); q++)
		if (sbase[q] == r && sregs[q] == nr)
		  seen = true;
	      if (!seen)
		sbase.safe_push (r), sregs.safe_push (nr);
	    }
	  }
      }

  for (unsigned sx = 0; sx < sbase.length (); sx++)
    {
      unsigned b = sbase[sx];
      int n = sregs[sx];
      unsigned full = (1u << n) - 1;
      unsigned written = 0;
      auto_vec<lms_composite_at> group;

      for (unsigned i = 0; i < seq.length (); i++)
	{
	  df_ref ref;
	  bool reset = false;

	  if (!NONDEBUG_INSN_P (seq[i]))
	    continue;

	  /* CONDITION 2, and the uses come first because an insn reads before
	     it writes: a read of a word this group has not written yet is a
	     read of the previous generation.  */
	  if (!group.is_empty ())
	    FOR_EACH_INSN_USE (ref, seq[i])
	      {
		unsigned ulo; int un;

		lms_ref_span (ref, &ulo, &un, NULL, seq[i]);
		if (ulo + un <= b || ulo >= b + (unsigned) n)
		  continue;
		for (unsigned w = MAX (ulo, b);
		     w < MIN (ulo + (unsigned) un, b + (unsigned) n); w++)
		  if (!(written & (1u << (w - b))))
		    { reset = true; break; }
		if (reset)
		  break;
	      }
	  if (reset)
	    {
	      lms_comp_abort++;
	      group.truncate (0), written = 0;
	    }

	  FOR_EACH_INSN_DEF (ref, seq[i])
	    {
	      unsigned dlo; int dn, slot;
	      unsigned mask;

	      lms_ref_span (ref, &dlo, &dn, &slot, seq[i]);
	      if (dlo + dn <= b || dlo >= b + (unsigned) n)
		continue;
	      /* Not a contributor: the whole span at once, something wider or
		 straddling, a write that does not fully define what it names
		 (condition 1's other half), or an operand the walk cannot
		 key.  Any of them ends the group -- condition 3.  */
	      if (dlo < b || dlo + dn > b + (unsigned) n
		  || (dlo == b && dn == n)
		  || (DF_REF_FLAGS (ref) & DF_REF_PARTIAL) != 0
		  || GET_CODE (PATTERN (seq[i])) == COND_EXEC
		  || slot < 0)
		{
		  if (!group.is_empty ())
		    lms_comp_abort++;
		  group.truncate (0), written = 0;
		  continue;
		}
	      mask = ((1u << dn) - 1) << (dlo - b);
	      if (written & mask)	/* a word written twice: a new generation */
		group.truncate (0), written = 0;
	      {
		lms_composite_at c = { i, slot, b, n };
		group.safe_push (c);
	      }
	      written |= mask;
	      if (written == full && group.length () > 1)
		{
		  /* Complete.  The FIRST contributor opens the span; the rest
		     meet it open and attach at their offsets.  */
		  lms_comp_at.safe_push (group[0]);
		  lms_comp_found++;
		  group.truncate (0), written = 0;
		}
	      else if (written == full)
		group.truncate (0), written = 0;
	    }
	}
    }

}

/* The composite SPAN that this definition heads, or false.  */

static bool
lms_composite_head (unsigned i, int slot, unsigned *base, int *nregs)
{
  if (!lms_composite || slot < 0)
    return false;
  for (unsigned z = 0; z < lms_comp_at.length (); z++)
    if (lms_comp_at[z].insn == i && lms_comp_at[z].slot == slot)
      {
	*base = lms_comp_at[z].base;
	*nregs = lms_comp_at[z].nregs;
	return true;
      }
  return false;
}

void
lms_build_lranges (const auto_vec<rtx_insn *> &seq,
		       auto_vec<lms_lrange_part *> &lr, int *ntie_out,
		       int *nunit_out, int *nheld_out, int *nwiden_out,
		       const auto_vec<HARD_REG_SET> *pre_xlive,
		       const auto_vec<lms_prop> *prop, int *ncarveroot_out,
		       int *ncarvedefer_out, int *ncarvemerge_out,
		       int *ncarvewrap_out)
{
  int ntie = 0, ntiebad = 0;
  /* References that CONTAIN an already-open range rather than sitting inside
     it -- the one sub-operand shape that is held instead of renamed.
     Counted so that "cannot arise on LVX" is a measurement.  */
  int nwiden_local = 0, *nwiden = &nwiden_local;
  /* CARVING'S OWN COUNTERS.  They were re-rooting's until 2026-12-28 and
     carving borrowed the variables, so the dump printed carve's roots,
     deferrals, merges and wraps under the names `reroot', `ungrown',
     `rrclash' and `rrxlive'.  With re-rooting gone they are named for what
     they count, and they stay zero unless -mlms-carve.  */
  int ncarveroot_local = 0, ncarvedefer_local = 0;
  int ncarvemerge_local = 0, ncarvewrap_local = 0;

  /* The range currently open for each hard register, as an index into LR, or
     -1.  A use with no open range is a reference to the previous iteration's
     value and opens one of its own, which the normalisation below folds into
     the register's first range.  */
  int open[FIRST_PSEUDO_REGISTER];
  /* The hard registers the body references at all, which is what an indirect
     use is allowed to open a range on -- see the long note at the indirect
     uses below.  */
  auto_bitmap touched;

  for (int r = 0; r < FIRST_PSEUDO_REGISTER; r++)
    open[r] = -1;
  for (unsigned i = 0; i < seq.length (); i++)
    {
      df_ref ref;

      FOR_EACH_INSN_USE (ref, seq[i])
	if (DF_REF_REGNO (ref) < FIRST_PSEUDO_REGISTER)
	  bitmap_set_bit (touched, DF_REF_REGNO (ref));
      FOR_EACH_INSN_DEF (ref, seq[i])
	if (DF_REF_REGNO (ref) < FIRST_PSEUDO_REGISTER)
	  bitmap_set_bit (touched, DF_REF_REGNO (ref));
    }

  /* The composites, recognised before the walk so that the first contributing
     write can open the whole span.  Syntactic, and read by the definition
     path alone.  */
  lms_find_composites (seq);

  if (lms_carve)
    lms_carve_build (seq, lr, pre_xlive, prop, touched, &ncarveroot_local,
			 &ncarvedefer_local, &ncarvemerge_local,
			 &ncarvewrap_local);
  for (unsigned i = 0; !lms_carve && i < seq.length (); i++)
    {
      df_ref ref;
      /* A TUPLE REFERENCE IS ONE OPERAND, and DF reports it once PER HARD
	 REGISTER -- all of them at the SAME location, so all at the same
	 slot.  Keyed on the reference's own regno and with a range opened per
	 register, a 256-bit load becomes FOUR ranges each claiming the same
	 operand:

	   lr3 r32 root=3 eff=1/0D,8/1U      lo.s $r32r33r34r35 = ..
	   lr4 r33 root=4 eff=1/0D,8/1U
	   lr5 r34 root=5 eff=1/0D,9/1U
	   lr6 r35 root=6 eff=1/0D,9/1U

	 and lms_verify_lranges, which counts the distinct ROOTS claiming
	 each operand, reports four for one -- `dup', which refuses the loop:
	 every body with a tuple reference, which is to say every vectorised
	 body.

	 So the range is keyed on the operand's BASE register, which is
	 REGNO (DF_REF_REG) -- the whole tuple's rtx -- and not on
	 DF_REF_REGNO, which is the individual word.  And the N references are
	 collapsed to one effect, since the SLOT identifies the operand: a
	 slot is the position of a REG in the pattern's sub-rtx walk, so two
	 different operands cannot share one.  SEENUSE and SEENDEF carry that
	 within the instruction, the two sides separately because a
	 read-modify-write operand is legitimately both.  */
      auto_vec<int> seenuse, seendef;

      /* Uses first: they read what the open range holds.  */
      FOR_EACH_INSN_USE (ref, seq[i])
	{
	  /* THE OPERAND'S WIDTH COMES FROM THE PATTERN, not from the
	     reference.  DF_REF_REG gives the individual word -- REG_NREGS of
	     it is 1 even for a quad -- while DF_REF_LOC points at the REG as
	     WRITTEN, whose mode carries the real width and whose REGNO is the
	     tuple's base.  Taking the width from the reference would leave every
	     range one register wide: the colouring would then allocate a single
	     name for a four-register operand and the substitution write an
	     unaligned tuple base, which lvx_qgr_reg_name and lvx_pgr_reg_name
	     assert on.  */
	  rtx *uloc = DF_REF_LOC (ref);
	  rtx ureg = (uloc && *uloc && REG_P (*uloc)) ? *uloc
							: DF_REF_REG (ref);
	  int nr = ureg && REG_P (ureg) ? REG_NREGS (ureg) : 1;
	  unsigned r = (ureg && REG_P (ureg)) ? REGNO (ureg)
					      : DF_REF_REGNO (ref);
	  lms_effect e = { i, lms_reg_index (PATTERN (seq[i]),
						    DF_REF_LOC (ref)),
			       nr, false, false };

	  if (r >= FIRST_PSEUDO_REGISTER)
	    continue;
	  e.relaxed = (lms_relax_lookup (seq[i], e.slot) != NULL);
	  /* A propagated operand belongs to the SOURCE's range, and reads the
	     previous instance of it where the copy it replaced was loop-carried.
	     The renaming then substitutes from that range with no special case at
	     emission.  */
	  {
	    const lms_prop *pe = lms_prop_lookup (prop, i, e.slot);

	    if (pe)
	      r = pe->regno, e.delayed = pe->delayed;
	  }
	  if (e.slot >= 0)
	    {
	      if (seenuse.contains (e.slot))
		continue;		/* another word of one operand */
	      seenuse.safe_push (e.slot);
	    }
	  /* A SUB-OPERAND OF AN OPEN RANGE JOINS IT.  OPEN is filled across a
	     range's whole span, so a narrower reference finds the range covering
	     it and hangs on it at its own offset instead of opening a second range
	     that would PARTIALLY overlap the first and have both held.

	     Containment is the test, and for LVX it is the only case that can
	     arise: the sub-tuples are aligned, so two spans are either disjoint,
	     equal, or one inside the other.  A reference that instead CONTAINS the
	     open range is counted and the live range held, since widening a range
	     mid-walk would move every offset already recorded against it.  */
	  e.regno = r;
	  if (open[r] >= 0)
	    {
	      unsigned blo = lr[open[r]]->regno;
	      unsigned bhi = blo + MAX (lr[open[r]]->nregs, 1);

	      if (r >= blo && r + nr <= bhi)
		e.offset = (int) (r - blo);		/* contained */
	      else
		{
		  /* A REFERENCE WIDER THAN THE RANGE IT FOUND.  Until
		     2026-12-28 this was repaired here -- the open part
		     re-rooted at the reference's span and its siblings
		     absorbed -- and the repair refused where it could not
		     re-key, holding the range.  The composite builds the span
		     at its WRITES instead (lms_find_composites), so a
		     reference that would have needed re-rooting now finds a
		     range that already contains it and takes the branch
		     above.  What is left here is the case no tiling
		     explained, which is what the hold is for.  */
		  if (nwiden)
		    (*nwiden)++;
		  if (dump_file && lms_probe)
		    fprintf (dump_file, ";; lvx cms:   XWIDEN body %u slot %d"
			     " ref r%u+%d open lr%d r%u+%d head=%s\n", i,
			     e.slot, r, nr, open[r], blo,
			     MAX (lr[open[r]]->nregs, 1),
			     lr[open[r]]->effects.is_empty () ? "none"
			     : (lr[open[r]]->effects[0].is_def ? "def"
								: "use"));
		  lms_set_noname (lr[open[r]], LVX_NONAME_WIDEN);
		  e.offset = 0;
		}
	    }
	  if (open[r] < 0)
	    {
	      lms_lrange_part *n = new lms_lrange_part ();
	      n->regno = r;
	      n->nregs = nr;
	      /* USE_FIRST means the CYCLIC WRAP and nothing else, so the
		 normalisation below is the only place that sets it.  A range
		 that is still use-headed afterwards belongs to a register the
		 body never writes, where the flag would say nothing: p2unroll
		 is 1 and the index is 0 whatever it holds.  */
	      n->use_first = false;
	      n->exit_live = false;
	      n->renamed = false;
	      n->noname = false;
	      n->p2unroll = 1;
	      n->ec = false;
	      n->capped = false;
	      n->tiedroot = false;
	      n->self = n->parent = (int) lr.length ();
	      n->first_date = n->last_date = 0;
	      open[r] = (int) lr.length ();
	      lr.safe_push (n);
	      for (int w = 1; w < nr && r + w < FIRST_PSEUDO_REGISTER; w++)
		open[r + w] = open[r];
	    }
	  lr[open[r]]->effects.safe_push (e);
	}

      /* THE BRANCH'S INDIRECT USES, between its operands' reads and any
	 write it makes, because that is where they happen: a branch reads
	 every register live-in on its exit edge by transferring control to a
	 block that reads it.  Entered as USES, so each attaches to the range
	 the register has open at this point -- which is the whole answer to
	 "which of the several ranges on this register is the one live out",
	 by the same rule that keys any other reference to its range.

	 WHERE NO RANGE IS OPEN YET, one is opened, exactly as an ordinary use
	 does -- and that case is the IMPORTANT one, not an edge.  In a
	 top-tested loop the exit branch precedes the definition it is
	 indirectly reading: `for (i..) { if (A[i] == stop) break; s += ..; }'
	 puts the branch at body index 2 and the accumulate at 6, so at the
	 branch there is no open range for the accumulator and the value live
	 on the exit edge is the PREVIOUS iteration's.  That is precisely a
	 cyclic use, and opening a use-headed range lets the normalisation
	 below fold it into the def-headed range at the bottom -- which is
	 what puts the branch's indirect use and the later definition in ONE
	 live range, and is why nothing has to union them by hand.

	 Requiring an already-open range instead would drop the indirect use in
	 exactly that shape -- the only case where the dependence is not
	 already implied.

	 TOUCHED is what keeps the tuple case out.  DF reports a tuple at its
	 first register, so the constituents above it are the regno of no
	 reference in the body; a range invented for one of them would be a
	 range on a register nothing names.  A live-out register the body
	 never references at all is excluded by the same test, and correctly:
	 it still holds the register the code after the loop reads, so there
	 is nothing to move.  NREGS comes from the open range where there is
	 one, because an effect of a different width makes the whole live range
	 non-renameable and would silently switch renaming off for every
	 live-out tuple.

	 Every out-of-loop successor counts, EXIT_BLOCK included.  The arc
	 builder's own version of this picks ONE such successor per branch
	 block and skips the branch entirely when that search finds none,
	 which leaves a branch exiting straight to the function's exit
	 unguarded; here the set is the union over the edges, so there is no
	 such hole.  */
      if (JUMP_P (seq[i]) && BLOCK_FOR_INSN (seq[i]) != NULL)
	{
	  basic_block jbb = BLOCK_FOR_INSN (seq[i]);
	  HARD_REG_SET xlive;
	  edge e;
	  edge_iterator ei;

	  /* THREADED IN WHERE THE CFG HAS MOVED.  On the
	     codegen path make_nodes has already created blocks and redirected
	     edges, so a successor here can be one DF never saw; the caller
	     captured this set while the CFG was still the loop's.  */
	  if (pre_xlive && i < pre_xlive->length ())
	    xlive = (*pre_xlive)[i];
	  else
	    {
	      CLEAR_HARD_REG_SET (xlive);
	      FOR_EACH_EDGE (e, ei, jbb->succs)
		{
		  bitmap lin;
		  bool inbody = false;

		  for (unsigned z = 0; z < seq.length (); z++)
		    if (BLOCK_FOR_INSN (seq[z]) == e->dest)
		      {
			inbody = true;
			break;
		      }
		  if (inbody || (lin = df_get_live_in (e->dest)) == NULL)
		    continue;
		  for (int r = 0; r < FIRST_PSEUDO_REGISTER; r++)
		    if (bitmap_bit_p (lin, r))
		      SET_HARD_REG_BIT (xlive, r);
		}
	    }
	  for (int r = 0; r < FIRST_PSEUDO_REGISTER; r++)
	    {
	      lms_effect e2;

	      if (!TEST_HARD_REG_BIT (xlive, r) || !bitmap_bit_p (touched, r))
		continue;
	      if (open[r] < 0)
		{
		  lms_lrange_part *n = new lms_lrange_part ();
		  n->regno = r;
		  n->nregs = 1;
		  n->use_first = false;
		  n->exit_live = false;
		  n->renamed = false;
		  n->noname = false;
		  n->p2unroll = 1;
		  n->ec = false;
		  n->capped = false;
		  n->tiedroot = false;
		  n->self = n->parent = (int) lr.length ();
		  n->first_date = n->last_date = 0;
		  open[r] = (int) lr.length ();
		  lr.safe_push (n);
		}
	      /* ONE INDIRECT USE PER RANGE, not one per register.  Since the build
		 fills OPEN across a range's whole span, every register of a tuple
		 finds the same range here and the per-register loop would push the
		 same effect once per word -- four copies at (insn, SLOT_INDIRECT) for
		 a quad, which is the same "one operand in several places" mistake in
		 the other direction.  */
	      {
		bool had = false;

		for (unsigned q = 0; q < lr[open[r]]->effects.length (); q++)
		  if (lr[open[r]]->effects[q].insn == i
		      && lr[open[r]]->effects[q].slot == LMS_SLOT_INDIRECT)
		    {
		      had = true;
		      break;
		    }
		if (had)
		  continue;
	      }
	      e2.insn = i;
	      e2.slot = LMS_SLOT_INDIRECT;
	      e2.nregs = MAX (lr[open[r]]->nregs, 1);
	      e2.is_def = false;
	      e2.delayed = false;
	      lr[open[r]]->effects.safe_push (e2);
	      if (dump_file && lms_probe)
		fprintf (dump_file, ";; lvx cms:   XIND body %u r%d -> lr%d"
			 " (regno %u nregs %d effects %u)\n", i, r, open[r],
			 lr[open[r]]->regno, lr[open[r]]->nregs,
			 lr[open[r]]->effects.length ());
	      /* And this is what EXIT_LIVE now means: a range with an
		 indirect use is one whose value leaves the loop.  */
	      lr[open[r]]->exit_live = true;
	    }
	}

      /* Then the definitions: each opens a new range.  */
      FOR_EACH_INSN_DEF (ref, seq[i])
	{
	  rtx *dloc = DF_REF_LOC (ref);
	  rtx reg = (dloc && *dloc && REG_P (*dloc)) ? *dloc
						     : DF_REF_REG (ref);
	  int nr = reg && REG_P (reg) ? REG_NREGS (reg) : 1;
	  unsigned r = (reg && REG_P (reg)) ? REGNO (reg)
					    : DF_REF_REGNO (ref);
	  lms_effect e = { i, lms_reg_index (PATTERN (seq[i]),
						    DF_REF_LOC (ref)),
			       nr, true, false };
	  bool nofull = false;
	  /* A WRITE THAT DOES NOT FULLY AND UNCONDITIONALLY DEFINE ITS VALUE
	     CANNOT BE EXPANDED.

	     Modulo expansion gives instance I a name of its own and assumes
	     that name is completely produced each iteration.  Two writes
	     break the assumption without breaking anything a later check
	     looks at:

	       PARTIAL     the bytes it does not write still hold what that
			   name held, which under expansion is instance
			   I - P2UNROLL's data rather than I - 1's.
	       PREDICATED  a false guard writes nothing at all, so the name
			   keeps instance I - P2UNROLL's value.  The same
			   defect in time rather than in bytes.

	     Neither is caught downstream, and that is why this is a guard
	     and not a verification: the renamed instruction is perfectly
	     valid -- a legal write to a legal register -- and `recog'
	     accepts it.  What is wrong is which instance the UNWRITTEN part
	     belongs to, and nothing examines that.

	     The third member of the family, a TIED write, is deliberately NOT
	     here.  Its miss is a refusal rather than a miscompile -- the
	     expansion puts source and destination in different registers and
	     the tie fails `recog' -- so the rename site can simply decline to
	     rewrite a tied operand, which is where it is handled.  Holding
	     tied-headed ranges here as well costs pipelines for nothing, once
	     that site reads the right constraint table.

	     Held rather than capped at degree one, which is the same thing
	     for a range with a single definition and the safer statement for
	     one with several.  */
	  if ((DF_REF_FLAGS (ref) & DF_REF_PARTIAL) != 0
	      || GET_CODE (PATTERN (seq[i])) == COND_EXEC)
	    {
	      if (r < FIRST_PSEUDO_REGISTER)
		{
		  if (open[r] >= 0)
		    lms_set_noname (lr[open[r]], LVX_NONAME_PARTIAL);
		  nofull = true;	/* and the range it may OPEN below */
		}
	    }


	  /* A READ-MODIFY-WRITE REFERENCE IS ONE OPERAND, and DF reports it
	     twice -- as a use and as a definition at the SAME location.  The
	     use already entered it; entering it again as a definition would
	     put one operand in two live ranges, which is the ambiguity this
	     structure exists to not have.  The write is what opens a range,
	     so the range opens and the operand stays the effect it already
	     is, now marked as the definition that heads it.  */

	  if (r >= FIRST_PSEUDO_REGISTER)
	    continue;
	  if (e.slot >= 0)
	    {
	      if (seendef.contains (e.slot))
		continue;		/* another word of one operand */
	      seendef.safe_push (e.slot);
	    }

	  /* A DEFINITION OF A SUB-SPAN IS A PARTIAL DEFINITION OF THE RANGE,
	     not a range of its own.

	     Opening one makes two live ranges PARTIALLY overlap -- [4,8) from
	     a quad write and [6,8) from a pair write inside it -- which makes
	     the partial-overlap rule hold BOTH, which puts them on the same
	     architectural registers, which leaves an intra-cycle circuit that
	     cannot be linearised.  On vectorised bodies that chain is the
	     dominant refusal.

	     Attaching costs almost nothing, because a partial definition is
	     just an effect with an offset:

	       - the HEAD is unchanged.  EFFECTS[0], USE_FIRST, the cyclic
		 normalisation and the live-out copy identify where the value
		 ENTERS the range, and a definition in the middle does not
		 change that;
	       - ONE INTERVAL is still right.  The range owns its whole span
		 continuously from first effect to last, which is what
		 interference needs; a per-sub-span interval would only let
		 another value pack into part of the span, an optimisation and
		 not a requirement;
	       - ONE P2UNROLL is still right.  Every effect addresses
		 reg[index] + offset, so iteration i's partial definition
		 writes a different name from iteration i+1's;
	       - DUP is untouched, precisely because nothing is split: one
		 operand stays in one root, and the colouring still sees one
		 unit per tuple so the aligned allocation stays free.

	     And the range then spanning two GENERATIONS of the sub-span
	     within one iteration needs no renaming to tell them apart: in a
	     sequential stream the register holds whatever was written last,
	     and the order between an earlier reader and the partial
	     definition is an ordinary anti-dependence the schedule already
	     carries.  */
	  e.regno = r;
	  if (open[r] >= 0 && e.slot >= 0)
	    {
	      unsigned blo = lr[open[r]]->regno;
	      unsigned bhi = blo + MAX (lr[open[r]]->nregs, 1);

	      if (r >= blo && r + nr <= bhi && !(r == blo && r + nr == bhi))
		{
		  unsigned q;

		  e.offset = (int) (r - blo);
		  /* A read-modify-write of the sub-span is one operand: the
		     use already entered it, so mark that effect as the
		     definition rather than adding a second.  */
		  for (q = 0; q < lr[open[r]]->effects.length (); q++)
		    if (lr[open[r]]->effects[q].insn == i
			&& lr[open[r]]->effects[q].slot == e.slot)
		      {
			lr[open[r]]->effects[q].is_def = true;
			break;
		      }
		  if (q == lr[open[r]]->effects.length ())
		    lr[open[r]]->effects.safe_push (e);
		  continue;		/* OPEN still owns the whole span */
		}
	    }

	  /* THE FIRST CONTRIBUTOR OF A COMPOSITE OPENS THE WHOLE SPAN, so the
	     writes that complete it meet an open range that contains them and
	     attach as partial definitions at their offsets, above.  The
	     effect keeps its own width and takes its offset from the span's
	     base, exactly as a sub-span write entered later does.  */
	  unsigned cbase = r;
	  int cregs = nr;

	  if (lms_composite_head (i, e.slot, &cbase, &cregs))
	    {
	      e.offset = (int) (r - cbase);
	      lms_comp_opened++;
	      /* Per LOOP, for the retry: the per-walk counter above is reset
		 by every analysis of the loop, and the question the
		 relaxation asks is whether composing changed anything at
		 all.  */
	      lms_composite_uses++;
	      if (dump_file && lms_probe)
		lms_dump (";; lvx cms:   COMPOSITE body %u slot %d r%u+%d"
			      " opens r%u+%d\n", i, e.slot, r, nr, cbase,
			      cregs);
	    }

	  lms_lrange_part *n = new lms_lrange_part ();
	  n->regno = cbase;
	  n->nregs = cregs;
	  n->use_first = false;
	  n->exit_live = false;
	  n->renamed = false;
	  /* NOFULL IS THE PARTIAL WRITE'S OTHER HALF.  The site that sets
	     `noname' on an already-open range also sets NOFULL for the range the
	     write OPENS, which is this one, so the cause is recorded here as well
	     and no part carries the bit with no cause.  */
	  n->noname = false;
	  n->noname_why = LVX_NONAME_NONE;
	  if (nofull)
	    lms_set_noname (n, LVX_NONAME_PARTIAL);
	  n->p2unroll = 1;
	  n->ec = false;
	  n->capped = false;
	  n->tiedroot = false;
	  n->self = n->parent = (int) lr.length ();
	  n->first_date = n->last_date = 0;
	  n->effects.safe_push (e);
	  lr.safe_push (n);
	  if (e.slot >= 0 && open[r] >= 0)
	    for (unsigned q = 0; q < lr[open[r]]->effects.length (); q++)
	      if (lr[open[r]]->effects[q].insn == i
		  && lr[open[r]]->effects[q].slot == e.slot)
		{
		  /* The same operand: drop the use's copy, and put the two
		     ranges in one live range -- the operand is read and written
		     in place, so one register has to serve both.  */
		  lr[open[r]]->effects.ordered_remove (q);
		  lms_lrange_union (lr, n, lr[open[r]]);
		  break;
		}
	  for (int w = 0; w < cregs && cbase + w < FIRST_PSEUDO_REGISTER; w++)
	    open[cbase + w] = (int) lr.length () - 1;
	}
    }

  if (lms_composite && dump_file && lms_probe
      && (lms_comp_found || lms_comp_abort))
    lms_dump (";; lvx cms:   COMPOSITE found=%d opened=%d abandoned=%d\n",
		  lms_comp_found, lms_comp_opened, lms_comp_abort);

  /* THE CYCLIC NORMALISATION.  A register read before it is written in the
     body is reading the value the LAST definition of that register produced
     in the PREVIOUS iteration.  Those references -- the ones that opened a
     use-headed range because no definition had been seen yet -- move into the
     range the last definition opened, flagged DELAYED, and that range is
     marked USE_FIRST.  The index arithmetic then carries the wrap:
     `+ use_first' puts the incoming value at index 0 and the first definition
     at index 1, `- delayed' sends a wrapped reference back one instance.

     This is unfold_igraph_make_ranges, and the direction is worth stating
     because the reference reads the other way round: unfold_igraph_map_range
     PREPENDS, so its `first_range' is the newest range and its `last_range'
     the oldest.  Its test -- first is 'D', last is neither 'D' nor 'C' -- is
     therefore `the latest range is def-headed and the earliest is use-headed',
     which is the test below.  Transcribed naively into this file's ordering
     it would read `lr[first]->use_first || !lr[last]->use_first' and could
     never fire:
     OPEN[r] is never cleared, so once any definition of R is seen no later
     use can open a range, and the latest range is use-headed only when R has
     no definition at all -- the case FIRST == LAST already excludes.  */
  /* SKIPPED UNDER CARVING.  Scanning two replicas makes the wrap an ordinary
     reaching definition, so there is nothing left to normalise -- and this
     pass is the one that does not survive several classes per register, which
     is why removing it rather than generalising it is the point.  */
  for (int r = 0; !lms_carve && r < FIRST_PSEUDO_REGISTER; r++)
    {
      int first = -1, last = -1;

      for (unsigned k = 0; k < lr.length (); k++)
	/* WHICH CLASSES BELONG TO R.  The scan keys a range by its base, so a
	   tuple is found only at its first register; carving derives the span
	   from the references, so the test is CONTAINMENT -- the quad
	   assembled at [34,36) must be found for r35 as well, or the wrap of a
	   value read through its upper half goes unnormalised.  */
	if ((lms_carve
	     ? ((unsigned) r >= lr[k]->regno
		&& (unsigned) r < lr[k]->regno + (unsigned) MAX (lr[k]->nregs,
								 1))
	     : (int) lr[k]->regno == r)
	    && !lr[k]->effects.is_empty ())
	  {
	    if (first < 0)
	      first = (int) k;
	    last = (int) k;
	  }
      if (first < 0 || first == last)
	continue;
      /* The earliest range must be use-headed and the latest def-headed.  */
      if (lr[first]->effects[0].is_def || !lr[last]->effects[0].is_def)
	continue;

      for (unsigned e = 0; e < lr[first]->effects.length (); e++)
	{
	  lms_effect d = lr[first]->effects[e];
	  d.delayed = true;
	  lr[last]->effects.safe_push (d);
	}
      lr[last]->use_first = true;
      /* THE FLAGS MOVE WITH THE EFFECTS.  The use-headed part is emptied
	 below, and an empty part is skipped by everything after this -- the
	 union walk that ORs exit_live into the root included.  Otherwise an exit
	 that reads the register BEFORE its definition in the body -- the
	 induction variable of `for (i..) if (x & (1 << i)) break; i++;'
	 read by the exit's return -- has its indirect use recorded on this
	 part and then lost: the root says exit_live=0, the range is renamed
	 with two names and no copy back, and every exit taken from the kernel
	 copy that holds the other name returns the previous iteration's value.  */
      lr[last]->exit_live |= lr[first]->exit_live;
      /* THE CAUSE TRAVELS WITH THE BIT, so a part that inherits `noname'
	 through the normalisation reports a cause.  First wins here too: if
	 LAST already has a cause it keeps it, since that one fired earlier.  */
      if (lr[first]->noname)
	lms_set_noname (lr[last],
			    (enum lms_noname_cause) lr[first]->noname_why);
      lr[first]->effects.truncate (0);
    }

  /* CARVE LINES 14-17, placed HERE and not at the end of the function: the
     walk leaves each effect's absolute register and no offset, and everything
     from the tie unification onwards -- the rebase check, the span loop that
     counts units and holds, every consumer outside this file -- reads
     `offset'.  The cyclic normalisation moves effects between classes, which
     is why this follows it rather than preceding it.  */
  if (lms_carve)
    lms_carve_finish (lr);

  /* THE TIE UNIFICATION.

     A TIED OPERAND MUST IMPLY ONE RENAMING UNIT, and it does not imply one
     range: an insn's uses are entered before its definitions, so the read of
     a tied accumulator attaches to the range the REACHING definition opened
     while the write opens a new one.  Those coincide only when the register
     has a single definition in the body -- then the cyclic normalisation
     merges the pre-def read into it -- and RA readily defines one register
     several times in a body.  There the fma's read lands on the load's range
     (four names) and its write on its own (one name), and `fma r1 = a, r41'
     does not recognise.

     The reference marks the tied DEFINITION non-renameable instead (type 'R'
     in unfold_igraph_store_effects, from op_alt[def].matched) and leaves the
     tied READ in the preceding range, where it is still renamed -- which
     emits exactly `fma r1 = a, r41'.  That is not followed here.

     The answer is a UNION over ranges rather than a merge of them: the two
     ranges share one stack of names, and every reference still belongs to
     exactly one range, so the lookup stays exact.

     Soundness of sharing a stack between two definitions: when the tie makes
     the second read what the first wrote, the RAW arc between them already
     serialises them within the iteration, and across iterations the names
     differ whenever the union expands.  Where it does not expand the
     anti-dependence is the one lms_verify_antidep checks.  */
  for (unsigned i = 0; i < seq.length (); i++)
    {
      rtx set = single_set (seq[i]);
      const operand_alternative *op_alt;
      int nop, d = -1, m;

      if (!set || !REG_P (SET_DEST (set))
	  || REGNO (SET_DEST (set)) >= FIRST_PSEUDO_REGISTER)
	continue;
      if (!INSN_P (seq[i]) || INSN_CODE (seq[i]) < 0)
	continue;
      /* Same care as lvx_insn_has_tied_operand_p: the non-aborting form, and
	 the alternative's range tested before which_op_alt asserts it.  */
      extract_insn (seq[i]);
      if (!constrain_operands (1, get_enabled_alternatives (seq[i])))
	continue;
      preprocess_constraints (seq[i]);
      if (!IN_RANGE (which_alternative, 0, recog_data.n_alternatives - 1))
	continue;
      nop = recog_data.n_operands;
      op_alt = which_op_alt ();
      for (int o = 0; o < nop; o++)
	if (recog_data.operand[o] == SET_DEST (set))
	  {
	    d = o;
	    break;
	  }
      if (d < 0 || (m = op_alt[d].matched) < 0 || m >= nop)
	continue;
      /* The matched operand is the input this destination must equal.  */
      {
	rtx u = recog_data.operand[m];
	lms_lrange_part *gd, *gu;
	int dslot, uslot;

	if (!u || !REG_P (u) || REGNO (u) >= FIRST_PSEUDO_REGISTER)
	  continue;
	/* BY SLOT, AND BY THE SAME SLOT THE SUBSTITUTION WILL USE.

	   A register number is not a key -- one instruction can mention one
	   regno for two values, and under carving a class spans a TUPLE, so a
	   reference inside it has a different base from the class.  Resolving
	   these two ends any way other than lms_rename_lr_insn_p resolves them
	   lets the union be built between the wrong pair, or not at all, while
	   the substitution then sees two ranges: the tie pass and the renaming
	   must agree BY CONSTRUCTION, which means one lookup.

	   The earlier pair of helpers did not agree.  lms_lrange_def_of tests
	   span CONTAINMENT and lms_lrange_use_of tested the class's base for
	   EQUALITY, which is the same test only while a live range is one
	   register's parts -- true of the incremental scan, false of carving.
	   tsvc.c's s251 reads its tied accumulator at r2 inside a class based
	   at r0 spanning four registers, so the use lookup returned null, the
	   union was never built, and this pass SKIPPED IN SILENCE.  The
	   substitution then gave the destination r0 and the tied addend r38,
	   and recog refused the loop -- reported as "a slot's insn refuses the
	   rename substitution", which names the symptom and not the cause.

	   recog_data.operand_loc[] holds the locations inside the pattern that
	   lms_reg_index numbers, so the operand index and the slot are joined
	   by pointer identity, exactly as lms_operand_tied_p joins them.  */
	dslot = lms_reg_index (PATTERN (seq[i]), recog_data.operand_loc[d]);
	uslot = lms_reg_index (PATTERN (seq[i]), recog_data.operand_loc[m]);
	gd = lms_lrange_of (lr, i, dslot, NULL, NULL, NULL);
	gu = lms_lrange_of (lr, i, uslot, NULL, NULL, NULL);
	/* REPORTED, NOT SKIPPED.  An end that does not resolve means the tie
	   cannot be honoured by construction, so the renaming is about to
	   build an insn recog will reject and the loop will be lost under a
	   reason that names the substitution rather than this pass.  The
	   silence is what hid s251 for as long as it existed.  */
	if (!gd || !gu)
	  {
	    if (dump_file && lms_probe)
	      lms_dump (";; lvx cms:   TIEUNRESOLVED insn=%u dslot=%d"
			    " uslot=%d d=%d m=%d gd=%d gu=%d\n",
			    i, dslot, uslot, d, m, gd ? 1 : 0, gu ? 1 : 0);
	    ntiebad++;
	    continue;
	  }
	if (lms_lrange_union (lr, gd, gu))
	  ntie++;
      }
    }

  /* THE KEPT ANTI-DEPENDENCES ARE LIVE RANGE CONSTRAINTS, and that is a
     property of the GRAPH, not a repair applied after it.

     A kept register WAR or WAW arc asserts that two references end in one
     register.  If they are two live ranges with two stacks of names, the
     renaming has separated exactly what the arc says cannot be separated --
     so either the arc is redundant or the live ranges must be one.

     Reading the arcs and unioning afterwards is the wrong direction: the
     kept arcs that join distinct live ranges are precisely the arcs that did
     not need to be kept.  The partition here is built from the body alone --
     the walk, the read-modify-write operands and the tie pass, none of which
     need a schedule -- so lms_build_graph can consult it while it decides
     which anti-dependences to keep, and the invariant holds by construction.
     That ordering is the reference's too: unfold_igraph_make_ranges runs
     before scheduling and unfold_igraph_set_range_dates after it.  */

  /* THE UNION IS THE RENAMING UNIT, so its span and its flags are the union
     of its members'.  A union holding a range that is not def-headed is not
     renamed at all: that range's value comes from outside the body, and the
     reference says the same of an unexpanded USE_FIRST range -- it keeps the
     original REGNO.  Here the tie would force the incoming register on every
     name, which is a stack of one.  */
  for (unsigned k = 0; k < lr.length (); k++)
    {
      int root;

      if (lr[k]->effects.is_empty ())
	continue;
      root = lms_lrange_root (lr, (int) k);
      if ((int) k == root)
	continue;
      /* A UNION ACROSS DIFFERENT BASES IS NOT RENAMEABLE.
	 Each member's effect offsets are relative to ITS OWN regno, so a
	 single stack of names cannot serve both: the substitution would read
	 one member's offsets against the other's base.  Held, which is
	 sound.

	 BUT THE ROOT'S SPAN IS STILL THE UNION'S SPAN, and taking the widest
	 member's WIDTH against the ROOT'S OWN BASE is not it.  Joining a part
	 at r2+2 to one at r0+4 under the r2 root gave r2+4 -- a span reaching
	 r5, which is neither member's and overlaps whatever lives there.  On
	 tsvc.c's s251 that is two other live ranges, reported as `lranges BAD
	 ... overlap=2', and the loop is refused for a malformed partition
	 rather than for anything about itself.  The span was right only while
	 every union shared one base, which is the incremental scan's model
	 again (§6 of docs/lms-liverange-carving.md) and not carving's.

	 So the span is derived from both ends, and when that moves the root's
	 base DOWN its own effects are re-expressed against the new base --
	 the one place a stored offset has to be revised, and the reason it is
	 safe here is that nothing has read an offset yet: this loop runs
	 before the colouring and before every consumer outside this file.  */
      if (lr[k]->regno != lr[root]->regno && !lms_rebase_names)
	lms_set_noname (lr[k], LVX_NONAME_REBASE);
      {
	unsigned lo = MIN (lr[root]->regno, lr[k]->regno);
	unsigned hi = MAX (lr[root]->regno
			   + (unsigned) MAX (lr[root]->nregs, 1),
			   lr[k]->regno + (unsigned) MAX (lr[k]->nregs, 1));

	if (lo != lr[root]->regno)
	  {
	    int d = (int) (lr[root]->regno - lo);

	    for (unsigned e = 0; e < lr[root]->effects.length (); e++)
	      lr[root]->effects[e].offset += d;
	    lr[root]->regno = lo;
	  }
	lr[root]->nregs = (int) (hi - lo);
      }
      lr[root]->use_first |= lr[k]->use_first;
    }
  for (unsigned k = 0; k < lr.length (); k++)
    {
      int root = lr[k]->effects.is_empty () ? (int) k
		 : lms_lrange_root (lr, (int) k);

      lr[root]->renamed = true;
    }
  /* AND NOW THE GUARDS THAT FIRED BEFORE THE RESET.

     `renamed' is reset optimistically above, once the unions are final,
     because the union does not merge flags: a guard writing `false' on a part
     that later becomes a non-root member would lose its answer.  The cost of
     that design is that a guard running EARLIER than the reset is silently
     undone, and three do -- the widening fallback, the different-bases
     union, and the partial or predicated write.  They set
     `noname' on the part instead, which the reset does not touch, and it is
     applied to the root here.  */
  for (unsigned k = 0; k < lr.length (); k++)
    if (lr[k]->noname)
      {
	/* GUARD 8 IS NOT A GUARD BUT THE NONAME CARRIER.  The three guards that
	   run before the optimistic reset -- the widening fallback, the
	   different-bases union, and the partial or predicated write -- set
	   `noname' on the part and have it applied to the root here, so they never
	   pass through lms_hold_range and would otherwise never name
	   themselves.  The report carries the recorded cause, so a range held THIS
	   way is distinguishable from one held by a numbered guard, which is what
	   the antidep refusals need.  */
	int rt = lms_lrange_root (lr, (int) k);

	if (lr[rt]->renamed && dump_file && lms_probe)
	  lms_dump (";; lvx cms:   HELDBY guard=8 lr%d r%u+%d inv=%d"
			" noname=%s (on part lr%u)\n", rt, lr[rt]->regno,
			lr[rt]->nregs,
			lms_lrange_invariant_p (lr, rt) ? 1 : 0,
			lms_noname_cause_name[lr[k]->noname_why
						  < 4 ? lr[k]->noname_why : 0],
			k);
	lr[rt]->renamed = false;
      }
  /* STILL USE-HEADED MEANS THE BODY NEVER WRITES IT.

     This looks like a refusal to rename the loop-carried values, which are
     exactly the ones worth renaming, and it is not: the normalisation above
     has already ROTATED them.  A register with a use-headed range at the top
     and a def-headed one at the bottom -- the cyclic wrap -- has the wrapped
     uses folded into the def-headed range with `delayed' set, so the merged
     range IS def-headed and passes this test.  That rotation is what makes
     `(iteration + use_first - delayed) & (p2unroll - 1)' the whole of the
     index computation.

     What reaches here still use-headed is the case the normalisation skips,
     FIRST == LAST: one range, opened by a use.  A definition always opens a
     range of its own, so a single use-headed range means the body contains no
     definition of that register at all -- a loop-invariant or a value defined
     outside.  There is one value for every iteration, p2unroll of 1 is the
     right answer rather than a conservative one, and giving it kunroll names
     would mean copying the incoming value into each of them.  So this is not
     a restriction to be lifted; it is the statement that there is nothing to
     expand.  Counted as `held' in the lranges dump.  */
  /* NOTHING TO EXPAND IS NOT NOTHING TO RELOCATE.  The paragraph above is
     right that P2UNROLL of 1 is the answer and that kunroll names would mean
     copying the incoming value into each of them.  It does not follow that
     the one name has to be the register the value ARRIVED in, and holding it
     there is what makes it collide with a tuple that needs that register --
     nearly every `a dropped anti-dependence is not separated' refusal is a
     held narrow range sitting inside a held wide one.

     Relocating costs ONE copy in the preheader, not kunroll of them,
     precisely because p2unroll stays 1.  So the range keeps its single name
     and gives up only its address.  */
  for (unsigned k = 0; k < lr.length (); k++)
    if (!lr[k]->effects.is_empty () && !lr[k]->effects[0].is_def)
      {
	int rt = lms_lrange_root (lr, (int) k);

	lms_hold_range (lr, rt, 3);
      }

  /* MULTI-REGISTER OPERANDS: THE FALLBACK.

     A reference to a register TUPLE covers NREGS registers starting at
     REGNO, and DF reports it as one reference at the first register.  Another instruction
     may reference part of that span on its own -- a widening multiply writes
     a pair and the shift after it reads only the high half -- and then one
     live range's span lies inside another's.  Renamed independently the pair
     moves to a fresh aligned pair while the half moves elsewhere, and the two
     stop naming the same storage.

     A narrower reference inside an open range joins it at an offset (above),
     and the renaming adds that offset to the name.  What remains is the
     fallback, which is immediate and sound: a live range with an effect
     outside its root's span, or at an offset its own width does not divide,
     or whose span PARTIALLY overlaps another live range's, is not renamed --
     it keeps the register RA gave it, like any held live range.  An exact
     overlap is fine: that is the ordinary case of two references to one
     tuple.  */
  for (unsigned k = 0; k < lr.length (); k++)
    {
      int root;

      if (lr[k]->effects.is_empty ())
	continue;
      root = lms_lrange_root (lr, (int) k);
      /* AN ALIGNED SUB-RANGE OF THE ROOT'S SPAN, not "all the same width": an
	 effect carries its offset, so a narrower reference is renameable --
	 reg[index] + offset at its own width -- and only a reference that leaves
	 the span, or sits at an offset its own width does not divide, cannot be.
	 On LVX the latter cannot arise from the register classes; it is tested
	 rather than assumed because nothing in this file should rely on that.  */
      for (unsigned e = 0; e < lr[k]->effects.length (); e++)
	{
	  int off = lr[k]->effects[e].offset;
	  int w = MAX (lr[k]->effects[e].nregs, 1);

	  if (lr[k]->effects[e].slot < 0)
	    continue;		/* no operand, nothing to substitute */
	  if (off < 0 || off + w > MAX (lr[root]->nregs, 1) || off % w != 0)
	    {
	      lms_hold_range (lr, root, 4);
	      break;
	    }
	}
    }
  for (unsigned a = 0; a < lr.length (); a++)
    {
      if (lr[a]->effects.is_empty ())
	continue;
      for (unsigned b = a + 1; b < lr.length (); b++)
	{
	  unsigned alo, ahi, blo, bhi;
	  int ra, rb;

	  if (lr[b]->effects.is_empty ())
	    continue;
	  ra = lms_lrange_root (lr, (int) a);
	  rb = lms_lrange_root (lr, (int) b);
	  if (ra == rb)
	    continue;
	  alo = lr[a]->regno;
	  ahi = alo + MAX (lr[a]->nregs, 1);
	  blo = lr[b]->regno;
	  bhi = blo + MAX (lr[b]->nregs, 1);
	  if (lms_span_straddle_p (alo, ahi, blo, bhi))
	    {
	      /* AN INVARIANT RANGE IS NOT A SUB-REGISTER VIEW.  The reason above --
		 "renamed independently the pair moves to a fresh aligned pair while
		 the half moves elsewhere, and the two stop naming the same storage" --
		 is about a reference that IS part of the wide value, where the aliasing
		 carries a dependence.  A range whose every reference is a read has no
		 definition anywhere in the body, so nothing in the body produced its
		 value and it is not a view of the other's output: the two merely occupy
		 overlapping storage, and separating them is the point rather than the
		 hazard.

		 Relocating such a range is sound even when the other range stays held
		 and keeps writing those registers, because the relocated range's copy
		 is taken in the preheader FROM the original register, before the body
		 writes anything -- and sound when both are invariant, for the same
		 reason: each copy reads the incoming storage, so the two still agree
		 about the value they came from.  */
	      lms_hold_range (lr, ra, 5);
	      lms_hold_range (lr, rb, 5);
	    }
	}
    }

  /* A WIDE REFERENCE REACHES REGISTERS ANOTHER RANGE OWNS.

     The loop above compares RANGE SPANS, and a range's span comes from its
     heading definition.  An EFFECT may be wider than that: DF reports a tuple
     read once per register but all at one pattern location, so it is one slot
     and one effect, attached to the range of its BASE register and carrying
     its own NREGS.  The other words of that reference are then accounted
     nowhere, and a range holding only them does not overlap anything by span.

     The shape: `fmuldp $r32r33' reads a pair, and the read attaches to r32's
     range (nregs 1, effect nregs 2, so the width rule above holds it,
     correctly).  If r33 is DEFINED separately -- `copyd $r33 = $r4' earlier in
     the body, nothing open on r33, so it opens its own one-register range --
     that range has a definition and NO use: the pair read never reached it.
     It looks dead, is renamed, and the write to r33 is deleted as dead while
     the fmuldp goes on reading r33, so lane 1 of every pair is stale.

     So the covered ranges must be held too.  Held rather than unioned
     because it is immediate and sound, which is this file's own stated
     fallback for the general shape; unioning them into one range of the
     reference's span is the better answer.  */
  for (unsigned k = 0; !lms_carve && k < lr.length (); k++)
    {
      /* SKIPPED ENTIRELY UNDER CARVING, because its premise cannot arise
	 there: CARVE's one rule unions the classes of every register a
	 reference spans, so no effect is ever wider than the class holding it
	 and no word of a reference is accounted nowhere.  This guard is the
	 scan's compensation for keying a reference on its base register
	 alone.  */
      if (lr[k]->effects.is_empty ())
	continue;
      for (unsigned e = 0; e < lr[k]->effects.length (); e++)
	{
	  unsigned base, top;
	  bool inside;
	  int rk;

	  if (lr[k]->effects[e].slot < 0)
	    continue;
	  if (MAX (lr[k]->effects[e].nregs, 1) <= 1)
	    continue;
	  base = lr[k]->regno + lr[k]->effects[e].offset;
	  top = base + MAX (lr[k]->effects[e].nregs, 1);
	  rk = lms_lrange_root (lr, (int) k);
	  /* A REFERENCE INSIDE ITS OWN RANGE'S SPAN REACHES NOTHING NEW.  This
	     guard exists for a reference WIDER than the range it is attached to,
	     whose other words nothing accounts.  One that lies within its own
	     range's span overlaps another range only
	     where the two RANGES overlap, and the span loop above already judges
	     that: an exact overlap is two values of one tuple and is fine, a
	     partial one is held.  Holding it here as well would hold every 256-bit
	     value whose 128-bit halves are read or updated in place -- `lo' a quad,
	     `mulwq' each pair, `so' the quad -- because the next value of the same
	     quad overlaps the halves' references; the store's read would then stay
	     ordered before the next iteration's load, a circuit of a dozen or more
	     cycles on every vectorized streaming loop.  Counted, because renaming
	     them costs registers and the loop may then find no colourable kernel;
	     see lms_wide_inside_on.  */
	  inside = (base >= lr[k]->regno
		    && top <= lr[k]->regno + MAX (lr[k]->nregs, 1));
	  for (unsigned j = 0; j < lr.length (); j++)
	    {
	      unsigned jlo, jhi;
	      int rj;

	      if (j == k || lr[j]->effects.is_empty ())
		continue;
	      rj = lms_lrange_root (lr, (int) j);
	      if (rj == rk)
		continue;
	      jlo = lr[j]->regno;
	      jhi = jlo + MAX (lr[j]->nregs, 1);
	      if (jlo < top && base < jhi && inside && lms_wide_inside_on)
		{
		  lms_wide_inside_releases++;
		  continue;
		}
	      if (jlo < top && base < jhi)
		{
		  if (dump_file && lms_probe
		      && lms_lrange_invariant_p (lr, rj))
		    lms_dump (";; lvx cms:   WIDEREACH lr%d r%u+%d held by"
				  " lr%u's effect insn=%u nregs=%d %s\n", rj,
				  lr[rj]->regno, lr[rj]->nregs, k,
				  lr[k]->effects[e].insn,
				  lr[k]->effects[e].nregs,
				  lr[k]->effects[e].is_def ? "DEF" : "read");
		  lms_hold_range (lr, rj, 6);
		  lms_hold_range (lr, rk, 6);
		}
	    }
	}
    }

  /* THE DOLOOP COUNTER IS HELD, NOT RENAMED.

     doloop_end_<mode> holds its counter FOUR times -- the `ne' comparison's
     match_operand, and three match_dups across the decrement and the
     unspec -- while the live range records the one effect DF reports.  The
     substitution rewrites a REG by its position in a sub-rtx walk, so a
     renamed copy has the new register in one place and the old one in the
     others, the match_dups no longer match, and recog rejects it.  That is
     the dry-run's "a slot's insn refuses the rename substitution", reached
     whenever the latch is kept.

     Holding the counter costs nothing.  It is a self-recurrence at distance
     one whose successive definitions are a true dependence, so the copies
     read what the previous copy wrote whether or not the name rotates, and
     RecMII is unchanged.  And the emission wants it held for its own reason:
     the explicit counter tests it builds for the non-closing instances, and
     the SETUP arithmetic for an unrolled kernel, resolve the counter through
     this live range and need it to name one register.

     Asked of the DOLOOP pattern specifically rather than of any pattern that
     mentions a register more often than the live range has effects on it.  The
     general rule is the right one eventually -- and the retry it wants is to
     hold the live range and re-colour, not to decline -- but a tied operand's
     read and write are also two occurrences of one register, so the general
     form would hold every accumulator of every fused multiply-add on the
     strength of a guess about how those effects are recorded.  */
  for (unsigned i = 0; i < seq.length (); i++)
    {
      if (!JUMP_P (seq[i]) || !lvx_doloop_end_p (seq[i]))
	continue;
      for (unsigned k = 0; k < lr.length (); k++)
	{
	  if (lr[k]->effects.is_empty ())
	    continue;
	  for (unsigned e = 0; e < lr[k]->effects.length (); e++)
	    if (lr[k]->effects[e].insn == i)
	      {
		lms_hold_range (lr, lms_lrange_root (lr, (int) k), 7);
		break;
	      }
	}
    }

  /* EVERY GUARDED COPY READS ITS ITERATION'S BASE.  The run-time unfold
     guards each surplus-capable copy with a condition on base(k), the
     induction at the start of the copy's iteration, built at emission from
     whichever instance is live at the copy's date.  The guard is not in the
     body, so without these the base's live range ended at its last real
     read and a copy scheduled outside it found no instance: symm's loop 2
     reads its replicated index only through reg+reg addresses, and its
     copies were dated where neither of its two values was live.

     Recorded on the range of the base's first read, which is the one
     lms_unfold_guard_base corrects from; dated by lms_effect_date.  */
  if (lms_unfold_did && lms_unfold_rem == 2 && lms_unfold_basereg >= 0)
    {
      int ubidx, ubslot;
      bool bdly = false;
      lms_lrange_part *bg = NULL;

      if (lms_unfold_base_read (seq, &ubidx, &ubslot))
	bg = lms_lrange_of (lr, (unsigned) ubidx, ubslot, &bdly, NULL, NULL);
      for (unsigned i = 0; bg && bdly && i < seq.length (); i++)
	if (NONDEBUG_INSN_P (seq[i]) && lms_unfold_guarded_p (seq[i]))
	  {
	    lms_effect ge = { i, LMS_SLOT_GUARD, MAX (bg->nregs, 1), false,
			      true, 0, false };
	    bg->effects.safe_push (ge);
	  }
    }

  if (nwiden_out)
    *nwiden_out = nwiden_local;
  if (ncarveroot_out)
    *ncarveroot_out = ncarveroot_local;
  if (ncarvedefer_out)
    *ncarvedefer_out = ncarvedefer_local;
  if (ncarvemerge_out)
    *ncarvemerge_out = ncarvemerge_local;
  if (ncarvewrap_out)
    *ncarvewrap_out = ncarvewrap_local;
  if (ntiebad && dump_file && lms_probe)
    lms_dump (";; lvx cms:   TIE unresolved=%d built=%d\n", ntiebad, ntie);
  if (ntie_out)
    *ntie_out = ntie;
  if (nunit_out || nheld_out)
    {
      int nunit = 0, nheld = 0;

      for (unsigned k = 0; k < lr.length (); k++)
	if (!lr[k]->effects.is_empty ()
	    && lms_lrange_root (lr, (int) k) == (int) k)
	  {
	    nunit++;
	    if (!lr[k]->renamed)
	      nheld++;
	  }
      if (nunit_out)
	*nunit_out = nunit;
      if (nheld_out)
	*nheld_out = nheld;
    }
}

/* THE DATE OF EFFECT E OF PART Q, in the frame of the instance it belongs
   to.  A guard's read of the base (LMS_SLOT_GUARD) is dated at the first
   instance whose bump has issued by the copy's date -- M iterations back,
   M at least the one a delayed read is -- since that is the instance
   lms_unfold_guard_base reads and corrects: the copy may be scheduled
   several periods before the bump that defines its own base(k).  */

/* PREC, the plan's own total order, named at last.

   [Dupont de Dinechin 1995, Theorem 1] orders scheduled instances
   lexicographically on (issuedate, iteration, body position):

     i < j  iff  date_i < date_j
             or (date_i = date_j and iter_i < iter_j)
             or (date_i = date_j and iter_i = iter_j and ord_i < ord_j)

   and lms_build_plan's walk `for d / for pass / for l / for i' IS this order
   -- the one exception being the chosen loopback, which pass 1 defers to the
   end of its date so that it terminates its block.

   It was stated in six comments across three files and nowhere expressed, so
   every consumer re-derived it.  This is the expression; a seventh consumer
   (oriented sharing) is the reason it now exists rather than a seventh copy.

   DATE IS NOT A PARAMETER: callers compare instances already known to share
   a cycle, so only the tie-break is asked for.  ITER is recovered rather than
   passed -- an instance of body index I at date D is iteration
   (D - sigma[I]) / II, the schedule being modulo.  */

static inline int
lms_prec_iter (int date, unsigned insn, const auto_vec<int> &sigma, int ii)
{
  return ii > 0 ? (date - sigma[insn]) / ii : 0;
}

/* Does instance (DATE, INSN_A) precede (DATE, INSN_B) in PREC?  Both are at
   DATE.  LOOPBACK, when not negative, is the body index pass 1 defers: it
   follows everything else at its date whatever its iteration or position.  */

static bool
lms_prec_at_date (int date, unsigned insn_a, unsigned insn_b,
		      const auto_vec<int> &sigma, int ii, int loopback)
{
  if ((int) insn_a == loopback)
    return false;			/* deferred: never first */
  if ((int) insn_b == loopback)
    return true;
  int la = lms_prec_iter (date, insn_a, sigma, ii);
  int lb = lms_prec_iter (date, insn_b, sigma, ii);

  if (la != lb)
    return la < lb;
  return insn_a < insn_b;
}

static int
lms_effect_date (const auto_vec<lms_lrange_part *> &lr, unsigned q,
		     unsigned e, const auto_vec<int> &sigma, int ii)
{
  const lms_effect &f = lr[q]->effects[e];
  int d = sigma[f.insn];

  if (f.slot != LMS_SLOT_GUARD || ii <= 0)
    return d + (f.delayed ? ii : 0);

  int root = lms_lrange_root (lr, (int) q), bdate = -1;

  for (unsigned p = 0; p < lr.length () && bdate < 0; p++)
    if (!lr[p]->effects.is_empty () && lms_lrange_root (lr, (int) p) == root)
      for (unsigned x = 0; x < lr[p]->effects.length (); x++)
	if (lr[p]->effects[x].is_def
	    && lr[p]->effects[x].insn < sigma.length ())
	  {
	    bdate = sigma[lr[p]->effects[x].insn];
	    break;
	  }

  int need = bdate + 1 - d, m = 1;

  if (need > ii)
    m = (need + ii - 1) / ii;
  return d + m * ii;
}

/* THE DATES, WHICH NEED A SCHEDULE.

   Split from the structural build because the structure must exist BEFORE the
   graph is finished -- lms_build_graph consults the live range partition to
   decide which anti-dependences to keep -- while the dates cannot exist until
   SIGMA does.  The reference splits it the same way, and at the same seam:
   unfold_igraph_make_ranges then unfold_igraph_set_range_dates.

   A DELAYED effect is dated one period later than its instruction, because it
   belongs to the previous instance: that is the whole of what the cyclic wrap
   costs in span, and it is why the accumulator of a loop-carried recurrence
   comes out with a life of exactly II.

   The span, the flags and the stack all belong to the LIVE RANGE, so they are
   aggregated onto the root and then copied back, and P2UNROLL is computed
   once from the root's span.  */

void
lms_set_lrange_dates (const auto_vec<rtx_insn *> &seq,
			  auto_vec<lms_lrange_part *> &lr,
			  const auto_vec<int> &sigma, int ii, bitmap liveout)
{
  for (unsigned k = 0; k < lr.length (); k++)
    {
      lms_lrange_part *g = lr[k];
      bool first = true, anyrelaxed = false;

      g->first_date = g->last_date = 0;
      if (g->effects.is_empty ())
	continue;
      for (unsigned e = 0; e < g->effects.length (); e++)
	{
	  unsigned i = g->effects[e].insn;
	  int d;

	  if (g->effects[e].relaxed)
	    anyrelaxed = true;
	  if (i >= sigma.length () || g->effects[e].relaxed)
	    continue;
	  d = lms_effect_date (lr, k, e, sigma, ii);
	  if (first)
	    {
	      g->first_date = g->last_date = d;
	      first = false;
	    }
	  else
	    {
	      g->first_date = MIN (g->first_date, d);
	      g->last_date = MAX (g->last_date, d);
	    }
	}
      /* A PART OF RELAXED READS ONLY has no date: a relaxed read before the
	 bump in the body opens a use-headed part of its own, and the zeros
	 it would otherwise keep would pull the live range's span back to
	 cycle 0 when the parts are joined below.  Empty interval, so the
	 MIN and MAX of the union ignore it.  */
      if (first && anyrelaxed)
	{
	  g->first_date = INT_MAX;
	  g->last_date = INT_MIN;
	  continue;
	}
      /* THE SPAN STARTS AT THE EARLIEST WRITE, NOT AT THE HEADING ONE.

	 The clamp this replaces read `g->first_date = sigma[g->effects[0].insn]'
	 -- the heading definition's date -- to keep a delayed read dated a
	 period later from becoming the first date.  That reason does not need
	 it: lms_effect_date returns `d + (delayed ? ii : 0)' and, in the GUARD
	 case, `d + m * ii' with m >= 1, so no effect is ever dated EARLIER than
	 its own instruction and a MIN can never be pulled back by one.  What
	 the clamp could do, and did, is push first_date FORWARD past one of the
	 range's own definitions.

	 EFFECTS ARE IN BODY ORDER (lms_effect_insn_cmp), and a range with two
	 definitions -- the two halves of a register pair, written by two
	 instructions -- may have them scheduled in the other order.  Then
	 effects[0] is not the earliest write, and the interval the colouring
	 reasons over excludes a cycle in which this range writes its register.
	 Measured on TSVC s122's reverse-accumulating loop: lr11 holds the pair
	 r46r47 with definitions at cycles 16 and 17, the interval came out
	 [17,18], and the colouring -- seeing those registers free at 16 --
	 handed them to two ranges read at 17, which the write at 16 destroyed.
	 Every verification downstream agreed, because each is built on this
	 same interval.  validation/tests/micro/pipeline-revacc.c is the
	 execution test.

	 So the MIN is taken over the DEFINITIONS, which is the property that
	 matters: a register must be reserved from its first write.  Out-of-order
	 non-delayed READS are still clamped away by starting from effects[0],
	 since a read before the heading definition reads the previous instance
	 and belongs to the delayed set, not to this span.  */
      if (g->effects[0].is_def && g->effects[0].insn < sigma.length ())
	{
	  int d0 = sigma[g->effects[0].insn];

	  for (unsigned e = 1; e < g->effects.length (); e++)
	    if (g->effects[e].is_def
		&& !g->effects[e].delayed
		&& !g->effects[e].relaxed
		&& g->effects[e].insn < sigma.length ())
	      d0 = MIN (d0, sigma[g->effects[e].insn]);
	  g->first_date = d0;
	}
      /* EXIT_LIVE IS NOT SET HERE.

	 A test of `bitmap_bit_p (liveout, g->regno) && g->renamed' asks about a
	 REGISTER: after allocation a live-out register may hold an unrelated
	 value, and a body may hold several ranges on one register -- the very
	 thing this structure exists to tell apart -- so an intra-iteration range
	 sharing a register with the loop-carried one would be flagged with it.

	 lms_build_lranges sets it instead, from the branch's INDIRECT
	 USES: the range that has one is the range live on the exit edge, by
	 the same rule that keys every other reference to its range.  That is
	 a structural answer, not a predicate over the side, and it needs no
	 dataflow of its own.

	 LIVEOUT stays in the signature because the callers hold it and
	 because a cross-check belongs here if the two are ever suspected of
	 disagreeing; it is deliberately not a second way to compute the
	 answer, since a rule stated twice goes stale.  */
      (void) liveout;
    }

  /* Onto the live range.  */
  for (unsigned k = 0; k < lr.length (); k++)
    {
      int root;

      if (lr[k]->effects.is_empty ())
	continue;
      root = lms_lrange_root (lr, (int) k);
      if (root == (int) k)
	continue;
      /* The root is the LATEST part of its union, which is what makes
	 `lr[root]->effects[0]' the definition that heads the live range for the
	 three consumers that read it.  Asserted rather than trusted, because
	 union-find states no order and lms_lrange_union is what imposes
	 one.  */
      gcc_assert (root > (int) k);
      lr[root]->first_date = MIN (lr[root]->first_date, lr[k]->first_date);
      lr[root]->last_date = MAX (lr[root]->last_date, lr[k]->last_date);
      lr[root]->exit_live |= lr[k]->exit_live;
    }

  /* A LIVE-OUT RANGE LIVES TO THE END OF ITS DRAIN, NOT TO ITS LAST IN-LOOP
     USE.

     An interval stopping at LAST_DATE, the last reference inside the body,
     is wrong for a range that leaves the loop, and the way it is wrong is
     not about interference between its own copies: two DIFFERENT live-out
     ranges then get disjoint intervals, which can TILE the circle of
     circumference kunroll * II exactly, and the colouring gives them ONE
     register, which no drain can unpick.  Both leave the loop, so every
     drain must restore both architectural registers from that one register
     -- and which value is resident depends on where the exit was taken.

     AND THE EXIT'S OWN DATE IS NOT THE BOUND EITHER.  A drain replays the
     work still in flight when its exit was taken, and that replayed work can
     include a live-out range's own definition, which overwrites the register
     before the reconciliation copy at the end of that drain reads it.  The
     value has to survive to the end of the DRAIN, which is bounded by the end
     of the schedule.

     So the interval runs to the schedule's last date.  Conservative -- it
     makes every live-out range conflict with everything scheduled after its
     definition -- and that is the direction a register's contents must be
     reasoned about when a drain is going to copy them back.  The control is
     -mno-lms-exit-live-span.  */
  {
    int endd = 0;

    for (unsigned i = 0; i < sigma.length (); i++)
      endd = MAX (endd, sigma[i] + ii);
    for (unsigned k = 0; k < lr.length (); k++)
      {
	lr[k]->occ_last = lr[k]->last_date;
	if (lms_exit_live_span
	    && !lr[k]->effects.is_empty ()
	    && lms_lrange_root (lr, (int) k) == (int) k
	    && lr[k]->exit_live)
	  lr[k]->occ_last = MAX (lr[k]->last_date, endd);
      }
  }

  /* THE ONE PAIRING THE SEQUENTIAL STREAM CANNOT ORDER, AS AN INTERFERENCE
     AND NOT AS A LONGER LIFE.

     A bundle reads every source before it writes any result, so a range whose
     last read is at cycle t and a range defined at t may share one register:
     the emission expresses it by putting the reader first, and lms_slot_order
     adds exactly that edge.  It cannot do so for one reader, the jump of that
     node, which must come last -- and the emission then refuses the period
     rather than mis-ordering it ("a slot follows its own path's exit
     branch").

     So the pair to keep apart is a range whose last read IS a jump's read and
     a range defined in that same cycle.  That is an interference between two
     ranges, which is what the colouring is for, and not a property of either
     interval: marking it here as JUMP_TAIL lets the OCCUPANCY carry it while
     the LIFE stays exact, so the range asks for the names its span needs and
     no more.  Reserving a register longer costs no extra name -- the same
     separation OCC_LAST already relies on.

     An early-clobber definition is the other way round and keeps the longer
     interval instead: its destination is written BEFORE the sources are read,
     so a reader in that cycle really does conflict, and the claim for it is
     the semantics rather than a workaround.  */
  for (unsigned k = 0; k < lr.length (); k++)
    {
      lr[k]->jump_tail = false;
      /* Unconditionally, because the loop that SETS it is gated on the
	 option and the colouring reads it either way.  */
      lr[k]->oriented_claim = false;
      if (lr[k]->effects.is_empty ())
	continue;
      for (unsigned e = 0; e < lr[k]->effects.length (); e++)
	{
	  unsigned i = lr[k]->effects[e].insn;

	  if (i >= sigma.length () || lr[k]->effects[e].relaxed
	      || lr[k]->effects[e].is_def || !JUMP_P (seq[i]))
	    continue;
	  if (lms_effect_date (lr, k, e, sigma, ii) == lr[k]->last_date)
	    lr[k]->jump_tail = true;
	}
    }

  /* ORIENTED SHARING: claim a definition cycle only where the ORDER needs it.

     The exact interval lets a range ending at cycle t hand its register to a
     range defined at t, which the bundle permits because it reads before it
     writes.  The emission must then put that reader first -- and it can, so
     long as the reader PRECEDES the writer in PREC, the plan's own walk
     order, because PREC is the order the slots are already in.  Where the
     reader comes LATER in PREC, the edge runs backwards; two such sharings in
     one cycle are a circuit, and the loop is declined.

     So the narrow repair is to claim the definition cycle of exactly those
     ranges whose definition is read-over by a PREC-later reader, instead of
     claiming every definition cycle as the blanket escalation does.  Per
     RANGE and not per PAIR -- the claim is an interval extension, so it
     separates this range from everything ending at t rather than from the one
     partner -- which is coarser than the condition and still far narrower
     than claiming all of them.

     Costs nothing where no such pair exists, which is the common case:
     measured over three suites only 264 cycles carry a circuit at all.  */
  if (lms_oriented_sharing)
    for (unsigned k = 0; k < lr.length (); k++)
      {
	lms_lrange_part *b = lr[k];
	int t = b->first_date;
	unsigned bdef = (unsigned) -1;

	if (b->effects.is_empty () || ii <= 0)
	  continue;
	/* This range's own definition at T.  */
	for (unsigned e = 0; e < b->effects.length () && bdef == (unsigned) -1; e++)
	  if (!b->effects[e].relaxed && b->effects[e].is_def
	      && b->effects[e].insn < sigma.length ()
	      && lms_effect_date (lr, k, e, sigma, ii) == t)
	    bdef = b->effects[e].insn;
	if (bdef == (unsigned) -1)
	  continue;
	/* Any other range whose LAST READ is at T and is not PREC-earlier
	   than that definition.  */
	for (unsigned q = 0; q < lr.length () && !b->oriented_claim; q++)
	  {
	    if (q == k || lr[q]->effects.is_empty ()
		|| lr[q]->last_date != t)
	      continue;
	    for (unsigned e = 0; e < lr[q]->effects.length (); e++)
	      {
		unsigned i = lr[q]->effects[e].insn;

		if (i >= sigma.length () || lr[q]->effects[e].relaxed
		    || lr[q]->effects[e].is_def)
		  continue;
		if (lms_effect_date (lr, q, e, sigma, ii) != t)
		  continue;
		/* LOOPBACK = -1: this function does not know which jump the
		   plan defers, and does not need to.  A range whose last read
		   is a jump's is already kept from handing its register on by
		   JUMP_TAIL above, which is the same separation arrived at
		   from the LAO rule; the deferral would only ever make this
		   test stricter on a pair that one has already caught.  */
		if (!lms_prec_at_date (t, i, bdef, sigma, ii, -1))
		  { b->oriented_claim = true; break; }
	      }
	  }
	if (b->oriented_claim && dump_file && lms_probe)
	  lms_dump (";; lvx cms:   ORIENTED lr%u r%u def at %d claimed:"
			" a reader there is PREC-later\n", k, b->regno, t);
      }

  /* Each live range's unroll factor: the instances its life spans, rounded up to
     a power of two so the index is a mask.  A live range that is not renamed is
     not expanded -- after the normalisation that is a register the body never
     writes, where every iteration reads the same value and the span says
     nothing about pressure.  The reference says the same in one line, "In case
     of USE_FIRST and not EXPANDED, allocate the original REGNO".  */
  for (unsigned k = 0; k < lr.length (); k++)
    {
      int root = lr[k]->effects.is_empty () ? (int) k
		 : lms_lrange_root (lr, (int) k);
      /* PROVISIONAL, AND READ ONLY BY THE DUMP.  The colouring
	 overwrites P2UNROLL with its own degree, and every functional read --
	 the index computation, the invariant check -- happens after that.  So
	 the `maxp2' of the lranges dump line is THIS value, not the one the
	 renaming uses: a trap worth knowing, since it makes that column
	 useless for measuring anything the colouring decides.  It carries the
	 same ec anyway, so the two never disagree in the direction that
	 matters.  */
      int life = (lr[root]->last_date - lr[root]->first_date
		  + (lms_lrange_ec_p (seq, lr[root]) ? 1 : 0));
      int need = ii > 0 ? (life + ii - 1) / ii : 1;
      int p2 = 1;

      /* THE SELF-BOUNDARY SHAPE.  A value defined at phase p
	 and read by the NEXT iteration at the same phase p has a last date
	 exactly II after its definition: in the kernel that cycle holds the
	 read of instance i and the definition of instance i + 1, of one
	 range.  The inclusive claim counts the cycle twice
	 and asks for a second name; one register serves when the read comes
	 before the write in the bundle, which slot_order guarantees for
	 every reader that is not the block's jump.  Decided here, where the
	 dates are, over every part of the union.  */
      {
	bool ok = (ii > 0
		   && lr[root]->last_date - lr[root]->first_date == ii);
	bool any = false;

	for (unsigned q = 0; q < lr.length () && ok; q++)
	  {
	    if (lr[q]->effects.is_empty ()
		|| lms_lrange_root (lr, (int) q) != root)
	      continue;
	    for (unsigned e = 0; e < lr[q]->effects.length () && ok; e++)
	      {
		unsigned i = lr[q]->effects[e].insn;
		int d;

		if (i >= sigma.length () || lr[q]->effects[e].relaxed)
		  continue;
		d = lms_effect_date (lr, q, e, sigma, ii);
		if (d != lr[root]->last_date)
		  continue;
		any = true;
		/* A guard built beside its copy is not ordered before the
		   next instance's definition in the bundle.  */
		if (lr[q]->effects[e].slot == LMS_SLOT_GUARD)
		  ok = false;
		if (lr[q]->effects[e].is_def || !lr[q]->effects[e].delayed
		    || JUMP_P (seq[i]))
		  ok = false;
	      }
	  }
	lr[k]->self_boundary_ok = ok && any;
	lr[k]->self_boundary = false;
      }

      if (!lr[root]->renamed)
	need = 1;
      while (p2 < need && p2 < LMS_MAX_KUNROLL)
	p2 <<= 1;
      lr[k]->p2unroll = MAX (p2, 1);
      lr[k]->use_first = lr[root]->use_first;
      lr[k]->first_date = lr[root]->first_date;
      lr[k]->last_date = lr[root]->last_date;
      for (int x = 0; x < LMS_MAX_KUNROLL; x++)
	lr[k]->reg[x] = (int) lr[k]->regno;
    }
}

/* THE LIVE RANGES, PRINTED.  A refusal count says what was rejected; this says
   what the structure IS, which is what a wrong answer needs.  */

void
lms_dump_lranges (const auto_vec<rtx_insn *> &seq,
		      const auto_vec<lms_lrange_part *> &lr, const char *tag)
{
  for (unsigned k = 0; k < lr.length (); k++)
    {
      lms_lrange_part *g = lr[k];

      if (g->effects.is_empty ())
	continue;
      lms_dump (";; lvx cms:   %s lr%u r%u+%d root=%d p2=%d uf=%d"
		    " ren=%d xl=%d tr=%d [%d,%d] regs=", tag, k, g->regno,
		    g->nregs, lms_lrange_root (lr, (int) k), g->p2unroll,
		    g->use_first ? 1 : 0, g->renamed ? 1 : 0,
		    g->exit_live ? 1 : 0, g->tiedroot ? 1 : 0,
		    g->first_date, g->last_date);
      for (int j = 0; j < g->p2unroll && j < LMS_MAX_KUNROLL; j++)
	lms_dump ("%sr%d", j ? "," : "", g->reg[j]);
      lms_dump (" eff=");
      for (unsigned e = 0; e < g->effects.length (); e++)
	lms_dump ("%s%u/%d%s%s", e ? "," : "", g->effects[e].insn,
		      g->effects[e].slot, g->effects[e].is_def ? "D" : "U",
		      g->effects[e].delayed ? "~" : "");
      lms_dump ("\n");
    }
  (void) seq;
}

/* OVERLAPPING SPANS MUST BE ONE LIVE RANGE.

   A reference to a register TUPLE covers NREGS registers starting at REGNO,
   and DF reports it as one reference at the first register.  Another instruction may
   reference one of the other registers on its own -- a widening multiply
   writes a pair and the shift that follows reads only its high half -- and
   that opens a SECOND live range inside the first one's span.  Renamed
   independently, the pair moves to a fresh aligned pair while the half moves
   somewhere else, and the two no longer name the same storage.

   So this is an invariant of the structure, checked rather than assumed: two
   live ranges may not overlap in registers.  It is the same constraint
   UNFOLD_EFFECT_FLAG_ALIASED states for the unfold's effects.  */

int
lms_lrange_overlaps (const auto_vec<lms_lrange_part *> &lr)
{
  int bad = 0;

  for (unsigned a = 0; a < lr.length (); a++)
    {
      if (lr[a]->effects.is_empty ())
	continue;
      for (unsigned b = a + 1; b < lr.length (); b++)
	{
	  unsigned alo, ahi, blo, bhi;

	  if (lr[b]->effects.is_empty ())
	    continue;
	  if (lms_lrange_root (lr, (int) a)
	      == lms_lrange_root (lr, (int) b))
	    continue;		/* one live range, one stack: consistent */
	  alo = lr[a]->regno;
	  ahi = alo + MAX (lr[a]->nregs, 1);
	  blo = lr[b]->regno;
	  bhi = blo + MAX (lr[b]->nregs, 1);
	  if (lms_span_straddle_p (alo, ahi, blo, bhi))
	    {
	      bad++;		/* a STRADDLE: the defect */
	      /* NAMING THE PAIR, because the count alone does not say where to
		 look.  Every residual `lranges BAD' is one of these, and the
		 construct-stage refusal `a dropped anti-dependence is not
		 separated' is downstream of it, so this is the first line to
		 read when a loop declines late.  */
	      if (dump_file && lms_probe)
		fprintf (dump_file, ";; lvx cms:   XOVERLAP lr%u r%u+%d"
			 " (head=%s noname=%s) vs lr%u r%u+%d"
			 " (head=%s noname=%s)\n",
			 a, alo, (int) (ahi - alo),
			 lr[a]->effects[0].is_def ? "def" : "use",
			 lms_noname_cause_name[lr[a]->noname_why < 4
						   ? lr[a]->noname_why : 0],
			 b, blo, (int) (bhi - blo),
			 lr[b]->effects[0].is_def ? "def" : "use",
			 lms_noname_cause_name[lr[b]->noname_why < 4
						   ? lr[b]->noname_why : 0]);
	    }
	}
    }
  return bad;
}

/* THE ANTI-DEPENDENCES THE GRAPH DROPPED, CHECKED AGAINST THE ASSIGNMENT.

   lms_antidep_real_p drops a register WAR or WAW arc whenever the two
   references belong to different live ranges and at least one of them is renamed,
   on the assumption that modulo expansion separates them.  That assumption is
   about the FINAL assignment -- which register each of a live range's names
   got -- and this is where it is checked.

   IT IS AN OCCUPANCY QUESTION, not a pairwise arc question.  If no register is
   held by two different live ranges in the same cycle of the unrolled kernel,
   then no WAR or WAW between two live ranges can exist to be violated -- the
   second reference simply is not using the first's storage.  So this rebuilds
   the occupancy from SIGMA and the assigned stacks and counts occupants per
   (cycle, register), the same shape as lms_verify_rename and for the same
   reason: the colouring decided interference from a model it built itself, so
   a bug in that model cannot be caught by the colouring.

   WHAT IT MUST COVER THAT THE COLOURING DOES NOT.  A HELD live range is not in
   the interference graph at all -- lms_colour_lranges skips every root
   that is not renamed -- so its register is invisible there and is kept out of
   AVAIL instead.  Here it is given an occupancy of its own, so a renamed name
   landing on it is caught rather than assumed away.

   THAT OCCUPANCY IS ITS LIFE AT EVERY ITERATION OFFSET, NOT THE WHOLE PERIOD.
   A held range has P2UNROLL 1 by construction, so every iteration's instance
   reuses the one register: the occupancy is LIFE cycles at each of the
   KUNROLL offsets, which is what the loop below builds and which makes a held
   range whose life approaches II overlap ITSELF across iterations.

   A VIOLATING PAIR IS REPORTED, not just counted, because fixRelaxed needs to
   know which two live ranges to reinstate an arc between.  */

bool
lms_verify_lr_antidep (const auto_vec<rtx_insn *> &seq,
			   const auto_vec<lms_lrange_part *> &lr,
			   int ii, int lo, int kunroll, int *nconf_out,
			   int *first_a, int *first_b, int *first_reg,
			   int *first_cycle, int *nheld_out, int *ninv_out,
			   int *nocc_out)
{
  int per = kunroll * ii;
  /* THREE CAUSES, COUNTED APART.  A loop that fails for register pressure
     and a loop whose expansion invariant broke must not report the same way,
     or neither can be acted on: the invariant is a statement about our own
     arithmetic and must be asserted, while an occupancy collision is an
     allocation outcome an input can reach and must be refused.  */
  int nheld = 0, ninv = 0, nocc = 0;
  int nconf = 0;

  *nconf_out = *nheld_out = *ninv_out = *nocc_out = 0;
  *first_a = *first_b = *first_reg = *first_cycle = -1;
  if (ii <= 0 || kunroll <= 0 || per > LMS_IG_MAX_PERIOD)
    return true;		/* not modelled: the caller's other gates */

  /* OCC[cycle][reg] is the live range root holding that register then, or -1.  */
  auto_vec<int> occ;
  occ.safe_grow_cleared (per * 64);
  for (int x = 0; x < per * 64; x++)
    occ[x] = -1;

  for (unsigned k = 0; k < lr.length (); k++)
    {
      lms_lrange_part *g = lr[k];
      int root, ec, d, life, nr;

      if (g->effects.is_empty ())
	continue;
      root = lms_lrange_root (lr, (int) k);
      if (root != (int) k)
	continue;		/* one live range, one occupancy */
      nr = MAX (g->nregs, 1);

      ec = g->ec ? 1 : 0;	/* what the COLOURING used. */
      d = g->first_date - lo + (ec ? 0 : 1);
      /* And the self-boundary relaxation it used.  */
      life = MAX (g->last_date - g->first_date
		  + (ec && !g->self_boundary ? 1 : 0), 1);

      if (!g->renamed)
	{
	  /* A HELD RANGE IS BUSY FOR ITS LIFE, NOT FOR THE PERIOD.

	     Claiming its register for all PER cycles, on the reasoning that a
	     range the expansion cannot rename is simply unavailable, over-claims
	     by the whole period: two SEQUENTIAL ranges of one hard register
	     then collide at every cycle, though they never overlap and the
	     incoming allocation already proved they do not -- the ordinary
	     case being one insn that reads the first and defines the second,
	     both in the same register.

	     The right occupancy is the one the expansion path below computes,
	     for P2UNROLL of 1: a single name, busy for LIFE cycles at every
	     iteration offset in the period.  So this is the same loop with
	     REGNO as the only name, and it keeps the ec convention, which is
	     what separates two such ranges into consecutive cycles rather than
	     leaving them adjacent in one.

	     The invariant check below is skipped, and that is not an
	     oversight: a held range's P2UNROLL is 1 by construction rather
	     than derived from its LIFE, so LIFE <= P2UNROLL * II is not a
	     statement about it.

	     BUT ONE NAME FOR A LIFE LONGER THAN II IS A COLLISION WITH
	     ITSELF.  The occupancy below lays the range out at every iteration
	     offset, and a life above II makes instance I + 1's definition land
	     inside instance I's life -- in its one register -- which the
	     occupancy test cannot report, since it reports only a DIFFERENT
	     root.  A predicated read-modify-write is the typical shape: the
	     guarded write is a partial definition, so the range is held, and a
	     reader later than def + II stretches its life past II, whereupon
	     the next iteration's heading write overwrites the value before
	     that reader sees it.  A range the body never defines is one value
	     for the whole loop and cannot collide with itself, so only a
	     defined one is tested.  */
	  {
	    bool defined = false;

	    for (unsigned e = 0; e < g->effects.length () && !defined; e++)
	      defined = g->effects[e].is_def;
	    if (defined && life > ii)
	      {
		if (nconf == 0)
		  {
		    *first_a = *first_b = root;
		    *first_reg = (int) g->regno;
		    *first_cycle = d;
		  }
		nconf++, nheld++;
	      }
	  }
	  for (int cp = 0; cp < kunroll; cp++)
	    for (int t = 0; t < life; t++)
	      {
		int c = ((d + cp * ii + t) % per + per) % per;

		for (int w = 0; w < nr; w++)
		  {
		    int r = (int) g->regno + w;

		    if (r < 0 || r >= 64)
		      continue;
		    if (occ[c * 64 + r] >= 0 && occ[c * 64 + r] != root)
		      {
			if (nconf == 0)
			  {
			    *first_a = occ[c * 64 + r];
			    *first_b = root;
			    *first_reg = r;
			    *first_cycle = c;
			  }
			nconf++, nheld++;
		      }
		    else
		      occ[c * 64 + r] = root;
		  }
	      }
	  continue;
	}

      /* THE SAME-LIVE RANGE DROP, CHECKED.

	 lms_antidep_real_p drops a WAR or WAW between two references of
	 ONE live range at OMEGA > 0 on the grounds that the expansion separates
	 the instances.  The occupancy test below cannot see that: it compares
	 pairs of DIFFERENT live ranges, and one live range on its own register is
	 never a conflict, so this class of drop needs a check of its own.

	 It is separated exactly when instance I's range is over before the
	 instance that reuses its register begins, which is LIFE <= P2UNROLL *
	 II.  The colouring chooses P2UNROLL >= ceil (LIFE / II), so this holds
	 whenever the colouring did its job and costs nothing; it fires only if
	 that ever stops being true, and then the loop is refused rather than
	 miscompiled.  */
      if (life > g->p2unroll * ii)
	{
	  /* NOT BAD LUCK WITH A LOOP: OUR OWN ARITHMETIC.
	     P2UNROLL is derived from LIFE to satisfy exactly this, so no
	     input can break it -- unless the derivation was abandoned, which
	     happens in one place only: a range needing more names than
	     LMS_MAX_KUNROLL has its degree capped, and says so.  That
	     case is a capacity limit an input can reach and is refused
	     below; every other way of arriving here is a bug, and refusing
	     the loop would hide it behind a silently unpipelined loop.  */
	  gcc_assert (g->capped);
	  if (nconf == 0)
	    {
	      *first_a = root;
	      *first_b = root;
	      *first_reg = (int) g->regno;
	      *first_cycle = -1;
	    }
	  nconf++, ninv++;
	}

      /* Name J carries the copies congruent to J modulo P2UNROLL, which is
	 exact because P2UNROLL divides KUNROLL.  */
      for (int j = 0; j < g->p2unroll && j < LMS_MAX_KUNROLL; j++)
	for (int cp = j; cp < kunroll; cp += g->p2unroll)
	  for (int t = 0; t < life; t++)
	    {
	      int c = ((d + cp * ii + t) % per + per) % per;

	      for (int w = 0; w < nr; w++)
		{
		  int r = g->reg[j] + w;

		  if (r < 0 || r >= 64)
		    continue;
		  if (occ[c * 64 + r] >= 0 && occ[c * 64 + r] != root)
		    {
		      if (nconf == 0)
			{
			  *first_a = occ[c * 64 + r];
			  *first_b = root;
			  *first_reg = r;
			  *first_cycle = c;
			}
		      nconf++, nocc++;
		    }
		  else
		    occ[c * 64 + r] = root;
		}
	    }
    }

  *nconf_out = nconf;
  *nheld_out = nheld;
  *ninv_out = ninv;
  *nocc_out = nocc;
  return nconf == 0;
}

/* THE DELAYED-READ WAR DROP, AND ITS WAY BACK.

   Dropping that arc lowers RecMII, which lowers the bound the II ladder
   starts from, and the ladder climbs only eight intervals.  A loop whose
   schedules near the new bound all need more registers than there are then
   finds none, although the interval it had with the arc colours; the deeper
   schedule can also overrun a dropped safelen that the shallower one
   respects.  So the drop is counted per loop, and a loop that fails in
   either way BEFORE anything is emitted is analysed once more with the drop
   disabled, which is the graph it had before.  The drop can then only help a
   loop, never cost it one.  The state is declared with lms_relaxed_p,
   before lms_build_lranges, which has a relaxation of its own.  */

/* IS A REGISTER ANTI-DEPENDENCE WORTH KEEPING?

   The arc is real when the two references END IN THE SAME REGISTER, and the
   partition decides that -- but NOT simply by whether the live range is one.

   ONE LIVE RANGE IS NOT ONE REGISTER.  A live range is a stack of P2UNROLL names,
   and within it a delayed read of iteration L takes index L + use_first - 1
   while the heading definition takes L + use_first: different names as soon
   as the live range expands.  So `one live range' means `one register' only where
   the live range is NOT expanded.

   That is where the circularity sits: expansion is P2UNROLL = ceil (life /
   II), life comes from the schedule and the schedule comes from these arcs.
   The split that breaks it is the one the whole pass relies on -- assume the
   expansion while scheduling, then CHECK the result -- and the sound,
   non-circular part of the assumption is exactly this:

     - one live range that is HELD: never expanded, so one register.  Real.
     - two live ranges that both keep the original register: two live ranges on one
       regno, so they still collide.  Real.  (`Keeps the original register' is
       not `not renamed': a renamed USE_FIRST live range's name 0 is PINNED to
       it, because the preheader wrote it, and name 0 comes round every
       P2UNROLL iterations.)
     - one live range that is renamed: dropped here, and whether the expansion
       really separated it is what lms_verify_antidep asks of the chosen
       SIGMA and the chosen P2 -- the condition being life < p2 * II, which
       p2 = ceil (life / II) gives, so only a live range that came out at p2 = 1
       can fail it.
     - otherwise one of them has moved to a register of its own.  Redundant.

   Neither simpler rule works.  `Either side keeps its register' (OR instead
   of AND) is wrong in the one-held-one-renamed case.  `One live range is
   real' keeps the anti-dependence of every loop-carried register in the body
   -- the normalisation puts every pre-def read into its definition's live
   range, so every induction variable and every accumulator qualifies -- which
   is `assume no expansion at all', and more than doubles the summed II.

   An unresolvable reference keeps the arc.  */

static bool
lms_lrange_keeps_regno_p (const auto_vec<lms_lrange_part *> &lr, int root)
{
  /* USE_FIRST keeps its register only because name 0 is pinned to it.  The
     pin stands, so a renamed use-headed range still keeps its architected
     register and its anti-dependences against it are real.  */
  return !lr[root]->renamed || lr[root]->use_first;
}

bool
lms_antidep_real_p (const auto_vec<lms_lrange_part *> &lr,
			lms_lrange_part *ga, lms_lrange_part *gb,
			int *why /* [5]: unresolved, one live range, partial
				    write, DELAYED disagreement, both keep --
				    the last three were ONE counter until
				    2026-12-25, which made "why was this arc
				    kept" unanswerable from the dump */,
			HOST_WIDE_INT omega, unsigned ia,
			unsigned ib, bool src_is_def)
{
  int ra, rb;

  if (!ga || !gb)
    {
      why[0]++;
      return true;
    }
  ra = lms_lrange_root (lr, ga->self);
  rb = lms_lrange_root (lr, gb->self);
  if (ra == rb)
    {
      /* THE EXPANSION SEPARATES ITERATIONS, NOT A SINGLE ITERATION'S OWN
	 REFERENCES.

	 "Renamed, so the expansion separates them" is sound for a
	 LOOP-CARRIED dependence, where the two ends are consecutive
	 instances and the rotation gives them different names.  At OMEGA
	 zero both ends are the SAME instance, so both use reg[index] for
	 the same index and nothing is separated at all.

	 This arises because a sub-span definition is a partial definition of
	 its range: two writes within one iteration are one live range, and
	 dropping their output dependence would let two writers of one
	 register share a cycle -- an intra-cycle circuit.

	 BUT OMEGA ZERO IS NOT ALWAYS THE SAME INSTANCE.  A DELAYED read in
	 iteration I reads instance I - 1 -- the value the previous
	 iteration's write left -- so a WAR from it to an undelayed killing
	 write later in the same body relates instance I - 1 to instance I:
	 one iteration apart, exactly the loop-carried case the expansion
	 separates.  That is the ordinary induction variable whose increment
	 closes the body, `ld = r7[r2]; ..; sd r7[r3] = ..; r7 = r7 + 8':
	 keeping the WAR from the store's read to the increment closes a
	 circuit load -> fmul -> store -> increment -> next load whose RecMII
	 is the whole latency chain against a ResMII of 1, and only RTL
	 unrolling amortises it.  Base+displacement bodies escape because
	 sched2 has already hoisted the increment above the uses, adjusting
	 their displacements, which makes the reads undelayed; an index use
	 has no displacement, so the increment stays last.

	 The general statement is the distance between the instances, D =
	 OMEGA + DELAYED (src) - DELAYED (dst).  Only the D = 1 case is
	 admitted here: OMEGA 0, the source delayed and the destination not.
	 Every other disagreement is decided below, and the drop is verified
	 like every same-range drop, by LIFE <= P2UNROLL * II in
	 lms_verify_lr_antidep.  */
      if (omega == 0)
	{
	  bool da = false, db = false, ha = false, hb = false;

	  if (ia != ~0u && ib != ~0u)
	    for (unsigned e = 0; e < lr[ra]->effects.length (); e++)
	      {
		if (lr[ra]->effects[e].insn == ia && !ha
		    && lr[ra]->effects[e].is_def == src_is_def)
		  da = lr[ra]->effects[e].delayed, ha = true;
		if (lr[ra]->effects[e].insn == ib && !hb
		    && lr[ra]->effects[e].is_def)
		  db = lr[ra]->effects[e].delayed, hb = true;
	      }
	  if (lms_delayed_war_drop_on
	      && ha && hb && da && !db && lr[ra]->renamed)
	    {
	      lms_delayed_war_drops++;
	      return false;
	    }
	  return true;
	}
      /* The expansion separates them, which is CHECKED rather than assumed:
	 lms_verify_lr_antidep requires LIFE <= P2UNROLL * II for every
	 renamed live range, and that inequality is exactly the statement that
	 instance I's range ends before instance I + P2UNROLL reuses its
	 register.

	 Keeping the arc instead is NOT the conservative choice it looks like:
	 a self-anti-dependence at OMEGA 1 reads sigma (def at I + 1) - sigma
	 (use at I) >= -II, which CAPS EVERY LIVE RANGE'S LIFETIME AT ABOUT II
	 -- precisely what modulo variable expansion exists to escape.  The
	 cost is invisible in how many loops pipeline and total in how deeply
	 they do.  */
      /* OMEGA IS NOT THE SAME QUESTION AS "DIFFERENT INSTANCES".

	 The drop reasons that at OMEGA > 0 the two references belong to
	 iterations I and I + OMEGA, which the expansion puts in different
	 registers.  That holds only when both references index the expansion
	 the same way.  They do not when their DELAYED flags differ: the index
	 is `(iteration + use_first - delayed) & (p2unroll - 1)', so a
	 reference at iteration I + 1 carrying DELAYED lands on the SAME name
	 as one at iteration I without it.

	 THE SHAPE IS THE ROTATION, NOT THE INSTRUCTION.  A write that also
	 READS its destination -- tied, partial or predicated, and the reason
	 does not matter -- standing before the full write that heads the
	 range produces exactly it.  The effects walk enters uses first, so
	 that write's read opens a USE-HEADED range; the full write opens a
	 def-headed one; and the normalisation folds the first into the second
	 with DELAYED set, carrying the earlier WRITE in as a delayed
	 reference.  It then indexes `(i + 1) - 1' against the heading write's
	 `i': one name, two writers, OMEGA 1.  Dropping the arc lets the next
	 iteration's write clobber this one's.

	 Keying on DELAYED rather than on the instruction's shape is what
	 covers all three kinds without enumerating them.

	 The exact test is `(omega - delta delayed) mod p2unroll != 0', and
	 P2UNROLL does not exist here -- it is derived after scheduling.  So
	 the conservative half is taken: where the two references disagree
	 about DELAYED, the arc is kept.  The occupancy verifier cannot stand
	 in for this, since both references share a root and it only reports
	 collisions BETWEEN roots.  */
      if (ia != ~0u && ib != ~0u)
	{
	  bool da = false, db = false, ha = false, hb = false;

	  /* THE REFERENCE THE ARC NAMES, NOT ANY REFERENCE AT THAT INSN.
	     One instruction can hold BOTH a def and a use of one register --
	     `r4 = r4 + 32' is the ordinary induction variable -- and after the
	     cyclic normalisation the use is DELAYED while the def is not.
	     Scanning for "an effect at this insn" would take whichever comes
	     last, compare a def against a use, invent a disagreement and keep
	     the arc: for a WAR relating a store's READ to the increment's
	     WRITE, both undelayed, the test would see the increment's own
	     delayed read and hold the induction recurrence.

	     A WAR or WAW destination is a write, so IB matches a definition.
	     The source is a read for a WAR and a write for a WAW, which
	     SRC_IS_DEF says.  */
	  for (unsigned e = 0; e < lr[ra]->effects.length (); e++)
	    {
	      if (lr[ra]->effects[e].insn == ia && !ha
		  && lr[ra]->effects[e].is_def == src_is_def)
		da = lr[ra]->effects[e].delayed, ha = true;
	      if (lr[ra]->effects[e].insn == ib && !hb
		  && lr[ra]->effects[e].is_def)
		db = lr[ra]->effects[e].delayed, hb = true;
	    }
	  if (ha && hb && da != db)
	    {
	      why[3]++;		/* the DELAYED disagreement */
	      return true;
	    }
	}
      if (lr[ra]->renamed)
	return false;
      why[1]++;
      return true;
    }
  /* A KILLING DEF OF A RENAMEABLE RANGE CANNOT BE THE DESTINATION OF A WAR OR
     A WAW.

     LMS runs after register allocation, so every register anti- and output
     dependence is an artefact of the allocator having reused a register --
     not a fact about the dataflow.  GB is the destination at both call sites
     (the WAR pushes src=read dst=write, the WAW pushes src=p dst=q).  If the
     range GB belongs to begins with a killing write and may be renamed, then
     the renaming gives that write a name of its own and the arc never existed
     in the values.  Nothing about II, lifetime or degree enters the
     judgement.

     THE DEGREE IS A CONSEQUENCE, NOT A PRECONDITION, which is what makes this
     sound without knowing P2UNROLL here.  Dropping the arc lets the earlier
     reference slip past the later write; the range's interval then WIDENS to
     cover it, LMS_SET_LRANGE_DATES measures that on the schedule the drop
     produced, and `ceil (life / II)' yields the second name by itself.  The
     invariant `life <= p2unroll * II' is checked afterwards rather than
     assumed, so the obligation is verified where it is discharged.

     USE_FIRST IS NOT AN EXCEPTION on the destination side.  `Both ends keep
     their architected register', with lms_lrange_keeps_regno_p =
     `!renamed || use_first', answers the question lms_lrange_reserved
     asks -- which registers the colouring may FREE -- and there USE_FIRST
     matters because name 0 is pinned to what the preheader wrote.  It is the
     wrong question here: name 0 being pinned does not stop names 1..p2-1
     from separating two references, and asking it would keep the WAR into
     an ivtmp's `r4 = r4 + 32' -- a killing def of a renameable range -- for
     a reason that is not about this arc, holding the induction recurrence.

     The source side is the other question: if the READER has been moved to
     a different register, the arc is equally spurious.  */
  if (!lms_lrange_keeps_regno_p (lr, ra))
    return false;
  if (lr[rb]->renamed && !lr[rb]->effects.is_empty ()
      && lr[rb]->effects[0].is_def)
    return false;
  why[4]++;		/* both ranges keep their architected register */
  return true;
}

/* THE REGISTERS A LOOP COULD BORROW, AND WHAT BORROWING ONE COSTS.

   lms_lrange_reserved below excludes from the pool every register live
   into the header, unconditionally.  Such a register holds a value some
   consumer after the loop still wants, so the kernel may not use it as
   scratch -- but a register the BODY NEVER MENTIONS could be lent to the
   kernel for the price of one store before the loop and one load after it,
   which a pipelined loop amortises over its whole trip count.  Nothing in
   the loop reads or writes it, so the only thing that must be preserved is
   its value across the loop, and a frame slot preserves that.

   That is a different repair from spilling inside the kernel: there the
   value spilled is one the KERNEL computes, so the store and the reload must
   land in a cycle inside the producer-latency window with a free slot, and
   that window admits them exactly where they are not needed.  A live-through
   register is not in any window -- it is spilled OUTSIDE the loop, where
   there is no interval to fit and no latency to absorb.  That is the whole
   reason this can work where an in-kernel spill cannot.

   WHICH REGISTERS.  Live into the header, not fixed, and mentioned by no
   instruction of the body.  The body test is over df refs rather than over
   the live ranges, because a register the body merely READS has a def-less
   range the colouring does not rewrite and must not be lent.  */

void
lms_borrowable_regs (const auto_vec<rtx_insn *> &seq, bitmap livein,
			 HARD_REG_SET *out)
{
  HARD_REG_SET touched;

  CLEAR_HARD_REG_SET (*out);
  CLEAR_HARD_REG_SET (touched);
  for (unsigned i = 0; i < seq.length (); i++)
    {
      df_ref r;

      if (!NONDEBUG_INSN_P (seq[i]))
	continue;
      FOR_EACH_INSN_DEF (r, seq[i])
	if (DF_REF_REGNO (r) < FIRST_PSEUDO_REGISTER)
	  SET_HARD_REG_BIT (touched, DF_REF_REGNO (r));
      FOR_EACH_INSN_USE (r, seq[i])
	if (DF_REF_REGNO (r) < FIRST_PSEUDO_REGISTER)
	  SET_HARD_REG_BIT (touched, DF_REF_REGNO (r));
    }
  if (!livein)
    return;
  {
    bitmap_iterator bi;
    unsigned r;

    EXECUTE_IF_SET_IN_BITMAP (livein, 0, r, bi)
      if (r < 64 && r < FIRST_PSEUDO_REGISTER
	  && !TEST_HARD_REG_BIT (fixed_reg_set, r)
	  && !TEST_HARD_REG_BIT (touched, r)
	  /* NEVER THE REGISTERS THE SPILL ITSELF STANDS ON.  The stack
	     pointer is r12 and IS fixed on this target, but the HARD FRAME
	     POINTER IS r14 AND IS NOT -- position 14 of
	     LVX_ABI_REGULAR_FIXED_REGISTERS is 0 -- so fixed_reg_set alone
	     would lend it, and the store and the load that pay for the loan
	     are addressed through the frame.  Lending the frame pointer
	     would corrupt the frame it is being saved into.  Spelled out
	     rather than left to the fixed set, because the fixed set is
	     generated from the ABI description and a future core could move
	     any of these.  */
	  && r != STACK_POINTER_REGNUM
	  && r != HARD_FRAME_POINTER_REGNUM
	  && r != FRAME_POINTER_REGNUM
	  && r != (unsigned) PC_REGNUM
	  /* A register the user declared global, or one holding the static
	     chain, is not this loop's to lend either.  */
	  && !global_regs[r]
	  /* It must be a register the ABI lets this function write at all:
	     a call-saved one the function never touches would need a
	     prologue save of its own, which is the caller's business and not
	     a loop's.  */
	  && (df_regs_ever_live_p (r)
	      || crtl->abi->clobbers_full_reg_p (r)))
	SET_HARD_REG_BIT (*out, r);
  }
}

/* THE REGISTERS THE RANGE MODEL HOLDS.

   A range enumerates its references, so the rule is the statement itself: a
   register is freeable exactly when EVERY range on it is one the colouring
   rewrites -- def-headed, so it has a stack of names, and not USE_FIRST, whose
   name 0 is pinned to this very register because the preheader wrote it.

   Counting definitions, as the value path's lms_reserved_regs does, is
   not enough: a register that holds a renamed value AND is the base of a
   store, the base defined in the preheader, has no body definition for the
   count to see.  In the range model that read opens a def-less range on the
   register, so it has a range the colouring does not rewrite and is not
   freeable.  */

void
lms_lrange_reserved (const auto_vec<rtx_insn *> &seq,
			 const auto_vec<lms_lrange_part *> &lr,
			 bitmap livein, HARD_REG_SET *reserved,
			 int *pool_out)
{
  /* Per register: how many ranges live on it, and how many of those the
     colouring will rewrite.  */
  int nrange[FIRST_PSEUDO_REGISTER], nren[FIRST_PSEUDO_REGISTER];
  HARD_REG_SET hard;

  memset (nrange, 0, sizeof (nrange));
  memset (nren, 0, sizeof (nren));

  *reserved = fixed_reg_set;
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
	  SET_HARD_REG_BIT (*reserved, DF_REF_REGNO (r));
      FOR_EACH_INSN_USE (r, seq[i])
	if (DF_REF_REGNO (r) < FIRST_PSEUDO_REGISTER)
	  SET_HARD_REG_BIT (*reserved, DF_REF_REGNO (r));
    }

  for (unsigned k = 0; k < lr.length (); k++)
    {
      lms_lrange_part *g = lr[k];
      bool rewritten;

      if (g->effects.is_empty ())
	continue;
      /* A register is freeable only if the LIVE RANGE that holds it is renamed:
	 a range whose union is held keeps its register, and so does a
	 USE_FIRST live range, whose name 0 is pinned to this very register
	 because the preheader wrote it.  */
      rewritten = lr[lms_lrange_root (lr, (int) k)]->renamed
		  && !lr[lms_lrange_root (lr, (int) k)]->use_first;
      for (int w = 0; w < MAX (g->nregs, 1); w++)
	if (g->regno + w < FIRST_PSEUDO_REGISTER)
	  {
	    nrange[g->regno + w]++;
	    if (rewritten)
	      nren[g->regno + w]++;
	  }
    }

  for (int r = 0; r < FIRST_PSEUDO_REGISTER; r++)
    if (nrange[r] > 0 && nrange[r] == nren[r])
      CLEAR_HARD_REG_BIT (*reserved, r);

  *reserved |= hard;

  /* THE POOL A SAVE AND A RESTORE WOULD RECOVER.

     A register reserved because it is LIVE-IN but never referenced by the
     body is held for one reason only: something outside the loop is using it.
     Saving it in the preheader and restoring it in the epilogue would hand it
     to the pipeline at the cost of two instructions outside the loop, which a
     loop pays back on its first trip.  Counted here so the size of that pool
     is measured rather than assumed.  */
  if (pool_out)
    {
      int pool = 0;

      for (int r = 0; r < 64 && r < FIRST_PSEUDO_REGISTER; r++)
	if (TEST_HARD_REG_BIT (*reserved, r)
	    && !TEST_HARD_REG_BIT (fixed_reg_set, r)
	    && nrange[r] == 0
	    && (df_regs_ever_live_p (r) || crtl->abi->clobbers_full_reg_p (r))
	    && livein && bitmap_bit_p (livein, r))
	  pool++;
      *pool_out = pool;
    }
}

/* DOES THIS LIVE RANGE CARRY A TIED REFERENCE?

   A tie forces one register on two references, so the range holding them
   cannot be expanded: the definition has `delayed' clear and the tied read
   has it set, and the index computation then hands them different names.
   Asked of the ROOT's whole union, because the register is the union's.  */

/* THE COPY THAT MAKES A CONSTRAINT GROUP ROTATABLE.

   A group with a delayed read cannot rotate, so the range holding it can
   have one name only and the loop is refused whenever its life exceeds II.
   The life exceeds II because of DOWNSTREAM READERS, not because
   of the group: the group's own read is the previous instance of its own
   definition, dated sigma + II, so on its own it needs exactly one name.

   SO ONE COPY IS ENOUGH, AND IT GOES AFTER.

       acc = fma (a, b, acc)     the group, {o0, o3}, one register, p2 = 1
       t   = acc                 the copy
       .. later .. read t      t rotates freely, untied

   There is no case needing a copy BEFORE it.  The group's read takes its
   value from the group's own definition one period earlier, so the value is
   already in the tied register and never has to be brought in from a rotating
   name -- ranges are per-definition and the normalisation folds the cyclic
   wrap into the one def-headed range, so a second definition
   of that register is a different range and cannot feed this read.

   WHAT THIS DECLINES, AND THE SECOND HALF IT LEAVES.  A reader BEFORE the
   group in body order reads the PREVIOUS iteration's value, so it is not
   dominated by the copy and is left alone: the copy is only placed where it
   dominates every reader it rewrites.

   The extension is one more copy, in the PREHEADER, and it completes the
   transformation rather than merely widening it:

       preheader:  t = acc          once per loop ENTRY
       body:       .. read t ..   the reader before the group
		   acc = fma (a, b, acc)
		   t = acc             once per ITERATION

   At the top of iteration i, T already holds ACC as of iteration i - 1 --
   written by the body copy at the end of i - 1 -- which is exactly what a
   reader placed before the group wants.  The only instance that copy does not
   cover is the first, and the preheader initialises T with ACC's loop-entry
   value for it.  So the per-iteration cost does not change: the preheader copy
   executes once.

   With it, every reader can be rewritten and the group's range is split
   unconditionally, so `tied AND delayed' stops costing a pipeline at all.
   Not built: it needs the preheader LMS already creates (create_preheader
   with CP_SIMPLE_PREHEADERS) and its own validation.

   Post-RA, so T must be a hard register no part of the loop touches.

   NOT VIABLE AS WRITTEN -- default off, for three reasons, each of which has
   to be answered before it is turned on:

     1. IT IS TOO EAGER.  The need is known only after colouring, so this
	inserts syntactically -- every group with a downstream reader -- and
	the groups that genuinely cannot rotate are a few in a thousand of
	those.  The gate has to be the real one (tied, delayed, degree would
	exceed 1), which needs the schedule, so the phase wants the
	bound-transform-re-bound retry the claim negotiation and the live-out
	arc drop both use.  Inserting before the graph is right; deciding
	before the schedule is not.
     2. IT COSTS WHAT IT WAS MEANT TO SAVE.  The extra instructions in the
	kernels raise ResMII, and fewer loops pipeline, less deeply.
     3. IT BREAKS DOWNSTREAM.  A copy emitted here with a hard register the
	loop does not touch can make GCC's own regrename ICE in scan_rtx_reg,
	so the register choice or the dataflow update after it is not yet
	what regrename's chain building expects.  */

int
lms_free_hard_reg (class loop *loop, basic_block *body, machine_mode mode,
		       HARD_REG_SET *also_taken)
{
  HARD_REG_SET taken;
  df_ref ref;
  rtx_insn *insn;

  CLEAR_HARD_REG_SET (taken);
  /* ALSO_TAKEN lets a caller pick SEVERAL registers, which the unfold's guard
     needs: without it, calling this twice returns the same register twice.
     The guard introduces u + 1
     values -- the invariant bound, the per-trip difference, and one predicate
     per surplus copy -- and post-reload every one of them must be a real hard
     register, because there are no pseudos left to create.  */
  if (also_taken != NULL)
    taken |= *also_taken;
  /* A CALLEE-SAVED REGISTER THE PROLOGUE DID NOT SAVE IS NOT FREE, though
     nothing in the loop touches it: the caller's value is in it.  This
     runs after the prologue was built from df_regs_ever_live_p, so the
     rule is lms_reserved_regs': usable if the function already has it live
     or the ABI lets a call clobber it.  The unfold took r14 for its bound
     in an out-of-line init_array, and main's value of r14 across the call
     was gone.  */
  for (int r = 0; r < FIRST_PSEUDO_REGISTER; r++)
    if (!df_regs_ever_live_p (r) && !crtl->abi->clobbers_full_reg_p (r))
      SET_HARD_REG_BIT (taken, r);
  for (unsigned b = 0; b < loop->num_nodes; b++)
    {
      bitmap_iterator bi;
      unsigned r;

      EXECUTE_IF_SET_IN_BITMAP (df_get_live_in (body[b]), 0, r, bi)
	if (r < FIRST_PSEUDO_REGISTER)
	  SET_HARD_REG_BIT (taken, r);
      EXECUTE_IF_SET_IN_BITMAP (df_get_live_out (body[b]), 0, r, bi)
	if (r < FIRST_PSEUDO_REGISTER)
	  SET_HARD_REG_BIT (taken, r);
      FOR_BB_INSNS (body[b], insn)
	{
	  if (!INSN_P (insn))
	    continue;
	  FOR_EACH_INSN_DEF (ref, insn)
	    if (DF_REF_REGNO (ref) < FIRST_PSEUDO_REGISTER)
	      SET_HARD_REG_BIT (taken, DF_REF_REGNO (ref));
	  FOR_EACH_INSN_USE (ref, insn)
	    if (DF_REF_REGNO (ref) < FIRST_PSEUDO_REGISTER)
	      SET_HARD_REG_BIT (taken, DF_REF_REGNO (ref));
	}
    }
  for (int r = 0; r < FIRST_PSEUDO_REGISTER; r++)
    if (!TEST_HARD_REG_BIT (taken, r)
	&& !fixed_regs[r] && !global_regs[r]
	&& targetm.hard_regno_mode_ok (r, mode)
	&& end_hard_regno (mode, r) <= FIRST_PSEUDO_REGISTER)
      {
	bool clash = false;

	for (unsigned k = 1; k < hard_regno_nregs (r, mode); k++)
	  if (TEST_HARD_REG_BIT (taken, r + k) || fixed_regs[r + k])
	    clash = true;
	if (!clash)
	  return r;
      }
  return -1;
}

/* The group's output operand, or NULL: the operand some other operand's
   matching constraint names.  */

static rtx *
lms_group_output (rtx_insn *insn)
{
  if (!INSN_P (insn) || recog_memoized (insn) < 0)
    return NULL;
  extract_insn (insn);
  for (int o = 0; o < recog_data.n_operands; o++)
    {
      const char *c = recog_data.constraints[o];

      /* A matching constraint is a digit naming another operand.  Only
	 single-digit ones occur here and `0' is the only one this port
	 writes, but the digit is read rather than assumed.  */
      for (; c && *c; c++)
	if (ISDIGIT (*c))
	  {
	    int m = *c - '0';

	    if (m >= 0 && m < recog_data.n_operands
		&& recog_data.operand_loc[m]
		&& *recog_data.operand_loc[m]
		&& REG_P (*recog_data.operand_loc[m]))
	      return recog_data.operand_loc[m];
	  }
    }
  return NULL;
}

/* Insert the constraint-group copies into LOOP's body.  Returns how many went
   in; the caller re-derives everything afterwards, since the body changed.  */

int
lms_tied_copies (class loop *loop, basic_block *body)
{
  int ncopy = 0;

  for (unsigned b = 0; b < loop->num_nodes; b++)
    {
      rtx_insn *insn, *next;

      for (insn = BB_HEAD (body[b]); insn; insn = next)
	{
	  rtx *out;
	  unsigned outreg;
	  machine_mode mode;
	  int t;
	  bool before = false, after = false;
	  rtx_insn *j;

	  next = (insn == BB_END (body[b]) ? NULL : NEXT_INSN (insn));
	  if (!NONJUMP_INSN_P (insn))
	    continue;
	  out = lms_group_output (insn);
	  if (!out || !*out || !REG_P (*out)
	      || REGNO (*out) >= FIRST_PSEUDO_REGISTER)
	    continue;
	  outreg = REGNO (*out);
	  mode = GET_MODE (*out);

	  /* READERS, AND WHICH SIDE THEY ARE ON.  A reader after the group is
	     dominated by the copy and may be rewritten; one before it reads
	     the previous iteration's value and would need the copy's register
	     initialised in the preheader, so its presence declines the
	     loop.  */
	  for (unsigned b2 = 0; b2 < loop->num_nodes; b2++)
	    FOR_BB_INSNS (body[b2], j)
	      {
		df_ref ref;

		if (!INSN_P (j) || j == insn)
		  continue;
		FOR_EACH_INSN_USE (ref, j)
		  if (DF_REF_REGNO (ref) == outreg)
		    {
		      if (b2 == b && DF_INSN_LUID (j) > DF_INSN_LUID (insn))
			after = true;
		      else
			before = true;
		    }
	      }
	  if (!after || before)
	    continue;

	  t = lms_free_hard_reg (loop, body, mode);
	  if (t < 0)
	    {
	      if (dump_file && lms_probe)
		lms_dump (";; lvx cms: fn=%s loop %d tied copy declined,"
			      " no spare hard register for r%u\n",
			      current_function_name (), loop->num, outreg);
	      continue;
	    }

	  /* The copy, then the readers after it.  */
	  emit_insn_after_noloc (gen_rtx_SET (gen_rtx_REG (mode, t),
					      gen_rtx_REG (mode, outreg)),
				 insn, body[b]);
	  for (j = NEXT_INSN (insn); j && j != NEXT_INSN (BB_END (body[b]));
	       j = NEXT_INSN (j))
	    {
	      df_ref ref;

	      if (!INSN_P (j))
		continue;
	      FOR_EACH_INSN_USE (ref, j)
		if (DF_REF_REGNO (ref) == outreg
		    && DF_REF_LOC (ref) && *DF_REF_LOC (ref)
		    && REG_P (*DF_REF_LOC (ref)))
		  validate_change (j, DF_REF_LOC (ref),
				   gen_rtx_REG (GET_MODE (*DF_REF_LOC (ref)),
						t), 1);
	    }
	  if (!apply_change_group ())
	    {
	      if (dump_file && lms_probe)
		lms_dump (";; lvx cms: fn=%s loop %d tied copy declined,"
			      " a reader refuses r%d\n",
			      current_function_name (), loop->num, t);
	      continue;
	    }
	  ncopy++;
	  lms_dump (";; lvx cms: fn=%s loop %d TIEDCOPY r%u -> r%d after"
			" insn %d\n", current_function_name (), loop->num,
			outreg, t, INSN_UID (insn));
	}
    }
  if (ncopy)
    df_analyze ();
  return ncopy;
}

/* THE LOCATION OF INSN'S TIED INPUT, the operand its destination must equal,
   or NULL.  The same recog dance the tie unification does, for the same
   reason: a tie lives in the constraint strings of the alternative recog
   selects, so there is nothing else to ask.  recog_data is global, so the
   caller must not hold a previous extract_insn's data across this.  */

static rtx *
lms_tied_input_loc (rtx_insn *insn)
{
  const operand_alternative *op_alt;
  rtx set = single_set (insn);
  int nop, d = -1, m;

  if (set == NULL_RTX || !REG_P (SET_DEST (set))
      || !NONDEBUG_INSN_P (insn) || INSN_CODE (insn) < 0)
    return NULL;
  extract_insn (insn);
  if (!constrain_operands (1, get_enabled_alternatives (insn)))
    return NULL;
  preprocess_constraints (insn);
  if (!IN_RANGE (which_alternative, 0, recog_data.n_alternatives - 1))
    return NULL;
  nop = recog_data.n_operands;
  op_alt = which_op_alt ();
  for (int o = 0; o < nop; o++)
    if (recog_data.operand[o] == SET_DEST (set))
      {
	d = o;
	break;
      }
  if (d < 0 || (m = op_alt[d].matched) < 0 || m >= nop)
    return NULL;
  return recog_data.operand_loc[m];
}

/* THE KERNEL COPY FOR A LOOP-CARRIED LIVE-OUT VALUE.

   A register that is live into the loop, carried across the back edge and
   live out of it -- an accumulator the code after the loop reads -- gives a
   use-headed live range: its first body reference reads the previous
   iteration's value, which the preheader wrote into the register itself, so
   name 0 is pinned to the architected register and every p2-th iteration
   writes it.  The CTRL_LIVEOUT arc from each exit branch to the next
   iteration's definition is therefore real, the live-out split cannot drop
   it (lms_liveout_arc_pinned_p), and where the exit test reads the value
   the arc closes a circuit through the branch that bounds II.

   The copy breaks it by moving the recurrence out of the architected
   register:

       preheader:   s = r                 once
       body:        r = r + x       ->    r = s + x            the duplicate
                                          s = s + x
       exit path:   reads r               unchanged

   The instruction writing R is the definition DUPLICATED with R as its
   destination, ahead of the update so that it reads the previous
   iteration's value as the update does: it is ready in the same cycle, and
   for a TINY-class operation costs the slot a copy would.  Where the
   definition cannot be duplicated -- a memory reference, a side effect, a
   resource demand above a copy's -- the plain copy `r = s' after the update
   stands in, one latency later.

   S is a hard register nothing in the loop touches (lms_free_hard_reg); it
   carries the recurrence and is not live at any exit, so it has no control
   arc at all.  R is now written by the copy alone -- a definition-headed,
   exit-live range, which is exactly the shape the live-out split handles:
   the arc moves from the add to the copy, and the split drops it and lets
   the drain reconcile.  The exit paths are untouched: at any exit the copy
   stands where the definition stood in body order, so the value they read
   is the one they read before.  The price is one TINY slot per iteration
   for the copy and one copy in the preheader.

   Only the definitions on the CRITICAL circuit are candidates, and only
   while RecMII exceeds ResMII: a copy anywhere else costs a slot and buys
   nothing.

   WHAT IS RENAMED IS A LIVE RANGE, NOT A REGISTER.  After allocation one
   hard register holds several values in turn -- zlib's inflate_fast keeps
   `e', `e & 64', the table index and the next `e' all in r6 -- and only
   the range the definition D heads is carried.  Its references are the uses
   D reaches inside the loop (lms_reaching_uses: forward from D, through the
   back edge into the header, killed by any other definition of R) plus D's
   own destination; the other definitions of R keep writing R and their
   uses keep reading it.  Two things decline the register: D does not reach
   the header (it is not the carried definition), or another definition
   also reaches one of D's uses (a merge; renaming the use would starve
   it).  Each reference is renamed IN ITS OWN MODE -- `precision' is kept
   as r0:DI by a zero_extend and decremented as r0:SI -- so the test is
   that every reference of the range is a plain REG spanning the same hard
   registers as D's destination, in a mode S accepts.  Partial and
   read-modify-write references (SUBREG, STRICT_LOW_PART, ZERO_EXTRACT)
   decline.  Bound, transform, re-bound: the caller rebuilds the graph and
   keeps the copies only if the lower bound improves, rolling them back
   otherwise (lms_kernel_copies_rollback).  */

/* The uses of hard register R that the definition D reaches inside LOOP,
   following the body's control flow from D, through the latch into the
   header and on, until another definition of R kills the walk.  The uses
   found are pushed on LOCS/INSNS (a use of D itself, `r = r + 1' reading
   R, is reached from the back edge and found when the walk comes round to
   D's block).  *REACHES_HEADER says whether the walk entered the header,
   i.e. whether D's value is the carried one.  A reference D reaches whose
   location is not a plain REG of R's span is pushed with a NULL location,
   for the caller to decline.  */

static void
lms_reaching_uses (class loop *loop, rtx_insn *d, unsigned r,
		   auto_vec<rtx *> *locs, auto_vec<rtx_insn *> *insns,
		   bool *reaches_header)
{
  auto_bitmap visited;
  auto_vec<basic_block> work;
  basic_block start = BLOCK_FOR_INSN (d);

  *reaches_header = false;
  /* Scan BB from FROM, collecting uses until a definition of R; returns
     whether the walk survives to the block's end.  */
  auto scan = [&] (basic_block bb, rtx_insn *from) -> bool
    {
      for (rtx_insn *insn = from; insn; insn = NEXT_INSN (insn))
	{
	  /* Debug insns neither kill nor get renamed: R keeps the value D
	     computed, written by the duplicate where D stood.  */
	  if (NONDEBUG_INSN_P (insn))
	    {
	      df_ref ref;
	      bool killed = false;

	      FOR_EACH_INSN_USE (ref, insn)
		if (DF_REF_REGNO (ref) == r)
		  {
		    rtx *loc = DF_REF_LOC (ref);
		    if (loc == NULL || !REG_P (*loc) || REGNO (*loc) != r
			|| (DF_REF_FLAGS (ref)
			    & (DF_REF_READ_WRITE | DF_REF_PARTIAL
			       | DF_REF_SUBREG | DF_REF_PRE_POST_MODIFY)))
		      loc = NULL;
		    locs->safe_push (loc);
		    insns->safe_push (insn);
		  }
	      FOR_EACH_INSN_DEF (ref, insn)
		if (DF_REF_REGNO (ref) == r)
		  killed = true;
	      if (killed)
		return false;
	    }
	  if (insn == BB_END (bb))
	    break;
	}
      return true;
    };
  auto push_succs = [&] (basic_block bb)
    {
      edge e;
      edge_iterator ei;
      FOR_EACH_EDGE (e, ei, bb->succs)
	if (flow_bb_inside_loop_p (loop, e->dest)
	    && bitmap_set_bit (visited, e->dest->index))
	  work.safe_push (e->dest);
    };

  if (d == BB_END (start) || scan (start, NEXT_INSN (d)))
    push_succs (start);
  while (!work.is_empty ())
    {
      basic_block bb = work.pop ();
      if (bb == loop->header)
	*reaches_header = true;
      if (scan (bb, BB_HEAD (bb)))
	push_succs (bb);
    }
}

struct lms_kernel_copy_saved
{
  rtx_insn *insn;
  rtx pattern;
};
static auto_vec<lms_kernel_copy_saved> lms_kernel_copy_changed;
static auto_vec<rtx_insn *> lms_kernel_copy_inserted;

int
lms_kernel_copies (class loop *loop, basic_block *body,
		   const auto_vec<rtx_insn *> &seq,
		   const auto_vec<lms_arc> &arcs,
		   const auto_vec<int> &crit)
{
  int ncopy = 0;
  HARD_REG_SET taken;
  basic_block pre = NULL;
  edge e;
  edge_iterator ei;

  CLEAR_HARD_REG_SET (taken);
  lms_kernel_copy_changed.truncate (0);
  lms_kernel_copy_inserted.truncate (0);
  /* THE PREHEADER, found by hand: loop_preheader_edge asserts a loop state
     this pass does not keep.  The copy needs the one entry block, and that
     block must reach the header alone -- S is free in the loop, not
     necessarily on another path out of a shared predecessor.  */
  FOR_EACH_EDGE (e, ei, loop->header->preds)
    if (!flow_bb_inside_loop_p (loop, e->src))
      {
	if (pre != NULL)
	  return 0;
	pre = e->src;
      }
  if (pre == NULL || pre == ENTRY_BLOCK_PTR_FOR_FN (cfun)
      || !single_succ_p (pre))
    return 0;

  for (unsigned c = 0; c < crit.length (); c++)
    {
      if (crit[c] < 0 || (unsigned) crit[c] >= arcs.length ())
	continue;
      const lms_arc &arc = arcs[crit[c]];
      /* THE TRIGGER.  A pinned exit-to-definition control arc is the shape
	 this was written for; a kept register ANTI-dependence closes a
	 circuit the same way and yields to the same remedy, so
	 -mlms-kernel-copy-war admits it.  The difference is only in what the
	 architected register must still serve: an exit path there, a tied
	 operand here, and either way the copy is what serves it.  */
      if (arc.kind != LVX_ARC_CTRL_LIVEOUT
	  && !(lms_kernel_copy_war && arc.kind == LVX_ARC_REG_WAR))
	continue;
      /* THE REGISTER is the one the arc's destination kills; THE DEFINITION
	 to move out of it is the one carrying the value round the back edge,
	 which is not always the same instruction: zlib's inflate_fast tests
	 `e & 64' in r6 at the top of the body, and the arc from that exit
	 lands on the AND, while the carried `e' is the load at the bottom.
	 The AND's range is definition-headed and goes with the split once
	 the carried range is out of r6, so the load is the candidate.  */
      rtx_insn *d0 = seq[arc.dst];
      df_ref dref;
      unsigned r = INVALID_REGNUM;
      FOR_EACH_INSN_DEF (dref, d0)
	if (DF_REF_REGNO (dref) < FIRST_PSEUDO_REGISTER
	    && bitmap_bit_p (df_get_live_in (loop->header), DF_REF_REGNO (dref)))
	  {
	    if (r != INVALID_REGNUM)
	      r = FIRST_PSEUDO_REGISTER;
	    else
	      r = DF_REF_REGNO (dref);
	  }
      /* Carried: live into the header, or the range is not use-headed and
	 the split already handles it.  One such register per arc.  */
      if (r == INVALID_REGNUM || r == FIRST_PSEUDO_REGISTER)
	continue;
      /* Already done for this register (several exits give several arcs).  */
      if (TEST_HARD_REG_BIT (taken, r))
	continue;

      /* THE DEFINITIONS OF R IN THE BODY, and the one that reaches the
	 header.  */
      auto_vec<rtx_insn *> defs;
      for (unsigned b = 0; b < loop->num_nodes; b++)
	{
	  rtx_insn *insn;
	  FOR_BB_INSNS (body[b], insn)
	    {
	      df_ref ref;
	      if (!NONDEBUG_INSN_P (insn))
		continue;
	      FOR_EACH_INSN_DEF (ref, insn)
		if (DF_REF_REGNO (ref) == r)
		  {
		    defs.safe_push (insn);
		    break;
		  }
	    }
	}
      rtx_insn *d = NULL;
      const char *why = NULL;
      auto_vec<rtx *> locs;
      auto_vec<rtx_insn *> loc_insns;
      for (unsigned i = 0; i < defs.length () && why == NULL; i++)
	{
	  auto_vec<rtx *> ilocs;
	  auto_vec<rtx_insn *> iinsns;
	  bool hdr;
	  lms_reaching_uses (loop, defs[i], r, &ilocs, &iinsns, &hdr);
	  if (lms_probe)
	    {
	      lms_dump (";; lvx cms:   KCDEF fn=%s loop %d r%u def=%d bb=%d"
			" hdr=%d nuses=%u uses=", current_function_name (),
			loop->num, r, INSN_UID (defs[i]),
			BLOCK_FOR_INSN (defs[i])->index, hdr ? 1 : 0,
			ilocs.length ());
	      for (unsigned j = 0; j < ilocs.length (); j++)
		lms_dump ("%d%s,", INSN_UID (iinsns[j]),
			  ilocs[j] == NULL ? "!" : "");
	      lms_dump ("\n");
	    }
	  if (!hdr)
	    continue;
	  if (d != NULL)
	    why = "several definitions reach the header";
	  else
	    {
	      d = defs[i];
	      locs.safe_splice (ilocs);
	      loc_insns.safe_splice (iinsns);
	    }
	}
      if (why == NULL && d == NULL)
	why = "no body definition reaches the header";
      /* THE SHAPE OF D: a single_set of the whole register, in one mode.  */
      rtx set = why == NULL && NONJUMP_INSN_P (d) ? single_set (d) : NULL_RTX;
      if (why == NULL
	  && (set == NULL_RTX || !REG_P (SET_DEST (set))
	      || REGNO (SET_DEST (set)) != r))
	why = "the carried definition is not a single set of the register";
      machine_mode mode = set != NULL_RTX && why == NULL
			  ? GET_MODE (SET_DEST (set)) : VOIDmode;
      if (why == NULL)
	{
	  df_ref ref;
	  FOR_EACH_INSN_DEF (ref, d)
	    if (DF_REF_REGNO (ref) == r
		&& (DF_REF_LOC (ref) == NULL || *DF_REF_LOC (ref) != SET_DEST (set)
		    || (DF_REF_FLAGS (ref)
			& (DF_REF_READ_WRITE | DF_REF_PARTIAL | DF_REF_SUBREG))))
	      why = "the definition is not of the whole register";
	}
      /* THE LIVE RANGE D HEADS: its destination and the uses D reaches.
	 Every reference must be a plain REG over R's span, in any mode S
	 accepts.  */
      for (unsigned i = 0; i < locs.length () && why == NULL; i++)
	if (locs[i] == NULL)
	  why = "a reference is not a plain register of the range's span";
	else if (end_hard_regno (GET_MODE (*locs[i]), r)
		 != end_hard_regno (mode, r))
	  why = "a reference spans other registers than the definition";
      /* THE TIE CHAIN THAT FEEDS D.

	 A tied definition's destination must equal its own input, so moving
	 the destination to S and leaving the input in R breaks the tie and
	 recog refuses the insn -- which is exactly where the WAR trigger
	 landed on tsvc.c's s211 before this ("a reference refuses r9").  The
	 input is not among D's reaching uses, because it is reached by the
	 definition BEFORE D, so it has to be added, and with it that
	 definition's own range, and so on until a definition that is not tied.

	 THE CHAIN STOPS AT A DEFINITION WHOSE DESTINATION STAYS IN R.  s211's
	 fused multiply-add at the top of the body is tied too, and its
	 destination is a DIFFERENT value -- a[i] -- which has no business in
	 S.  Its tied input is the carried value, so it appears among D's
	 reaching uses and would otherwise be rewritten, breaking that tie
	 instead.  It is pruned below, and the copy-back is what serves it:
	 the architected register holds the carried value again by the end of
	 the body, which is the next iteration's input.  That is the same
	 division of labour the CTRL_LIVEOUT case has, with a tied operand in
	 the place of an exit path.  */
      auto_vec<rtx_insn *> chain;
      chain.safe_push (d);
      for (unsigned ci = 0; ci < chain.length () && why == NULL; ci++)
	{
	  rtx *tl = lms_tied_input_loc (chain[ci]);

	  if (tl == NULL || !REG_P (*tl) || REGNO (*tl) != r)
	    continue;
	  /* The input itself.  */
	  {
	    bool seen = false;
	    for (unsigned k = 0; k < locs.length (); k++)
	      if (locs[k] == tl)
		seen = true;
	    if (!seen)
	      {
		locs.safe_push (tl);
		loc_insns.safe_push (chain[ci]);
	      }
	  }
	  /* And the definition that reaches it, with its own range.  */
	  for (unsigned i = 0; i < defs.length (); i++)
	    {
	      auto_vec<rtx *> flocs;
	      auto_vec<rtx_insn *> finsns;
	      bool fhdr, feeds = false;

	      if (defs[i] == chain[ci] || chain.contains (defs[i]))
		continue;
	      lms_reaching_uses (loop, defs[i], r, &flocs, &finsns, &fhdr);
	      for (unsigned j = 0; j < flocs.length (); j++)
		if (flocs[j] == tl)
		  feeds = true;
	      if (!feeds)
		continue;
	      {
		rtx fset = single_set (defs[i]);

		if (fset == NULL_RTX || !REG_P (SET_DEST (fset))
		    || REGNO (SET_DEST (fset)) != r
		    || GET_MODE (SET_DEST (fset)) != mode)
		  {
		    why = "a tie chain member is not a single set of the"
			  " register";
		    break;
		  }
		chain.safe_push (defs[i]);
		locs.safe_push (&SET_DEST (fset));
		loc_insns.safe_push (defs[i]);
		for (unsigned j = 0; j < flocs.length (); j++)
		  {
		    bool seen = false;
		    for (unsigned k = 0; k < locs.length (); k++)
		      if (locs[k] == flocs[j])
			seen = true;
		    if (!seen && flocs[j] != NULL)
		      {
			locs.safe_push (flocs[j]);
			loc_insns.safe_push (finsns[j]);
		      }
		  }
	      }
	      break;
	    }
	}
      /* PRUNE THE TIED INPUTS OF DEFINITIONS THAT ARE STAYING.  */
      for (unsigned i = 0; i < locs.length () && why == NULL; )
	{
	  rtx *tl = lms_tied_input_loc (loc_insns[i]);

	  if (tl != NULL && tl == locs[i] && !chain.contains (loc_insns[i]))
	    {
	      locs.ordered_remove (i);
	      loc_insns.ordered_remove (i);
	    }
	  else
	    i++;
	}

      /* The other definitions of R in the body must reach none of these
	 uses: a merge would starve the renamed use.  A CHAIN MEMBER IS NOT
	 ANOTHER DEFINITION -- it is part of the range being moved, and its
	 reaching the chain's own references is the point.  */
      for (unsigned i = 0; i < defs.length () && why == NULL; i++)
	{
	  auto_vec<rtx *> olocs;
	  auto_vec<rtx_insn *> oinsns;
	  bool hdr;
	  if (defs[i] == d || chain.contains (defs[i]))
	    continue;
	  lms_reaching_uses (loop, defs[i], r, &olocs, &oinsns, &hdr);
	  for (unsigned j = 0; j < olocs.length () && why == NULL; j++)
	    for (unsigned k = 0; k < locs.length (); k++)
	      if (olocs[j] != NULL && olocs[j] == locs[k])
		{
		  why = "another definition reaches a reference of the range";
		  break;
		}
	}
      if (why != NULL)
	{
	  lms_dump (";; lvx cms: fn=%s loop %d kernel copy declined for r%u:"
		    " %s\n", current_function_name (), loop->num, r, why);
	  continue;
	}
      /* The destination joins the references to rename.  */
      locs.safe_insert (0, &SET_DEST (set));
      loc_insns.safe_insert (0, d);
      int t = lms_free_hard_reg (loop, body, mode, &taken);
      for (unsigned i = 1; i < locs.length () && t >= 0; i++)
	if (!targetm.hard_regno_mode_ok (t, GET_MODE (*locs[i])))
	  t = -1;
      if (t < 0)
	{
	  lms_dump (";; lvx cms: fn=%s loop %d kernel copy declined for r%u:"
		    " no spare hard register\n", current_function_name (),
		    loop->num, r);
	  continue;
	}

      /* Remember the patterns, then rewrite every reference to S.  */
      unsigned first_saved = lms_kernel_copy_changed.length ();
      for (unsigned i = 0; i < loc_insns.length (); i++)
	{
	  bool seen = false;
	  for (unsigned j = first_saved; j < lms_kernel_copy_changed.length (); j++)
	    if (lms_kernel_copy_changed[j].insn == loc_insns[i])
	      seen = true;
	  if (!seen)
	    {
	      lms_kernel_copy_saved sv;
	      sv.insn = loc_insns[i];
	      sv.pattern = copy_rtx (PATTERN (loc_insns[i]));
	      lms_kernel_copy_changed.safe_push (sv);
	    }
	  validate_change (loc_insns[i], locs[i],
			   gen_rtx_REG (GET_MODE (*locs[i]), t), 1);
	}
      if (!apply_change_group ())
	{
	  lms_kernel_copy_changed.truncate (first_saved);
	  lms_dump (";; lvx cms: fn=%s loop %d kernel copy declined for r%u:"
		    " a reference refuses r%d\n", current_function_name (),
		    loop->num, r, t);
	  continue;
	}
      /* The preheader copy.  */
      rtx_insn *pc = lms_emit_at_block_end (gen_rtx_SET (gen_rtx_REG (mode, t),
						       gen_rtx_REG (mode, r)),
					    pre);
      /* THE KERNEL INSTRUCTION THAT WRITES R: A DUPLICATE OF THE DEFINITION
	 WHERE IT COSTS NO MORE THAN A COPY, THE COPY OTHERWISE.

	 A copy after the definition hands the exit its value one latency
	 later than the definition computed it.  The definition repeated with
	 R as its destination and the same sources -- placed BEFORE the
	 update in the sequential stream, so it reads the value of the
	 previous iteration as the update does -- is ready in the same cycle,
	 and for a TINY-class operation occupies the slot the copy would.
	 It must be a plain SET with no memory reference and no side effect,
	 must recognise with R as destination, and must demand exactly the
	 copy's resources; anything else takes the copy.  */
      rtx_insn *kc = NULL;
      const char *how = "copy";
      if (GET_CODE (PATTERN (d)) == SET
	  && !contains_mem_rtx_p (PATTERN (d))
	  && !side_effects_p (PATTERN (d)))
	{
	  rtx dup = copy_rtx (PATTERN (d));
	  SET_DEST (dup) = gen_rtx_REG (mode, r);
	  rtx_insn *di = emit_insn_before_noloc (dup, d, BLOCK_FOR_INSN (d));
	  rtx_insn *ci = emit_insn_before_noloc (gen_rtx_SET (gen_rtx_REG (mode, r),
							    gen_rtx_REG (mode, t)),
						 d, BLOCK_FOR_INSN (d));
	  bool same = recog_memoized (di) >= 0 && recog_memoized (ci) >= 0;
	  if (same)
	    {
	      struct lvx_sched_resources dres, cres;

	      memset (&dres, 0, sizeof (dres));
	      memset (&cres, 0, sizeof (cres));
	      lvx_sched_resources_add (&dres, di);
	      lvx_sched_resources_add (&cres, ci);
#define LMS_SAME_RES(R) if (dres.R##_count != cres.R##_count) same = false;
	      LVX_ISSUE_RESOURCES (LMS_SAME_RES)
#undef LMS_SAME_RES
	    }
	  delete_insn (ci);
	  if (same)
	    {
	      kc = di;
	      how = "duplicate";
	    }
	  else
	    delete_insn (di);
	}
      if (kc == NULL)
	kc = emit_insn_after_noloc (gen_rtx_SET (gen_rtx_REG (mode, r),
					       gen_rtx_REG (mode, t)),
				    d, BLOCK_FOR_INSN (d));
      lms_kernel_copy_inserted.safe_push (pc);
      lms_kernel_copy_inserted.safe_push (kc);
      SET_HARD_REG_BIT (taken, r);
      for (unsigned k = 0; k < hard_regno_nregs (t, mode); k++)
	SET_HARD_REG_BIT (taken, t + k);
      ncopy++;
      lms_dump (";; lvx cms: fn=%s loop %d KERNELCOPY r%u -> r%d, %s %s"
		" insn %d\n", current_function_name (), loop->num, r, t, how,
		how[0] == 'd' ? "before" : "after", INSN_UID (d));
      if (lms_probe)
	{
	  lms_dump (";; lvx cms:   KCRANGE fn=%s loop %d r%u def=%d refs=",
		    current_function_name (), loop->num, r, INSN_UID (d));
	  for (unsigned i = 1; i < locs.length (); i++)
	    lms_dump ("%d%s", INSN_UID (loc_insns[i]),
		      i + 1 < locs.length () ? "," : "");
	  lms_dump (" otherdefs=");
	  for (unsigned i = 0; i < defs.length (); i++)
	    if (defs[i] != d)
	      lms_dump ("%d,", INSN_UID (defs[i]));
	  lms_dump ("\n");
	}
    }
  if (ncopy)
    df_analyze ();
  return ncopy;
}

/* Undo lms_kernel_copies: the rewritten instructions get their patterns
   back and the two copies per register go.  */
void
lms_kernel_copies_rollback (void)
{
  for (unsigned i = 0; i < lms_kernel_copy_changed.length (); i++)
    {
      rtx_insn *insn = lms_kernel_copy_changed[i].insn;
      PATTERN (insn) = lms_kernel_copy_changed[i].pattern;
      INSN_CODE (insn) = -1;
      df_insn_rescan (insn);
    }
  for (unsigned i = 0; i < lms_kernel_copy_inserted.length (); i++)
    delete_insn (lms_kernel_copy_inserted[i]);
  if (!lms_kernel_copy_changed.is_empty () || !lms_kernel_copy_inserted.is_empty ())
    df_analyze ();
  lms_kernel_copy_changed.truncate (0);
  lms_kernel_copy_inserted.truncate (0);
}

/* A CONSTRAINT GROUP, and the one shape of it that cannot rotate.

   A CONSTRAINT GROUP is the set of operands of one instruction that the
   TARGET requires to hold the same register.  On this port it is always a
   pair: an output and an input joined by a matching constraint, written `"0"'
   on the input and naming operand 0 --

     (set (match_operand:SF 0 "register_operand" "=r"); fmasf4
          (fma:SF (match_operand:SF 1 "register_operand" "r")
                  (match_operand:SF 2 "register_operand" "r")
                  (match_operand:SF 3 "register_operand" "0")))

   -- and the group is {o0, o3}.  The accumulating multiplies, the FMAs and
   the conditional moves all have one, across scalar.md, builtin.md,
   control.md and vector.md.  THE GROUP IS THE RENAMING UNIT, not the
   operand: give its members different
   registers and `constrain_operands' fails, so the rewritten insn does not
   recognise and the whole loop is declined -- late, after a schedule was
   built on a promise the target never accepts.

   WHICH GROUPS CANNOT ROTATE IS A ONE-LINE CONSEQUENCE OF THE INDEX.  Both
   members belong to the same live range -- a tied operand's read and write
   are references to the same register in the same instruction -- and the
   name each gets is

       (iteration + use_first - delayed) & (p2unroll - 1)

   so the DEF (delayed = false) and the read differ by exactly one name when
   the read is DELAYED and p2unroll >= 2.  They then always disagree and the
   group can never be satisfied.  A read that is NOT delayed lands on the
   def's own index and is fine at any degree.

   So the predicate is `tied AND delayed', not `tied'.

   CAPPING ON IT IS NEVERTHELESS WRONG.  Capping denies the range a second
   name, the colouring then assigns one, `life <= p2unroll * ii' fails and
   the loop is REFUSED; `capped' only silences the assert.  So the cap
   MANUFACTURES the refusal it claims to prevent, and on a five-suite corpus
   the predicate fires on some two hundred ranges for every loop `recog'
   actually declines: those ranges evidently do get their names and the
   target accepts them, so there is nothing to prevent.  The predicate is
   kept as the correct STATEMENT of which groups cannot rotate, and as the
   gate for the constraint-group copy, not as a cap.  */

static bool
lms_lrange_tied_p (const auto_vec<rtx_insn *> &seq,
		       const auto_vec<lms_lrange_part *> &lr, int root)
{
  for (unsigned k = 0; k < lr.length (); k++)
    {
      if (lr[k]->effects.is_empty ()
	  || lms_lrange_root (lr, (int) k) != root)
	continue;
      for (unsigned e = 0; e < lr[k]->effects.length (); e++)
	{
	  unsigned i = lr[k]->effects[e].insn;

	  if (lr[k]->effects[e].is_def
	      || lr[k]->effects[e].slot < 0
	      || i >= seq.length ())
	    continue;
	  if (lms_operand_tied_p (seq[i], lr[k]->effects[e].slot))
	    return true;
	}
    }
  return false;
}

bool
lms_colour_lranges (const auto_vec<rtx_insn *> &seq,
			auto_vec<lms_lrange_part *> &lr, int ii, int lo,
			unsigned HOST_WIDE_INT avail, int *nn_out,
			int *stuck_out, int *maxreg_out, int *kun_out,
			int *pin_out, int *pinfail_out, int *wide_out,
			int claim_def_cycle,
			auto_vec<int> *stuck_lr,
			/* Registers name 0 of a use-headed range may
			   not take, because the entry copy would destroy
			   an incoming value the pipeline still reads.
			   Zero where there is no entry copy.  */
			unsigned HOST_WIDE_INT entrybusy)
{
  auto_vec<int> idx, def_, last_, deg, nregs_, ec_, vregno, vuf;
  auto_vec<int> av, an, ar, stuck;
  int nn = 0, ne = 0, msq = 0, spl = 0, per = 0, kun = 1, maxreg = -1;
  int pinned = 0, pinfail = 0, wide = 0, unres = 0, nshift = 0;

  for (unsigned k = 0; k < lr.length (); k++)
    {
      lms_lrange_part *g = lr[k];
      int ec, life;
      bool ec_tied_dbg = false, ec_ecp_dbg = false;

      /* ONE UNIT PER LIVE RANGE.  A member that is not the root shares the
	 root's stack and is filled in from it below; a live range that is not
	 renamed holds its register and is not a unit at all.  */
      if (g->effects.is_empty () || !g->renamed
	  || lms_lrange_root (lr, (int) k) != (int) k)
	continue;
      /* CLAIM_DEF_CYCLE makes every interval [def, last] instead of
	 [def + !earlyclobber, last].  That is not the true interval -- a VLIW
	 reads before it writes -- but it is the one that stops two live ranges
	 being packed into one register across a cycle boundary, which is what
	 makes a cycle's reads and writes unlinearisable.  Used
	 only as a retry, so the pressure it costs is paid only where the exact
	 interval cannot be emitted.  */
      /* CLAIM_DEF_CYCLE: 0 none, 1 every range, 2 every range EXCEPT one
	 carrying a tie.

	 The claim lengthens an interval by a cycle so two live ranges cannot
	 be packed into one register across a cycle boundary.
	 Inside this model the longer interval genuinely needs a second name
	 when it passes II, so the degree must follow it -- decoupling the two
	 makes `life <= p2unroll * II' false and fires the capacity assert.

	 But a range carrying a TIE cannot take a second name at all, and
	 claiming for it turns a loop's entire pipeline into a late `recog'
	 refusal.  Mode 2 withholds the claim from exactly those
	 ranges, which is LESS conservative and therefore not assumed to be
	 sound: lms_slot_order is run on the result and the mode is used
	 only if it still linearises.  */
      /* BOTH PREDICATES ASKED ONCE, IN A DEFINED ORDER.

	 lms_lrange_tied_p and lms_lrange_ec_p each run
	 extract_insn and constrain_operands, so each LEAVES recog_data and
	 WHICH_ALTERNATIVE pointing at whatever insn it looked at last.  Asked
	 inside one `||' expression they are therefore order-dependent, and
	 the same two in the other order can give a DIFFERENT answer -- a
	 range with claim=2, tied and not earlyclobber coming out with ec=1,
	 taking a second name it does not need and splitting a constraint
	 group across two registers.

	 Hoisted into locals, so the order is written down rather than implied
	 by `||', and so the dump can print exactly what the decision used.  */
      {
	int root_k = lms_lrange_root (lr, (int) k);
	bool tied_k = lms_lrange_tied_p (seq, lr, root_k);
	bool ecp_k = lms_lrange_ec_p (seq, g);

	/* The jump's read is NOT here: it is an interference with the range
	   defined in that cycle, carried by JUMP_TAIL in the occupancy below,
	   and making it a longer life would ask for a name the span does not
	   need.  What claims here is an early-clobber destination, whose
	   write really does precede the reads, and the blanket attempts of
	   the negotiation.  */
	/* ORIENTED_CLAIM is the narrow claim: this range's definition cycle is
	   claimed because a PREC-later reader shares it, where CLAIM_DEF_CYCLE
	   claims every range's.  It is a disjunct and not a mode, so it
	   composes with the escalation rather than replacing it.  */
	/* ONE MECHANISM, NOT TWO.  A claim and a jump-tail reservation were
	   separate: the claim lengthened LIFE (and so could cost a name) while
	   the jump tail lengthened the OCCUPANCY alone.  Both exist to stop a
	   range handing its register to one defined in its last read's cycle,
	   which is one question, so they are one disjunct here and the
	   occupancy below no longer carries its own term.  */
	ec = ((claim_def_cycle == 1
	       || (claim_def_cycle == 2 && !tied_k))
	      || g->oriented_claim
	      || g->jump_tail
	      || ecp_k) ? 1 : 0;
	ec_tied_dbg = tied_k;
	ec_ecp_dbg = ecp_k;
      }
      /* STORED, so the verifier checks the ec the colouring actually used
	 rather than recomputing one that could diverge from it.  */
      g->ec = ec != 0;
      /* THE CLAIM'S CYCLE IS NEVER COUNTED AGAINST THE RANGE'S OWN NEXT
	 INSTANCE.  Where a value is read by its own next instance at the same
	 phase, that one cycle holds instance i's read and instance i+1's
	 definition of ONE range; the bundle reads before it writes, so one
	 register serves and counting the cycle twice would ask for a second
	 name.  The shape test already excludes the reader the stream cannot
	 order first, and a pattern early clobber (ECP) keeps the claim, its
	 destination being written before the sources are read.

	 No option: with the exact interval this is reachable only through the
	 negotiation's blanket attempts, and relaxing it there is right for
	 the same reason it is right anywhere -- the pairing is a range with
	 itself, which no interference can separate and no name needs to.  */
      g->self_boundary = (ec && !ec_ecp_dbg && g->self_boundary_ok);
      life = g->last_date - g->first_date
	     + (ec && !g->self_boundary ? 1 : 0);
      if (g->self_boundary && dump_file && lms_probe)
	lms_dump (";; lvx cms:   SELFRELAX lr%u r%u [%d,%d] ii=%d: one"
		      " name, the claim cycle shared with its own next"
		      " instance\n", k, g->regno, g->first_date, g->last_date,
		      ii);
      idx.safe_push ((int) k);
      def_.safe_push (g->first_date);
      /* The OCCUPANCY, which is what the interference edges are built from --
	 "two nodes meet iff their occupancies share a cycle".  DEG below
	 stays on LIFE, so reserving the register longer costs no extra
	 name.  */
      /* THE OCCUPANCY, which is what the interference edges are built from.
	 A range whose last read is the jump's cannot hand its register to a
	 range defined in that cycle -- the emission cannot put that reader
	 first -- so its register stays reserved through the read, one cycle
	 past the exact interval.  DEG below stays on LIFE, so this costs no
	 name.  */
      last_.safe_push (g->occ_last);
      /* An invariant range keeps ONE name, and relocation does not change
	 that.  But one name only works while LIFE fits in it, so where it
	 does not the range goes back to being held rather than silently
	 asking the capacity invariant to fail.  */
      deg.safe_push (ii > 0 ? MAX ((life + ii - 1) / ii, 1) : 1);
      /* The degree's own inputs, for ranges that will rotate: what the
	 computation actually used, not an EC re-deduced from the pattern and
	 the claim mode, which can disagree with it.  */
      if (dump_file && lms_probe && deg.last () > 1)
	lms_dump (";; lvx cms:   DEG lr%u r%u [%d,%d] ec=%d life=%d ii=%d"
		      " deg=%d claim=%d tied=%d ecp=%d\n", k, g->regno,
		      g->first_date, g->last_date, ec, life, ii, deg.last (),
		      claim_def_cycle,
		      ec_tied_dbg ? 1 : 0, ec_ecp_dbg ? 1 : 0);
      if (dump_file && lms_probe && g->jump_tail)
	lms_dump (";; lvx cms:   JUMPTAIL fn=%s lr%u r%u last=%d: the jump"
		  " reads it there, so no range defined in that cycle may"
		  " share its register\n", current_function_name (), k,
		  g->regno, g->last_date);
      /* WHICH REMEDY WOULD THIS RANGE NEED?

	 A range that cannot rotate is forced to one name, and then the
	 capacity invariant demands LIFE <= II.  Over-long means LIFE > II
	 with no rotation available, and WHICH SIDE of the definition the
	 excess lies on decides the remedy:

	   LIFE = LAST_DATE - FIRST_DATE, and for a DEF-HEADED range
	   FIRST_DATE *is* the definition's date -- so the excess can only be
	   at the far end, a reader later than def + II.  That is remedy 1,
	   the copy AFTER, and remedy 2 cannot apply to such a range at all.

	 So remedy 2 -- the copy BEFORE, which is what needs a preheader
	 instance to seed iteration 0 -- is specifically for USE-HEADED
	 ranges, where the value arrives from outside the iteration and the
	 excess sits between its arrival and its consumption.  Counted here
	 so the population is measured rather than asserted.  */
      if (dump_file && lms_probe && ii > 0 && life > ii
	  && !g->renamed)
	lms_dump (";; lvx cms:   REMEDY lr%u r%u uf=%d life=%d ii=%d"
		      " excess=%d want=%d\n", k, g->regno,
		      g->use_first ? 1 : 0, life, ii, life - ii,
		      g->use_first ? 2 : 1);
      nregs_.safe_push (MAX (g->nregs, 1));
      ec_.safe_push (ec);
      vregno.safe_push ((int) g->regno);
      vuf.safe_push (g->use_first ? 1 : 0);
    }

  /* MORE NAMES DO NOT LOOSEN THE COLOURING.

     A name carries the kernel copies congruent to it modulo its degree, so a
     range of degree 2 in a kernel unrolled 4 times has copies 0 and 2 FORCED
     to share one name; raising every renamed range's degree to KUNROLL makes
     each name carry one copy and the interference graph sparser by that
     factor.  It costs no instruction -- the copies already exist as instances
     in the unrolled kernel -- so it is a renaming and not a split.

     Measured, it buys nothing: the colouring does assign differently, so the
     transformation is effective rather than inert, but no loop's II moves,
     because `stuck' and `pinfail' are zero everywhere -- the colouring never
     fails, and freedom to avoid a failure cannot pay -- while the extra names
     cost registers and lose loops to pressure.

     P2UNROLL ITSELF IS NOT KUNROLL, even when every reallocatable range ends
     up expanded KUNROLL times: it is the per-range degree the index
     computation masks with, the quantity LIFE <= P2UNROLL * II is stated over,
     and 1 for a held range.

     KEPT AS A CONTROL, default off, for experimenting with a different
     register allocator: the mechanism works and is unrewarded HERE, which is
     not the same as being wrong.  An allocator that does get stuck
     is where it would pay, and that is a property of the allocator rather
     than of this transformation.  */
  if (lms_force_p2unroll && !deg.is_empty ())
    {
      int mx = 1, k2 = 1, forced = 0;

      for (unsigned u = 0; u < deg.length (); u++)
	mx = MAX (mx, deg[u]);
      while (k2 < mx && k2 < LMS_MAX_KUNROLL)
	k2 <<= 1;
      for (unsigned u = 0; u < deg.length (); u++)
	{
	  if (deg[u] >= k2)
	    continue;
	  /* Setting 1 spares the ranges that pay: which name holds a live-out
	     value depends on the rotation its exit came from, so raising their
	     degree multiplies the drain's reconciliation copies -- once per
	     loop ENTRY, not per iteration.  */
	  if (lms_force_p2unroll < 2 && lr[idx[u]]->exit_live)
	    continue;
	  deg[u] = k2, forced++;
	}
      /* `fn=' IS LOAD-BEARING: dump consumers filter lines on it, so a line
	 without it is invisible.  */
      if (forced && lms_probe)
	lms_dump (";; lvx cms: fn=%s forcep2 kunroll=%d forced=%d of %u\n",
		      current_function_name (), k2, forced, deg.length ());
    }

  /* VNOTOWN: when the CTRL_LIVEOUT arcs have been dropped, an exit-live
     range has PROMISED to write a name of its own, so the architected register
     is excluded from its choices.  Indexed like VREGNO, by value.  A range
     that is also USE_FIRST is left alone -- its name 0 is pinned to the
     register the preheader wrote, which is an external constraint the promise
     cannot override, and such a range keeps its arc.  */
  /* THE COPY-DELETING PREFERENCE.  Indexed like VREGNO, by
     value: the register this value would like, because taking it deletes the
     drain's copy back to the architected register.  Only where the colouring
     can know that -- an exit-live range at degree one, whose single name is
     what the drain reads whichever iteration it drains from.  A range
     excluded from its own register by VNOTOWN is left at -1: that exclusion
     is a correctness constraint for the live-out drop and outranks a
     code-size preference.  */
  auto_vec<int> vprefer;
  vprefer.safe_grow_cleared (idx.length ());
  for (unsigned u = 0; u < idx.length (); u++)
    {
      lms_lrange_part *g = lr[idx[u]];

      vprefer[u] = (g->exit_live && !g->effects.is_empty ()
		    && g->effects[0].is_def
		    && u < deg.length () && deg[u] == 1)
		   ? (int) g->regno : -1;
    }

  auto_vec<int> vnotown;
  if (lms_liveout_split)
    {
      vnotown.safe_grow_cleared (idx.length ());
      for (unsigned u = 0; u < idx.length (); u++)
	{
	  lms_lrange_part *g = lr[idx[u]];

	  /* A use-headed range keeps its own register: its name 0 is pinned to
	     it, so the exclusion that makes the live-out promise satisfiable
	     applies to definition-headed ranges only.  */
	  vnotown[u] = (g->exit_live && !g->use_first
			&& !g->effects.is_empty () && g->effects[0].is_def)
		       ? (int) g->regno : -1;
	  if (vnotown[u] >= 0)
	    vprefer[u] = -1;	/* the exclusion outranks the preference */
	}
    }

  lms_colour (def_, last_, deg, nregs_, ec_, ii, lo, &nn, &ne, &msq,
		  &spl, &per, &kun, &stuck, &av, &an, &ar, &maxreg, avail,
		  &vregno, &vuf, &pinned, &pinfail,
		  lms_liveout_split ? &vnotown : NULL,
		  lms_copy_pref ? &vprefer : NULL, entrybusy);

  for (unsigned u = 0; u < idx.length (); u++)
    {
      lms_lrange_part *g = lr[idx[u]];
      int p2 = lms_value_p2 (av, (int) u);

      for (int j = 0; j < LMS_MAX_KUNROLL; j++)
	g->reg[j] = (int) g->regno;
      if (p2 > LMS_MAX_KUNROLL)
	{
	  /* More names than the stack can hold.  Not a correctness choice
	     to make quietly: the range would silently wrap onto a name it
	     does not own, as a degree that does not divide KUNROLL would.  */
	  wide++;
	  g->p2unroll = 1;
	  g->capped = true;
	  continue;
	}

      g->p2unroll = MAX (p2, 1);
      for (int j = 0; j < p2; j++)
	{
	  int q = lms_anode_of (av, an, (int) u, j);
	  if (q >= 0 && ar[q] >= 0)
	    g->reg[j] = ar[q];
	  else
	    /* COUNTED, NOT DUMPED.  The feasibility test calls this per
	       candidate schedule, so a per-name line here is hundreds of
	       lines of noise per loop; the count is what the caller acts
	       on.  */
	    unres++;
	}
    }

  /* THE LIVE RANGE'S STACK IS EVERY MEMBER'S STACK, SHIFTED TO THE MEMBER'S
     OWN BASE.  Copied rather than followed through the parent at lookup time:
     the index arithmetic then reads one range and one range only, which is
     what keeps lms_lrange_reg the single place a register is decided.

     THE SHIFT IS NOT OPTIONAL, because the two halves of the name formula are
     measured from different places.  `lms_lrange_reg' returns the register
     this PART's span starts at, and its caller adds the reference's offset
     WITHIN THAT PART (`lms_lrange_of' computes it from the part's own base).
     So a member whose span starts above the root's must hold the root's
     register plus that difference, or a reference is placed at the root's
     base and the part's offset -- two bases mixed, and the same architected
     register renamed to two different ones depending on which part claims it.

     It is zero for every union the incremental scan builds, which is why
     copying verbatim was right for four weeks: the verifier's model is that
     a live range is a contiguous sublist of ONE REGISTER's parts, so every
     member shares the root's base.  CARVING BREAKS THAT.  tsvc.c's s222 loop
     3 has a quad at r0 carved into four parts unioned under one root --
     r0+4, r0+2, r2+2, r0+4 -- and the r2+2 member's definition of r2 came
     out as r0 while the r0+4 member's reference to the same r2 came out as
     r2.  recog rejected the result (`RENREFUSE recog ... pat=fmav2df4') and
     the loop was refused with "a slot's insn refuses the rename
     substitution"; had it matched, the loop would have been wrong.

     A HELD RANGE NEEDS IT TOO, and gets it from the same arithmetic: for a
     held root `reg[j]' is its own `regno', so the member resolves to
     `root->regno + shift', which is exactly the member's own architected
     register -- the identity the hold is supposed to mean.  Without the
     shift a held member was renamed to the root's register, which is the
     one thing a hold promises not to do.

     An unresolved name (-1) stays unresolved, and a shift that leaves the
     register file is not representable: it becomes unresolved too, so the
     renaming refuses the loop instead of naming a register that does not
     exist.  */
  for (unsigned k = 0; k < lr.length (); k++)
    {
      int root = lms_lrange_root (lr, (int) k);
      int shift;

      if (root == (int) k)
	continue;
      lr[k]->p2unroll = lr[root]->p2unroll;
      lr[k]->ec = lr[root]->ec;
      lr[k]->capped = lr[root]->capped;
      lr[k]->use_first = lr[root]->use_first;
      lr[k]->renamed = lr[root]->renamed;
      shift = (int) lr[k]->regno - (int) lr[root]->regno;
      if (shift != 0)
	nshift++;
      for (int j = 0; j < LMS_MAX_KUNROLL; j++)
	{
	  int rr = lr[root]->reg[j];

	  if (rr < 0)
	    lr[k]->reg[j] = rr;
	  else if (rr + shift < 0
		   || rr + shift + MAX (lr[k]->nregs, 1)
		      > FIRST_PSEUDO_REGISTER)
	    lr[k]->reg[j] = -1, unres++;
	  else
	    lr[k]->reg[j] = rr + shift;
	}
    }

  *nn_out = nn;
  *stuck_out = (int) stuck.length ();
  *maxreg_out = maxreg;
  *kun_out = kun;
  *pin_out = pinned;
  *pinfail_out = pinfail;
  /* A NAME WITH NO COLOURED ANODE IS NOT A FALLBACK TO THE ORIGINAL REGISTER.
     REG[] is seeded with the original regno so that a held live range reads
     correctly, but for a RENAMED live range an unresolved name leaves two of its
     names sharing one register -- no expansion where the span needs it -- and
     the occupancy check then finds the live range conflicting with whatever else
     holds that register.  Counted and refused rather than emitted.  */
  if (nshift && dump_file && lms_probe)
    lms_dump (";; lvx cms:   LRSHIFT members=%d\n", nshift);
  *wide_out = wide + unres;
  if (stuck_lr)
    {
      /* STUCK holds UNIT indices; the caller wants live ranges.  */
      stuck_lr->truncate (0);
      for (unsigned q = 0; q < stuck.length (); q++)
	if (stuck[q] >= 0 && stuck[q] < (int) idx.length ()
	    && !stuck_lr->contains (idx[stuck[q]]))
	  stuck_lr->safe_push (idx[stuck[q]]);
    }
  /* NOTHING TO COLOUR IS NOT A FAILURE.  A kernel in which every live range
     keeps its register -- nothing needs a name, NN = 0 -- is not "kernel not
     colourable".  At II >= M, one iteration in flight, that is every kernel,
     and the honest refusal it deserves -- nstages < 2, nothing to overlap --
     sits one step later; a loop below M whose ranges all fit without
     renaming is simply colourable.  */
  return stuck.is_empty () && pinfail == 0 && wide == 0 && unres == 0;
}

/* COLOUR THE KERNEL, RAISING THE BORROWED SET UNTIL IT FITS.

   The order matters: modulo schedule first,
   then try to allocate with the pool as it stands, and only when that fails
   lend registers one at a time until the allocation succeeds.  So a loop that
   colours borrows nothing, and a loop that cannot colour borrows the FEWEST
   registers that let it -- never a fixed quota, and never a spill decided
   before the schedule that would need it.

   BORROWED is the set lent, empty when the base pool sufficed.  The caller
   must emit a store before the loop and a load after it for exactly that set,
   and must emit NOTHING if the pipeline is declined later for any other
   reason: the spill exists to serve a pipeline, so a declined pipeline leaves
   the loop as it was.  That is why this returns the set rather than emitting
   anything itself.

   Registers are lent in register-number order, which is arbitrary but
   DETERMINISTIC -- the alternative, lending by some measure of usefulness,
   makes the output depend on a heuristic nobody can reproduce from the dump.  */

/* BORROWING IS A LAST RESORT, AND THIS FLAG IS WHAT MAKES IT ONE.

   The escalation below sits inside a colouring, so left ungated it can be
   taken on the FIRST attempt at the first interval -- and then the Squeaky
   Wheel search stops at a schedule that colours WITH a loan instead of
   carrying on to one that colours without, taking loans for loops that
   would have been built identically without them.  A loan that buys nothing
   is still two instructions and a frame slot, so that is a regression
   wearing a feature's clothes.

   So the driver runs its interval ladder twice: once with this false, which
   is the ordinary search, and only if that finds nothing again with it true:
   try to allocate, and then raise the number of freed registers until
   allocation succeeds -- where `try to allocate' means the whole ordinary
   attempt, not its first pass.  */

bool lms_borrow_allowed;

bool
lms_colour_borrowing (const auto_vec<rtx_insn *> &seq,
			  auto_vec<lms_lrange_part *> &lr,
			  int ii, int lo, unsigned HOST_WIDE_INT avail,
			  HARD_REG_SET borrowable, int *nn, int *stuck,
			  int *mx, int *kun, int *pin, int *pinf, int *wide,
			  int split_wide, auto_vec<int> *stuckv,
			  unsigned HOST_WIDE_INT entry,
			  unsigned HOST_WIDE_INT *avail_out,
			  HARD_REG_SET *borrowed, int *nborrow)
{
  CLEAR_HARD_REG_SET (*borrowed);
  *nborrow = 0;
  if (avail_out)
    *avail_out = avail;
  if (lms_colour_lranges (seq, lr, ii, lo, avail, nn, stuck, mx, kun,
			      pin, pinf, wide, split_wide, stuckv, entry))
    return true;
  if (!lms_borrow_livethrough || !lms_borrow_allowed)
    return false;
  for (int r = 0; r < 64 && r < FIRST_PSEUDO_REGISTER; r++)
    {
      if (!TEST_HARD_REG_BIT (borrowable, r))
	continue;
      if ((avail >> r) & 1)			/* already in the pool */
	continue;
      /* NEVER MORE THAN THE FRAME RESERVED.  Each borrowed register needs a
	 word of the borrow area to be parked in, and that area was sized at
	 frame-layout time; lending past it would leave the emission with a
	 register to spill and nowhere to spill it.  */
      if (*nborrow >= lms_borrow_slots)
	break;
      avail |= (unsigned HOST_WIDE_INT) 1 << r;
      SET_HARD_REG_BIT (*borrowed, r);
      (*nborrow)++;
      if (lms_colour_lranges (seq, lr, ii, lo, avail, nn, stuck, mx, kun,
				  pin, pinf, wide, split_wide, stuckv, entry))
	{
	  if (avail_out)
	    *avail_out = avail;
	  return true;
	}
    }
  /* Every borrowable register lent and still no colouring: give them all
     back, so a caller that ignores the return value cannot emit spills for
     a loop that is about to be declined.  */
  CLEAR_HARD_REG_SET (*borrowed);
  *nborrow = 0;
  return false;
}

/* THE RANGE A REFERENCE BELONGS TO.  Mirrors
   unfold_kernel_find_rename_range: a definition matches a range whose FIRST
   effect is this instruction, a use matches one with a later effect on it.
   That is what tells two ranges in one register apart, and it is the whole of
   what an ambiguity gate would stand in for.  */

lms_lrange_part *
lms_lrange_of (const auto_vec<lms_lrange_part *> &lr, unsigned insn,
		   int slot, bool *delayed_out, int *offset_out,
		   int *nregs_out)
{
  if (slot < 0)
    return NULL;
  for (unsigned k = 0; k < lr.length (); k++)
    {
      lms_lrange_part *g = lr[k];

      for (unsigned e = 0; e < g->effects.length (); e++)
	if (g->effects[e].insn == insn && g->effects[e].slot == slot)
	  {
	    if (delayed_out)
	      *delayed_out = g->effects[e].delayed;
	    /* THE SUB-OPERAND'S OFFSET, which the renaming adds to the
	       live range's name.  */
	    if (offset_out)
	      *offset_out = g->effects[e].offset;
	    if (nregs_out)
	      *nregs_out = MAX (g->effects[e].nregs, 1);
	    return g;
	  }
    }
  return NULL;
}

/* The same, by register and side, for the places that have an operand only as
   `the destination of this insn' -- the tie pass reading recog_data.  Keyed on
   the heading definition, which is unique per range.

   KEPT, where lms_lrange_use_of went with the tie pass that was its only
   caller: lms-graph.cc's arc builder asks this twice, and there the question
   really is "the range holding a definition of REGNO at this insn" -- it has
   a register and a side and no operand position, because the arc joins two
   references the walk found by register.  Containment is right for that: a
   definition of r2 inside a class spanning r0+4 belongs to that class.  The
   tie pass had an operand position all along and now keys on it.  */

/* A RANGE COVERS A SPAN, AND THE ARCS ASK ABOUT ITS COMPONENTS.

   A live range on a tuple is registered under its BASE: `r8+4' spans r8 to
   r11 and its REGNO is 8.  The dependence graph, though, builds register WAR
   and WAW arcs one COMPONENT at a time, because that is how DF reports them --
   so an arc on r9 asks for the range spanning r9.  Matching the base exactly
   would find none, the caller would read the NULL as "unresolvable
   reference, keep the arc", and every anti-dependence drop on all but the
   FIRST register of every tuple would be lost.  Scalar code never notices; a
   vectorized loop loses three components in four, and one such kept arc can
   close a recurrence that pins II at several times ResMII.

   The span test is what the range already means everywhere else: EFFECTS
   carry an OFFSET within the span precisely so that a narrower reference
   belongs to the wider range.  */

lms_lrange_part *
lms_lrange_def_of (const auto_vec<lms_lrange_part *> &lr, unsigned insn,
		       unsigned regno)
{
  for (unsigned k = 0; k < lr.length (); k++)
    {
      if (lr[k]->effects.is_empty ()
	  || regno < lr[k]->regno
	  || regno >= lr[k]->regno + (unsigned) MAX (lr[k]->nregs, 1))
	continue;
      /* ANY DEFINITION IN THE RANGE, NOT ONLY THE ONE THAT HEADS IT.  A
	 read-modify-write does not open a range -- that is the whole point of
	 the in-place rule -- so its WRITE is an effect in the middle of the
	 range its read already belongs to.  Requiring EFFECTS[0] would make
	 every such write unfindable, and the caller would again read NULL as
	 "unresolvable, keep the arc".  Resolving it instead returns the SAME
	 range for both endpoints, which is the "one live range" answer
	 lms_antidep_real_p wants: two writes that share a register by
	 construction, whose order is real.  */
      for (unsigned e = 0; e < lr[k]->effects.length (); e++)
	if (lr[k]->effects[e].is_def && lr[k]->effects[e].insn == insn)
	  return lr[k];
    }
  return NULL;
}

/* The register a range's copy for ITERATION lives in.  The one index
   computation, and the only place the renaming decides anything.  */

int
lms_lrange_reg (lms_lrange_part *g, int iteration, bool delayed)
{
  int index = (iteration + (g->use_first ? 1 : 0) - (delayed ? 1 : 0))
	      & (g->p2unroll - 1);
  return g->reg[index];
}

/* CHECK THE STRUCTURE: every reference of every body instruction must land on
   exactly one range.  A reference on none would be renamed by nothing; one on
   two would be the ambiguity this is meant to retire.  */

bool
lms_verify_lranges (const auto_vec<rtx_insn *> &seq,
			const auto_vec<lms_lrange_part *> &lr,
			int *nrange_out, int *orphan_out, int *dup_out,
			int *noloc_out, int *hole_out)
{
  int orphan = 0, dup = 0, noloc = 0, hole = 0;

  /* A LIVE RANGE IS A CONTIGUOUS SUBLIST OF ONE REGISTER'S PARTS.

     LR is appended to as the walk meets each opening reference, so a part's
     index is its position in program order, and the shape of a union is a
     CONSECUTIVE RUN of the parts of one register.  That is a stronger and
     far more checkable statement than the root rule it implies, and it is
     what makes the positional facts positional: the run's LAST part heads
     the live range, only its FIRST part can be use-headed (a definition
     opens every later one), and the parts of one register partition into
     runs that ARE its live ranges.

     A union with a hole would mean two values on one register joined around
     a third, and the merged interval would then span a live range that is
     not in the union.

     REFUSED, NOT ASSERTED.  A hole looks like a design error and never bad
     luck with a loop, but A TIE THAT WRAPS THE BACK EDGE makes one: an insn
     at the top of the body that reads a register and writes it through a
     tied operand, reading the value the bottom of the previous iteration
     defined.  The tie joins the first part of that register to the last,
     with other values of it between them -- consecutive around the
     iteration, a hole in program order.  The structure is real, but the
     renaming does not support it: the read is the previous iteration's
     instance (delayed) and the write this iteration's, which the index
     computation sends to different names, while the tie needs one.  So the
     loop is refused, with its own reason, rather than the compiler aborting
     -- or, were the check simply relaxed, the tie silently broken.
     Supporting a wrapped union is the work this leaves.

     The one case deliberately NOT asserted is a union across two different
     registers, which the tie pass can in principle build.  That is sound --
     the union is held and marked `noname' -- rather than wrong, so it is
     excluded here instead of trapped.  It is not observed in practice.  */
  for (unsigned k = 0; k < lr.length (); k++)
    {
      int lo = -1, hi = -1;
      bool onereg = true;

      if (lr[k]->effects.is_empty ()
	  || lms_lrange_root (lr, (int) k) != (int) k)
	continue;
      for (unsigned j = 0; j < lr.length (); j++)
	if (!lr[j]->effects.is_empty ()
	    && lms_lrange_root (lr, (int) j) == (int) k)
	  {
	    if (lo < 0)
	      lo = (int) j;
	    hi = (int) j;
	    if (lr[j]->regno != lr[k]->regno)
	      onereg = false;
	  }
      if (!onereg || lo < 0)
	continue;
      for (int j = lo + 1; j < hi; j++)
	if (!lr[j]->effects.is_empty ()
	    && lr[j]->regno == lr[k]->regno
	    && lms_lrange_root (lr, j) != (int) k)
	  {
	    hole++;
	    break;
	  }
    }

  /* EVERY OPERAND ON EXACTLY ONE LIVE RANGE.  Asked of DF rather than of the
     builder: for each reference of each body instruction, resolve the operand
     it sits at and count the LIVE RANGES that claim it.  Two ranges of one
     live range answering is not a defect -- they share a stack, so they give the
     same register -- which is why the count is over roots and not ranges.

     An operand DF gives no location for is counted apart.  It is not an
     orphan (nothing is wrong with the structure) and not renameable either,
     so the rewrite has to refuse it; conflating the two would hide the
     question.  */
  for (unsigned i = 0; i < seq.length (); i++)
    {
      df_ref ref;

      FOR_EACH_INSN_DEF (ref, seq[i])
	{
	  unsigned r = DF_REF_REGNO (ref);
	  int slot, nroot = 0, root = -1;

	  if (r >= FIRST_PSEUDO_REGISTER)
	    continue;
	  slot = lms_reg_index (PATTERN (seq[i]), DF_REF_LOC (ref));
	  if (slot < 0)
	    {
	      noloc++;
	      continue;
	    }
	  for (unsigned k = 0; k < lr.length (); k++)
	    for (unsigned e = 0; e < lr[k]->effects.length (); e++)
	      if (lr[k]->effects[e].insn == i
		  && lr[k]->effects[e].slot == slot)
		{
		  int rt = lms_lrange_root (lr, (int) k);

		  if (root < 0)
		    {
		      root = rt;
		      nroot = 1;
		    }
		  else if (rt != root)
		    nroot++;
		  break;
		}
	  if (nroot == 0)
	    orphan++;
	  else if (nroot > 1)
	    dup++;
	}

      FOR_EACH_INSN_USE (ref, seq[i])
	{
	  unsigned r = DF_REF_REGNO (ref);
	  int slot, nroot = 0, root = -1;

	  if (r >= FIRST_PSEUDO_REGISTER)
	    continue;
	  slot = lms_reg_index (PATTERN (seq[i]), DF_REF_LOC (ref));
	  if (slot < 0)
	    {
	      noloc++;
	      continue;
	    }
	  for (unsigned k = 0; k < lr.length (); k++)
	    for (unsigned e = 0; e < lr[k]->effects.length (); e++)
	      if (lr[k]->effects[e].insn == i
		  && lr[k]->effects[e].slot == slot)
		{
		  int rt = lms_lrange_root (lr, (int) k);

		  if (root < 0)
		    {
		      root = rt;
		      nroot = 1;
		    }
		  else if (rt != root)
		    nroot++;
		  break;
		}
	  if (nroot == 0)
	    orphan++;
	  else if (nroot > 1)
	    dup++;
	}
    }

  int live = 0;
  for (unsigned k = 0; k < lr.length (); k++)
    if (!lr[k]->effects.is_empty ())
      live++;

  *nrange_out = live;
  *orphan_out = orphan;
  *dup_out = dup;
  *noloc_out = noloc;
  if (hole_out)
    *hole_out = hole;
  return orphan == 0 && dup == 0 && hole == 0;
}

/* THE RENAME MAP, and the first half of make_insns.

   Modulo expansion IS the renaming, so this is the part of codegen that
   cannot be deferred: there is no useful subset of make_insns that moves
   instructions without it (kunroll is 1 on hardly any pipelined loop, and no
   loop with kunroll == 1 also has nstages >= 2, so the restricted class where
   renaming is unnecessary is empty).  It is also where an implementation is
   most exposed to ICEs, which is why the map is built and CHECKED as data
   here, before any RTL is touched.

   WHAT THE MAP IS.  Rau's scheme, and it is one line: value V's copy for
   iteration L lives in the register given to V's name (L mod P2(V)).  Name J
   carries the iterations congruent to J modulo P2(V) -- which is exactly what
   lms_colour's occupancy construction assumed when it built the
   interference graph, so the two cannot disagree without one of them being
   rewritten.  A definition in instance L of instruction OWNER(V) writes that
   register; a use in instance L of a consumer reading V across OMEGA
   iterations reads the copy iteration L - OMEGA wrote, so its name is
   (L - OMEGA) mod P2(V).

   P2 IS NOT PASSED IN; it is the number of anodes the colouring made for the
   value.  Recomputing it from DEG and the rounding rule would be six lines
   duplicating lms_colour, and a duplicate of a rounding rule is a thing
   that goes stale -- this cannot, because it counts what the allocator
   actually built.  A value with no anode has P2 == 0 and is not renamed at
   all: it keeps the register RA gave it.  */

/* Value V's expansion degree as the allocator built it, and the anode index of
   its name J, or -1.  Linear in the anode count, which is bounded by
   LMS_IG_MAX_NODES; called per operand, so the loops are the cost of not
   keeping a parallel index that could disagree with the list it indexes.  */

int
lms_value_p2 (const auto_vec<int> &anode_value, int v)
{
  int n = 0;
  for (unsigned q = 0; q < anode_value.length (); q++)
    if (anode_value[q] == v)
      n++;
  return n;
}

int
lms_anode_of (const auto_vec<int> &anode_value,
		  const auto_vec<int> &anode_name, int v, int name)
{
  for (unsigned q = 0; q < anode_value.length (); q++)
    if (anode_value[q] == v && anode_name[q] == name)
      return (int) q;
  return -1;
}

/* The register value V's iteration-L copy lives in, or -1 to mean "leave the
   operand alone".  Returns the original register for an unexpanded value, so
   a caller can rewrite unconditionally without asking whether a value was
   renamed -- which is what keeps the emission free of a special case that
   could be got wrong in one direction only.  */

static int
lms_rename_regno (const auto_vec<int> &anode_value,
		      const auto_vec<int> &anode_name,
		      const auto_vec<int> &anode_regno,
		      const auto_vec<int> &vregno, int v, int l)
{
  int p2 = lms_value_p2 (anode_value, v);
  if (p2 <= 0)
    return v < (int) vregno.length () ? vregno[v] : -1;
  /* Floored modulo: L - OMEGA goes negative in the prologue, where a use
     reaches back past iteration zero.  C's % would give a negative name and
     index nothing.  */
  int name = ((l % p2) + p2) % p2;
  int q = lms_anode_of (anode_value, anode_name, v, name);
  return q < 0 ? -1 : anode_regno[q];
}

/* VERIFY THE ASSIGNMENT, independently of the graph that produced it.

   The colouring is a squeeze over an interference graph it built itself, so a
   bug in the occupancy construction cannot be caught by the colouring: the
   same wrong bitmaps decide both who interferes and who is safe.  This
   rebuilds the occupancy from the schedule and asks the only question that
   matters at the point of emission -- is any register written by two values
   that are live at the same cycle of the unrolled kernel -- by counting
   occupants per (cycle, register) rather than by consulting any edge.

   RESERVED is the hole the colouring structurally cannot see.  It must not
   skip a value whose adjusted life collapses to zero with the very test
   lms_colour skips it with, or the counter can never fire and reports
   zero for the wrong reason.

   The hole is larger than that value class anyway.  The interference graph
   contains exactly the values that get an expansion name; it does not contain

     - a value whose adjusted life is zero, which still CLAIMS its register at
       the cycle it is written, even though the model gives it no occupancy
       (the consumer reads in the cycle the producer writes, which a VLIW
       permits -- so the range is empty but the write is not),
     - a definition with no reader inside the loop at all, which
       lms_collect_values drops before the graph is built,
     - every register the body merely reads: an address base, a loop-invariant,
       anything live across the loop.

   None of those is renamed, so each holds its register for the whole kernel,
   and a renamed anode handed that register destroys it.  The protection is
   AVAIL, which codegen must pass as the allocatable set MINUS the registers
   the body touches and the renaming does not replace.  RESERVED counts that set and
   CLASH counts the anodes landing in it, which makes the figure a measurement
   instead of an assumption -- and makes it impossible to run emission while
   believing the default AVAIL of all-ones is safe, because it is not.

   AMBIGUITY is the other thing emission needs decided here.  To rewrite a use
   the emitter must find the operand reading the value, and it finds it by
   original register number.  If two distinct values reaching one consumer
   carry the same original regno -- RA reusing a register -- the operand is not
   determined and the loop must be declined rather than guessed at.  */

bool
lms_verify_rename (const auto_vec<rtx_insn *> &seq,
		       const auto_vec<lms_arc> &arcs,
		       const auto_vec<int> &def_, const auto_vec<int> &last_,
		       const auto_vec<int> &nregs_, const auto_vec<int> &ec_,
		       const auto_vec<int> &owner, const auto_vec<int> &vregno,
		       const auto_vec<int> &vusefirst, bitmap livein,
		       const auto_vec<int> &anode_value,
		       const auto_vec<int> &anode_name,
		       const auto_vec<int> &anode_regno,
		       int ii, int lo, int kunroll,
		       int *conflicts_out, int *unseen_out, int *ambig_out,
		       int *unassigned_out, int *misaligned_out,
		       int *nondiv_out, int *reserved_out, int *clash_out)
{
  int conflicts = 0, unseen = 0, ambig = 0, unassigned = 0, misaligned = 0;
  int nondiv = 0, nreserved = 0, clash = 0;
  int per = kunroll * ii;

  *conflicts_out = *unseen_out = *ambig_out = 0;
  *unassigned_out = *misaligned_out = *nondiv_out = 0;
  *reserved_out = *clash_out = 0;
  if (per <= 0 || per > LMS_IG_MAX_PERIOD)
    return false;

  /* Occupants per (cycle, register) over the unrolled period.  Rebuilt from
     the schedule, which is the point: the colouring's own bitmaps cannot
     check themselves.  */
  auto_vec<int> occ, occ_unseen;
  occ.safe_grow_cleared (per * FIRST_PSEUDO_REGISTER);
  /* Whether a (cycle, register) already holds something the interference
     graph did not contain.  Needed to attribute a collision: charging it on
     the CURRENT occupant alone counts a clash with a model-invisible value as
     a colouring bug, which is the conflation this check exists to avoid.  */
  occ_unseen.safe_grow_cleared (per * FIRST_PSEUDO_REGISTER);

  /* RESERVED comes from lms_reserved_regs, the same set the caller used
     to build AVAIL -- recomputing it here would let the check and the
     colouring disagree about what is held, which is the one disagreement this
     function exists to make impossible.  */
  HARD_REG_SET reserved;
  lms_reserved_regs (seq, def_, last_, nregs_, ec_, vregno, vusefirst,
			 livein, &reserved);
  for (int r = 0; r < FIRST_PSEUDO_REGISTER; r++)
    if (TEST_HARD_REG_BIT (reserved, r))
      nreserved++;

  for (unsigned v = 0; v < def_.length (); v++)
    {
      int d = def_[v] - lo + (ec_[v] ? 0 : 1);
      /* Same convention as lms_colour: [def + !earlyclobber, last].  A
	 check that models the schedule differently from the allocator tests a
	 different program.  */
      int life = last_[v] - def_[v] + (ec_[v] ? 1 : 0);
      int nr = MAX (nregs_[v], 1);
      int p2 = lms_value_p2 (anode_value, (int) v);

      /* THE INVARIANT THE WHOLE SCHEME RESTS ON: P2 divides KUNROLL, so that
	 the kernel's K-th copy is always name K mod P2.  Reported as its own
	 defect because it is the root cause and the register conflicts are
	 only its symptom.  */
      if (p2 > 0 && kunroll % p2 != 0)
	nondiv++;

      for (int k = 0; k < kunroll; k++)
	{
	  int reg;
	  bool seen;

	  if (p2 > 0)
	    {
	      int q = lms_anode_of (anode_value, anode_name, (int) v,
					k % p2);
	      reg = q < 0 ? -1 : anode_regno[q];
	      seen = true;
	      if (reg < 0)
		{
		  unassigned++;
		  continue;
		}
	      /* A tuple's base must be a multiple of its width, which is what
		 lvx_pgr_reg_name and lvx_qgr_reg_name assert and what the
		 select phase is supposed to have enforced.  Checked here
		 because an assert in the printer fires long after the choice
		 that was wrong.  */
	      if (nr > 1 && reg % nr != 0)
		misaligned++;
	    }
	  else
	    {
	      /* No expansion name: the register RA gave it, which the graph
		 never contained.  Its occupancy is empty under the model --
		 the consumer reads in the cycle the producer writes -- but the
		 WRITE is not empty, so it claims the definition cycle and is
		 entered with a single-cycle range to make that visible.  */
	      reg = (int) v < (int) vregno.length () ? vregno[v] : -1;
	      seen = false;
	      if (reg < 0)
		continue;
	    }

	  if (reg + nr > FIRST_PSEUDO_REGISTER)
	    continue;

	  /* MAX (life, 1) and the start at D, exactly as lms_colour clamps
	     them: a check that models the schedule differently from the
	     allocator tests a different program.  */
	  for (int t = 0; t < MAX (life, 1); t++)
	    {
	      int c = (d + k * ii + t) % per;
	      for (int w = 0; w < nr; w++)
		{
		  int at = c * FIRST_PSEUDO_REGISTER + reg + w;
		  if (occ[at])
		    {
		      /* A colouring bug only when BOTH occupants were nodes
			 the graph contained; otherwise the colouring was
			 never given the chance to separate them.  */
		      if (seen && !occ_unseen[at])
			{
			  conflicts++;
			  /* WHERE, not just how many: a count cannot be
			     checked against the schedule it describes.  */
			  if (conflicts <= 6)
			    lms_dump (";; lvx cms:   rename conflict"
					  " cycle=%d reg=r%d v=%u k=%d"
					  " seen=%d p2=%d life=%d\n",
					  c, reg + w, v, k, (int) seen, p2,
					  life);
			}
		      else
			{
			  unseen++;
			  if (unseen <= 4)
			    lms_dump (";; lvx cms:   rename unseen"
					  " cycle=%d reg=r%d v=%u k=%d"
					  " seen=%d p2=%d life=%d orig=r%d"
					  " resv=%d\n", c, reg + w, v, k,
					  (int) seen, p2, life,
					  v < vregno.length () ? vregno[v] : -1,
					  (int) TEST_HARD_REG_BIT (reserved,
								   reg + w));
			}
		    }
		  occ[at]++;
		  if (!seen)
		    occ_unseen[at] = 1;
		}
	    }
	}
    }

  /* CLASH: anodes landing on a register the body holds for something the
     renaming does not rewrite.  Once per anode, which is once per bad choice
     -- counting it per unroll copy would multiply one wrong register by
     KUNROLL and make the figure unreadable against ANODES.  */
  for (unsigned q = 0; q < anode_regno.length (); q++)
    {
      int reg = anode_regno[q];
      int v = anode_value[q];
      int nr = v >= 0 && v < (int) nregs_.length () ? MAX (nregs_[v], 1) : 1;
      if (reg < 0)
	continue;
      /* A USE_FIRST value's name 0 IS the original register and the reserved
	 set keeps it on purpose, so it is not a clash.  A counter that
	 reported the intended case as a defect would never read zero and so
	 would never alarm.  */
      if (anode_name[q] == 0 && v >= 0 && v < (int) vusefirst.length ()
	  && vusefirst[v])
	continue;
      for (int w = 0; w < nr; w++)
	if (reg + w < FIRST_PSEUDO_REGISTER
	    && TEST_HARD_REG_BIT (reserved, reg + w))
	  {
	    clash++;
	    break;
	  }
    }

  /* AMBIGUITY: two values with the same original regno reaching one consumer.
     Walked over the arcs rather than over the values, because it is the
     consumer's operand that is or is not determined.  */
  for (unsigned j = 0; j < seq.length (); j++)
    for (unsigned a = 0; a < arcs.length (); a++)
      {
	if (arcs[a].kind != LVX_ARC_REG_RAW || arcs[a].dst != j)
	  continue;
	for (unsigned b = a + 1; b < arcs.length (); b++)
	  {
	    if (arcs[b].kind != LVX_ARC_REG_RAW || arcs[b].dst != j
		|| arcs[b].src == arcs[a].src)
	      continue;
	    int va = -1, vb = -1;
	    for (unsigned v = 0; v < owner.length (); v++)
	      {
		if (owner[v] == (int) arcs[a].src)
		  va = (int) v;
		if (owner[v] == (int) arcs[b].src)
		  vb = (int) v;
	      }
	    if (va < 0 || vb < 0)
	      continue;
	    if (vregno[va] >= 0 && vregno[va] == vregno[vb])
	      ambig++;
	  }
      }

  *conflicts_out = conflicts;
  *unseen_out = unseen;
  *ambig_out = ambig;
  *unassigned_out = unassigned;
  *misaligned_out = misaligned;
  *nondiv_out = nondiv;
  *reserved_out = nreserved;
  *clash_out = clash;
  /* CLASH and RESERVED are reported, not gated on: AVAIL defaults to all-ones
     in the probe, so a clash there is the expected consequence of asking for
     an assignment without telling the colouring what is taken.  What gates is
     the part that would be wrong however AVAIL is set.  */
  return conflicts == 0 && unseen == 0 && ambig == 0 && unassigned == 0
	 && misaligned == 0 && nondiv == 0;
}

/* RENAME CLASSES: values a tied operand forces to share a register.

   In practice every refused substitution comes from an instruction such as
   `fma', whose addend is tied to its destination.  A tie is not a
   preference the allocator expressed; it is the machine saying the two
   operands ARE one register.  So the producer's value and the consumer's
   value cannot be given different expansion names, and the unit of renaming
   is not the value but the class a tie closes over.

   DETECTED BY ASKING THE TARGET, one arc at a time.  Testing the register
   numbers instead -- a tie that RA satisfied leaves the consumer's
   destination holding the same register as the producer it reads --
   OVER-MERGES badly: it also fires on every coincidental reuse along a RAW
   edge, which is common.  Merging on a coincidence is not wrong, but it
   gives up an expansion copy the machine does not forbid, and at the rate
   coincidences occur it would give up most of them.

   So each incoming arc's substitution is tried ALONE, with the register the
   map actually assigns, and the pair is merged only when `insn_invalid_p'
   refuses it.  That is precise by construction: the classes are exactly the
   pairs the target will not let be renamed apart.  It costs one
   verify_changes per arc per slot.

   The class is a union-find over values; a class's range is the union of its
   members' ranges, which is what makes the merge cost something: a longer
   range means a higher degree and possibly more names.  */

int
lms_tie_find (auto_vec<int> &parent, int v)
{
  while (parent[v] != v)
    {
      parent[v] = parent[parent[v]];
      v = parent[v];
    }
  return v;
}

/* Would substituting value PV's register for NEU in INSN's uses be accepted?
   One arc's worth of change, asked and cancelled.  */

static bool
lms_subst_use_ok_p (rtx_insn *insn, int old, int neu)
{
  rtx pat = PATTERN (insn);
  rtx set = single_set (insn);
  int base = num_validated_changes ();
  bool ok = true;

  if (old < 0 || neu < 0 || old == neu)
    return true;

  subrtx_ptr_iterator::array_type array;
  FOR_EACH_SUBRTX_PTR (it, array, &pat, NONCONST)
    {
      rtx *loc = *it;
      if (!*loc || !REG_P (*loc) || (int) REGNO (*loc) != old)
	continue;
      if (set && loc == &SET_DEST (set))
	continue;
      validate_change (insn, loc, gen_rtx_REG (GET_MODE (*loc), neu), 1);
    }
  if (num_validated_changes () > base)
    ok = verify_changes (base);
  cancel_changes (base);
  return ok;
}

void
lms_tie_classes (const auto_vec<rtx_insn *> &seq,
		     const auto_vec<lms_arc> &arcs,
		     const auto_vec<int> &owner,
		     const auto_vec<int> &vregno,
		     const auto_vec<int> &anode_value,
		     const auto_vec<int> &anode_name,
		     const auto_vec<int> &anode_regno,
		     auto_vec<int> &parent, int *nclass_out,
		     int *nmerged_out, int *biggest_out, int *orphan_out)
{
  unsigned n = owner.length ();
  int orphan = 0;

  parent.truncate (0);
  for (unsigned v = 0; v < n; v++)
    parent.safe_push ((int) v);

  for (unsigned a = 0; a < arcs.length (); a++)
    {
      if (arcs[a].kind != LVX_ARC_REG_RAW)
	continue;
      int pv = -1, cv = -1;
      for (unsigned v = 0; v < n; v++)
	{
	  if (owner[v] == (int) arcs[a].src)
	    pv = (int) v;
	  if (owner[v] == (int) arcs[a].dst)
	    cv = (int) v;
	}
      if (pv < 0 || arcs[a].dst >= seq.length ())
	continue;

      /* The register this use would become at some iteration where the name
	 differs from the original.  Name 1 exists whenever the value expands
	 at all; a value with one name is never renamed and cannot be tied
	 apart from anything.  */
      int old = vregno[pv];
      int neu = lms_rename_regno (anode_value, anode_name, anode_regno,
				      vregno, pv, 1);
      if (old < 0 || neu < 0 || neu == old)
	continue;
      if (lms_subst_use_ok_p (seq[arcs[a].dst], old, neu))
	continue;

      /* Refused.  The consumer's own value must share this register -- and
	 when the consumer owns no value there is nothing to merge with, which
	 is a loop codegen has to decline rather than repair.  */
      if (cv < 0 || pv == cv)
	{
	  orphan++;
	  continue;
	}
      int rp = lms_tie_find (parent, pv);
      int rc = lms_tie_find (parent, cv);
      if (rp != rc)
	parent[rc] = rp;
    }

  int nclass = 0, biggest = 0;
  auto_vec<int> size;
  size.safe_grow_cleared (n);
  for (unsigned v = 0; v < n; v++)
    size[lms_tie_find (parent, (int) v)]++;
  for (unsigned v = 0; v < n; v++)
    if (lms_tie_find (parent, (int) v) == (int) v)
      {
	nclass++;
	if (size[v] > biggest)
	  biggest = size[v];
      }

  *nclass_out = nclass;
  *nmerged_out = (int) n - nclass;
  *biggest_out = biggest;
  *orphan_out = orphan;
}

/* CAN EVERY SLOT BE RENAMED AND STILL RECOGNISE?

   The rename map says which register each instance's operands become and
   lms_verify_rename says the assignment is consistent.
   Neither asks whether the INSTRUCTION survives the substitution.  Post-RA it
   need not: an operand's constraint may admit only a subset of the register
   file, a tuple's alternative may require an aligned base, and a pattern may
   match on the register class rather than on the mode.  A substitution that
   fails those does not produce wrong code -- it produces an unrecognisable
   insn, which is an ICE in the next pass that looks at it, and arrives with
   no trace of the choice that caused it.

   Asked here as a DRY RUN, before a block exists to emit into, because the
   answer is a property of the schedule and the assignment alone.  The
   validate_change / verify_changes / cancel_changes trio is GCC's own way to
   ask "would this change be legal" -- verify_changes runs insn_invalid_p over
   every touched insn and cancel_changes puts the insn back exactly as it was,
   so nothing is modified and no copy has to be built to ask.

   DEFS AND USES ARE REWRITTEN SEPARATELY, from SET_DEST and from the rest of
   the pattern, because one register can be both: an induction variable
   updated in place has its own regno on both sides, and its def takes name
   L while its use takes name L - OMEGA.  Walking the whole pattern with one
   substitution would pick whichever it met first.  */

static bool
lms_rename_insn_p (rtx_insn *insn, int iter,
		       const auto_vec<lms_arc> &arcs,
		       const auto_vec<int> &insn2cls,
		       const auto_vec<int> &cregno,
		       const auto_vec<int> &anode_value,
		       const auto_vec<int> &anode_name,
		       const auto_vec<int> &anode_regno,
		       unsigned self, int *nsubst, bool apply)
{
  rtx pat = PATTERN (insn);
  rtx set = single_set (insn);
  int base = num_validated_changes ();
  bool ok = true;

  /* THE DEFINITION.  The rename unit this instruction defines into, if any,
     moves to its iteration's name.  Addressed by CLASS rather than by value,
     because a tied operand makes two values one register and the unit of
     renaming is therefore the class.  */
  if (set && REG_P (SET_DEST (set)))
    {
      int c = self < insn2cls.length () ? insn2cls[self] : -1;
      int old = c >= 0 ? cregno[c] : -1;
      int neu = c >= 0 ? lms_rename_regno (anode_value, anode_name,
					      anode_regno, cregno, c, iter)
			: -1;
      if (old >= 0 && neu >= 0 && neu != old
	  && (int) REGNO (SET_DEST (set)) == old)
	{
	  validate_change (insn, &SET_DEST (set),
			   gen_rtx_REG (GET_MODE (SET_DEST (set)), neu), 1);
	  (*nsubst)++;
	}
    }

  /* THE USES.  One pass per incoming RAW arc, since each names a different
     class and a different distance.  */
  for (unsigned a = 0; a < arcs.length (); a++)
    {
      if (arcs[a].kind != LVX_ARC_REG_RAW || arcs[a].dst != self)
	continue;
      int pv = arcs[a].src < insn2cls.length () ? insn2cls[arcs[a].src] : -1;
      if (pv < 0)
	continue;
      int old = cregno[pv];
      int pl = iter - (int) arcs[a].omega;
      if (old < 0)
	continue;
      /* An instance reaching back past iteration zero reads what the
	 preheader left, which is the original register.  */
      if (pl < 0)
	continue;
      int neu = lms_rename_regno (anode_value, anode_name, anode_regno,
				      cregno, pv, pl);
      if (neu < 0 || neu == old)
	continue;
      /* NO SKIP WHEN THE USE IS IN THE CONSUMER'S OWN CLASS.  A tie puts the
	 use and the destination in one class on purpose, so rewriting the
	 destination and leaving the use is how the tie would be broken.

	 At OMEGA = 0 both sides take name L and land on the same register, so
	 the tie survives.  At OMEGA >= 1 they take different names and it
	 cannot: such a class must not expand at all, which is handled where
	 the class degree is computed rather than here.  */

      /* THE OPERAND THE ARC NAMES, not every REG with that number.  The arc
	 recorded which reference reads this class when the graph was built,
	 so there is nothing to disambiguate: one arc, one operand.  An arc
	 without a locator -- DF gave no DF_REF_LOC -- cannot be rewritten
	 precisely, and the loop is refused rather than guessed at.  */
      {
	rtx *loc = lms_reg_at (&pat, arcs[a].useidx);

	if (!loc)
	  {
	    ok = false;
	    break;
	  }
	if ((int) REGNO (*loc) != old)
	  continue;
	validate_change (insn, loc, gen_rtx_REG (GET_MODE (*loc), neu), 1);
	(*nsubst)++;
      }
    }

  /* APPLY OR CANCEL, one function and not two.  The dry run and the real
     substitution must agree about every operand they touch, and the only way
     to be sure of that is for there to be one piece of code -- a separate
     emitter would be a second statement of the same rule, and the second
     copy is the one that goes stale.  */
  if (num_validated_changes () > base)
    {
      ok = verify_changes (base);
      if (ok && apply)
	{
	  confirm_change_group ();
	  return true;
	}
    }
  cancel_changes (base);
  return ok;
}

/* REWRITE ONE INSTANCE'S REGISTERS FROM THE RANGES.

   ORIG is the body instruction DF knows about; TARGET is the instruction to
   change -- the same insn for the dry run, the emitted copy for the real
   thing.  They have to be separate arguments because copy_insn produces an
   insn DF has never seen: the references are resolved on the original and
   applied to the copy BY POSITION, lms_reg_index giving a reference's
   ordinal in the pattern's REG walk and lms_reg_at recovering that slot.

   EVERY REFERENCE IS REWRITTEN, AND EACH FROM ITS OWN RANGE.  Rewriting only
   what an arc names -- one pass per incoming RAW arc -- would leave alone a
   read the value model has no arc for, and would have to address the
   definition by tie class because a value does not know which operand is
   its own.  DF enumerates the references and the range owns them, so there
   is nothing left to match up and no gate standing in for the match.

   THE INDEX IS THE WHOLE DECISION:

       (iteration + use_first - delayed) & (p2unroll - 1)

   and two special cases fall out of it.  A delayed reference at iteration 0
   lands on index 0, which for a USE_FIRST range is the register the
   colouring pinned -- the one the preheader wrote -- so an instance reaching
   back past iteration zero reads the original register with no test.  And
   an in-place update's read and write are one range differing only by
   `delayed', so at p2unroll 1 they agree and the tie survives with nothing
   said about ties.  */

/* Probe only: which node the emission is filling, so the
   UFREAD trace can be read per path instead of per reference.  */
int lms_ufread_node = -1;

int lms_ufread_kind = -1;

/* The ROOT of the live range G belongs to.  The renaming sites hold the part
   pointer and not its index, and only the root identifies the live range --
   a part is not the whole -- which is why this is not just `g' itself.  */
static int
lms_flow_root_of (const auto_vec<lms_lrange_part *> &lr,
		      const lms_lrange_part *g)
{
  for (unsigned z = 0; z < lr.length (); z++)
    if (lr[z] == g)
      return lms_lrange_root (lr, (int) z);
  return -1;
}

bool
lms_rename_lr_insn_p (rtx_insn *orig, rtx_insn *target, unsigned self,
			  int iter, const auto_vec<lms_lrange_part *> &lr,
			  int *nsubst, bool apply, bool trace0)
{
  /* The option enables the same trace from every call site, so the
     emission's substitutions can be compared between two runs without
     threading a flag through each caller.  */
  bool trace = trace0 || lms_subst_trace;
  int base = num_validated_changes ();
  auto_vec<int> at, to;
  bool ok = true;
  df_ref ref;

  FOR_EACH_INSN_DEF (ref, orig)
    {
      /* THE OPERAND'S BASE, not the reference's word: DF reports a tuple
	 once per register, and the comparison below is against the register
	 the substitution would replace -- the whole operand's.  */
      rtx *rloc = DF_REF_LOC (ref);
      rtx rreg = (rloc && *rloc && REG_P (*rloc)) ? *rloc
						  : DF_REF_REG (ref);
      unsigned r = (rreg && REG_P (rreg)) ? REGNO (rreg)
					  : DF_REF_REGNO (ref);
      lms_lrange_part *g;
      int idx, neu, off = 0;

      if (r >= FIRST_PSEUDO_REGISTER)
	continue;
      idx = lms_reg_index (PATTERN (orig), DF_REF_LOC (ref));
      g = lms_lrange_of (lr, self, idx, NULL, &off);
      if (!g)
	{
	  if (dump_file && lms_probe)
	    lms_dump (";; lvx cms:   RENREFUSE norange-def insn=%u"
			  " slot=%d\n", self, idx);
	  ok = false;
	  break;
	}
      neu = lms_lrange_reg (g, iter, false);
      /* The live range names its whole span; this reference is at OFF within
	 it, and keeps its own mode -- so its width -- below.  */
      if (neu >= 0)
	neu += off;
      /* RECORDED BEFORE THE SKIP BELOW: an operand whose name happens to
	 equal the register it already had needs no substitution and is just
	 as much part of the dataflow, so the flow check must see it.  */
      /* ONLY THE WALK THAT EMITS.  `apply' is false for
	 lms_rename_lr_dryrun, which the claim negotiation runs several
	 times per loop -- throwaway plans whose insns are never emitted and
	 never reach the group table, and recording them would overstate the
	 share of the dataflow the check covers.  */
      /* THE RANGE'S WIDTH, NOT THE OPERAND'S.  Recording `hard_regno_nregs'
	 of the reference's own mode gives far more false positives, so the
	 narrower width is not the answer even though the range's width is too
	 wide -- it reports a partial read of a tuple as a read of the whole.
	 The residual is accepted and characterised rather than guessed at.  */
      if (apply && target != NULL && neu >= 0)
	lms_flow_record (target, lms_flow_root_of (lr, g),
			     neu, MAX (g->nregs, 1), true, false,
			     g->p2unroll);
      if (neu < 0 || neu == (int) r)
	continue;
      if (trace)
	lms_dump (";; lvx cms:     SUBST node=%d kind=%d insn=%u iter=%d"
		      " D slot=%d dly=0 r%u p2=%d uf=%d -> r%d\n",
		      lms_ufread_node, lms_ufread_kind, self, iter,
		      idx, r, g->p2unroll, g->use_first ? 1 : 0, neu);
      if (idx < 0)
	{
	  if (dump_file && lms_probe)
	    lms_dump (";; lvx cms:   RENREFUSE noidx-def insn=%u\n",
			  self);
	  ok = false;
	  break;
	}
      at.safe_push (idx);
      to.safe_push (neu);
    }

  if (ok)
    FOR_EACH_INSN_USE (ref, orig)
      {
	rtx *rloc = DF_REF_LOC (ref);
	rtx rreg = (rloc && *rloc && REG_P (*rloc)) ? *rloc
						    : DF_REF_REG (ref);
	unsigned r = (rreg && REG_P (rreg)) ? REGNO (rreg)
					    : DF_REF_REGNO (ref);
	lms_lrange_part *g;
	bool dly = false;
	int idx, neu, off = 0;

	if (r >= FIRST_PSEUDO_REGISTER)
	  continue;
	idx = lms_reg_index (PATTERN (orig), DF_REF_LOC (ref));
	g = lms_lrange_of (lr, self, idx, &dly, &off);
	if (!g)
	  {
	    /* An operand no live range claims.  With the read-modify-write
	       operand entered once, the only way here is a reference DF gave
	       no location for, which cannot be rewritten precisely.  */
	    if (dump_file && lms_probe)
	      lms_dump (";; lvx cms:   RENREFUSE norange-use insn=%u"
			    " slot=%d\n", self, idx);
	    ok = false;
	    break;
	  }
	neu = lms_lrange_reg (g, iter, dly);
	/* The read side of the flow record, recorded with the offset applied
	   just below so it names the component actually read.  */
	if (neu >= 0)
	  neu += off;
	if (apply && target != NULL && neu >= 0)
	  lms_flow_record (target, lms_flow_root_of (lr, g),
			       neu, MAX (g->nregs, 1), false, dly,
			       g->p2unroll);
	if (neu < 0 || neu == (int) r)
	  continue;
	if (trace)
	  lms_dump (";; lvx cms:     SUBST node=%d kind=%d insn=%u iter=%d"
			" U slot=%d dly=%d r%u p2=%d uf=%d -> r%d\n",
			lms_ufread_node, lms_ufread_kind, self, iter,
			idx, dly ? 1 : 0, r, g->p2unroll,
			g->use_first ? 1 : 0, neu);
	if (idx < 0)
	  {
	    if (dump_file && lms_probe)
	      lms_dump (";; lvx cms:   RENREFUSE noidx-use insn=%u\n",
			    self);
	    ok = false;
	    break;
	  }
	at.safe_push (idx);
	to.safe_push (neu);
      }

  /* ONE SLOT, ONE REGISTER.  DF reports a read-modify-write reference as both
     a definition and a use AT THE SAME LOCATION; it cannot take two names,
     and applying both would silently keep whichever came second.  Refusing is
     the honest answer and it is countable.  It should also be rare, because
     the normalisation puts an in-place update's read and write in one range
     where they agree unless that range expands.  */
  for (unsigned a = 0; a < at.length () && ok; a++)
    for (unsigned b = a + 1; b < at.length (); b++)
      if (at[a] == at[b] && to[a] != to[b])
	{
	  /* Counted apart from the recog refusal below, because the two
	     say different things: THIS is one RTL location that DF
	     reports as both a definition and a use -- an in-place
	     update -- being asked for two names, which only happens once
	     its range EXPANDS; recog refusing is the pattern rejecting a
	     register it was given.  */
	  if (dump_file && lms_probe)
	    lms_dump (";; lvx cms:   RENREFUSE rmw insn=%u slot=%d\n",
			  self, at[a]);
	  ok = false;
	  break;
	}

  if (ok)
    {
      rtx pat = PATTERN (target);

      for (unsigned a = 0; a < at.length (); a++)
	{
	  rtx *loc = lms_reg_at (&pat, at[a]);

	  if (!loc || !REG_P (*loc))
	    {
	      if (dump_file && lms_probe)
		lms_dump (";; lvx cms:   RENREFUSE noloc insn=%u slot=%d\n",
			      self, at[a]);
	      ok = false;
	      break;
	    }
	  validate_change (target, loc,
			   gen_rtx_REG (GET_MODE (*loc), to[a]), 1);
	  (*nsubst)++;
	}
    }

  /* Apply or cancel, the same trio as the value path: one piece of code for
     the dry run and the emission, so they cannot disagree.  */
  if (ok && num_validated_changes () > base)
    {
      ok = verify_changes (base);
      if (!ok && dump_file && lms_probe)
	{
	  int code = INSN_CODE (target);

	  lms_dump (";; lvx cms:   RENREFUSE recog insn=%u pat=%s subst=",
			self,
			(code >= 0 ? insn_data[code].name : "unrecognised"));
	  for (unsigned a = 0; a < at.length (); a++)
	    lms_dump ("%sslot%d->r%d", a ? "," : "", at[a], to[a]);

	  /* THE CONSTRAINT GROUP, NAMED.  A late `recog' decline is a
	     renaming rule the earlier phases did not know, so the report
	     has to say WHICH rule: for every operand, the register it
	     holds, the matching constraint it is under, and the register
	     this substitution would give it.  The slot is a positional
	     register index from lms_reg_index, not the match_operand
	     number, and the two do not agree (fmasf4 ties operand 3 to
	     0, *cmov ties operand 4), so the slot numbers alone cannot
	     name the tie.  */
	  /* EVERY OPERAND, INCLUDING THE SKIPPED ONES, WITH ITS RANGE.

	     The substitution list above shows only the operands that MOVED.
	     An operand is skipped when the name its range gives equals the
	     register it already holds (`neu == r'), and for a constraint group
	     that is exactly the interesting case: one member renamed, the
	     other pinned, the group split across two registers.  So the report
	     has to name, per DF reference, which live RANGE owns it and what
	     that range would give it -- which is the question the slot numbers
	     cannot answer.  */
	  {
	    df_ref r2;

	    lms_dump (" refs=");
	    FOR_EACH_INSN_DEF (r2, orig)
	      {
		int ix = lms_reg_index (PATTERN (orig), DF_REF_LOC (r2));
		int off2 = 0;
		lms_lrange_part *g2
		  = lms_lrange_of (lr, self, ix, NULL, &off2);
		int nm2 = g2 ? lms_lrange_reg (g2, iter, false) : -1;

		lms_dump ("D%d:r%u", ix, DF_REF_REGNO (r2));
		if (g2)
		  {
		    int k2 = -1;

		    for (unsigned z = 0; z < lr.length (); z++)
		      if (lr[z] == g2)
			k2 = (int) z;
		    lms_dump ("[lr%d root%d p2=%d uf=%d ren=%d ->r%d]", k2,
				  k2 >= 0 ? lms_lrange_root (lr, k2) : -1,
				  g2->p2unroll, g2->use_first ? 1 : 0,
				  g2->renamed ? 1 : 0,
				  nm2 >= 0 ? nm2 + off2 : -1);
		  }
		else
		  lms_dump ("[norange]");
		lms_dump (" ");
	      }
	    FOR_EACH_INSN_USE (r2, orig)
	      {
		int ix = lms_reg_index (PATTERN (orig), DF_REF_LOC (r2));
		int off2 = 0;
		bool dly2 = false;
		lms_lrange_part *g2
		  = lms_lrange_of (lr, self, ix, &dly2, &off2);
		int nm2 = g2 ? lms_lrange_reg (g2, iter, dly2) : -1;

		lms_dump ("U%d:r%u", ix, DF_REF_REGNO (r2));
		if (g2)
		  {
		    int k2 = -1;

		    for (unsigned z = 0; z < lr.length (); z++)
		      if (lr[z] == g2)
			k2 = (int) z;
		    lms_dump ("[lr%d root%d p2=%d uf=%d ren=%d dly=%d"
				  " ->r%d]", k2,
				  k2 >= 0 ? lms_lrange_root (lr, k2) : -1,
				  g2->p2unroll, g2->use_first ? 1 : 0,
				  g2->renamed ? 1 : 0, dly2 ? 1 : 0,
				  nm2 >= 0 ? nm2 + off2 : -1);
		  }
		else
		  lms_dump ("[norange]");
		lms_dump (" ");
	      }
	  }

	  if (code >= 0)
	    {
	      /* The STATIC constraints, not the chosen alternative: the
		 substitution is what made `constrain_operands' fail, so
		 asking it again answers nothing.  A `0' here is the matching
		 constraint, and the operand it names must hold the same
		 register.  */
	      extract_insn (target);
	      lms_dump (" ops=");
	      for (int o = 0; o < recog_data.n_operands; o++)
		{
		  rtx x = *recog_data.operand_loc[o];

		  lms_dump ("%so%d:", o ? " " : "", o);
		  if (x && REG_P (x))
		    lms_dump ("r%u", REGNO (x));
		  else
		    lms_dump ("-");
		  lms_dump ("\"%s\"",
				recog_data.constraints[o]
				? recog_data.constraints[o] : "");
		}
	    }
	  lms_dump ("\n");
	}
      if (ok && apply)
	{
	  confirm_change_group ();
	  return true;
	}
    }
  cancel_changes (base);
  return ok;
}

/* Every slot, dry-run, over the ranges.  */

bool
lms_rename_lr_dryrun (const auto_vec<rtx_insn *> &seq,
			  const auto_vec<lms_slot> &slots,
			  const auto_vec<lms_lrange_part *> &lr,
			  int *subst_out, int *fail_out,
			  auto_vec<int> *refused)
{
  int subst = 0, fail = 0;

  if (refused)
    refused->truncate (0);
  for (unsigned q = 0; q < slots.length (); q++)
    {
      int n = 0;
      unsigned i = (unsigned) slots[q].insn;

      if (i >= seq.length ())
	continue;
      if (!lms_rename_lr_insn_p (seq[i], seq[i], i, slots[q].iter, lr,
				     &n, false))
	{
	  fail++;
	  if (refused && !refused->contains ((int) i))
	    refused->safe_push ((int) i);
	  if (fail <= 2)
	    {
	      int code = INSN_CODE (seq[i]);
	      int n2 = 0;

	      lms_dump (";; lvx cms:   lrrename refused insn=%u iter=%d"
			    " uid=%u subst=%d pattern=%s\n", i, slots[q].iter,
			    INSN_UID (seq[i]), n,
			    code >= 0 ? get_insn_name (code) : "?");
	      /* Trace every reference.  A refusal count says only that
		 something was rejected; which reference took which name is
		 what says WHY.  */
	      lms_rename_lr_insn_p (seq[i], seq[i], i, slots[q].iter, lr,
					&n2, false, true);
	    }
	}
      subst += n;
    }

  *subst_out = subst;
  *fail_out = fail;
  return fail == 0;
}

/* Every slot, dry-run.  Reports how many instances needed a substitution and
   how many of those the target would refuse.  */

bool
lms_rename_dryrun (const auto_vec<rtx_insn *> &seq,
		       const auto_vec<lms_arc> &arcs,
		       const auto_vec<lms_slot> &slots,
		       const auto_vec<int> &insn2cls,
		       const auto_vec<int> &cregno,
		       const auto_vec<int> &anode_value,
		       const auto_vec<int> &anode_name,
		       const auto_vec<int> &anode_regno,
		       int *subst_out, int *fail_out,
		       auto_vec<int> *refused)
{
  int subst = 0, fail = 0;

  if (refused)
    refused->truncate (0);
  for (unsigned q = 0; q < slots.length (); q++)
    {
      int n = 0;
      unsigned i = (unsigned) slots[q].insn;
      if (i >= seq.length ())
	continue;
      if (!lms_rename_insn_p (seq[i], slots[q].iter, arcs, insn2cls,
				  cregno, anode_value, anode_name,
				  anode_regno, i, &n, false))
	{
	  fail++;
	  if (refused && !refused->contains ((int) i))
	    refused->safe_push ((int) i);
	  /* WHICH insn and WHICH instance, bounded.  A refusal count cannot be
	     acted on: the decision is whether to decline the loop or to fix
	     the substitution, and that needs the pattern.  */
	  if (fail <= 3)
	    {
	      int code = INSN_CODE (seq[i]);
	      lms_dump (";; lvx cms:   rename refused insn=%u iter=%d"
			    " uid=%u subst=%d pattern=%s\n", i, slots[q].iter,
			    INSN_UID (seq[i]), n,
			    code >= 0 ? get_insn_name (code) : "?");
	    }
	}
      subst += n;
    }

  *subst_out = subst;
  *fail_out = fail;
  return fail == 0;
}

/* VERIFY THE MASTER SCHEDULE'S DATAFLOW, over the recorded slots.

   The plan counts slots and the rename map assigns registers, and neither
   answers the question emission actually depends on: does every instance
   READ a value some earlier instance WROTE, along the path that reaches it?
   A pipeline can be correctly counted, correctly coloured, and still deliver
   an instance whose operand was never produced on the path taken -- which is
   a wrong answer, not a crash, and so the kind of defect that only running
   the program would otherwise find.

   THREE PATHS REACH AN INSTRUCTION, and each is checked as its own linear
   order:

     - the prologue then the kernel's first trip,
     - the prologue, the kernel, and the main epilogue,
     - the prologue, the kernel, and one early-exit epilogue.

   For a RAW arc from producer P to consumer C at distance OMEGA, consumer
   instance L reads what producer instance L - OMEGA wrote.  That instance
   must appear EARLIER on the path, or be absent because it belongs to an
   iteration before the loop began -- L - OMEGA < 0 -- which is the live-in
   case and is exactly what USE_FIRST pins to the preheader's register.
   Anything else is a read of an undefined register.

   The kernel is CYCLIC, so "earlier" there is not position in the slot list:
   a kernel instance may legitimately read what the PREVIOUS trip's instance
   wrote.  So a kernel consumer is satisfied by a producer anywhere in the
   kernel when OMEGA >= 1, and only by an earlier position when OMEGA == 0.
   Getting that wrong in the strict direction would report every
   loop-carried value as a violation.  */

bool
lms_verify_slots (const auto_vec<rtx_insn *> &seq,
		      const auto_vec<lms_arc> &arcs,
		      const auto_vec<lms_slot> &slots,
		      const auto_vec<lms_node> &nodes,
		      int *undef_out, int *order_out, int *paths_out)
{
  int undef = 0, order = 0, paths = 0;

  *undef_out = *order_out = *paths_out = 0;

  /* One path per epilogue, plus the bare kernel path.  Each is the prologue
     and kernel slots in walk order followed by that epilogue's slots.  */
  for (unsigned ep = 0; ep <= nodes.length (); ep++)
    {
      /* EP == length  is the path that stays in the kernel.  */
      bool bare = (ep == nodes.length ());
      if (!bare && nodes[ep].kind != LMS_NODE_EPILOGUE)
	continue;
      paths++;

      /* Position of each (insn, iter) on this path, and -1 for absent.  The
	 iteration range is bounded by the slots themselves.  */
      int maxiter = 0;
      for (unsigned q = 0; q < slots.length (); q++)
	if (slots[q].iter > maxiter)
	  maxiter = slots[q].iter;

      auto_vec<int> pos, inkernel;
      pos.safe_grow_cleared (seq.length () * (maxiter + 1));
      inkernel.safe_grow_cleared (seq.length () * (maxiter + 1));
      for (unsigned t = 0; t < pos.length (); t++)
	pos[t] = -1;

      /* A PATH LEAVES THE WALK AT ITS EXIT.  On an epilogue path the main
	 walk's slots after the exit are not executed, and entering them would
	 let a drain copy of an instance overwrite the position of the copy
	 that is on the path, so that a producer appears to come AFTER its
	 consumer.  */
      int at = 0;
      for (unsigned q = 0; q < slots.length (); q++)
	{
	  int nd = slots[q].node;
	  bool is_ep = (nd >= 0 && nd < (int) nodes.length ()
			&& nodes[nd].kind == LMS_NODE_EPILOGUE);
	  if (is_ep && (bare || nd != (int) ep))
	    continue;
	  if (!is_ep && !bare)
	    {
	      /* Past the exit this path takes?  Then it is not on this path.
		 Walk order is (date, iteration, insn).  */
	      int xd = nodes[ep].exit_date, xl = nodes[ep].exit_iter;
	      int xi = nodes[ep].exit_insn;
	      if (slots[q].date > xd
		  || (slots[q].date == xd
		      && (slots[q].iter > xl
			  || (slots[q].iter == xl && slots[q].insn > xi))))
		continue;
	    }
	  int t = slots[q].insn * (maxiter + 1) + slots[q].iter;
	  pos[t] = at++;
	  if (nd >= 0 && nd < (int) nodes.length ()
	      && nodes[nd].kind == LMS_NODE_KERNEL)
	    inkernel[t] = 1;
	}

      for (unsigned q = 0; q < slots.length (); q++)
	{
	  int nd = slots[q].node;
	  bool is_ep = (nd >= 0 && nd < (int) nodes.length ()
			&& nodes[nd].kind == LMS_NODE_EPILOGUE);
	  if (is_ep && (bare || nd != (int) ep))
	    continue;
	  if (!is_ep && !bare)
	    {
	      int xd = nodes[ep].exit_date, xl = nodes[ep].exit_iter;
	      int xi = nodes[ep].exit_insn;
	      if (slots[q].date > xd
		  || (slots[q].date == xd
		      && (slots[q].iter > xl
			  || (slots[q].iter == xl && slots[q].insn > xi))))
		continue;
	    }

	  int ct = slots[q].insn * (maxiter + 1) + slots[q].iter;
	  for (unsigned a = 0; a < arcs.length (); a++)
	    {
	      if (arcs[a].kind != LVX_ARC_REG_RAW
		  || (int) arcs[a].dst != slots[q].insn)
		continue;
	      int pi = (int) arcs[a].src;
	      int pl = slots[q].iter - (int) arcs[a].omega;
	      if (pl < 0)
		continue;		/* live-in: the preheader wrote it */
	      if (pl > maxiter)
		continue;		/* no such instance in the walk */
	      int pt = pi * (maxiter + 1) + pl;
	      if (pos[pt] < 0)
		{
		  undef++;
		  continue;
		}
	      /* Order, with the kernel's cyclicity allowed for: a
		 loop-carried read inside the kernel is satisfied by the
		 previous trip.  */
	      if (pos[pt] >= pos[ct]
		  && !(arcs[a].omega >= 1 && inkernel[pt] && inkernel[ct]))
		{
		  order++;
		  if (order <= 3)
		    lms_dump (";; lvx cms:   slot order path=%u"
				  " cons=%d@%d/pos%d prod=%d@%d/pos%d"
				  " omega=%u kcons=%d kprod=%d\n", ep,
				  slots[q].insn, slots[q].iter, pos[ct],
				  pi, pl, pos[pt], arcs[a].omega,
				  inkernel[ct], inkernel[pt]);
		}
	    }
	}
    }

  *undef_out = undef;
  *order_out = order;
  *paths_out = paths;
  return undef == 0 && order == 0;
}
