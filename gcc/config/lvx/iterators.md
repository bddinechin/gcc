;; Mapping between modes and suffixes used by LSU instruction mnemonics.
(define_mode_attr lsusize [
  (QI "b")
  (HI "h")
  (HF "h")
  (SI "w")
  (SF "w")
  (HC "w")
  (DI "d")
  (DF "d")
  (SC "d")
  (TI "q")
  (DC "q")
  (OI "o")
  (V8QI "d")
  (V4HI "d")
  (V4HF "d")
  (V2SI "d")
  (V2SF "d")
  (V16QI "q")
  (V8HI "q")
  (V8HF "q")
  (V4SI "q")
  (V2DI "q")
  (V4SF "q")
  (V2DF "q")
  (V32QI "o")
  (V16HI "o")
  (V16HF "o")
  (V8SI "o")
  (V4DI "o")
  (V8SF "o")
  (V4DF "o")
])

;; Zero extension for LSU when applicable (mode narrower than a register).
(define_mode_attr lsusizezx [
  (QI "bz")
  (HI "hz")
  (HF "hz")
  (SI "wz")
  (SF "wz")
  (HC "wz")
  (DI "d")
  (DF "d")
  (SC "d")
  (TI "q")
  (DC "q")
  (OI "o")
  (V8QI "d")
  (V4HI "d")
  (V4HF "d")
  (V2SI "d")
  (V2SF "d")
  (V16QI "q")
  (V8HI "q")
  (V8HF "q")
  (V4SI "q")
  (V2DI "q")
  (V4SF "q")
  (V2DF "q")
  (V32QI "o")
  (V16HI "o")
  (V16HF "o")
  (V8SI "o")
  (V4DI "o")
  (V8SF "o")
  (V4DF "o")
])

;; Code iterator for sign/zero extension.
(define_code_iterator ANY_EXTEND [sign_extend zero_extend])

;; Sign-extending or zero-extending sub-word load instructions.
(define_code_attr lsux [
  (sign_extend "s")
  (zero_extend "z")
])

;; Code iterator for the even/odd conditional patterns.
(define_code_iterator EQNE [eq ne])

;; Code attribute to generate "even" or "odd".
(define_code_attr evenodd [
  (eq "even")
  (ne "odd")
])

;; Code attribute to generate "any" or "none", the ccbcomp values that test
;; the AND of the two register operands rather than comparing them.
(define_code_attr anynone [
  (eq "none")
  (ne "any")
])

;; Binary saturating shift code iterator, for the byte-lane LITE patterns.
(define_code_iterator BINSHLRL [
  ss_ashift
  us_ashift
])

(define_code_attr binshlrl [
  (ss_ashift "SS_ASHIFT")
  (us_ashift "US_ASHIFT")
])

;; Code attribute for mapping ALU code to prefix of pattern name.
(define_code_attr prefix [
  (bswap "bswap")
  (neg "neg")
  (ss_neg "ssneg")
  (abs "abs")
  (ss_abs "ssabs")
  (clrsb "clrsb")
  (clz "clz")
  (ctz "ctz")
  (popcount "popcount")
  (not "one_cmpl")
  (plus "add")
  (ss_plus "ssadd")
  (us_plus "usadd")
  (minus "sub")
  (ss_minus "sssub")
  (us_minus "ussub")
  (mult "mul")
  (div "div")
  (udiv "udiv")
  (mod "mod")
  (umod "umod")
  (smin "smin")
  (smax "smax")
  (umin "umin")
  (umax "umax")
  (and  "and")
  (ior  "ior")
  (xor  "xor")
  (ashift "ashl")
  (ss_ashift "ssashl")
  (us_ashift "usashl")
  (ashiftrt "ashr")
  (lshiftrt "lshr")
  (rotate "rotl")
  (rotatert "rotr")
])

;; Code attribute for mapping ALU code to instruction mnemonic stem.
(define_code_attr stem [
  (neg "neg")
  (ss_neg "negs")
  (abs "abs")
  (ss_abs "abss")
  (clrsb "cls")
  (clz "clz")
  (ctz "ctz")
  (popcount "cbs")
  (not "not")
  (plus "add")
  (ss_plus "adds")
  (us_plus "addus")
  (minus "sbf")
  (ss_minus "sbfs")
  (us_minus "sbfus")
  (smin "min")
  (smax "max")
  (umin "minu")
  (umax "maxu")
  (ashift "sll")
  (ss_ashift "sls")
  (us_ashift "slus")
  (ashiftrt "sra")
  (lshiftrt "srl")
  (rotate "rol")
  (rotatert "ror")
])

;; Iterator for SI, QI and HI modes
(define_mode_iterator SHORT [  QI HI SI])

;; Sub-word integer modes (QI, HI).  LVX has no native QI/HI arithmetic — C
;; promotes narrow integer operands to int (SImode) — so these modes normally
;; never reach RTL.  The exception is the lane-mask: get_mask_mode hands back a
;; QImode (or HImode) bit-per-lane mask, and composing two masks with a boolean
;; operator (e.g. _mm_cmpunord_pd = isnan(a) & isnan(b)) emits an (and:QI ...)
;; that had no matching insn — an ICE at the vregs pass.  The 32-bit word
;; logicals compute the low bits correctly, which is all a QI/HI value defines.
(define_mode_iterator QIHI [  QI HI])

;; Iterator for the scalar floating-point compare modes: FCOMPH, FCOMPW and
;; FCOMPD, all on both cores.  HF compares natively rather than widening to SF.
(define_mode_iterator ALLF [  HF SF DF])

;; Scalar modes used by the mov pattern that fit in a register.
;; TI and OI and to be handled elsewhere.
;; (define_mode_iterator ALLIF [  QI HI HF SI SF DI DF])
(define_mode_iterator ALLIF [  QI HI HF SI SF DI DF])

;; Attribute for ALLIF copies (COPYW, COPYD, COPYQ, COPYO).
(define_mode_attr copyx [
  (QI "w")
  (HI "w")
  (HF "w")
  (SI "w")
  (SF "w")
  (DI "d")
  (DF "d")
  (HC "w")
  (SC "d")
  (TI "q")
  (DC "q")
  (OI "o")
])

(define_mode_iterator ALLP [  SI DI])

(define_mode_iterator P [(SI "Pmode == SImode") (DI "Pmode == DImode")])

(define_mode_iterator SIDI [  SI DI])

;; The 32-bit immediate a pattern may take depends on how wide its result is.
;; A `*W` instruction produces a 32-bit result, so bit 31's sign-extension to
;; 64 bits is invisible to it and the widest immediate it accepts is the
;; "wrapped" 32-bit constant, W32 -- which also covers the values 0x80000000
;; through 0xFFFFFFFF that a signed I32 rejects.  A `*D` instruction consumes
;; the same field as a 64-bit value, sign-extended, so only I32 is faithful
;; there: giving it W32 made `cmoved $r0 = 0xFFFFFFFF` write -1 (fixed
;; 2026-09-25).  These attributes carry that distinction through the mode
;; iterators that mix the two widths.
(define_mode_attr imm32pred [
  (QI "register_w32_operand") (HI "register_w32_operand")
  (HF "register_w32_operand") (SI "register_w32_operand")
  (SF "register_w32_operand") (DI "register_s32_operand")
  (DF "register_s32_operand")
])

