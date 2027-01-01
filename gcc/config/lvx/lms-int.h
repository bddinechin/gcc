/* Late Modulo Scheduling: the framework's internal interface.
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

/* What the framework's translation units share and the back end does not
   see: the plan's structures, the per-loop context the driver's phases
   work on, and the functions and state the unfold and the framework
   exchange.  Included by lms.cc and lms-unfold.cc after lms.h.  */

#ifndef GCC_LMS_INT_H
#define GCC_LMS_INT_H

/* Whether the loop being scheduled is mapped to a hardware loop; set by the
   bounds phase, cleared by lms_hwloop_scope below.  Defined in lms.cc.  */
extern bool lms_loop_is_hwloop;

/* ONE SLOT OF THE MASTER SCHEDULE, and the node it is emitted into.

   The master schedule is the whole pipeline laid out flat: every instance of
   every instruction at its own date, walked in (date, iteration, order).
   Recording it is what lets the plan's counts and the emission's placement be
   the SAME walk, rather than two walks that merely happen to agree.  */

struct lms_slot
{
  int insn;			/* index into SEQ */
  int iter;			/* which iteration's instance */
  int date;			/* master-schedule cycle, origin at zero */
  int node;			/* index into the node list */
};

enum lms_nodekind
{
  LMS_NODE_PROLOGUE,
  LMS_NODE_KERNEL,
  LMS_NODE_EPILOGUE
};

/* A BLOCK THE PIPELINE NEEDS.  The prologue stages and the kernel come out of
   the walk up to ITER_SLOT; the epilogues come from the exits found in it --
   one per non-chosen jump instance, plus the main one that ITER_SLOT itself
   falls into.  EXIT_DATE and EXIT_ITER name the instance whose exit enters an
   epilogue, which is what decides WHICH iterations that epilogue drains.  */

struct lms_node
{
  enum lms_nodekind kind;
  int stage;
  int exit_date, exit_iter, exit_insn;	/* the jump instance whose exit
					   enters it -- which is also where
					   a path into it LEAVES the walk */
  bool main_epilogue;
};

struct lms_plan
{
  int slots;			/* master slots in all */
  int prologue;			/* slots before the kernel head */
  int kernel;			/* slots in the k-unrolled kernel */
  int epilogue;			/* slots after it, the main epilogue */
  int epilogue_sym;		/* what the symmetry assumption would give */
  int exit_slots;		/* slots in all the early-exit epilogues */
  int steady_bad;		/* instructions NOT appearing kunroll times in
				   the kernel -- nonzero means the window is
				   not a steady state */
  int blocks_reused;		/* source body blocks taken over */
  int blocks_allocated;		/* fresh blocks the stages need */
  int exit_epilogues;		/* one per exit before ITER_SLOT */
  bool ok;
  const char *why;
};

/* THE PROPAGATION RECORD, WITH THE PRODUCER PINNED.

   One entry per operand that is to be taken as reading a copy's source
   instead of its destination.  Keyed by the insn's index in SEQ and the slot
   the arc builder numbers operands with -- never by register number, since
   one instruction can mention one regno for two different values, which is
   why the arc carries USEIDX at all.

   PRODUCER IS IN THE RECORD.  Naming only the register would leave the arc
   builder to resolve the reaching definition itself, by searching backward
   for the last write of that register before the reader.  Post-RA that
   search finds the wrong answer: a hard register carries several values --
   three live ranges on one register in one body is ordinary -- and for a
   LOOP-CARRIED read, where the reader precedes the copy in program order,
   the nearest earlier definition is generally not the one that fed the copy
   at all.  The graph would then be built against a different value,
   silently.

   DELAYED says the operand reads the PREVIOUS instance.  The reader took the
   copy's destination as the copy wrote it an iteration earlier -- a
   use-headed reference the cyclic normalisation folds in with this flag set
   -- and the source's range is def-headed, so injecting the use plainly
   would read the current instance: right register, wrong iteration.  The
   flag is a bool and the index computation subtracts exactly one, so a reader
   two or more iterations behind has no representation and is refused rather
   than approximated.  */

struct lms_prop
{
  unsigned insn;		/* the reader, as an index into SEQ */
  int slot;			/* which operand of it */
  unsigned regno;		/* the register it is to be taken to read */
  unsigned producer;		/* and WHICH definition of it: an index into SEQ */
  HOST_WIDE_INT omega;		/* the distance from that definition */
  bool delayed;			/* it reads the previous instance */
};

/* Clears the hardware-loop flag when the loop's context goes out of scope,
   whichever phase ended the pipelining.  */
struct lms_hwloop_scope
{
  ~lms_hwloop_scope () { lms_loop_is_hwloop = false; }
};

/* THE STATE ONE LOOP'S PIPELINING CARRIES FROM PHASE TO PHASE.  Every
   field was a local of the driver; the phases below alias the ones they
   read or write, so each phase's interface is the list at its top.  */
