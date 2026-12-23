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
  int lrdropped[4] = { 0, 0, 0, 0 };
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
		const auto_vec<int> *vunpin = NULL,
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

#endif /* GCC_LMS_INT_H */