(define_mode_attr imm32cons [
  (QI "W32") (HI "W32") (HF "W32") (SI "W32") (SF "W32")
  (DI "I32") (DF "I32")
])

;; Type suffix and length for materializing a symbol depending on pointer
;; size.  Alternatives using these should only be enabled for valid
;; pointer modes: SI or DI. Anything else is an error.
;; Values 999 are used for modes where the alternative must be disabled.
(define_mode_attr symlen1 [
  (SI "_x") (DI "_x2") (QI "") (HI "") (HF "") (SF "") (DF "")])
(define_mode_attr symlen2 [
  (SI "8") (DI "12") (QI "999") (HI "999") (HF "999") (SF "999") (DF "999")])

;; Iterator for Atomic Integer modes
(define_mode_iterator AI [  QI HI SI DI TI])

;; Iterator for Atomic Integer modes supported by Compare And Swap.  TI is in:
;; acswapq is a real instruction, and the ISS that could not run it was QEMU,
;; which this project has not used since gem5 became the simulator.  Enabling
;; it makes a 128-bit __atomic_compare_exchange lock-free, where it was a
;; libatomic call -- something base RISC-V cannot do at all.
(define_mode_iterator ACSI [  QI HI SI DI TI])

;; The modes the atomic read-modify-write instructions cover: a byte, a half
;; word, a word and a double word.  The ISA has al* and as* at all four, which
;; is what RISC-V gets only with Zabha -- so no masking loop is ever needed
;; here, unlike riscv's subword_atomic_fetch_strong_* path.  TI is absent
;; because only acswap reaches 128 bits (acswapq), not the RMW families.
(define_mode_iterator AMO [QI HI SI DI])

;; The read-modify-write operations the ISA performs in ONE instruction, and
;; the mnemonic infix each takes.  `sub' is not here: there is no alsbf, and a
;; subtract is an add of the negation, which is what riscv does with amoadd.
;; `nand' is not here either -- no instruction computes it -- so it keeps the
;; compare-and-swap loop.  min/max/minu/maxu exist in the ISA (almin, almax,
;; alminu, almaxu) but GCC has no standard optab for an atomic min or max, the
;; same reason riscv never emits amomin: they are reachable through a builtin
;; only.
(define_code_iterator amo_op [plus and ior xor])
(define_code_attr amo_mnemonic [(plus "add") (and "and") (ior "ior") (xor "eor")])

;; The atomic min and max, signed and unsigned.  Separate from amo_op because
;; GCC has no standard optab for an atomic minimum -- the same reason riscv
;; never emits amomin/amomax -- so these are reachable through a builtin only
;; and need no entry in the lvx_amo_code table.  The operands are ordered at
;; the ACCESS width, so a byte 0xff is -1 to almin and 255 to alminu, which is
;; why the signed and unsigned forms are different instructions and the
;; builtins take correspondingly signed and unsigned C types.
(define_code_iterator amo_mm [smin smax umin umax])
(define_code_attr amo_mm_mnemonic
  [(smin "min") (smax "max") (umin "minu") (umax "maxu")])

;; Iterator for atomic binary operations
;; (mult op stands for nand)
(define_code_iterator atomic_op [plus ior xor minus and mult])
(define_code_attr atomic_optab [
  (plus "add")
  (ior "or")
  (xor "xor")
  (minus "sub")
  (and "and")
  (mult "nand")])

;; Iterator for the modes tested by cbranch<m>4
(define_mode_iterator CBRANCH [
  SI HF SF DI DF TI
])

;; Iterator for the integer modes that fit in a GPR.
(define_mode_iterator WI [
  QI HI SI DI
])

;; Iterator for the scalar modes that fit in a GPR.
(define_mode_iterator SCALAR [
  QI HI HF SI SF DI DF
])

;; Iterator for the modes that fit in a GPR.
(define_mode_iterator FITGPR [
  QI HI HF SI SF DI DF
])

;; Iterator for all 128-bit real modes.
(define_mode_iterator ALL128 [
  TI
  V16QI V8HI V8HF V4SI V2DI V4SF V2DF
])

;; Iterator for the 128-bit vector modes.
(define_mode_iterator SIMD128 [
  V16QI V8HI V8HF V4SI V2DI V4SF V2DF
])

;; Iterator for all 256-bit modes.
(define_mode_iterator ALL256 [
  OI
  V32QI V16HI V16HF V8SI V4DI V8SF V4DF
])

(define_mode_iterator ALL256X [
  V1OI OI
  V32QI V16HI V16HF V8SI V4DI V8SF V4DF
])

;; Iterator for the 256-bit vector modes.
(define_mode_iterator SIMD256 [
  V32QI V16HI V16HF V8SI V4DI V8SF V4DF
])

;; Iterator for all 512-bit modes.
(define_mode_iterator ALL512 [
  V64QI V32HI V32HF V16SI V8DI V16SF V8DF
])

;; Iterator for the 512-bit vector modes.
(define_mode_iterator SIMD512 [
  V64QI V32HI V32HF V16SI V8DI V16SF V8DF
])

;; Iterator for all SIMD modes that have a compare.
(define_mode_iterator SIMDCMP [
  V16QI V8HI V8HF V4SI V2DI V4SF V2DF
  V32QI V16HI V16HF V8SI V4DI V8SF V4DF
  V64QI V32HI V32HF V16SI V8DI V16SF V8DF
])

;; Iterator for all the SIMD modes.
(define_mode_iterator SIMDALL [
  V16QI V8HI V8HF V4SI V2DI V4SF V2DF
  V32QI V16HI V16HF V8SI V4DI V8SF V4DF
  V64QI V32HI V32HF V16SI V8DI V16SF V8DF
])

;; Iterator for all scalar and vector integer modes (up to 256-bit)
(define_mode_iterator ALLIV [
  QI HI SI DI TI OI
  V16QI V8HI V4SI V2DI
  V32QI V16HI V8SI V4DI
  V64QI V32HI V16SI V8DI
])

;; Iterator for all modes (integer, float, vector) for MOV*CC.
(define_mode_iterator ALLIFV [
  QI HI HF SI SF DI DF TI OI
  V16QI V8HI V8HF V4SI V2DI V4SF V2DF
  V32QI V16HI V16HF V8SI V4DI V8SF V4DF
  V64QI V32HI V32HF V16SI V8DI V16SF V8DF
])