struct lms_loop_ctx
{
  class loop *loop;
  basic_block *body;
  lms_hwloop_scope hwloop_scope;
  auto_vec<rtx_insn *> seq;
  auto_vec<lms_arc> arcs;
  auto_vec<int> height;
  int dropped_safelen = 0;
  bool losplit_applied = false;
  int lrdropped[6] = { 0, 0, 0, 0, 0, 0 };
  auto_vec<lms_prop> prop;
  int m;
  int r;
  int k;
  auto_vec<int> crit;
  int delta;
  int lower;
  struct lvx_sched_resources rdem;
  const char *tight_name = "none";
  int tight_dem = 0;
  int tight_cap = 0;
  double tight_frac = 0.0;
  int uroll = 1;
  int ugain = 0;
  int ucoal = 0;
  int uwide = 0;
  int ufits = 0;
  int ufitsno = 0;
  int ufitsunk = 0;
  int ufwhy_nomem = 0;
  int ufwhy_two = 0;
  int ufwhy_size = 0;
  int ufwhy_base = 0;
  int ufwhy_addr = 0;
  int ufwhy_addr_plus = 0;
  int ufwhy_base_scaled = 0;
  int umins = 0;
  int umdels = 0;
  const char *umwhy = "notrun";
  int ulimstep = 0;
  const char *ulimwhy = "notrun";
  const char *uroundwhy = "notrun";
  int ubasereg = -1;
  int ubndreg;
  int ufbasecode[NUM_RTX_CODE];
  char ufbasecodes[256];
  int ufbuild = 0;
  int ufbcoll = 0;
  int ufbforeign = 0;
  const char *ufbwhy = "notrun";
  const char *ubind_name = "none";
  bool ulsu = false;
  auto_vec<int> sigma;
  int found = 0;
  const char *last_bad = NULL;
  int passes = 0;
  int first_ii;
  const struct lms_engine *eng;
  struct lms_problem prob;
  basic_block exitbb = NULL;
  auto_vec<bool> exitlive;
  const char *uguardwhy = "notrun";
  int uguardn = 0;
  bool uguardok;
  void *est;
  bool found_borrowing = false;
  int top_ii;
  const char *blamed = "retired";
  int blamed_cost = 0;
  bool hw;
  rtx_insn *loopdo;
  int ltunref = 0;
  int ufii = 0;
  int ufiir = 0;
  int ufu = 0;
  int ufspan = 0;
  int ufrspan = 0;
  const char *ufiiwhy = NULL;
  const char *ufiirwhy = NULL;
  int uladu = 1;
  int uladii = 0;
  int ulad1 = 0;
  int ulad2 = 0;
  int ulad4 = 0;
  const char *uladwhy = "notrun";
  int ufactor = 1;
  int uremneed = 0;
  const char *ufactorwhy = "notrun";
  bool uplanok = false;
  const char *uplanwhy = "notrun";
  int uplanslots = 0;
  int uplanblocks = 0;
  int uplanexep = 0;
  int uplankun = 0;
  bool uladundec = false;
  int ufreeu = -1;
  HOST_WIDE_INT utripn = -1;
  int utripcode = 0;
  const char *utrip;
  int uexits = 0;
  bool utripdiv;
  HOST_WIDE_INT utwas = -1;
  HOST_WIDE_INT utnow = -1;
  const char *utdivwhy = "notrun";
  int unodes;
  int uguardregs = 0;
  int lo;
  int hi;
  int hilat;
  int span;
  int spanlat;
  int nstages;
  int nstageslat;
  bool drop_ok;
  int emptycyc = 0;
  int bs = -1;
  int preps;
  int mvemax = 1;
  int mvep2 = 1;
  int mven = 0;
  int mvetop = 0;
  int mve2nd = 0;
  int mveregs = 0;
  auto_vec<int> sp_def;
  auto_vec<int> sp_lat;
  auto_vec<int> sp_last;
  auto_vec<int> sp_deg;
  auto_vec<int> sp_nregs;
  auto_vec<int> sp_ec;
  unsigned HOST_WIDE_INT mvelcm = 1;
  bool mvelcm_overflow = false;
  auto_bitmap bodydef;
  int spec = 0;
  auto_vec<rtx_insn *> spec_insns;
  auto_vec<rtx> spec_mems;
  int staged = 0;
  int maxsig;
  int mvepress = 0;
  int mvesplit0 = 1;
  int mvesplit = 1;
  int mvesplitr = 1;
  int mvesplitx = 1;
  int mvenospl = 0;
  int mvewide = 0;
  int mvewidemax = 1;
  int mvecatdq = 0;
  int mveregsx = 0;
  int ignodes = 0;
  int igedges = 0;
  int igmaxsq = 0;
  int igspill = 0;
  int igperiod = 0;
  int igkunroll = 1;
  int igec = 0;
  int igmaxreg = -1;
  int igassigned = 0;
  int igpinned = 0;
  int igpinfail = 0;
  int igfreeregs = -1;
  auto_vec<int> q_def;
  auto_vec<int> q_last;
  auto_vec<int> q_deg;
  auto_vec<int> q_nr;
  auto_vec<int> q_ec;
  auto_vec<int> q_own;
  auto_vec<int> q_regno;
  auto_vec<int> q_uf;
  auto_vec<int> av;
  auto_vec<int> an;
  auto_vec<int> ar;
  struct lms_plan pl;
  auto_vec<lms_slot> plslots;
  auto_vec<lms_node> plnodes;
  int plkun = 1;
  int plclaimed = 0;
  bool negotiated = false;
  bool emittable = true;
  int slundef = 0;
  int slorder = 0;
  int slpaths = 0;
  bool slok;
  int rnsubst = 0;
  int rnfail = 0;
  bool rnok = false;
  int tnclass = 0;
  int tnmerged = 0;
  int tbiggest = 0;
  int torphan = 0;
  int cgliveout_renamed = 0;
  int cgambig_classes = 0;
  bitmap liveout;
  int cmaxreg = -1;
  int cassigned = 0;
  int cnodes = 0;
  int cedges = 0;
  int ckunroll = 1;
  int cgpasses = 0;
  int cgpinned = 0;
  HARD_REG_SET cgsurv;
  auto_vec<int> cgperiod;
  auto_vec<int> cglife;
  auto_vec<int> cgnames;
  bool cgocc = false;
  int cgconf = 0;
  int cgunseen = 0;
  int cgambig = 0;
  int cgunass = 0;
  int cgmisal = 0;
  int cgnondiv = 0;
  int cgresv2 = 0;
  int cgclash2 = 0;
  auto_vec<int> cgi2c;
  auto_vec<int> cgcregno;
  auto_vec<int> cgav;
  auto_vec<int> cgan;
  auto_vec<int> cgar;
  int adshort = 0;
  int adpair = 0;
  int ada = -1;
  int adb = -1;
  int adc = -1;
  bool adok;
  auto_vec<HARD_REG_SET> xlcap;
  struct lvx_sched_resources dem;
  int nlin = 0;
  int nseq = 0;
  int linnodes = 0;
  int linedges = 0;
  int linsq = 0;
  int linspill = 0;
  int splitok = 0;
  int spillok = 0;
  int cand = 0;
  int nsplit = 0;
  int spl_after = -1;
  int spl_nodes = 0;
  int spl_before = -1;
  int nspill = 0;
  int sp_after = -1;
  int sp_why = 0;
  int winempty = 0;
  int winfirst = -1;
  int winmake = 0;
  int mcrl = -1;
  int mcrlbad = -1;
  int mcrldep = -1;
  int mcrlmake = 0;
  int mcrl2 = -1;
  int mcrlmake2 = 0;
  unsigned mcrlnn = 0;
  unsigned mcrlne = 0;
  HOST_WIDE_INT mcrllife = -1;
  HOST_WIDE_INT mcrllife2 = -1;
  HOST_WIDE_INT mcrlsigma = -1;
  int pfxops = 0;
  int pfxshared = 0;
};

/* THE FRAMEWORK'S SIDE OF THE UNFOLD, defined in lms.cc.  */

void
lms_build_plan (const auto_vec<rtx_insn *> &seq,
		    const auto_vec<int> &sigma, int ii, int kunroll,
		    int nstages, unsigned nblocks, struct lms_plan *pl,
		    auto_vec<lms_slot> *slots = NULL,
		    auto_vec<lms_node> *nodes_out = NULL);

void
lms_collect_mem_ivs (class loop *, const auto_vec<rtx_insn *> &seq,
			 auto_vec<lvx_mem_iv> &ivs);

