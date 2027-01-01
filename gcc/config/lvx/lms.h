/* Late Modulo Scheduling for LVX: the framework/engine interface.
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

/* LMS is the framework -- loop admission, the dependence graph, the bounds,
   the relaxations, the resource model, acceptance, live ranges, register
   allocation and pipeline construction.  An ENGINE is the part that chooses
   dates at a given initiation interval: CMS -- convergent modulo scheduling,
   an unwinding constructor steered by Squeaky Wheel Optimization -- SMS, and
   RCMS, a time-indexed integer program.

   This header is what an engine may see of the framework, and what the
   framework sees of an engine.  Everything here is deliberately small: a
   rule that is about the PROGRAM belongs in LMS and arrives as an arc or an
   acceptance refusal, so no engine has to know it exists.  */

#ifndef GCC_LMS_H
#define GCC_LMS_H

/* ONE PREFIX A CYCLE HOLDS, AND HOW MANY OPS ARE UNDER IT.
   The GUARD, MASKS and MASKM prefixes are BCU syllables that several ops in
   one bundle share when their condition (or mask register and lanetodo) is
   the same, so a cycle's BCU cost from prefixes is the number of DISTINCT
   prefixes among its ops, not the number of prefixed ops.  WHEN is the op's
   date in the single-iteration frame -- see lms_resources_add_prefix for
   why two instances of one prefix are one prefix only in one cycle of one
   iteration.  KEY is NULL_RTX for an empty entry.  */
struct lms_prefix
{
  rtx key;
  int when;
  int lanetodo;
  unsigned char kind;		/* enum lvx_bcu_kind */
  unsigned short count;
};

/* Distinct prefixes one row remembers.  The BCU has two slots, so a row with
   more is already infeasible; the table only has to be large enough that the
   rolling MRT's transient overflows stay exact.  Beyond it a prefix is
   charged without being remembered (prefix_extra), which is conservative.  */
#define LMS_NPREFIX 8

/* The WHEN that says "do not share": a demand summed over a whole body has
   no cycle for a prefix to be shared within.  */
#define LMS_NO_DATE INT_MIN

/* WHAT A TAKEN BRANCH COSTS BEFORE ITS TARGET ISSUES.  A drain does not begin
   at the cycle of the exit that enters it; the branch has to be delivered
   first, which the ISA puts at two cycles (`minTaken').  Used only to shorten
   the residual latency a drain inherits, so an error here costs a little
   over- or under-delay in the drain's first cycle and never correctness --
   the machine interlocks.  */
#define LMS_TAKEN_BRANCH_CYCLES 2

/* THE MELD ANCHOR'S OWN CYCLE, which is one cycle of that same bubble.  The
   anchor (lvx.md's `lvx_dangle') reserves a WHOLE bundle so that SCHED2 puts
   no real instruction in the drain's first scheduled cycle -- and that costs
   nothing, because the anchor is of length zero, so the bundle it occupies
   emits no syllables and the cycle it stands for is one the taken branch had
   already lost.  A TINY reservation instead would take one of the four
   ALU-class slots of a bundle that IS emitted, which is a real loss and never
   a gain.  Residuals are measured from the anchor's cycle, so this comes off
   them too: see lms_drain_wait_report.  */
#define LMS_MELD_ANCHOR_CYCLES 1

struct lvx_sched_resources
{
  const char *message;
  /* Instructions, counted two ways.  INSN_COUNT is rtl insns, which is what a
     loop-size cutoff means; NINSNS_COUNT is the instructions they issue, which
     is larger wherever a composite issue class covers several and is what the
     issue rate bounds.  */
  unsigned insn_count;
  unsigned ninsns_count;
  /* One accumulated demand per resource column of lvx_issue_table, named after
     the column.  The columns, their availabilities and this list all come from
     the generated lvx-issue-table.inc, so there is no list to maintain here.  */
#define LVX_SCHED_RESOURCE_FIELD(R) unsigned R##_count;
  LVX_ISSUE_RESOURCES (LVX_SCHED_RESOURCE_FIELD)
#undef LVX_SCHED_RESOURCE_FIELD
  /* The prefixes this row holds, so that an op under one already present
     costs no BCU; and the prefixed ops charged without an entry -- the
     table was full, or the add had no date.  Only LMS fills these
     (lms_resources_add); lvx_sched_resources_add leaves them zero.  */
  struct lms_prefix prefix[LMS_NPREFIX];
  unsigned prefix_extra;
};