;; Attribute for arithmetic scalar and vector suffixes.
(define_mode_attr suffix [
  (QI      "b")
  (HI      "h")
  (SI      "w")
  (DI      "d")
  (TI      "q")
  (HF      "h")
  (SF      "w")
  (DF      "d")
  (V1OI    "o")
  (V2OI    "x")
  (V4OI    "v")
  (V2QI    "bo")
  (V2HI    "hq")
  (V8QI    "bo")
  (V4HI    "hq")
  (V4HF    "hq")
  (V2SI    "wp")
  (V2SF    "wp")
  (V1DI    "du")
  (V16QI   "bx")
  (V8HI    "ho")
  (V8HF    "ho")
  (V4SI    "wq")
  (V4SF    "wq")
  (V2DI    "dp")
  (V2DF    "dp")
  (V32QI   "bv")
  (V16HI   "hx")
  (V16HF   "hx")
  (V8SI    "wo")
  (V8SF    "wo")
  (V4DI    "dq")
  (V4DF    "dq")
  (V64QI   "bt")
  (V32HI   "hv")
  (V32HF   "hv")
  (V16SI   "wx")
  (V16SF   "wx")
  (V8DI    "do")
  (V8DF    "do")
])

;; Attribute for LSU and EXT builtin vector suffixes.
(define_mode_attr lsvs [
  (DI      "d")
  (DF      "fd")
  (SC      "fwc")
  (TI      "q")
  (OI      "o")
  (V8QI    "bo")
  (V4HI    "hq")
  (V4HF    "fhq")
  (V2SI    "wp")
  (V2SF    "fwp")
  (V1DI    "d_")
  (V16QI   "bx")
  (V8HI    "ho")
  (V8HF    "fho")
  (V4SI    "wq")
  (V4SF    "fwq")
  (V2DI    "dp")
  (V2DF    "fdp")
  (V32QI   "bv")
  (V16HI   "hx")
  (V16HF   "fhx")
  (V8SI    "wo")
  (V8SF    "fwo")
  (V4DI    "dq")
  (V4DF    "fdq")
  (V64QI   "bt")
  (V32HI   "hv")
  (V32HF   "fhv")
  (V16SI   "wx")
  (V16SF   "fwx")
  (V8DI    "do")
  (V8DF    "fdo")
])

;; Attribute to get the inner MODE of a vector mode.
(define_mode_attr INNER [
  (QI      "QI")
  (HI      "HI")
  (SI      "SI")
  (HF      "HF")
  (SF      "SF")
  (DI      "DI")
  (DF      "DF")
  (SC      "SC")
  (V8QI    "QI")
  (V4HI    "HI")
  (V4HF    "HF")
  (V2SI    "SI")
  (V2SF    "SF")
  (V1DI    "DI")
  (V16QI   "QI")
  (V8HI    "HI")
  (V8HF    "HF")
  (V4SI    "SI")
  (V4SF    "SF")
  (V2DI    "DI")
  (V2DF    "DF")
  (V32QI   "QI")
  (V16HI   "HI")
  (V16HF   "HF")
  (V8SI    "SI")
  (V8SF    "SF")
  (V4DI    "DI")
  (V4DF    "DF")
  (V64QI   "QI")
  (V32HI   "HI")
  (V32HF   "HF")
  (V16SI   "SI")
  (V16SF   "SF")
  (V8DI    "DI")
  (V8DF    "DF")
])

;; Attribute to get the inner mode of a vector mode.
(define_mode_attr inner [
  (QI      "qi")
  (HI      "hi")
  (SI      "si")
  (HF      "hf")
  (SF      "sf")
  (DI      "di")
  (DF      "df")
  (SC      "sc")
  (V8QI    "qi")
  (V4HI    "hi")
  (V4HF    "hf")
  (V2SI    "si")
  (V2SF    "sf")
  (V1DI    "di")
  (V16QI   "qi")
  (V8HI    "hi")
  (V8HF    "hf")
  (V4SI    "si")
  (V4SF    "sf")
  (V2DI    "di")
  (V2DF    "df")
  (V32QI   "qi")
  (V16HI   "hi")
  (V16HF   "hf")
  (V8SI    "si")
  (V8SF    "sf")
  (V4DI    "di")
  (V4DF    "df")
  (V64QI   "qi")
  (V32HI   "hi")
  (V32HF   "hf")
  (V16SI   "si")
  (V16SF   "sf")
  (V8DI    "di")
  (V8DF    "df")
])

(define_mode_attr MASK [
  (V8QI    "V8QI")
  (V4HI    "V4HI")
  (V4HF    "V4HI")
  (V2SI    "V2SI")
  (V2SF    "V2SI")
  (V16QI   "V16QI")
  (V8HI    "V8HI")
  (V8HF    "V8HI")
  (V4SI    "V4SI")
  (V4SF    "V4SI")
  (V2DI    "V2DI")
  (V2DF    "V2DI")
  (V32QI   "V32QI")
  (V16HI   "V16HI")
  (V16HF   "V16HI")
  (V8SI    "V8SI")
  (V8SF    "V8SI")
  (V4DI    "V4DI")
  (V4DF    "V4DI")
  (V64QI   "V64QI")
  (V32HI   "V32HI")
  (V32HF   "V32HI")
  (V16SI   "V16SI")
  (V16SF   "V16SI")
  (V8DI    "V8DI")
  (V8DF    "V8DI")
  (HF      "HI")
  (SF      "SI")
  (DF      "DI")
])

;; Attribute to get the mask mode of a vector mode.
(define_mode_attr mask [
  (V8QI    "v8qi")
  (V4HI    "v4hi")
  (V4HF    "v4hi")
  (V2SI    "v2si")
  (V2SF    "v2si")
  (V16QI   "v16qi")
  (V8HI    "v8hi")
  (V8HF    "v8hi")
  (V4SI    "v4si")
  (V4SF    "v4si")
  (V2DI    "v2di")
  (V2DF    "v2di")
  (V32QI   "v32qi")
  (V16HI   "v16hi")
  (V16HF   "v16hi")
  (V8SI    "v8si")
  (V8SF    "v8si")
  (V4DI    "v4di")
  (V4DF    "v4di")
  (V64QI   "v64qi")
  (V32HI   "v32hi")
  (V32HF   "v32hi")
  (V16SI   "v16si")
  (V16SF   "v16si")
  (V8DI    "v8di")
  (V8DF    "v8di")
])

;; Attribute to get the wide MODE of a vector mode.
(define_mode_attr QUAD [
  (V16QI   "V32QI")
  (V8HI    "V16HI")
  (V8HF    "V16HF")
  (V4SI    "V8SI")
  (V4SF    "V8SF")
  (V2DI    "V4DI")
  (V2DF    "V4DF")
])

(define_mode_attr lane [
  (V16QI "b") (V8HI "h") (V8HF "h") (V4SI "w") (V4SF "w") (V2DI "d") (V2DF "d")
])

;; The 128-bit integer SIMD modes, and their bit-per-lane GPR mask (COMP* packs
;; one bit per lane into it, BLEND* reads it -- see lvx_get_mask_mode): HImode
;; for V16QI's 16 lanes, QImode for the 8/4/2 lanes of the others.  <compx> is
;; the COMP*/BLEND* mnemonic suffix for the lane width.
(define_mode_iterator SIMD128I [V16QI V8HI V4SI V2DI])

;; The 128-bit float SIMD modes take the same GPR bit-mask, produced by FCOMP*
;; (no byte float, so no bx), and their selects blend through the int sibling.
(define_mode_iterator SIMD128F [V8HF V4SF V2DF])