void
lms_collect_values (const auto_vec<rtx_insn *> &seq,
			const auto_vec<lms_arc> &arcs,
			const auto_vec<int> &sigma, int ii,
			auto_vec<int> &def_, auto_vec<int> &last_,
			auto_vec<int> &deg, auto_vec<int> &nregs_,
			auto_vec<int> &ec_, auto_vec<int> *owner = NULL,
			auto_vec<int> *regno_ = NULL,
			auto_vec<int> *usefirst_ = NULL);

void
lms_colour (const auto_vec<int> &def_, const auto_vec<int> &last_,
		const auto_vec<int> &deg, const auto_vec<int> &nregs_,
		const auto_vec<int> &ec_, int ii, int lo0,
		int *nn_out, int *ne_out, int *msq_out, int *spl_out,
		int *per_out, int *kun_out, auto_vec<int> *stuck = NULL,
		auto_vec<int> *anode_value = NULL,
		auto_vec<int> *anode_name = NULL,
		auto_vec<int> *anode_regno = NULL,
		int *maxreg_out = NULL,
		unsigned HOST_WIDE_INT avail = ~(unsigned HOST_WIDE_INT) 0,
		const auto_vec<int> *vregno = NULL,
		const auto_vec<int> *vusefirst = NULL,
		int *pinned_out = NULL, int *pinfail_out = NULL,
		const auto_vec<int> *vnotown = NULL,
		const auto_vec<int> *vprefer = NULL,
		unsigned HOST_WIDE_INT entrybusy = 0,
		/* HOW MANY REGISTERS OF THE POOL THE COLOURING LEFT UNASSIGNED.
		   Not derivable from what is already reported: MAXREG is an INDEX
		   (`r + nr - 1') while AVAIL is a COUNT (the mask's popcount), so
		   their difference is a number with no meaning.  LAST in the list on
		   purpose: every caller passes positionally, so a parameter inserted
		   mid-list would shift them all.  */
		int *freeregs_out = NULL);

int
lms_delta (const auto_vec<lms_arc> &arcs);

rtx_insn *
lms_emit_at_block_end (rtx pat, basic_block bb);

rtx_insn *
lms_find_loopdo (class loop *loop);

int
lms_free_hard_reg (class loop *loop, basic_block *body, machine_mode mode,
		       HARD_REG_SET *also_taken = NULL);

basic_block
lms_loop_entry_block (class loop *loop);

void
lms_recompute_heights (const auto_vec<lms_arc> &arcs,
			   auto_vec<int> &height);

bool
lms_regno_increment_p (rtx_insn *insn, unsigned regno, HOST_WIDE_INT *c);

/* The last date the value defined at I is read, in SIGMA's absolute frame at
   initiation interval II, or -1 when no register-RAW arc leaves I.  Defined
   in lms-graph.cc; see the note there for why there is one of it.  */
int
lms_last_read_date (const auto_vec<lms_arc> &arcs, const auto_vec<int> &sigma,
		    int ii, unsigned i);

/* NEED rounded UP to a power of two, at least one, UNCAPPED.  The degree of
   an expansion must be a power of two because an instance picks its name by a
   MASK, `(iteration + use_first - delayed) & (p2unroll - 1)', not by a
   division -- so a degree that is not a power of two, or that does not divide
   KUNROLL, lets a range wrap onto a name it does not own.

   THE CAP IS THE CALLER'S, DELIBERATELY, and the two callers want opposite
   things.  lms_set_lrange_dates wants a provisional figure and truncates at
   LMS_MAX_KUNROLL, which is sound there only because nothing colours from it
   -- its value reaches `lrmaxp2' and an XL-DISAGREE dump and no decision.
   lms_colour_lranges wants the real one and must NOT truncate: it compares the
   uncapped result against LMS_MAX_KUNROLL and, when it is over, holds the
   range (p2unroll = 1, `capped', counted in `wide') rather than silently
   under-rotating it.  Truncating there would be exactly the wrap this comment
   opens with.  So this returns the uncapped value and each caller applies its
   own policy, with a line saying which.  Defined in lms-liverange.cc.  */
int
lms_round_p2 (int need);

/* CEIL (LIFE / II), the modulo-variable-expansion degree: how many names a
   value whose lifetime spans LIFE cycles needs at interval II.  At least one,
   because a value always occupies a register even when its lifetime is empty,
   and one when II is not positive, which is not a degree question.

   ONE SPELLING ON PURPOSE.  This arithmetic stood in four places with THREE
   different clampings -- none, `life <= 0 ? 1 : .', and `MAX (., 1)' behind an
   `ii > 0' guard -- and three of the four relied on the consumer to repair a
   degree of zero rather than stating their own precondition.  Every consumer
   does repair it: each rounds up from `int p2 = 1', so a degree of zero or
   less yields one name, which is the right answer.  But the degree is what the
   whole expansion keys on -- a degree that did not divide KUNROLL would let a
   range wrap onto a name it does not own, which lms_colour_lranges guards by
   name -- so it is spelled once, here, with the clamping stated rather than
   inherited.  Defined in lms-liverange.cc.  */
int
lms_lifetime_degree (int life, int ii);

/* The registers of the GPR file that RESERVED does not hold, as a bit per
   register -- the AVAIL mask every colouring is handed.  Defined in
   lms-liverange.cc.  */
unsigned HOST_WIDE_INT
lms_avail_mask (const HARD_REG_SET &reserved);

/* The part of the held set that the loop body cannot release: the fixed
   registers, the ones the function has not already made live, the loop's
   live-in, and the unfold's bound register.  Both reserved-set builders start
   from it.  Defined in lms-liverange.cc.  */
void
lms_reserved_base (bitmap livein, HARD_REG_SET *reserved);

/* THE UNFOLD'S STATE AND ENTRY POINTS, defined in lms-unfold.cc.  */

extern int lms_unfold_factor;
extern int lms_unfold_rem;
extern int lms_unfold_r;
extern int lms_unfold_limitreg;
extern int lms_unfold_basereg;
extern HOST_WIDE_INT lms_unfold_step;
extern bool lms_unfold_pipelined;
extern const char *lms_unfold_nopipe_why;
extern auto_vec<rtx> lms_unfold_saved;
extern rtx_insn *lms_unfold_init_insn;
extern rtx lms_unfold_init_src;
extern auto_vec<rtx_insn *> lms_unfold_pre;
extern bool lms_unfold_did;
extern auto_vec<int> lms_unfold_copyof;

void
lms_unfold_reset_state (void);

int
lms_unfold_copy_of (rtx_insn *insn);

bool
lms_unfold_guard_feasible_p (const auto_vec<rtx_insn *> &seq,
				 const auto_vec<bool> &exitlive, bool tagged,
				 const char **why, int *nguard_out);

void
lms_unfold_rollback (class loop *loop, basic_block *body);

bool
lms_pipeline_loop_unfold_gain (lms_loop_ctx &ctx);

bool
lms_pipeline_loop_unfold (lms_loop_ctx &ctx);