/* One arc of the LMS dependence graph: a dependence from SRC to DST with
   latency THETA and iteration distance OMEGA, so the constraint it imposes on a
   modulo schedule at initiation interval II is

     date (DST) - date (SRC)  >=  THETA - OMEGA * II

   The graph is over the loop body ONCE -- one node per instruction -- with the
   distance carried explicitly here.  That is deliberately not the two-copy form
   of kvx-unfold.cc: a graph over a straightened pair of copies can represent
   neither a circuit (so its RecMII has to be recovered by tracing a spanning
   tree) nor a distance above one (so those dependences vanish rather than being
   approximated).    */

/* Where an arc came from.  Carried so that the circuit which sets RecMII can
   be named rather than merely measured: a recurrence through a register RAW
   chain is the program's own arithmetic and nothing but algebra will shorten
   it, whereas one through a memory arc or a control arc may be an artefact of
   what the compiler could not prove, and is then worth attacking.  The order
   is the order the builder creates them in.  */

enum lms_arc_kind
{
  LVX_ARC_REG_RAW,	/* register true dependence; the only latency-bearing kind */
  LVX_ARC_REG_WAR,	/* register anti, kept only where renaming cannot remove it */
  LVX_ARC_REG_WAW,	/* register output, same  */
  LVX_ARC_MEM_INTRA,	/* memory dependence inside one iteration */
  LVX_ARC_MEM_CROSS,	/* memory dependence across the back edge, omega = safelen */
  LVX_ARC_CTRL_ORDER,	/* one branch precedes the next in the iteration */
  LVX_ARC_CTRL_STORE,	/* a branch precedes a store or volatile reference */
  LVX_ARC_CTRL_LIVEOUT,	/* a branch precedes a def live out on its exit edge */
  LVX_ARC_CTRL_BACKEDGE,	/* the last branch precedes the first, omega = 1 */
  LVX_ARC_REG_RELAX	/* a relaxed read within LMS_MAX_OVERLAP of its induction */
};

struct lms_arc
{
  unsigned src;
  unsigned dst;
  HOST_WIDE_INT theta;
  HOST_WIDE_INT omega;
  enum lms_arc_kind kind;
  /* For a REG_RAW arc: WHICH operand of the consumer reads the value, as an
     index into a deterministic sub-rtx walk of its pattern.  -1 otherwise.

     A register number is not a key: register allocation maps many values
     onto one hard register, so one instruction can mention the same regno
     for two different classes -- `fixedd.rz r0 = r0', an instruction reading
     two classes both in r0, or `sd $r3[$r6] = ..' where r3 is both a renamed
     value's original and an index belonging to something else.  A rename
     rewrite keyed on the number would put the wrong register in.

     DF knows exactly which reference is which -- DF_REF_LOC points at the
     rtx inside the pattern -- and the arc builder is already walking those
     refs when it decides the producer.  Recording the position there turns
     "every REG with this number" into "this operand", and the ambiguity
     cannot arise.

     An INDEX rather than the pointer, because the rewrite runs on a COPY of
     the instruction: a pointer into the original addresses nothing in the
     copy, while the traversal order is structural and identical in both.  */
  int useidx;
};

/* The BCU prefix kinds that share a bundle's two BCU syllables.  Tagging each
   occupied slot with its kind keeps a MASKS mask keyed on $rN from aliasing a
   GUARD condition, or a MASKM byte-enable, on the same register: a slot is
   shared only when kind, lanetodo and the key register all match.  */
enum lvx_bcu_kind { BCU_PLAIN, BCU_GUARD, BCU_MASKS, BCU_MASKM };

/* A memory reference's address as an affine function of the iteration number,
   SYM + OFF + STEP * k over SIZE bytes.  */