;; The 256-bit modes wear the same bit-per-lane GPR mask, but a COMP*/FCOMP*
;; only reaches 128 bits: their vec_cmp compares the two halves and stitches the
;; masks with INSFD (lvx_lower_comparison), and their vcond_mask blends each
;; 128-bit half with its slice of that mask (lvx_expand_256_blend).
(define_mode_iterator SIMD256I [V32QI V16HI V8SI V4DI])
(define_mode_iterator SIMD256F [V16HF V8SF V4DF])

;; The modes a conditional (masked) arithmetic optab is offered for -- the union
;; of the four iterators above, which is every mode that has both an `add<mode>3'
;; and a `vcond_mask_<mode><lanemask>', the two halves cond_<optab> is built from.
;; Not shared with MASKMEM, which happens to hold the same fourteen modes for an
;; unrelated reason (the widths MASKM can address); an access width and an
;; arithmetic lane shape are free to diverge, and a single iterator standing for
;; both would hide it when they do.
;; The scalar integer modes lvx_get_mask_mode hands out as lane masks: QI for 2, 4
;; and 8 lanes, HI for 16, SI for 32.  One mode serves several lane counts, which
;; is exactly why `while_ult<m><n>' takes the lane count as operand 3 whenever the
;; mask mode is not a vector mode (internal-fn.cc, "the exact vector length may not
;; be clear to the backend").
(define_mode_iterator LANEMASKM [QI HI SI])

(define_mode_iterator CONDOP [
  V16QI V8HI V8HF V4SI V2DI V4SF V2DF
  V32QI V16HI V16HF V8SI V4DI V8SF V4DF
])

(define_mode_attr LANEMASK [
  (V16QI "HI") (V8HI "QI") (V4SI "QI") (V2DI "QI")
  (V8HF "QI") (V4SF "QI") (V2DF "QI")
  (V32QI "SI") (V16HI "HI") (V8SI "QI") (V4DI "QI")
  (V16HF "HI") (V8SF "QI") (V4DF "QI")
])

(define_mode_attr lanemask [
  (V16QI "hi") (V8HI "qi") (V4SI "qi") (V2DI "qi")
  (V8HF "qi") (V4SF "qi") (V2DF "qi")
  (V32QI "si") (V16HI "hi") (V8SI "qi") (V4DI "qi")
  (V16HF "hi") (V8SF "qi") (V4DF "qi")
])

;; The byte-enable mask a MASKM-prefixed access carries: one bit per byte of the
;; access, so it is the *access width* in bytes and not the lane count -- HI for
;; a 128-bit access, SI for a 256-bit one.  Distinct from <LANEMASK>, which is
;; the lane count: V4SI and V8SI share a QI lane mask but need HI and SI byte
;; masks, which is why the EXTB*D patterns come in (in,out) pairs.
(define_mode_attr BYTEMASK [
  (V16QI "HI") (V8HI "HI") (V8HF "HI") (V4SI "HI") (V2DI "HI")
                                       (V4SF "HI") (V2DF "HI")
  (V32QI "SI") (V16HI "SI") (V16HF "SI") (V8SI "SI") (V4DI "SI")
                                         (V8SF "SI") (V4DF "SI")
])

(define_mode_attr bytemask [
  (V16QI "hi") (V8HI "hi") (V8HF "hi") (V4SI "hi") (V2DI "hi")
                                       (V4SF "hi") (V2DF "hi")
  (V32QI "si") (V16HI "si") (V16HF "si") (V8SI "si") (V4DI "si")
                                         (V8SF "si") (V4DF "si")
])

;; Every vector a MASKM access can carry, both widths and both element kinds.
;; The optab expanders are shared; the insns they pick differ (lq/sq against
;; lo/so).  The float modes belong here for the same reason their mask does:
;; MASKM takes byte enables, and EXTB{2,4,8}D widens a lane mask by element
;; SIZE, so a V2DF access is byte-for-byte a V2DI one.  Without them the
;; vectorizer cannot use partial vectors on a float loop at all -- it reports
;; "the target doesn't have the appropriate partial vectorization load or
;; store" and falls back to a scalar epilogue.
(define_mode_iterator MASKMEM [
  V16QI V8HI V8HF V4SI V2DI V4SF V2DF
  V32QI V16HI V16HF V8SI V4DI V8SF V4DF
])

;; The COMP*/BLEND* lane-shape suffix.  It is set by the element, not the
;; vector width, so a 256-bit mode carries its 128-bit sibling's suffix -- what
;; its per-half COMP*/BLEND* use.
(define_mode_attr compx [
  (V16QI "bx") (V8HI "ho") (V4SI "wq") (V2DI "dp")
  (V8HF "ho") (V4SF "wq") (V2DF "dp")
  (V32QI "bx") (V16HI "ho") (V8SI "wq") (V4DI "dp")
  (V16HF "ho") (V8SF "wq") (V4DF "dp")
])

;; A float SIMD mode's integer sibling of the same lane width, for the bitcast
;; that lets a float select reuse the integer BLEND* (a lane bit-select).
(define_mode_attr vintmode [
  (V8HF "V8HI") (V4SF "V4SI") (V2DF "V2DI")
  (V16HF "V16HI") (V8SF "V8SI") (V4DF "V4DI")
])

(define_mode_attr WIDE [
  (V8QI    "V8HI")
  (V4HI    "V4SI")
  (V4HF    "V4SF")
  (V2SI    "V2DI")
  (V2SF    "V2DF")
  (V16QI   "V16HI")
  (V8HI    "V8SI")
  (V8HF    "V8SF")
  (V4SI    "V4DI")
  (V4SF    "V4DF")
  (V32QI   "V32HI")
  (V16HI   "V16SI")
  (V16HF   "V16SF")
  (V8SI    "V8DI")
  (V8SF    "V8DF")
])

;; Attribute to get the wide mode of a vector mode.
(define_mode_attr wide [
  (V8QI    "v8hi")
  (V4HI    "v4si")
  (V4HF    "v4sf")
  (V2SI    "v2di")
  (V2SF    "v2df")
  (V16QI   "v16hi")
  (V8HI    "v8si")
  (V8HF    "v8sf")
  (V4SI    "v4di")
  (V4SF    "v4df")
  (V32QI   "v32hi")
  (V16HI   "v16si")
  (V16HF   "v16sf")
  (V8SI    "v8di")
  (V8SF    "v8df")
])

;; Attribute to get the widening suffix of a vector mode.
(define_mode_attr narrowx [
  (V8HF    "who")
  (V4SF    "dwq")
  (V16HF   "who")
  (V8SF    "dwq")
])

(define_mode_attr widenx [
  (V8QI    "bho")
  (V4HI    "hwq")
  (V4HF    "hwq")
  (V2SI    "wdp")
  (V2SF    "wdp")
  (V16QI   "bhx")
  (V8HI    "hwo")
  (V8HF    "hwo")
  (V4SI    "wdq")
  (V4SF    "wdq")
  (V32QI   "bhv")
  (V16HI   "hwx")
  (V16HF   "hwx")
  (V8SI    "wdo")
  (V8SF    "wdo")
])

;; Attribute to get the half MODE of a vector mode.
(define_mode_attr HALF [
  (V1OI    "TI")
  (OI      "TI")
  (V16QI   "V8QI")
  (V8HI    "V4HI")
  (V8HF    "V4HF")
  (V4SI    "V2SI")
  (V4SF    "V2SF")
  (V2DI    "DI")
  (V2DF    "DF")
  (V32QI   "V16QI")
  (V16HI   "V8HI")
  (V16HF   "V8HF")
  (V8SI    "V4SI")
  (V8SF    "V4SF")
  (V4DI    "V2DI")
  (V4DF    "V2DF")
  (V64QI   "V32QI")
  (V32HI   "V16HI")
  (V32HF   "V16HF")
  (V16SI   "V8SI")
  (V16SF   "V8SF")
  (V8DI    "V4DI")
  (V8DF    "V4DF")
  (V2OI    "V1OI")
  (V4OI    "V2OI")
  (V8OI    "V4OI")
  (V16OI   "V8OI")
  (V32OI   "V16OI")
])

;; Attribute to get the half mode of a vector mode.
(define_mode_attr half [
  (OI      "ti")
  (V16QI   "v8qi")
  (V8HI    "v4hi")
  (V8HF    "v4hf")
  (V4SI    "v2si")
  (V4SF    "v2sf")
  (V2DI    "di")
  (V2DF    "df")
  (V32QI   "v16qi")
  (V16HI   "v8hi")
  (V16HF   "v8hf")
  (V8SI    "v4si")
  (V8SF    "v4sf")
  (V4DI    "v2di")
  (V4DF    "v2df")
  (V64QI   "v32qi")
  (V32HI   "v16hi")
  (V32HF   "v16hf")
  (V16SI   "v8si")
  (V16SF   "v8sf")
  (V8DI    "v4di")
  (V8DF    "v4df")
])

;; Attribute to get the half mask MODE of a vector mode.
(define_mode_attr HMASK [
  (V16QI   "V8QI")
  (V8HI    "V4HI")
  (V8HF    "V4HI")
  (V4SI    "V2SI")
  (V4SF    "V2SI")
  (V2DI    "DI")
  (V2DF    "DI")
  (V32QI   "V16QI")
  (V16HI   "V8HI")
  (V16HF   "V8HI")
  (V8SI    "V4SI")
  (V8SF    "V4SI")
  (V4DI    "V2DI")
  (V4DF    "V2DI")
  (V64QI   "V32QI")
  (V32HI   "V16HI")
  (V32HF   "V16HI")
  (V16SI   "V8SI")
  (V16SF   "V8SI")
  (V8DI    "V4DI")
  (V8DF    "V4DI")
])

;; Attribute to get the half mask mode of a vector mode.
(define_mode_attr hmask [
  (V16QI   "v8qi")
  (V8HI    "v4hi")
  (V8HF    "v4hi")
  (V4SI    "v2si")
  (V4SF    "v2si")
  (V2DI    "di")
  (V2DF    "di")
  (V32QI   "v16qi")
  (V16HI   "v8hi")
  (V16HF   "v8hi")
  (V8SI    "v4si")
  (V8SF    "v4si")
  (V4DI    "v2di")
  (V4DF    "v2di")
  (V64QI   "v32qi")
  (V32HI   "v16hi")
  (V32HF   "v16hi")
  (V16SI   "v8si")
  (V16SF   "v8si")
  (V8DI    "v4di")
  (V8DF    "v4di")
])

;; Attribute to get the half wide MODE of a vector mode.
(define_mode_attr HWIDE [
  (V8QI    "V4HI")
  (V4HI    "V2SI")
  (V4HF    "V2SF")
  (V2SI    "DI")
  (V2SF    "DF")
  (V16QI   "V8HI")
  (V32QI   "V16HI")
  (V64QI   "V32HI")
  (V8HI    "V4SI")
  (V8HF    "V4SF")
  (V4SI    "V2DI")
  (V4SF    "V2DF")
  (V32QI   "V16HI")
  (V16HI   "V8SI")
  (V16HF   "V8SF")
  (V8SI    "V4DI")
  (V8SF    "V4DF")
  (V2HI     "SI")
  (V2SI     "DI")
])

;; Attribute to get the half wide mode of a vector mode.
(define_mode_attr hwide [
  (V8QI    "v4hi")
  (V4HI    "v2si")
  (V4HF    "v2sf")
  (V2SI    "di")
  (V2SF    "df")
  (V16QI   "v8hi")
  (V32QI   "v16hi")
  (V64QI   "v32hi")
  (V8HI    "v4si")
  (V8HF    "v4sf")
  (V4SI    "v2di")
  (V4SF    "v2df")
  (V32QI   "v16hi")
  (V16HI   "v8si")
  (V16HF   "v8sf")
  (V8SI    "v4di")
  (V8SF    "v4df")
])

;; Attribute to get the half widening suffix of a vector mode.
(define_mode_attr hwidenx [
  (V8QI    "bhq")
  (V4HI    "hwp")
  (V4HF    "hwp")
  (V2SI    "wd")
  (V2SF    "wd")
  (V16QI   "bho")
  (V32QI   "bhx")
  (V64QI   "bhv")
  (V8HI    "hwq")
  (V8HF    "hwq")
  (V4SI    "wdp")
  (V4SF    "wdp")
  (V32QI   "bhx")
  (V16HI   "hwo")
  (V16HF   "hwo")
  (V8SI    "wdq")
  (V8SF    "wdq")
])

;; Attribute to get the quarter MODE of a vector mode.
(define_mode_attr QUART [
  (V32QI   "V8QI")
  (V16HI   "V4HI")
  (V16HF   "V4HF")
  (V8SI    "V2SI")
  (V8SF    "V2SF")
  (V4DI    "DI")
  (V4DF    "DF")
  (V64QI   "V16QI")
  (V32HI   "V8HI")
  (V32HF   "V8HF")
  (V16SI   "V4SI")
  (V16SF   "V4SF")
  (V8DI    "V2DI")
  (V8DF    "V2DF")
])

;; Attribute to get the quarter mask MODE of a vector mode.
(define_mode_attr QMASK [
  (V32QI   "V8QI")
  (V16HI   "V4HI")
  (V16HF   "V4HI")
  (V8SI    "V2SI")
  (V8SF    "V2SI")
  (V4DI    "DI")
  (V4DF    "DI")
  (V64QI   "V16QI")
  (V32HI   "V8HI")
  (V32HF   "V8HI")
  (V16SI   "V4SI")
  (V16SF   "V4SI")
  (V8DI    "V2DI")
  (V8DF    "V2DI")
])

;; Iterator for all the Integral SIMD modes to which a vector can be unpacked.
(define_mode_iterator UNPACKI [
  V4SI V8SI V16SI
  V8HI V16HI V32HI
])

;; Attribute to get the packed mode of a vector
(define_mode_attr PACKI [
    (V2SI "V4HI")
    (V4SI "V8HI")
    (V8SI "V16HI")
    (V16SI "V32HI")

    (V4HI "V8QI")
    (V8HI "V16QI")
    (V16HI "V32QI")
    (V32HI "V64QI")
])

(define_mode_attr packi [
   ;(DI   "v2si")
    (V2DI "v4si")
    (V4DI "v8si")
    (V8DI "v16si")

    (V2SI  "v4hi")
    (V4SI  "v8hi")
    (V8SI  "v16hi")
    (V16SI "v32hi")

    (V4HI  "v8qi")
    (V8HI  "v16qi")
    (V16HI "v32qi")
    (V32HI "v64qi")
])

;; Attribute to get the trunc(ate) suffix of a vector mode.
(define_mode_attr truncx [
  (V8QI    "hbo")
  (V4HI    "whq")
  (V4HF    "whq")
  (V2SI    "dwp")
  (V2SF    "dwp")
  (V16QI   "hbx")
  (V8HI    "who")
  (V8HF    "who")
  (V4SI    "dwq")
  (V4SF    "dwq")
  (V32QI   "hbv")
  (V16HI   "whx")
  (V16HF   "whx")
  (V8SI    "dwo")
  (V8SF    "dwo")
])

;; Attribute to get the chunk MODE of a vector mode.
(define_mode_attr CHUNK [
  (V8QI    "V8QI")
  (V4HI    "V4HI")
  (V4HF    "V4HF")
  (V2SI    "V2SI")
  (V2SF    "V2SF")
  (V1DI    "V1DI")
  (DI      "DI")
  (DF      "DF")
  (V16QI   "V8QI")
  (V8HI    "V4HI")
  (V8HF    "V4HF")
  (V4SI    "V2SI")
  (V4SF    "V2SF")
  (V2DI    "DI")
  (V2DF    "DF")
  (V32QI   "V8QI")
  (V16HI   "V4HI")
  (V16HF   "V4HF")
  (V8SI    "V2SI")
  (V8SF    "V2SF")
  (V4DI    "DI")
  (V4DF    "DF")
  (V64QI   "V8QI")
  (V32HI   "V4HI")
  (V32HF   "V4HF")
  (V16SI   "V2SI")
  (V16SF   "V2SF")
  (V8DI    "DI")
  (V8DF    "DF")
  (V1OI    "V1OI")
  (V2OI    "V1OI")
  (V4OI    "V1OI")
  (V8OI    "V1OI")
  (V16OI   "V1OI")
  (V32OI   "V1OI")
])

;; Attribute to get the chunk mode of a vector mode.
(define_mode_attr chunk [
  (V8QI    "v8qi")
  (V4HI    "v4hi")
  (V4HF    "v4hf")
  (V2SI    "v2si")
  (V2SF    "v2sf")
  (V1DI    "v1di")
  (DI      "di")
  (DF      "df")
  (V16QI   "v8qi")
  (V8HI    "v4hi")
  (V8HF    "v4hf")
  (V4SI    "v2si")
  (V4SF    "v2sf")
  (V2DI    "di")
  (V2DF    "df")
  (V32QI   "v8qi")
  (V16HI   "v4hi")
  (V16HF   "v4hf")
  (V8SI    "v2si")
  (V8SF    "v2sf")
  (V4DI    "di")
  (V4DF    "df")
  (V64QI   "v8qi")
  (V32HI   "v4hi")
  (V32HF   "v4hf")
  (V16SI   "v2si")
  (V16SF   "v2sf")
  (V8DI    "di")
  (V8DF    "df")
])

;; Attribute to get the chunk suffix of a vector mode.
(define_mode_attr chunkx [
  (V8QI    "bo")
  (V4HI    "hq")
  (V4HF    "hq")
  (V2SI    "wp")
  (V2SF    "wp")
  (DI      "d")
  (DF      "d")
  (V16QI   "bo")
  (V8HI    "hq")
  (V8HF    "hq")
  (V4SI    "wp")
  (V4SF    "wp")
  (V2DI    "d")
  (V2DF    "d")
  (V32QI   "bo")
  (V16HI   "hq")
  (V16HF   "hq")
  (V8SI    "wp")
  (V8SF    "wp")
  (V4DI    "d")
  (V4DF    "d")
  (V64QI   "bo")
  (V32HI   "hq")
  (V32HF   "hq")
  (V16SI   "wp")
  (V16SF   "wp")
  (V8DI    "d")
  (V8DF    "d")
])

;; Iterator for the small element 128-bit vector FP modes.
(define_mode_iterator S128F [
  V8HF V4SF
])

;; Iterator for the small-element 128-bit vector integer modes -- the shifts,
;; which exist at every lane width including the byte (SLLBX, SRABX, SRLBX and
;; the saturating forms).
;;
;; The averages share it, and for the same reason rather than by coincidence:
;; AVGBX, AVGHO and AVGWQ exist but there is no AVGDP, so a 64-bit lane has no
;; average to name.  That used to be carried by HAVE_LVX_AVG_V2DI and friends
;; being 0 while the small-element ones were 1; the macros are gone and the
;; iterator is the record.
(define_mode_iterator S128I [
  V16QI V8HI V4SI
])

;; Iterator S128L.
(define_mode_iterator S128K [
  (V16QI "1") V8HI V4SI
])

;; Iterator for all the small element 128-bit vector integer modes.
(define_mode_iterator S128L [
  V16QI V8HI V4SI
])

(define_mode_iterator V128B [
  (V16QI "1")
  V8HI V8HF
  V4SI V4SF
  V2DI V2DF
])

;; Iterator for all the 128-bit vector FP modes.
(define_mode_iterator V128F [
  V8HF V4SF V2DF
])

;; Iterator for all the 128-bit vector FP modes without half float.
(define_mode_iterator V128G [
  V4SF V2DF
])

;; Iterator for the 128-bit vector integer modes.  The byte lanes belong here: ADDBX, SBFBX, MINBX,
;; MAXBX, ABSBX, NEGBX and the saturating forms all exist -- they were left
;; out while the byte modes were synthesised from half-word ones, the way this
;; port inherited from KV3_1, which the LVX ISA makes unnecessary.
(define_mode_iterator V128J [
  V16QI V8HI V4SI V2DI
])

;; Every 128-bit lane shape has a native rotate now that ROLBX/RORBX and
;; ROLHO/RORHO joined ROLWQ/RORWQ and ROLDP/RORDP: V16QI was synthesised from
;; half-word rotates and V8HI was lowered to shift-left/shift-right/or.
(define_mode_iterator V128R [
  V16QI V8HI V4SI V2DI
])

;; MINQ/MAXQ/MINUQ/MAXUQ: the 128-bit integer min and max, signed and unsigned.
;; The SPN carries the signedness (smin/umin), the mnemonic spells it as a `u'
;; infix, so the two attributes differ.
(define_code_iterator MINMAXQ [smin smax umin umax])
(define_code_attr minmaxq  [(smin "smin") (smax "smax") (umin "umin") (umax "umax")])
(define_code_attr minmaxqm [(smin "min")  (smax "max")  (umin "minu") (umax "maxu")])