/* SHARED BETWEEN THE FRAMEWORK'S FILES, since the split of 2026-12-23.
   Types and macros first, then state, then the functions by the file that
   defines them.  A function declared here keeps its default arguments on
   the declaration; its definition carries none.  */

/* INSN's processing time in cycles: how long after its issue date its result
   is ready, which is what a makespan runs to.  Floored at one cycle because an
   instruction occupies its issue cycle whatever the DFA says, and some say
   zero -- a doloop_end among them, whose `all'/alu attribute pair matches no
   reservation at all.  A mapped-back decrement-test-branch is a branch, and a
   branch feeds no in-iteration consumer, so one cycle is its whole cost.  */

/* Interference graph over the UNROLLED modulo kernel, coloured by Smith's
   squeeze.

   Why unroll first rather than test interference cyclically.  kvx-unfold.cc
   replicates each range p2unroll - 1 times and then asks
   unfold_range_overlap_p, which shifts one range's dates by multiples of II in
   both directions until it finds an overlap or runs past.  That is correct but
   delicate -- and its two `first_def_p' terms are commented out, so the
   earlyclobber adjustment is not applied.  Materialising KUNROLL instances
   instead turns the question back into a plain overlap, and the power-of-two
   closure of the degrees is what makes it exact: p2unroll divides KUNROLL, so
   name J of a value occupies exactly KUNROLL / p2unroll intervals, evenly
   spaced p2unroll * II apart, and a lifetime never exceeds p2unroll * II so
   those intervals cannot overlap each other.

   A node is therefore (value, name) with an occupancy bitmap over the unrolled
   period P = KUNROLL * II, and two nodes interfere iff their bitmaps meet.  */

#define LMS_IG_MAX_NODES 512
#define LMS_IG_MAX_PERIOD 1024
/* LIVE RANGES WITH EFFECTS, the rename unit.

   A renaming built over VALUES -- one per instruction defining a register
   something reads -- or over tie CLASSES that merge only what the target
   forbids separating is a strictly smaller merge than a live range, and
   every consequence is a guard: two classes sharing a hard register, a class
   live out with its reader unrewritten, a pin forcing degree 1, a tied
   operand with no class to merge with.

   kvx-unfold.cc's unit is the live range, and each range enumerates its own
   references:

       struct unfold_range_ { .. unfold_effect_ *effects; .. };
       int index = (iteration + use_first - delayed) & (p2unroll - 1);
       return rename->ranges[index];

   A RANGE IS ONE DEFINITION OF ONE HARD REGISTER plus every reference to it.
   Two values in one register are two ranges, and they are told apart not by
   the register but by WHICH REFERENCE is being rewritten: the def lookup
   matches a range whose first effect is this instruction, a use lookup
   searches past the first effect.  An instruction cannot read one register
   for two ranges, because two reads of one register in one instruction read
   the same value.

   THE CYCLIC WRAP IS A NORMALISATION, not a special case.  If a register's
   first range begins with a definition and its last begins with uses -- uses
   that precede the first def in body order, so they read the previous
   iteration -- the last range's effects move into the first, flagged DELAYED,
   and the range is marked USE_FIRST.  The index arithmetic then carries both:
   `+ use_first' shifts the stack so the incoming value sits at index 0 and
   the first definition at index 1, and `- delayed' sends a wrapped reference
   back one instance.  No pinned name 0, so no forced degree 1, and none of
   the unsoundness a pin brings.

   This part of the pass BUILDS and CHECKS the structure and renames nothing.  */

/* AN EFFECT IS ONE READ OR WRITE OF ONE OPERAND, not an instruction.

   A key of (insn, is_def) identifies a reference only up to the
   instruction, and that is not enough in two places.  `x * x' reads one
   register through two operands, which the structural check would have to
   count TWICE because the lookup could not tell them apart; and
   `fixedd.rz r0 = r0' reads two different live ranges that RA put in one
   register, where answering with either is wrong half the time.

   SLOT is the operand: the ordinal of the reference's location in a
   deterministic sub-rtx walk of the pattern, which is exactly what
   lms_reg_index computes from DF_REF_LOC.  It is an index rather than the
   location because the rewrite runs on a COPY, where a pointer into the
   original addresses nothing and the traversal order is identical.  Keyed on
   (insn, slot) the lookup needs no is_def argument and cannot be ambiguous --
   one operand belongs to one live range.  */

/* AN INDIRECT USE HAS NO OPERAND, so it has no slot.  A branch reads, by
   transferring control to a block where the register is live, every register
   live-in on its exit edge -- a use that is entirely real while the OPERAND is
   not there to be found, which is why it cannot be keyed like the others.

   The term is the KVX unfold's: `indirect' says the use is mediated by the CFG
   edge rather than by the instruction's operands.  Not `pseudo', which in a
   GCC back end means a pseudo-REGISTER -- FIRST_PSEUDO_REGISTER is all over
   this file -- and these are hard registers after allocation, so the word
   would say the opposite of what is meant.

   The value is -2 and not -1 so that it cannot be confused with
   lms_reg_index's "not in this pattern", and it is negative so that every
   lookup keyed on a real operand position passes it by: lms_lrange_of
   returns null for a negative slot, and the renaming walks the pattern's REGs
   and so never visits an effect that has none.  */
#define LMS_SLOT_INDIRECT (-2)
/* THE UNFOLD'S DYNAMIC GUARD READS THE BASE, and has no operand either: the
   guard is built at emission, beside a guarded copy, from whichever
   instance of the base is live at the copy's date (lms_unfold_guard_base).
   An effect at (copy, LMS_SLOT_GUARD) on the base's live range is what
   keeps one live there.  Its own value, distinct from the exit's indirect
   use, because a guarded copy may be a jump and the exit's use means the
   range leaves the loop.  */
#define LMS_SLOT_GUARD (-3)
#define LMS_MAX_KUNROLL 32
#define LMS_MAX_LINEAR_RETRIES 4

/* Register classes, by how many consecutive registers a value occupies.  */
enum lms_rclass { LVX_RC_SINGLE = 0, LVX_RC_PAIR, LVX_RC_QUAD, LVX_RC_N };

/* AN EFFECT IS ON A SUB-OPERAND, so it carries its OFFSET within the
   live range's span as well as its width.

   A live range is the renaming unit for a whole tuple, and references to it need
   not all be the same width: a quad is loaded whole and read as two pairs,

       insn 1 slot 0  defines  r32 r33 r34 r35
       insn 8 slot 1  reads    r32 r33            offset 0, nregs 2
       insn 9 slot 1  reads    r34 r35            offset 2, nregs 2

   which is the out-tree of effects on sub-operands: the root is the widest
   span and every reference hangs on the node it covers.  For LVX that tree is
   at most quad -> two pairs -> four singles, because the ISA has only ALIGNED
   sub-tuples -- singleReg, pairedReg, quadReg -- so the spans nest perfectly
   and every reference lands on exactly one node.  The offset is what the
   renaming adds to the live range's name: reg[index] + offset, at the
   reference's own width.  */

