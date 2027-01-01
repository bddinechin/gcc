# LMS refactor notes (worktree at b95b1d0448e, gcc/config/lvx)

## 1. Survey

32,372 lines over 14 files. The shape is a **framework + engine** split stated in
`lms.h`: an engine chooses dates at a given II and nothing else; every rule about
the program is the framework's and reaches an engine as an arc or as an
acceptance refusal.

| file | lines | responsibility |
|---|---|---|
| `lms.cc` | 4,681 | **the driver.** Per-loop entry, eligibility, the II floor, the walk over the function's loops, and the nine phases (`graph`, `bounds`, `ladder`, `shape`, `pressure`, `colour`, `plan`, `rename`, `emit`, `stats`, `report`) as one function each over an `lms_loop_ctx`. |
| `lms-construct.cc` | 6,216 | **the construction.** Plan, reserved registers, skeleton blocks, intra-cycle order, parallel copy, counted-exit placement, the six-phase emitter, spill/split repairs, the bundle carrier. |
| `lms-liverange.cc` | 7,537 | **the registers.** Value colouring, MCRL, live-range carving/parts/unions/ties, live-out arcs and exit liveness, assignment over the borrowable and reserved pools, renaming. |
| `lms-graph.cc` | 3,634 | **the dependence graph** and what is computed on it: admission and shape, trip count, inductions, memory IVs, the resource model with prefix sharing and the rolling MRT, squeeze/stage-scheduling/lineages, bounds, heights, acceptance, copy propagation. |
| `lms-unfold.cc` | 2,693 | unrolling before modulo scheduling: trip arithmetic, factor choice, body builder, surplus-copy guards, materialisation and rollback. |
| `lms-cms.cc` | 1,585 | **engine:** unwound list scheduling + Squeaky Wheel Optimization. |
| `lms-rcms.cc` | 1,388 | **engine:** time-indexed integer program (writes a model, shells out, reads back). |
| `lms-sms.cc` | 1,328 | **engine:** swing modulo scheduling (order once, bi-directional placement). |
| `lms-int.h` | 1,276 | what the framework's TUs share: plan structures, `lms_loop_ctx`, the unfold exchange. |
| `lms-network.cc/.h` | 695+170 | min-cost flow for MCRL release dates, with self-tests. |
| `lms-plc.cc/.h` | 498+190 | parametric label correcting: RecMII, the binding circuit, earliest potentials; with self-tests. |
| `lms.h` | 481 | framework/engine interface. |

Connections: driver → `lms_build_graph` → `lms_bounds` (PLC for RecMII, resource
table for ResMII) → ladder over II calling `engine->schedule_at_ii`, each of
which ends in the *shared* `lms_accept_p` (verification **plus** a trial live-range
colouring, so allocability decides the interval) → pressure/colour → `lms_build_plan`
→ renaming → the emitter. `lms-plc` and `lms-network` are the two halves of LCPC'96
and are the only self-tested parts.

The three engines are already well factored against each other: they share
`lms_problem`, `lms_engine` and `lms_accept_p`, and differ only in their own
search. The duplication is **not** between the engines; it is between the
framework's own phases.

## 2 & 3. Findings, ranked by value over risk

"Output" = the emitted schedule/code. "know how" is the evidence.