;; The two rotate directions, which differ only by a letter in the mnemonic.
(define_code_iterator ROTCODE [rotate rotatert])
(define_code_attr rotm [(rotate "l") (rotatert "r")])

;; The bit-counting operations: CLZ, CLS, CTZ and CBS.  The byte lanes belong here
;; now -- CLZBX, CLSBX, CTZBX and CBSBX landed 2026-10-13, which is what this
;; iterator was waiting for and why it used to be "V128J without the byte lanes".
(define_mode_iterator V128CZ [
  V16QI V8HI V4SI V2DI
])

;; V128J minus V2DI: the 128-bit integer vector modes whose element add/sub/etc.
;; has a scalar-broadcast form (addho/addwq broadcast a sub-64-bit scalar from a
;; single register).  V2DI is excluded: a 64-bit element fills a whole register,
;; so adddp/subdp have no single-register broadcast -- a V2DI broadcast splats to
;; a pair first and uses the regular pair/pair form.
(define_mode_iterator V128JB [
  V8HI V4SI
])

;; Iterator V128L.
(define_mode_iterator V128K [
  (V16QI "1") V8HI V4SI V2DI
])

;; Iterator for all the 128-bit vector integer modes.
(define_mode_iterator V128L [
  V16QI V8HI V4SI V2DI
])

