;; -*- scheme -*-
;; What an instruction IS.  Semantic, hand-written, and deliberately saying
;; nothing about which slot it occupies or how long it takes: the slot is the
;; "issue" attribute, generated from the machine description, and the latency
;; is in scheduling.md.  Keeping the three apart is what lets a second LVX
;; core cost one file of latencies instead of a thousand edits.

(define_attr "type"
 "all,
  nop,
  ghost,
  alu,
  imul,
  imadd,
  idiv,
  fmuls,
  fmadds,
  fmuld,
  fmaddd,
  fcvt,
  fcvts,
  fdotp,
  fdmda,
  fdiv,
  load,
  xload,
  store,
  xstore,
  aload,
  aloadc,
  atomic,
  copy,
  cache,
  prefetch,
  branch,
  branch2,
  jump,
  ijump,
  sysget,
  sysiget,
  sysset,
  xmoveto,
  xmovef,
  xcopy,
  ext,
  ext_int,
  ext_float"
  (const_string "alu"))

;; Which variant of a memory access this is, in the MDS sense: LD, LD.S, LD.U
;; and LD.US are one instruction carrying the "variant" modifier, not four
;; instructions -- which is why the variant is an attribute of its own and not
;; two more values of "type" above.
;;
;; The default reads the variant off the RTL, from the address space of the
;; memory touched or from the modifier string a builtin passed, so no pattern
;; has to state it.  A pattern whose instruction has no cached form at all
;; overrides it.
;;
;; Nothing but the load latency in scheduling.md keys on this.

;; THE VALUES MUST MATCH lvx-mds' lvx-family/BE/GCC/scheduling-types.md, which
;; is where an instruction class's variant gating is authored BY HAND and from
;; which generated scheduling.md gets `variant" "uncached,streaming"'.  The two
;; sides live in different repositories and nothing checks them against each
;; other: a mismatch is a broken build, and only for whoever happens to rebuild.
;; (lvx-mds is adding that check to check-scheduling.py, which already knows the
;; set it emits.)
;;
;; `preload' was here until 2027-01-01.  The reason first given for removing it
;; -- that the ISA has no preload instruction -- was WRONG: xplb/xpld/xplh/
;; xplo/xplq/xplw are the extension unit's preload into an XBUFF, typed
;; `prefetch' above.  The real objection is that `preload' is not among
;; Modifier@variant's cases AND collides with that unrelated mechanism, so a
;; reader could go looking for xpl*.  It was a choice made in the generator,
;; not a reading of the description.
(define_attr "variant" "cached,speculate,uncached,streaming"
  (cond [(match_test "lvx_insn_variant (insn) == LVX_VARIANT_SPECULATE")
	   (const_string "speculate")
	 (match_test "lvx_insn_variant (insn) == LVX_VARIANT_L1BYPASS")
	   (const_string "uncached")
	 (match_test "lvx_insn_variant (insn) == LVX_VARIANT_STREAMING")
	   (const_string "streaming")]
	(const_string "cached")))