| # | what | where | output-preserving? | value | risk |
|---|---|---|---|---|---|
| 1 | **"avail mask from a reserved set" computed 6×** | `lms.cc` 1388/1504/1961/2251/2689, `lms-graph.cc` 1986 | **yes** — the six bodies were character-identical; the helper has the same bound and the same `1 << r` | high | very low | **DONE** |
| 2 | **`lms_reserved_base`: the held set built twice** | `lms-construct.cc` `lms_reserved_regs` vs `lms-liverange.cc` `lms_lrange_reserved` | **yes** — the two prologues were character-identical up to `hard = *reserved` | high | low | **DONE** |
| 3 | **"registers the value at I occupies" computed 9×** | `lms.cc` 889/923/1074/3345/3401, `lms-liverange.cc` 133/983/1078, `lms-rcms.cc` 405/439 | **yes bar one site** (see below) | high | very low | **DONE** |
| 4 | **"last read date of the value at I" computed 5×** | `lms.cc` 861/1045/3337/3389, `lms-liverange.cc` 116 | **yes** — identical loops; the one accumulating form became `MAX` against the same start value `-1` | high | very low | **DONE** |
| 5 | **acyclic makespan: 3 spellings of a formula whose own comment says it "lives here alone"** | `lms_makespan` (`lms-graph.cc` 1867) vs `lms_bounds` 3318 vs `lms_probe_ddg` (`lms.cc` 4118) | **yes** — same init (1), same loop; `lms_makespan` additionally clamps to `asap.length ()`, which every caller already satisfies (it indexes `height[i]` for `i < n` regardless) | high | very low | **DONE** |
| 6 | **`lms_sigma_span` reimplemented inline** | `lms.cc` 4145 (`lms_probe_ddg`, a dump-only probe) | **yes** | medium | none | **DONE** |
| 7 | **`lms_regno_increment_p` is defined 40 lines below a verbatim copy of itself**, and the copy is what `lms_collect_mem_ivs` pass 2 uses | `lms-graph.cc` 749 vs 793 | **yes** — the helper's own comment says it "is the one definition shape pass 2 accepts"; the test and the `INTVAL` extraction are identical | high | very low | **DONE** |
| 8 | **dead cluster: `lms_resource_name[]`, `LMS_NRESOURCES`, `lms_blocking_resource`, `lms_insn_uses_resource_p`** (~70 lines) | `lms-graph.cc` 1331–1490 | yes (static, unreferenced, side-effect-free) | medium | low | **LEFT — see §5** |
| 9 | **a third spelling of ResMII**, which also names the binding resource | `lms-unfold.cc` `LMS_UBIND` 1812 vs `lvx_sched_resources_full_bundles` (`lvx.cc` 9098) | **no** — its `bind` name feeds `ulsu`, which gates `if (uroll > 1 ‖ ulsu)` at `lms-unfold.cc` 1869 | medium | medium | **LEFT** |
| 10 | **`(span + ii - 1) / ii` as a stage count in 4 places** and as a lifetime degree in ~20 more, with three different clampings (`MAX (·,1)`, `life<=0?1:·`, none) | `lms.cc` 781/788, `lms-cms.cc` 922, `lms-unfold.cc` 2391; degrees throughout | a plain `lms_nstages` is; **unifying the degrees is not** — the clampings differ | medium | medium for the degrees | **LEFT** |
| 11 | **`lms_pipeline_loop_emit` 950 lines, `lms_build_graph` 1085, `lms_cms_swo_at_ii` 635, `lms_rcms_model` 621, `lms_build_lranges` 594, `lms_emit_pipeline_walk` 590, `lms_pipeline_loop_rename` 578** | various | splitting is in principle, in practice every split moves live locals | high if done | **high** | **LEFT** |
| 12 | **667 `auto &x = ctx.x;` re-binding lines** (433 in `lms.cc`, 146 in `lms-construct.cc`, 88 in `lms-unfold.cc`); `lms_pipeline_loop_report` re-binds the same ~120 fields the producing phases bind, which is how a field gets reported under a stale name | `lms.cc` 199/210/707/992/3270/3544/3615/3652/3668, `lms-unfold.cc` 1610/2034 | yes, mechanically | medium | medium (huge diff, collides with anything in flight) | **LEFT** |
| 13 | **dump code interleaved with logic**: 64 `lms_dump` sites inside `lms-liverange.cc`, 53 inside `lms-construct.cc`, 90 in `lms.cc` | various | extraction is | low–medium | medium | **LEFT** |
| 14 | **13 bare `gcc_assert`/`gcc_checking_assert` that name neither loop nor insn** | `lms-unfold.cc` 565/1345/1349/1382/1392, `lms-construct.cc` 4543, `lms-liverange.cc` 3544/4056, `lms.cc` 3145, `lms-graph.cc` 1044 | yes on correct input | low | low | **LEFT** |
| 15 | `int rmax = 64;` — the register file as a literal, again | `lms-rcms.cc` 417 | yes | low | none | **LEFT** (it is an option default, not a file size) |
| 16 | the same ~60-line `#include` block, 8× | every `lms*.cc` | yes | low | low (but it is the GCC back-end convention) | **LEFT** |

## 4. What was changed