struct lms_effect
{
  unsigned insn;		/* index into SEQ */
  int slot;			/* the operand: ordinal in the REG walk */
  int nregs;			/* THIS reference's width in registers */
  bool is_def;			/* a write (it may also head the range) */
  bool delayed;			/* reads the previous instance */
  int offset;			/* registers from the live range's REGNO */
  /* A RELAXED READ (inductive relaxation): it reads whichever instance of
     the induction the register holds, so it is not part of the range's
     span and constrains neither its dates nor its expansion.  It stays an
     effect so that the operand still has its one range.  */
  bool relaxed;
  /* THIS reference's own base register, kept ABSOLUTE.  Under the carving
     algorithm a range's span is DERIVED after the walk, so an effect cannot
     store only an offset into a base that does not exist yet -- and once the
     absolute number is here, merging two classes is a concatenation of effect
     vectors with no offset arithmetic at all.  OFFSET above is computed from
     it and stays what every consumer reads.

     LAST IN THE STRUCT ON PURPOSE: the build initialises an effect
     positionally, so a field inserted in the middle silently shifts every
     later one.  */
  unsigned regno;
};

/* THE OVERLAP INDUCTIVE RELAXATION MAY ASSUME, the `o' of PaCT 1997 section
   4: how many instances of a simple induction a relaxed read may be away
   from the one it originally read.  It is a promise in both directions.
   The graph keeps every relaxed read within it by two bounding arcs
   (LVX_ARC_REG_RELAX), and lms_relaxed_base_use_p admits a read only if its
   displacement still recognises after moving by this many steps either way
   -- so the emission's adjustment always fits, and never has to refuse.  */
#define LMS_MAX_OVERLAP 8

/* A relaxed read: operand SLOT of INSN, the base of its one memory
   reference, reading induction REGNO, which BUMP advances by DELTA.  OMEGA
   is the distance of the read from the bump it originally read: 1 when it
   precedes the bump in the body, so reads the previous iteration's value.
   Recorded per loop by the graph builder, keyed on the insn itself so that
   the bodies analysed beside the emitted one (the ladder's, the tie
   variant's) can share the table without disturbing it.  */
struct lms_relax_use
{
  rtx_insn *insn;
  int slot;
  unsigned regno;
  HOST_WIDE_INT delta;
  rtx_insn *bump;
  int omega;
};

extern void lms_relax_reset (void);
extern const lms_relax_use *lms_relax_lookup (const rtx_insn *insn, int slot);
extern bool lms_relax_any (void);

/* A PART OF A LIVE RANGE, NOT A LIVE RANGE.

   The renaming unit -- the thing that gets P2UNROLL names, one occupancy and
   one colour -- is a UNION of these, identified by its root through
   lms_lrange_root.  One object is a member of it, and only a root object
   stands for the whole; the colouring says so where it skips the others
   ("ONE UNIT PER LIVE RANGE"), and so does the verifier ("one live range, one
   occupancy").

   Most live ranges are a single part: on a five-suite corpus roughly one
   unit in sixteen belongs to a union.  That is exactly why the distinction is
   easy to forget -- the compensating call to lms_lrange_root is correct in
   all but a sixteenth of cases even if omitted.

   The functions keep the `lms_lrange_' prefix as a module name: .._root
   maps a part to its live range, .._union joins two, and the rest take a
   part and are written to be called on the root where the answer is the live
   range's.  */

struct lms_lrange_part
{
  unsigned regno;
  int nregs;
  bool use_first;
  bool exit_live;
  /* THE OCCUPANCY END, SEPARATE FROM LAST_DATE.
     LAST_DATE is the last reference INSIDE the body, and it is what the
     DEGREE must be computed from: that is how long the value really lives,
     so that is how many names its copies need.  OCC_LAST is how long its
     REGISTER must be reserved, which for a live-out range runs to the end of
     the schedule because the drain's replayed work must not overwrite the
     register the reconciliation copy will read.  Folding the two into one
     field would move the degree as a side effect -- forcing modulo expansion
     on ranges that then fail `recog', for a requirement that is only about
     not SHARING.  */
  int occ_last;
  bool renamed;			/* its union gets a stack of names */
  int first_date, last_date;
  int p2unroll;
  bool ec;			/* the early clobber the COLOURING used, stored so the
			   verifier cannot recompute a different one. */
  /* Whether the range's last date is exactly one period after its
     definition and every effect there is a delayed read by a non-jump --
     the shape whose claim cycle may be shared with the range's own next
     instance (SELF_BOUNDARY_OK, set with the dates), and whether the
     colouring DID share it (SELF_BOUNDARY, stored for the verifier).  */
  bool self_boundary_ok;
  bool self_boundary;
  /* THE ONE PAIRING THE SEQUENTIAL STREAM CANNOT ORDER.  A cycle's reads all
     precede its writes in the bundle, so a range read for the last time at
     cycle t may hand its register to a range defined at t -- provided the
     emission puts the reader first, which lms_slot_order does for every
     reader except the jump of that node, which must come last.  Set when
     THIS range's last read is such a jump's, which makes it interfere with
     whatever is defined in that cycle.  Carried in the OCCUPANCY and not in
     the life, so it costs a register's reservation and never a name.  */
  bool jump_tail;
  /* ORIENTED SHARING.  This range is DEFINED in a cycle where some other
     range's last read is ordered AFTER this definition in the plan's own
     total order PREC (date, iteration, body position).  Letting the two share
     a register would orient a linearisation edge backwards, and two such
     sharings at one cycle are a circuit -- the exchange the emission cannot
     sequentialise.  Claiming the definition cycle for THIS range only is the
     narrow form of the blanket claim: see lms_prec and
     docs/lms-exchange-problem.md.  */
  bool oriented_claim;
  /* ROOTED ON A VIRTUAL TIED COPY (-mlms-carve-tiedcopy).  The range is
     renamable only because a copy is modelled in front of its heading
     definition; nothing emits that copy yet, so this says which ranges would
     need one -- and, read beside P2UNROLL, how many would need one at all: at
     degree 1 the single name satisfies the tie and the copy is free.  */
  bool tiedroot;
  bool capped;			/* p2unroll was forced to 1 by LMS_MAX_KUNROLL,
			   not derived from LIFE. */
  /* WHY `noname' was set, because the bit alone is not actionable: three
     sites set it and they call for three different responses.  FIRST WINS,
     the same rule lms_hold_range uses for guards: the earliest cause is
     the one that would have to be lifted first.  */
  unsigned char noname_why;	/* enum lms_noname_cause */
  bool noname;			/* this PART cannot take a stack of names, so its
			   union cannot either.  Sticky because `renamed' is
			   RESET optimistically once the unions are final:
			   a guard that fires before that point has to leave
			   its answer somewhere the reset does not touch.  */
  int self;			/* own index into LR */
  int parent;			/* union-find over LR: the live range */
  int reg[LMS_MAX_KUNROLL];
  auto_vec<lms_effect> effects;
};