struct lvx_mem_iv
{
  rtx sym;
  HOST_WIDE_INT off;
  HOST_WIDE_INT step;
  HOST_WIDE_INT size;
  bool valid;
  /* WHY an invalid one is invalid, so the unfold can tell a reference it could
     reach by another route from one it cannot reach at all.  ADDR_CODE carries
     the address's RTL code in the NOT_REG_PLUS_CONST case, which is the one
     that decides whether a per-copy base-register adjustment would cover it.  */
  enum lvx_mem_iv_why {
    MEM_IV_OK,
    MEM_IV_NO_MEM,		/* no MEM in the pattern at all */
    MEM_IV_TWO_MEMS,		/* two, so neither is THE reference */
    MEM_IV_SIZE_UNKNOWN,	/* MEM_SIZE absent or not a constant */
    MEM_IV_ADDR_SHAPE,		/* address is not reg + const */
    MEM_IV_BASE_NOT_IV		/* the base register's defs are not increments */
  } why;
  int addr_code;
};

/* The framework, as an engine sees it.  */

extern const char *
lms_accept_p (const auto_vec<rtx_insn *> &seq,
		  const auto_vec<lms_arc> &arcs,
		  int ii, const auto_vec<int> &sigma, bitmap livein,
		  auto_vec<int> *blame, auto_vec<int> *culprit);

extern bool
lms_bounds (class loop *loop, basic_block *body,
		const auto_vec<rtx_insn *> &seq,
		const auto_vec<lms_arc> &arcs,
		const auto_vec<int> &height, int *pm, int *pr, int *pk,
		auto_vec<int> *crit = NULL);

extern int
lms_dates_in_window (const auto_vec<rtx_insn *> &seq,
			 const auto_vec<lms_arc> &arcs,
			 const auto_vec<int> &dates,
			 const auto_vec<int> &tosink,
			 int ii, int *first_out, int *makespan_out,
			 int *empty_out, auto_vec<int> *estart_out = NULL,
			 auto_vec<int> *lstart_out = NULL,
			 int makespan_floor = 0);

extern void ATTRIBUTE_PRINTF_1
lms_dump (const char *fmt, ...);

extern int
lms_latency (rtx_insn *insn);

/* How many hard registers the value INSN defines occupies -- 1, 2 or 4 -- and
   1 for an instruction with no single register destination.  The one spelling
   every pressure and expansion count multiplies by.  */
extern int
lms_def_nregs (rtx_insn *insn);

extern enum lms_network_result
lms_mcrl_dates (const auto_vec<rtx_insn *> &seq,
		    const auto_vec<lms_arc> &arcs,
		    const auto_vec<int> &estart,
		    const auto_vec<int> &lstart,
		    int ii, auto_vec<int> &dates,
		    HOST_WIDE_INT *cost_out, unsigned *nn_out,
		    unsigned *ne_out, bool *binding_out = NULL);

extern unsigned
lms_mrt_trial (auto_vec<struct lvx_sched_resources> &mrt,
		   const auto_vec<int> &mrow, const auto_vec<int> &mwhen,
		   rtx_insn *insn, unsigned i, int row, int when);

extern unsigned
lms_mrt_violations (const auto_vec<struct lvx_sched_resources> &mrt);

/* THE CRITICAL PATH LENGTH: max over i of ASAP (i) + p_i, the
   LATENCY-INCLUSIVE figure ALAP is taken against.  Reported as `cpl='.

   NOT A MAKESPAN, which is why it is not called one: a makespan is a schedule
   LENGTH, here lms_sigma_span's `spanlat + 1', and it is reported under that
   name.  This used to be lms_makespan and the two were confused in the
   dumps, in a dump message, and in a census that had to be withdrawn.  */
extern int
lms_critical_path (const auto_vec<rtx_insn *> &seq, const auto_vec<int> &asap);

extern void
lms_path_metrics (const auto_vec<rtx_insn *> &seq,
		      const auto_vec<lms_arc> &arcs,
		      const auto_vec<int> &asap,
		      auto_vec<int> &tosink, auto_vec<int> &slack);

