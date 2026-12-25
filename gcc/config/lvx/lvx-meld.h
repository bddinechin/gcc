/* Meld scheduling for LVX: the latency a scheduling region inherits from the
   region that ran before it.
   Copyright (C) 2026 Free Software Foundation, Inc.

   This file is part of GCC.

   GCC is free software; you can redistribute it and/or modify it under the
   terms of the GNU General Public License as published by the Free Software
   Foundation; either version 3, or (at your option) any later version.

   GCC is distributed in the hope that it will be useful, but WITHOUT ANY
   WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
   FOR A PARTICULAR PURPOSE.  See the GNU General Public License for more
   details.

   You should have received a copy of the GNU General Public License along
   with GCC; see the file COPYING3.  If not see
   <http://www.gnu.org/licenses/>.  */

#ifndef GCC_LVX_MELD_H
#define GCC_LVX_MELD_H

/* MELD SCHEDULING, AFTER ABRAHAM, KATHAIL AND DEITRICH (IJPP 1998).

   A scheduler that forms regions and schedules each independently assumes
   every live-in is READY when the region is entered.  That is false whenever
   the preceding region left a long-latency result in flight: the consumer
   placed in the new region's first cycle waits for it.  LVX interlocks, so
   this is stalls rather than wrong code, and the remedy is to propagate a
   scheduled region's latency constraints to the boundaries of the regions
   that follow it.

   THIS IS NOT A PIPELINER FACILITY.  The software pipeliner is its first
   producer -- a drain's live-ins are what the iterations still in flight have
   not delivered -- but nothing here knows what a drain is.  Any producer that
   can say "on entry to this block, register R is owed W more cycles" can use
   it: a superblock whose predecessor was scheduled separately, an EBB
   boundary, a region the pipeliner never saw.  That is why it is a target
   module and not a module of LMS, and why the interface below is two
   functions and a block.

   HOW IT WORKS.  A producer calls lvx_meld_record for each block it has a
   residual for.  Nothing is emitted then: the records are held until
   lvx_meld_materialise runs, which is deliberate and is the second bug this
   module exists to prevent -- the anchor is a pass-through DEFINITION of each
   register it names, so a producer still in the middle of its own emission
   reads it as a definition and reconciles against it, which cost TSVC_2 56
   real instructions it did not need.  An artefact for the scheduler must not
   exist while the code is still being built.

   Then: lvx_meld_materialise emits one anchor at the head of each recorded
   block, lvx_meld_price_dependences prices the dependences leaving each
   anchor once per scheduling region, and lvx_meld_drop_carriers deletes them
   all the moment scheduling is over.  Nothing downstream ever sees one.  */

/* Say that on entry to BB, each REGS[i] is owed WAITS[i] more cycles than a
   region-local scheduler would assume.  Residuals must already have the
   anchor's own cycle taken off them (see LMS_MELD_ANCHOR_CYCLES); a
   non-positive one is not worth an anchor and is the producer's to drop.
   Recorded, not emitted -- see above.  */
extern void lvx_meld_record (basic_block bb, const vec<int> &regs,
			     const vec<int> &waits);

/* Emit the anchors for everything recorded since the last reset, each at the
   head of its block and ahead of that block's first real insn.  Call once,
   after every producer has finished emitting.  */
extern void lvx_meld_materialise (void);

/* Is INSN one of our anchors?  */
extern bool lvx_meld_carrier_p (rtx_insn *insn);

/* Write the residual onto every dependence leaving an anchor in [HEAD, TAIL],
   which is TARGET_SCHED_DEPENDENCIES_EVALUATION_HOOK's job.  */
extern void lvx_meld_price_dependences (rtx_insn *head, rtx_insn *tail);

/* Delete every anchor still in the insn stream, handing on the bundle mark of
   any that holds one.  Call once scheduling is over.  */
extern void lvx_meld_drop_carriers (void);

/* Forget every record, for the next function.  */
extern void lvx_meld_reset (void);

#endif /* GCC_LVX_MELD_H */