;; The integer multiply-add widths.  V4SI was conditioned out of both of
;; these while the ISA had no MADDWQ/MSBFWQ; it has since 2026-09-11.
(define_mode_iterator V128M [
  V16QI V8HI V4SI V2DI
])

;; Iterator V128K excluding VV128KDI.
(define_mode_iterator V128N [
  (V16QI "1") V8HI V4SI (V2DI "1")
])

;; Iterator for the small element 256-bit vector FP modes.
(define_mode_iterator S256F [
  V16HF V8SF
])

;; The same at 256 bits, two halves at a time.
(define_mode_iterator S256I [
  V32QI V16HI V8SI
])

;; Iterator S256L.
(define_mode_iterator S256K [
  (V32QI "1") V16HI V8SI
])

;; Iterator for all the small element 256-bit vector integer modes.
(define_mode_iterator S256L [
  V32QI V16HI V8SI
])

(define_mode_iterator V256B [
  (V32QI "1")
  V16HI V16HF
  V8SI V8SF
  V4DI V4DF
])

;; Iterator for all the 256-bit vector FP modes.
(define_mode_iterator V256F [
  V16HF V8SF V4DF
])

;; Iterator for all the 256-bit vector FP modes without half float.
(define_mode_iterator V256G [
  V8SF V4DF
])