/* WHEN is the insn's date in the single-iteration frame, the key under which
   its GUARD/MASKS/MASKM prefix is shared with the row's other ops; the
   default shares nothing.  */
extern void
lms_resources_add (struct lvx_sched_resources *resources, rtx_insn *insn,
		       int when = LMS_NO_DATE);

extern void
lms_resources_sub (struct lvx_sched_resources *resources, rtx_insn *insn,
		       int when = LMS_NO_DATE);

extern int
lms_sigma_span (const auto_vec<int> &sigma);

extern bool
lms_slot_fits_p (const struct lvx_sched_resources *slot, rtx_insn *insn,
		     int when = LMS_NO_DATE);

extern const char *lms_verify (const auto_vec<rtx_insn *> &,
				   const auto_vec<lms_arc> &, int,
				   const auto_vec<int> &);

/* THE PROBLEM ONE ENGINE IS ASKED TO SCHEDULE.

   Everything an engine needs about the loop, and nothing about how to search:
   the body in chain order, the arcs with their (theta, omega), the
   intra-iteration dependence depth, the circuit that set RecMII, the
   registers live into the header, and the unwinding budget Delta.  An
   engine's own knobs are its own options, read where it reads them.  */

struct lms_problem
{
  const auto_vec<rtx_insn *> *seq;
  const auto_vec<lms_arc> *arcs;
  const auto_vec<int> *height;
  const auto_vec<int> *crit;
  bitmap livein;
  int delta;
  int lower;			/* max (RecMII, ResMII), the bound the ladder starts from */
  /* Per operation: its destination is live on the loop's exit edge, so its
     register is held to the end of the schedule.  The same
     test MaxLive uses.  */
  const auto_vec<bool> *exitlive;
  /* The registers the loop's own values may use: 64 minus the fixed ones,
     the call-saved ones the function never touches, and those live THROUGH
     the loop (live into the header, never defined in the body).  What an
     in-solver pressure bound at "the real pool" is measured against.  */
  int pool;
};

/* AN ENGINE, WHICH IS ASKED FOR A SCHEDULE AT A GIVEN II AND NOTHING ELSE.

   Two phases, because the ordering an engine computes is a property of the
   LOOP and not of the period: SMS's cost argument is that the nodes are
   ordered once however many initiation intervals are tried, and CMS has its
   own per-loop work (the path metrics) that would otherwise be redone at
   every II.  PREPARE returns an opaque state, SCHEDULE_AT_II is called once
   per candidate interval, FINISH releases it.

   SCHEDULE_AT_II returns true with SIGMA filled, having already satisfied
   lms_accept_p; on failure it leaves WHY naming the last obstacle.  Any
   search of its own -- CMS's Squeaky Wheel passes and its two MCRL arms, an
   integer program's branch and bound -- happens inside it, so that two
   engines asked for the same II differ in one thing only.  PASSES accumulates
   whatever the engine wants to report as work done.  */

struct lms_engine
{
  const char *name;
  void *(*prepare) (const struct lms_problem *);
  bool (*schedule_at_ii) (void *state, int ii, auto_vec<int> &sigma,
			  const char **why, int *passes);
  void (*finish) (void *state);
};

/* The engines.  */

extern const struct lms_engine lms_cms_engine;
extern const struct lms_engine lms_sms_engine;
extern const struct lms_engine lms_rcms_engine;

extern bool
lms_cms_swo_at_ii (const auto_vec<rtx_insn *> &seq,
		   const auto_vec<lms_arc> &arcs,
		   const auto_vec<int> &height,
		   int ii, int delta, auto_vec<int> &sigma,
		   int budget, int *passes, const char **last_bad,
		   int pin, int mcrl_release = -1,
		   bitmap livein = NULL,
		   const auto_vec<int> *crit = NULL);

/* Helpers the framework shares with the rest of the back end.  */

extern int
lvx_arc_latency (rtx_insn *prod, rtx_insn *cons, enum reg_note dep_type);

extern bool
lvx_doloop_end_p (rtx_insn *insn);

extern bool
lvx_fp_insn_p (rtx_insn *insn);

extern rtx
lvx_hwloop_pattern_reg (rtx_insn *insn);