Seven extractions, all of them "ask the function that already computes this".

1. **`lms_avail_mask (const HARD_REG_SET &)`** — new, `lms-liverange.cc`, declared in
   `lms-int.h`. Replaces six character-identical copies of the reserved→available
   bitmask loop. Uses the description's `LVX_GPR_FIRST_REGNO`/`LVX_GPR_LAST_REGNO`
   instead of a literal 64, with two `STATIC_ASSERT`s for the facts the bit
   positions rely on (file starts at 0, fits one `HOST_WIDE_INT`).
2. **`lms_reserved_base (bitmap, HARD_REG_SET *)`** — new, `lms-liverange.cc`. The
   held set that the body cannot release — fixed registers, registers the function
   has not already made live, live-in, the unfold's bound register — was built
   identically by the value model (`lms_reserved_regs`) and the range model
   (`lms_lrange_reserved`). Now one builder; each caller keeps its own freeing pass.
   The long rationale comments moved with it; `lms_lrange_reserved`'s own doc
   comment was kept attached to `lms_lrange_reserved`.
3. **`lms_def_nregs (rtx_insn *)`** — new, `lms-graph.cc` beside `lms_latency`,
   declared in `lms.h` (an engine reads it). Replaces nine copies of
   `single_set` → `REG_P (SET_DEST)` → `REG_NREGS` → `MAX (·, 1)`.
4. **`lms_last_read_date (arcs, sigma, ii, i)`** — new, `lms-graph.cc`, declared in
   `lms-int.h`. Replaces five copies of the max over register-RAW consumers of
   `sigma (dst) + omega * ii`. This is the date every MVE degree, the pressure
   count and the split/spill candidacy key on.
5. **`lms_bounds` now asks `lms_makespan`** rather than restating it, as does
   `lms_probe_ddg`. `lms_makespan`'s comment already claimed "the formula lives
   here alone so that every consumer uses the same quantity"; there were three.
6. **`lms_probe_ddg` now asks `lms_sigma_span`** rather than re-deriving `hi - lo + 1`.
7. **`lms_collect_mem_ivs` pass 2 now calls `lms_regno_increment_p`**, which is
   defined 40 lines below it and whose comment says it exists to be that test.
   The redundant re-extraction of the constant went with it.

Also: one provably dead `CLEAR_HARD_REG_SET (*reserved)` in `lms_reserved_regs`
(the next statement assigned the whole set) was dropped.

### The one site that is not bit-identical on all inputs

`lms-rcms.cc:439` spelled the nregs fact **without** the `ds != NULL` and
`REG_P` guards the other eight sites carry:

```c
rtx ds = single_set (seq[i]);
nregs[i] = MAX (REG_NREGS (SET_DEST (ds)), 1);
```

It runs for every `exitlive[i]` with no in-loop reader, and `single_set` returns
NULL for a PARALLEL, so this is a latent NULL dereference (and, under
`--enable-checking=rtl`, a `REG_CHECK` failure on a non-REG destination).
`lms_def_nregs` returns 1 there. That **differs from the present behaviour only
where the present behaviour is undefined**. Blast radius: the RCMS pressure rows,
i.e. a non-default engine behind `-mlms-rcms-objective`/`-mlms-rcms-max-pressure`.

## 5. What was left, and why

### In-flight work — do not disturb