;; Iterator for the 256-bit vector integer modes.  The byte lanes belong here: ADDBX, SBFBX, MINBX,
;; MAXBX, ABSBX, NEGBX and the saturating forms all exist -- they were left
;; out while the byte modes were synthesised from half-word ones, the way this
;; port inherited from KV3_1, which the LVX ISA makes unnecessary.
(define_mode_iterator V256J [
  V32QI V16HI V8SI V4DI
])

;; The same at 256 bits: each half is a 128-bit bit-count.  The byte lanes have
;; somewhere to split to now that CLZBX and its siblings exist.
(define_mode_iterator V256CZ [
  V32QI V16HI V8SI V4DI
])

;; The 256-bit rotate, two native 128-bit halves at a time.  Was: V256J minus
;; V4DI, the modes whose element rotate had
;; no native lane-rotate instruction (V4DI uses ROLDP two-halves instead).
(define_mode_iterator V256R [
  V32QI V16HI V8SI V4DI
])

;; Iterator V256L.
(define_mode_iterator V256K [
  (V32QI "1") V16HI V8SI V4DI
])

;; Iterator for all the 256-bit vector integer modes.
(define_mode_iterator V256L [
  V32QI V16HI V8SI V4DI
])

;; The integer multiply-add widths at 256 bits.
(define_mode_iterator V256M [
  V32QI V16HI V8SI V4DI
])

;; Iterator V256L excluding V4DI.
(define_mode_iterator V256N [
  (V32QI "1") V16HI V8SI (V4DI "1")
])

(define_mode_iterator V512B [
  (V64QI "1")
  V32HI V32HF
  V16SI V16SF
  V8DI V8DF
])

;; Iterator for the non-byte 512-bit vector integer modes.
(define_mode_iterator V512J [
  V32HI V16SI V8DI
])

;; Iterator for all the 512-bit vector FP modes.
(define_mode_iterator V512F [
  V32HF V16SF V8DF
])

;; Iterator for all the 512-bit vector FP modes without half float.
(define_mode_iterator V512G [
  V16SF V8DF
])

;; Iterator for all the 512-bit vector integer modes.
(define_mode_iterator V512L [
  V64QI V32HI V16SI V8DI
])

;; Iterator for the vector HF modes.
(define_mode_iterator VXHF [
  V8HF
  V16HF
  V32HF
])

;; The wider HF modes only -- V8HF is the single-instruction case (FIXEDHO/
;; FLOATHO), so the split expands cover just these, one V8HF chunk each.
(define_mode_iterator VXHFW [
  V16HF
  V32HF
])

;; Iterator for the vector SF modes.
(define_mode_iterator VXSF [
  V4SF
  V8SF
])

;; Iterator for the vector DF modes.
(define_mode_iterator VXDF [
  V2DF
  V4DF
])

;; The 512-bit byte mode alone: V16QI and V32QI reach the general V128J and
;; V256J patterns now, and the half-word synthesis these carried was
;; unreachable -- it was guarded by !HAVE_LVX_SELECT_*, a macro that was 1 at
;; every width, and both the branch and the macro are gone.
(define_mode_iterator VYQI [
  V64QI
])

;; Iterator for the non-byte integer vector modes.
(define_mode_iterator VWXI [
  V8HI V4SI
])

;; Iterator for LVX integer vector builtins
(define_mode_iterator LVXI [
  V16QI V8HI V4SI V2DI
  V32QI V16HI V8SI V4DI
])

;; Iterator for the all the widening integer vector modes.
(define_mode_iterator WIDENI [
  V16QI V8HI V4SI
  V32QI V16HI V8SI
])

;; Attribute to get the widened chunk of a vector mode.
;; Attribute to get the 128-bit sub-chunk mode of a vector mode.  The WIDEN*
;; lane-extension instructions read a 128-bit vector, so the extend expanders
;; step their source in 128-bit pieces rather than the 64-bit pieces CHUNK
;; names.
;; Attribute to get the suffix of a mode's 128-bit half.  A 256-bit operation
;; is issued as two 128-bit instructions (%l then %m), so its templates need
;; the half's name -- <suffix> would give the 256-bit spelling, which has no
;; instruction behind it.
;; Scalar floating-point modes, with the mnemonic suffix LVX uses for each.
(define_mode_iterator FLOATM [HF SF DF])
(define_mode_attr fmode [(HF "h") (SF "w") (DF "d")])

;; The latency class of a conversion or rounding: f16 is a cycle faster than
;; f32 and f64 (scheduling.md, fcvts against fcvt).
(define_mode_attr fcvt_type [(HF "fcvts") (SF "fcvt") (DF "fcvt")
                             (V8HF "fcvts") (V4SF "fcvt") (V2DF "fcvt")])