extern bool
lvx_hwloop_relink (rtx_insn *loopdo, rtx_insn *closing, basic_block before,
		   basic_block entry, basic_block exit_bb, long kernel_bytes);

extern void
lvx_hwloop_unmap_end (rtx_insn *closing);

extern bool
lvx_insn_defs_regno_p (rtx_insn *insn, unsigned regno, bool *partial = NULL);

extern bool
lvx_insn_dest_earlyclobber_p (rtx_insn *insn);

extern bool
lvx_insn_has_tied_operand_p (rtx_insn *insn);

extern bool
lvx_insns_may_alias_p (rtx_insn *insn1, rtx_insn *insn2);

extern bool
lvx_load_class_p (enum attr_type type);

extern bool
lvx_loop_has_doloop_p (class loop *loop);

extern bool
lvx_masked_prefix (rtx_insn *insn, enum lvx_bcu_kind *kind, rtx *mask,
		   int *lanetodo);

extern bool
lvx_mem_read_insn_p (rtx_insn *insn);

extern bool
lvx_mem_write_insn_p (rtx_insn *insn);

extern bool
lvx_mems_disjoint_p (const vec<rtx_insn *> &seq, unsigned p, unsigned q);

extern int
lvx_sched_issue_rate (void);

extern void
lvx_sched_resources_add (struct lvx_sched_resources *resources, rtx_insn *insn);

/* Slot K of the frame area the pipeliner may park live-through registers in,
   as a memory reference.  Lives in lvx.cc because only that file sees
   lvx_frame_info.  */
extern rtx
lms_borrow_slot_mem (int k);

/* ResMII for a body unrolled U times: the max over counters of
   ceil(U * demand / availability), and -- where BIND_OUT is given -- the name
   of the counter that attains it, which is the resource to relieve.  One
   spelling of the scaled ceiling AND of the argmax, so a caller cannot reach
   a different answer about which resource is tight than about how tight it
   is.  BIND_OUT is a string literal or "none"; the caller does not own it.  */
extern unsigned
lvx_sched_resources_full_bundles_at (const struct lvx_sched_resources *r,
				     unsigned u, const char **bind_out);

/* The same at U = 1, which is what every caller but the unroll analysis
   wants.  */
extern unsigned
lvx_sched_resources_full_bundles (struct lvx_sched_resources *resources);

extern bool
lvx_speculatable_p (rtx_insn *insn);

extern rtx
lvx_split_plus_const (rtx x, HOST_WIDE_INT *c);

extern void
lms_flow_record (rtx_insn *insn, int root, int reg, int nregs, bool is_def,
		     bool dly, int p2);

extern void
lms_group_tag (rtx_insn *after, int node, int date, int key);
/* The (node, date) tag of an emitted insn, 0 when untagged -- what
   lms_own_blocks turns into bundles, read back by the counted-exit
   placement.  */
extern int
lms_group_of_uid (int uid);
/* Every insn the pipeliner emitted, and whether a block holds one -- what
   keeps the inner-loop renamer out of pipelined code.  */
extern void
lms_mark_pipelined (rtx_insn *insn);
extern bool
lms_pipelined_bb_p (basic_block bb);

/* THE BUNDLE CARRIER, as the reorg drives it: mark the owned blocks and
   put TImode on each bundle's first insn; check the plan against those
   bundles; copy the plan's dates into the annotation table; free it all.  */
extern bool
lms_own_blocks (void);
extern void
lms_verify_bundles (void);
extern void
lms_seed_dates (short *cycle, int max_uid);

/* Re-derive the bundle marks from the group table, after anything that can
   delete an insn: the mark lives ON an insn, so deleting the first insn of a
   bundle merges that bundle into the one before it.  */
extern void
lms_remark_bundles (void);

extern void
lms_bundles_free (void);

/* The framework, as the back end sees it.  */

extern void lms_probe_ddg (struct ddg *, int);

extern void
lms_dump_cfg (const char *when);

extern int
lms_load_latency_delta (rtx_insn *insn);

extern void
lms_pipeline_loops (void);

extern void
lms_restore_preheaders (void);

#endif /* GCC_LMS_H */