- **`lvx.cc` / `lvx.opt`** — untouched by instruction. Finding #9 lives partly in
  `lvx.cc` (`lvx_sched_resources_full_bundles`, whose own comment at line 9120
  says the unroll analysis calls it "rather than computing the scaled ceiling
  itself" — `LMS_UBIND` does compute it itself, to get the resource's *name*).
  The fix is to have the canonical function optionally report the binding
  counter; that is a `lvx.cc` edit.
- **The dead cluster (#8)** — `lms_resource_name[]`, `LMS_NRESOURCES`,
  `lms_blocking_resource`, `lms_insn_uses_resource_p`. Zero references anywhere in
  the tree; it is currently producing three `-Wunused-*` warnings, which is itself
  the evidence that nothing suppressed it. But it is *named, commented scaffolding*
  for a stated experiment ("Deprioritising a candidate whose placement would
  overflow a residue … is worth building only if both answers are yes"), and
  `lms_accept_p`'s blame path now blames uncoloured live ranges instead. Deleting
  it is output-preserving; deciding whether it is still wanted is the author's.
- **The `ctx` re-binding (#12)** and the dump/logic interleaving (#13) touch
  nearly every phase function in `lms.cc`; a diff that size cannot be merged
  against anything in progress.

### Too risky to do blind

- **Splitting the seven very long functions (#11).** `lms_pipeline_loop_emit`
  (950), `lms_build_graph` (1085) and `lms_emit_pipeline_walk` (590) carry dozens
  of mutually-dependent locals; every plausible split either passes fifteen
  arguments or promotes locals to a struct, and a promoted local that one half
  writes and the other half reads at the wrong time changes the schedule silently.
  `lms_emit_ctx` (`lms-construct.cc`) is the precedent for how to do it — the
  emitter already *is* split into six phases over a context — so the pattern for
  `lms.cc`'s emit phase exists; it just needs a build to verify.
- **Unifying the lifetime degree (#10).** The four stage counts agree; the ~20
  degree computations do not — three different clampings for what is nominally
  `ceil (life / II)`. Choosing one would change MVE degrees, hence the kernel
  unroll factor, hence allocation. Worth doing *with* measurement, because the
  disagreement is more likely a bug than a design; not worth doing without.
- **Arguing the assertions (#14).** Adding the loop number and insn UID is cheap
  and right, but touching `lms-unfold.cc`'s five and `lms-construct.cc`'s
  `gcc_assert (hwreg >= 0)` means editing the two files most likely to be under
  edit, for a diagnostic improvement. Bundle it with the next change there.

## 6. What the confidence rests on (no build was run)

For every change: the replaced text and the helper body were compared
**character by character** and the replacement was applied by an exact-match
script that asserts a unique occurrence, so a silent partial match is
impossible. Beyond that:

- **#1** — the six loops were literally the same four lines; the helper's bound is
  `LVX_GPR_FIRST_REGNO..LVX_GPR_LAST_REGNO` = 0..63, read out of the checked-in
  generated `lvx-registers.h`, i.e. exactly the old `r < 64`. Every call site's
  accumulator was verified to be initialised to 0, so `=` is equivalent to the
  `|=` it replaces.
- **#2** — diffed the two prologues; identical including comment wording. The only
  behavioural question is ordering, and nothing between the removed lines and
  `hard = *reserved` reads `*reserved`.
- **#3, #4** — pure functions of their arguments with no state.
- **#5** — `lms_makespan` adds `i < asap.length ()` to the loop; both call sites
  index `height[i]` for all `i < n` already, so a shorter `height` was already
  undefined behaviour, not a different answer.
- **#7** — the helper re-checks `NONDEBUG_INSN_P`, which the caller has just
  established, and sets `*c` with the same `INTVAL` the caller then recomputed.
  `pat` is still live for the `addr_code` recording on the failure path.
- Mechanical checks run: brace/paren balance per file (all zero), no added line
  over 80 columns, no shadowed local introduced (checked the enclosing scopes of
  the two new `int last` / `int nr`), `REG_NREGS` is an 8-bit bit-field so the
  `(int)` cast is well-formed, `STATIC_ASSERT` is `system.h`'s, and every new
  declaration is in a header the using TU includes (`lms.h` for `lms_def_nregs`,
  since `lms-rcms.cc` includes only that one; `lms-int.h` for the other three).
- Not checked by compilation. The residual risk is a typo that the brace and
  column checks would not catch — most plausibly a wrong identifier in one of the
  six `lms_avail_mask` call sites, which the diff review in §4 covers.

## 7. `git diff --stat`

```
 gcc/config/lvx/lms-construct.cc |  54 +++----------------
 gcc/config/lvx/lms-graph.cc     |  73 +++++++++++++++++++------
 gcc/config/lvx/lms-int.h        |  20 +++++++
 gcc/config/lvx/lms-liverange.cc | 114 +++++++++++++++++++++++++++-------------
 gcc/config/lvx/lms-rcms.cc      |   8 +--
 gcc/config/lvx/lms.cc           | 105 ++++++++----------------------------
 gcc/config/lvx/lms.h            |   6 +++
 7 files changed, 192 insertions(+), 188 deletions(-)
```