;; The lane letter of a load-and-splat (lbso/lhso/lwso/ldso): the width of one
;; element of the 256-bit vector, whatever the element's type.
(define_mode_attr lsplat [
  (V32QI "b") (V16HI "h") (V16HF "h") (V8SI "w") (V8SF "w") (V4DI "d") (V4DF "d")
])

(define_mode_attr hsuffix [
  (V32QI   "bx")
  (V16HI   "ho")
  (V16HF   "ho")
  (V8SI    "wq")
  (V8SF    "wq")
  (V4DI    "dp")
  (V4DF    "dp")
  (V64QI   "bv")
  (V32HI   "hx")
  (V32HF   "hx")
  (V16SI   "wo")
  (V16SF   "wo")
  (V8DI    "dq")
  (V8DF    "dq")
])

(define_mode_attr S128CHUNK [
  (V16QI   "V16QI")
  (V8HI    "V8HI")
  (V8HF    "V8HF")
  (V4SI    "V4SI")
  (V4SF    "V4SF")
  (V32QI   "V16QI")
  (V16HI   "V8HI")
  (V16HF   "V8HF")
  (V8SI    "V4SI")
  (V8SF    "V4SF")
  (V64QI   "V16QI")
  (V32HI   "V8HI")
  (V32HF   "V8HF")
  (V16SI   "V4SI")
  (V16SF   "V4SF")
])

(define_mode_attr WCHUNK [
  (V8QI    "V8HI")
  (V4HI    "V4SI")
  (V4HF    "V4SF")
  (V2SI    "V2DI")
  (V2SF    "V2DF")
  (V16QI   "V8HI")
  (V8HI    "V4SI")
  (V8HF    "V4SF")
  (V4SI    "V2DI")
  (V4SF    "V2DF")
  (V32QI   "V8HI")
  (V16HI   "V4SI")
  (V16HF   "V4SF")
  (V8SI    "V2DI")
  (V8SF    "V2DF")
])

;; Attribute to get the widened chunk extension of a vector mode.
(define_mode_attr wchunkx [
  (V8QI    "bho")
  (V4HI    "hwq")
  (V4HF    "hwq")
  (V2SI    "wdp")
  (V2SF    "wdp")
  (V16QI   "bho")
  (V8HI    "hwq")
  (V8HF    "hwq")
  (V4SI    "wdp")
  (V4SF    "wdp")
  (V32QI   "bho")
  (V16HI   "hwq")
  (V16HF   "hwq")
  (V8SI    "wdp")
  (V8SF    "wdp")
])

;; Attribute to get the double MODE of a vector mode.
(define_mode_attr DMODE [
  (V8QI    "V16QI")
  (V4HI    "V8HI")
  (V4HF    "V8HF")
  (V2SI    "V4SI")
  (V2SF    "V4SF")
  (V1DI    "V2DI")
  (DI      "V2DI")
  (DF      "V2DF")
  (V16QI   "V32QI")
  (V8HI    "V16HI")
  (V8HF    "V16HF")
  (V4SI    "V8SI")
  (V4SF    "V8SF")
  (V2DI    "V4DI")
  (V2DF    "V4DF")
  (V2DI    "V4DI")
])

(define_mode_iterator V128 [  V2DI])
(define_mode_iterator V256 [  V4DI])
(define_mode_iterator V512 [  V8DI])

(define_mode_iterator X256 [  V1OI])
(define_mode_iterator X512 [  V2OI])
(define_mode_iterator X1024 [  V4OI])
(define_mode_iterator XBUFF [
  V2OI V4OI V8OI V16OI V32OI
])

;; Modes for XCOPY
(define_mode_iterator XCOPYM [
  V1OI V2OI V4OI
])

;; Modes for XCAT
(define_mode_iterator XCATM [
  V2OI V4OI V8OI V16OI V32OI
])

;; Modes for XMOV
;; This is used to group the moves bigger than 252-bits in the EXT
(define_mode_iterator XMOVM [
  V2OI V4OI V8OI V16OI V32OI
])

;; Attribute to map data move mode to bit size.
(define_mode_attr bitsize [
  (V1DI    "64")
  (V2DI    "128")
  (V4DI    "256")
  (V1OI    "256")
  (V2OI    "512")
  (V4OI    "1024")
  (V8OI    "2048")
  (V16OI   "4096")
  (V32OI   "8192")
])

;; Attribute to map data move mode to half the bit size.
(define_mode_attr hbitsize [
  (V1DI    "32")
  (V2DI    "64")
  (V4DI    "128")
  (V1OI    "128")
  (V2OI    "256")
  (V4OI    "512")
  (V8OI    "1024")
  (V16OI   "2048")
  (V32OI   "4096")
])

;; Attribute to map data move mode to half the byte size.
(define_mode_attr hbytesize [
  (V1DI    "4")
  (V2DI    "8")
  (V4DI    "16")
  (V1OI    "32")
  (V2OI    "32")
  (V4OI    "64")
  (V8OI    "128")
  (V16OI   "256")
  (V32OI   "512")
])

;; The four IEEE min/max families, so the 256-bit aggregates are written once.
;; fmin/fmax propagate a NaN (754-2019 minimum/maximum); fminn/fmaxn return the
;; numeric operand (754-2008 minNum/maxNum).  See the note in builtin.md.
(define_int_iterator MINMAX [UNSPEC_FMIN UNSPEC_FMINN UNSPEC_FMAX UNSPEC_FMAXN])

(define_int_attr minmax [(UNSPEC_FMIN "fmin") (UNSPEC_FMINN "fminn")
			 (UNSPEC_FMAX "fmax") (UNSPEC_FMAXN "fmaxn")])

;; The word-to-double substitutions.  Every 32-bit ALU instruction carries the
;; `signextw` modifier, which widens its result to 64 bits: without the
;; modifier by zero-extension (a *W instruction clears the upper half), with
;; `.sx` by sign-extension.  So an SI pattern whose mnemonic has that modifier
;; can absorb a following zero_extend or sign_extend to DI, and these two
;; define_subst generate exactly those variants from the base pattern:
;; write the name as `foo<arith_zx><arith_sx>` and the mnemonic as `bar<_sx>`.
;; They live here, not beside the patterns, because an md file is read in
;; order and a pattern cannot use a subst declared after it.

(define_subst_attr "arith_zx" "arith_zx_subst" "" "_zx")
(define_subst "arith_zx_subst"
  [(set (match_operand:SI 0 "" "")
        (match_operand:SI 1 "" ""))]
  ""
  [(set (match_operand:DI 0 "register_operand" "=r")
        (zero_extend:DI (match_dup 1)))]
)

(define_subst_attr "arith_sx" "arith_sx_subst" "" "_sx")
(define_subst_attr "_sx" "arith_sx_subst" "" ".sx")
(define_subst "arith_sx_subst"
  [(set (match_operand:SI 0 "" "")
        (match_operand:SI 1 "" ""))]
  ""
  [(set (match_operand:DI 0 "register_operand" "=r")
        (sign_extend:DI (match_dup 1)))]
)