/* lms-construct.cc: the unfold's dynamic guard and the base it reads.  */
extern bool lms_unfold_base_read (const auto_vec<rtx_insn *> &, int *, int *);
extern bool lms_unfold_guarded_p (rtx_insn *);
extern bool lms_unfold_guard_base (const auto_vec<rtx_insn *> &,
				       const auto_vec<lms_slot> &,
				       const auto_vec<lms_node> &,
				       const auto_vec<lms_lrange_part *> &,
				       unsigned, lms_lrange_part *, int, int *,
				       HOST_WIDE_INT *);
/* lms-construct.cc: inductive relaxation at emission.  */
extern bool lms_relax_fix_insn (const auto_vec<rtx_insn *> &,
				    const auto_vec<lms_slot> &,
				    const auto_vec<lms_node> &, unsigned,
				    rtx_insn *, const char **);
extern bool lms_relax_precheck (const auto_vec<rtx_insn *> &,
				    const auto_vec<lms_slot> &,
				    const auto_vec<lms_node> &,
				    const auto_vec<lms_lrange_part *> &,
				    int *, int *, const char **);
extern bool lms_unfold_guard_precheck (const auto_vec<rtx_insn *> &,
					   const auto_vec<lms_slot> &,
					   const auto_vec<lms_node> &,
					   const auto_vec<lms_lrange_part *> &,
					   int *);

/* MAKE_NODES: build the pipeline's block structure.

   The construction is in two phases -- build the whole CFG, then fill it --
   because that is what lets the epilogue shape be settled before an insn is
   committed.  This is phase one.

   PHASE ONE USES `split_edge', NOT HAND-ROLLED SURGERY.  The usual reason
   for avoiding split_edge when building a pipeline -- that the block the
   edge leaves is still empty -- is about filling blocks that do not exist
   yet; this inserts an empty block between two blocks that both already have
   insns, which is exactly what split_edge is for.  It gets the
   NOTE_INSN_BASIC_BLOCK in the right place, the layout right (load-bearing,
   since `schedule_ebbs' walks `bb->next_bb' rather than the edges), the loop
   registration right, and the redirect right.  Hand-rolled edge work is what
   the emission needs, not make_nodes.

   WHAT THIS BUILDS AND WHAT IT DOES NOT.  The prologue stages and the epilogue
   are created EMPTY and the body is left where it is, so the loop still runs
   exactly as before: an empty block with a fall-through edge is a no-op, and
   the function is semantically unchanged.  That is deliberate -- the edge
   surgery is the part most likely to be wrong, and this way it can be verified
   against a known-good program (`verify_flow_info' plus a differential run)
   before the schedule is allowed to move a single instruction.

   Returns false and leaves the CFG untouched if anything cannot be built,
   which the caller treats as "do not pipeline this loop".  */

/* What one pipelineable loop needs, gathered in one place so make_nodes takes
   a described site rather than eight arguments.  Raw basic blocks, with the
   edges re-derived at use: an edge pointer is CFG state and would survive, but
   re-finding it cannot go stale against a redirect elsewhere.  */
struct lms_site
{
  /* The loop itself, so the emission can ask which of a jump's successors
     leaves it -- a multi-exit body needs that per jump, not once.  */
  class loop *loop;
  basic_block preheader, header, latch, exit_src, exit_dest;
  int nstages;
  struct lms_plan plan;
  /* Whether every slot's insn survives the rename substitution and still
     recognises.  Recorded rather than gated on here: phase one
     renames nothing, so declining a loop for it would cost coverage for no
     reason -- but the phase that emits a second instance must require it,
     because a tied operand makes the substitution unrealisable rather than
     merely unwise.  */
  bool renameable;
  /* Whether every register the renaming leaves alone keeps its order.  A
     pinned class is such a register by construction, so this is the check
     that pinning does not reintroduce an anti-dependence violation.  */
  bool antidep_ok;
  /* Whether the CLASS-level assignment -- the one codegen renames from --
     passes the occupancy check, independently of the value-level one.  */
  bool classocc_ok;
  /* The unroll factor the plan and the renaming agreed on,
     which the hardware loop's trip count has to be divided by.  */
  int kunroll;
  /* DOES ENTERING THE LOOP GUARANTEE THAT ITERATION 0 COMPLETES?  The
     prologue's iteration-0 side effects are sound only if it does, and that
     is a property of the loop's SHAPE: with a single jump in the body and
     every exit leaving from that jump's block, the path from the header to
     it is unconditional, so entering runs the whole body once -- a
     bottom-tested loop, where the zero-trip case was decided before the
     preheader.  A TOP-tested loop has its single jump at the head and can be
     entered with nothing to do, and there an iteration-0 store in the
     prologue is a real speculation.

     Checked rather than assumed: an iteration-0 side effect in the prologue
     is sound only if that sentence is true of the loop in hand.  */
  bool entry_admits;
  /* The lvx_loopdo that reorg_loops put on this loop, or NULL.  RECORDED
     HERE because it must be found BEFORE make_nodes splits the preheader
     edge: after that the header's non-loop predecessor is LMS's own prologue
     block and the LOOPDO is no longer reachable from it.  */
  rtx_insn *loopdo;
  /* THE TRIP COUNT, WHEN IT IS A CONSTANT, else -1.  The
     number of loopback instances the original loop executes -- the value
     the preheader sets the doloop counter to -- from lms_doloop_trip_count,
     which reads exactly that and nothing looser.  Found before make_nodes
     splits the preheader edge, like LOOPDO above.  */
  HOST_WIDE_INT trip;
};

/* WHAT THE EMISSION HANDS BACK ABOUT THE KERNEL'S HARDWARE LOOP.  Filled
   only for a doloop whose closing instance was emitted; the caller decides
   between relinking the inherited LOOPDO onto it and turning it into a
   branch loop, and needs the geometry to do either.  */
struct lms_hwkernel
{
  rtx_insn *closing;	/* the kernel's one doloop_end copy, or NULL */
  basic_block before;	/* the block that falls through into the kernel */
  basic_block entry;	/* blocks[kfirst] */
  basic_block exit;	/* the main epilogue the closing copy falls into */
  long bytes;		/* the kernel blocks' summed insn lengths */
  /* Counted exits emitted INSIDE a kernel node: each is a software decrement
     of the counter the hardware would not make, so one of these is what
     forbids the hardware loop -- not the unroll factor as such.  */
  int kernel_exits;
  /* The emission resolved the counted exits from a constant trip count, so
     blocks nothing reaches any more -- drains of exits that cannot fire, the
     leftover copy past its cut -- are to be deleted once the LOOPDO has been
     relinked.  */
  bool const_trip;
};

extern const char *const lms_arc_kind_name[];
extern const int lms_rclass_size[LVX_RC_N];
extern bool lms_delayed_war_drop_on;
extern int lms_delayed_war_drops;
extern bool lms_wide_inside_on;
extern int lms_wide_inside_releases;

extern bool lms_retry_wanted;
extern int lms_ii_floor;
extern int lms_linear_retry_ii;
extern bool lms_borrow_allowed;
extern int lms_ufread_node;
extern int lms_ufread_kind;

/* Defined in lms-graph.cc.  */

HOST_WIDE_INT
lms_doloop_trip_count (class loop *loop, basic_block *body);

void
lms_push_arc (auto_vec<lms_arc> &arcs, unsigned src, unsigned dst,
		  HOST_WIDE_INT theta, HOST_WIDE_INT omega,
		  enum lms_arc_kind kind);

int
lms_reg_index (rtx pat, rtx *loc);

rtx *
lms_reg_at (rtx *pat, int idx);

bool
lms_speculated_load_p (rtx_insn *insn, bitmap bodydef);

int
lms_force_speculative_loads (const auto_vec<rtx_insn *> &seq,
				 bitmap bodydef, vec<rtx_insn *> *changed_insns,
				 vec<rtx> *changed_mems);

enum lms_rclass
lms_rclass_of (int nregs);

int
lms_squeeze (enum lms_rclass n, const int deg[LVX_RC_N]);

int
lms_stage_schedule (const auto_vec<lms_arc> &arcs, unsigned n,
			auto_vec<int> &sigma, int ii);

bool
lms_repair_fits_ii_p (const auto_vec<rtx_insn *> &seq,
			    const auto_vec<lms_arc> &arcs,
			    const struct lvx_sched_resources *demand,
			    unsigned i, int ii, int extra_lat, int cost_tiny,
			    int cost_lsu = 0, int cost_memw = 0);

void
lms_lineages (const auto_vec<lms_arc> &arcs, unsigned n,
		  const auto_vec<bool> &defines,
		  auto_vec<int> &lin, int *nlin_out, int *nseq_out);

int
lms_sigma_min (const auto_vec<int> &sigma);

bool
lms_build_graph (class loop *loop, basic_block *body,
		     auto_vec<rtx_insn *> &seq,
		     auto_vec<lms_arc> &arcs,
		     auto_vec<int> &height,
		     int *dropped_safelen, int *lrdrop_out /* [6] */ = NULL,
		    const auto_vec<lms_prop> *prop = NULL,
		    const char **why = NULL);

int
lms_find_copy_prop (const auto_vec<rtx_insn *> &seq,
			const auto_vec<lms_arc> &arcs,
			auto_vec<lms_prop> *prop);

void
lms_count_copy_prop (const auto_vec<rtx_insn *> &seq,
			 const auto_vec<lms_arc> &arcs,
			 int *ncand_out, int *ntied_out, int *nmultidef_out,
			 int *nmultip_out, int *nwide_out);

/* Defined in lms-liverange.cc.  */

int
lms_kernel_copies (class loop *loop, basic_block *body,
		   const auto_vec<rtx_insn *> &seq,
		   const auto_vec<lms_arc> &arcs,
		   const auto_vec<int> &crit);

void
lms_kernel_copies_rollback (void);

HOST_WIDE_INT
lms_cumulative_lifetime (const auto_vec<rtx_insn *> &seq,
			     const auto_vec<lms_arc> &arcs,
			     const auto_vec<int> &dates, int ii);

int
lms_lrange_root (const auto_vec<lms_lrange_part *> &lr, int k);

bool
lms_operand_tied_p (rtx_insn *insn, int useidx);

bool
lms_liveout_arc_reconciled_p (const auto_vec<lms_lrange_part *> &lr,
				  unsigned q);

bool
lms_liveout_arc_pinned_p (class loop *loop,
			      const auto_vec<rtx_insn *> &seq, unsigned q);

bool
lms_verify_liveout_split (const auto_vec<lms_lrange_part *> &lr,
			      int *nbad_out);

const lms_prop *
lms_prop_lookup (const auto_vec<lms_prop> *prop, unsigned i, int slot);

void
lms_capture_exit_live (const auto_vec<rtx_insn *> &seq,
			   auto_vec<HARD_REG_SET> &xl);

bool
lms_lrange_invariant_p (const auto_vec<lms_lrange_part *> &lr,
			    int root);

bool
lms_relaxed_p (void);

void
lms_build_lranges (const auto_vec<rtx_insn *> &seq,
		       auto_vec<lms_lrange_part *> &lr, int *ntie_out,
		       int *nunit_out, int *nheld_out, int *nwiden_out = NULL,
		       const auto_vec<HARD_REG_SET> *pre_xlive = NULL,
		       const auto_vec<lms_prop> *prop = NULL,
		       int *ncarveroot_out = NULL, int *ncarvedefer_out = NULL,
		       int *ncarvemerge_out = NULL, int *ncarvewrap_out = NULL);

void
lms_set_lrange_dates (const auto_vec<rtx_insn *> &seq,
			  auto_vec<lms_lrange_part *> &lr,
			  const auto_vec<int> &sigma, int ii, bitmap liveout);

void
lms_dump_lranges (const auto_vec<rtx_insn *> &seq,
		      const auto_vec<lms_lrange_part *> &lr, const char *tag);

int
lms_lrange_overlaps (const auto_vec<lms_lrange_part *> &lr);

bool
lms_verify_lr_antidep (const auto_vec<rtx_insn *> &seq,
			   const auto_vec<lms_lrange_part *> &lr,
			   int ii, int lo, int kunroll, int *nconf_out,
			   int *first_a, int *first_b, int *first_reg,
			   int *first_cycle, int *nheld_out, int *ninv_out,
			   int *nocc_out);

bool
lms_antidep_real_p (const auto_vec<lms_lrange_part *> &lr,
			lms_lrange_part *ga, lms_lrange_part *gb,
			int *why /* [3]: unresolved, one live range, both keep */,
			HOST_WIDE_INT omega, unsigned ia = ~0u,
			unsigned ib = ~0u, bool src_is_def = false);

void
lms_borrowable_regs (const auto_vec<rtx_insn *> &seq, bitmap livein,
			 HARD_REG_SET *out);

void
lms_lrange_reserved (const auto_vec<rtx_insn *> &seq,
			 const auto_vec<lms_lrange_part *> &lr,
			 bitmap livein, HARD_REG_SET *reserved,
			 int *pool_out = NULL);

int
lms_tied_copies (class loop *loop, basic_block *body);

bool
lms_colour_lranges (const auto_vec<rtx_insn *> &seq,
			auto_vec<lms_lrange_part *> &lr, int ii, int lo,
			unsigned HOST_WIDE_INT avail, int *nn_out,
			int *stuck_out, int *maxreg_out, int *kun_out,
			int *pin_out, int *pinfail_out, int *wide_out,
			int claim_def_cycle = 0,
			auto_vec<int> *stuck_lr = NULL,
			/* Registers name 0 of a use-headed range may
			   not take, because the entry copy would destroy
			   an incoming value the pipeline still reads.
			   Zero where there is no entry copy.  */
			unsigned HOST_WIDE_INT entrybusy = 0);

bool
lms_colour_borrowing (const auto_vec<rtx_insn *> &seq,
			  auto_vec<lms_lrange_part *> &lr,
			  int ii, int lo, unsigned HOST_WIDE_INT avail,
			  HARD_REG_SET borrowable, int *nn, int *stuck,
			  int *mx, int *kun, int *pin, int *pinf, int *wide,
			  int split_wide, auto_vec<int> *stuckv,
			  unsigned HOST_WIDE_INT entry,
			  unsigned HOST_WIDE_INT *avail_out,
			  HARD_REG_SET *borrowed, int *nborrow);

lms_lrange_part *lms_lrange_of (const auto_vec<lms_lrange_part *> &,
					  unsigned, int, bool *,
					  int * = NULL, int * = NULL);

lms_lrange_part *
lms_lrange_def_of (const auto_vec<lms_lrange_part *> &, unsigned, unsigned);

int
lms_lrange_reg (lms_lrange_part *g, int iteration, bool delayed);

bool
lms_verify_lranges (const auto_vec<rtx_insn *> &seq,
			const auto_vec<lms_lrange_part *> &lr,
			int *nrange_out, int *orphan_out, int *dup_out,
			int *noloc_out, int *hole_out = NULL);

int lms_value_p2 (const auto_vec<int> &, int);

int lms_anode_of (const auto_vec<int> &, const auto_vec<int> &,
			     int, int);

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
		       int *nondiv_out, int *reserved_out, int *clash_out);

int
lms_tie_find (auto_vec<int> &parent, int v);

void
lms_tie_classes (const auto_vec<rtx_insn *> &seq,
		     const auto_vec<lms_arc> &arcs,
		     const auto_vec<int> &owner,
		     const auto_vec<int> &vregno,
		     const auto_vec<int> &anode_value,
		     const auto_vec<int> &anode_name,
		     const auto_vec<int> &anode_regno,
		     auto_vec<int> &parent, int *nclass_out,
		     int *nmerged_out, int *biggest_out, int *orphan_out);

bool
lms_rename_lr_insn_p (rtx_insn *orig, rtx_insn *target, unsigned self,
			  int iter, const auto_vec<lms_lrange_part *> &lr,
			  int *nsubst, bool apply, bool trace0 = false);

bool
lms_rename_lr_dryrun (const auto_vec<rtx_insn *> &seq,
			  const auto_vec<lms_slot> &slots,
			  const auto_vec<lms_lrange_part *> &lr,
			  int *subst_out, int *fail_out,
			  auto_vec<int> *refused = NULL);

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
		       auto_vec<int> *refused = NULL);

bool
lms_verify_slots (const auto_vec<rtx_insn *> &seq,
		      const auto_vec<lms_arc> &arcs,
		      const auto_vec<lms_slot> &slots,
		      const auto_vec<lms_node> &nodes,
		      int *undef_out, int *order_out, int *paths_out);

/* Defined in lms-construct.cc.  */

void
lms_reserved_regs (const auto_vec<rtx_insn *> &seq,
		       const auto_vec<int> &def_, const auto_vec<int> &last_,
		       const auto_vec<int> &nregs_, const auto_vec<int> &ec_,
		       const auto_vec<int> &vregno,
		       const auto_vec<int> &vusefirst,
		       bitmap livein, HARD_REG_SET *reserved);

int
lms_emit_borrow_saves (const struct lms_site *site,
			   const auto_vec<lms_node> &nodes,
			   const auto_vec<basic_block> &blocks,
			   HARD_REG_SET borrowed);

bool
lms_make_nodes (const struct lms_site *site,
		    const auto_vec<lms_node> *nodes,
		    auto_vec<basic_block> *blocks, const char **why);

bool
lms_verify_antidep (const auto_vec<rtx_insn *> &seq,
			const auto_vec<int> &sigma, int ii,
			const HARD_REG_SET *surviving,
			const auto_vec<int> &classreg,
			const auto_vec<int> &classlife,
			const auto_vec<int> &classnames,
			int *short_out, int *pair_out,
			int *first_a, int *first_b, int *first_c);

bool
lms_slot_order (const auto_vec<rtx_insn *> &seq,
		    const auto_vec<lms_slot> &slots,
		    const auto_vec<lms_lrange_part *> &lr, int loopback,
		    auto_vec<int> &order, bool *any_rw,
		    const auto_vec<lms_node> &nodes);

/* lms_emit_pipeline's pre-walk refusals, asked of the plan before
   lms_make_nodes: false and *WHY when the unfold's guards would refuse.  */
bool
lms_emit_pipeline_dry (const struct lms_site *site,
			   const auto_vec<rtx_insn *> &seq,
			   const auto_vec<lms_slot> &slots,
			   const auto_vec<lms_node> &nodes,
			   const auto_vec<lms_lrange_part *> &lr,
			   unsigned HOST_WIDE_INT avail, int hwres,
			   const char **why);

bool
lms_emit_pipeline (const struct lms_site *site,
		       const auto_vec<rtx_insn *> &seq,
		       const auto_vec<lms_slot> &slots,
		       const auto_vec<lms_node> &nodes,
		       const auto_vec<basic_block> &blocks,
		       const auto_vec<lms_lrange_part *> &lr,
		       unsigned HOST_WIDE_INT avail,
		       int *nemit_out, const char **why,
		       struct lms_hwkernel *hk = NULL,
		       /* The register withheld from the colouring for the
			  hardware loop's counter, or -1.  */
		       int hwres = -1);

int
lms_spill_until_colourable (const auto_vec<rtx_insn *> &seq,
				const auto_vec<lms_arc> &arcs,
				const auto_vec<int> &sigma,
				const struct lvx_sched_resources *demand,
				int ii, int lo, int *spill_out, int *nodes_out,
				int *spill0_out);

int
lms_split_until_colourable (const auto_vec<rtx_insn *> &seq,
				const auto_vec<lms_arc> &arcs,
				const auto_vec<int> &sigma,
				const struct lvx_sched_resources *demand,
				int ii, int lo, int *spill_out, int *nodes_out,
				int *spill0_out);

#endif /* GCC_LMS_INT_H */
