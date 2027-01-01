# LVX machine-description survey and refactoring notes

Scope: `gcc/config/lvx/{vector,builtin,scalar,control,atomic,extension,constraints,iterators}.md`
plus `lvx-builtins.{cc,def}` and `lvx_builtins.h`. `lvx.cc` and `lvx.opt` were **read only**
(another session owns them); findings in them are reported, not changed.

Method: a worktree-local expander that reads every `.md`, expands each `define_insn` /
`define_expand` / `define_insn_and_split` over its mode/code/int iterators and attributes,
extracts the leading mnemonic of every output template (3,892 template instances), and joins
that against `lvx-binutils/opcodes/lvx-opc.c` — 773 mnemonics, 332 of them `lvx_2`-only, 441
on both cores, 0 `lvx_1`-only — including each mnemonic's **operand register classes**
(`singleReg` / `pairedReg` / immediate), parsed per opcode entry. **`mddump` was not run and
no build was done**: every claim below about which pattern *fires* is reasoned from the
sources and from the generated-code rules, not measured.

## 1. Survey

| file | lines | insn | expand | insn_and_split | split | iter | attr | what it covers |
|---|---|---|---|---|---|---|---|---|
| `vector.md` | 5,770 | 181 | 119 | 40 | 15 | 15 | 7 | vector moves, splat/dup, packed arithmetic, shifts/rotates, FP, conversions, reductions, masks |
| `builtin.md` | 5,232 | 204 | 82 | 40 | 13 | 1 | 5 | the `__builtin_lvx_*` surface: widening mul/madd/msbf, SBMM, select, loads/stores, FP families |
| `scalar.md` | 3,484 | 237 | 46 | 2 | 0 | 0 | 0 | GPR integer and scalar FP, `addx*`, divmod, extends |
| `control.md` | 1,733 | 46 | 7 | 24 | 0 | 0 | 0 | branches, `cb/ccb`, compares (`comp*/compn*/fcomp*/fcompn*`), `cmov`, `select*`, cond_exec, predicated ld/st |
| `lvx.md` | 1,265 | 52 | 17 | 5 | 0 | 4 | 0 | the include root: moves, calls, cache ops, SFR get/set, hardware loops |
| `extension.md` | 915 | 37 | 7 | 8 | 1 | 0 | 0 | the lvx-2 extension unit / XVR file (`x*`) — all 52 constructs gated `LVX_2` |
| `atomic.md` | 531 | 12 | 14 | 0 | 0 | 1 | 3 | `al*`/`as*`/`acswap*` and the `__atomic_*` expanders |
| `predicates.md` | 377 | – | – | – | – | – | – | 40 predicates |
| `iterators.md` | 1,632 | – | – | – | – | 95 | 64 | the shared iterator/attribute vocabulary, plus two `define_subst` (`arith_zx`, `arith_sx`) |
| `constraints.md` | 123 | – | – | – | – | – | – | 21 constraints |
| `types.md` / `unspec.md` | 69 / 267 | – | – | – | – | – | – | the `type` and `variant` attributes; the unspec enum |

Iterators/attributes: 95 iterators + 64 attributes live in `iterators.md`; another ~20 are
declared locally where they are used (`vector.md`'s `SPLAT*`/`REDUC_*`/`V64*`, `builtin.md`'s
`WEXT`/`wx_*`, `atomic.md`'s `ACSWAP_*`). Naming is by width-and-shape (`V128J`, `S128I`,
`SIMD256`, `ALL512`) with per-mode attributes for suffix (`suffix`, `hsuffix`, `chunkx`),
container (`CHUNK`, `HALF`, `QUART`, `WIDE`) and mask (`MASK`, `LANEMASK`, `BYTEMASK`).

Constraints: two register classes (`SFR`, `x`), four memory (`a` 10-bit, `b` 32-bit,
`c` register, `d` 27-bit), two address (`Aa`, `Ab`), and integer/float immediate classes
(`I10 I16 I32 W32 U06 H16 H32 H43 S01 SZ0 SXW SYM Cp`). `SXW` (66 uses in `vector.md`) is the
splat-32 immediate; `I16H16`/`I32H32` are used as concatenated pairs in `lvx.md`'s big mov.

Builtins: `lvx-builtins.def` is 423 `LVX_BUILTIN_DIRECT (name, FTYPE, params, availability)`
rows (no `LVX_BUILTIN_DISPATCH` is live — the only one is commented out). Availability is
`lvx_2` on 320 and `true` on 102. The signature names drive `lvx-ftypes.def`, generated into
the build dir by `t-lvx`. `lvx-builtins.cc` (2,253 lines) holds the modifier tables, the
argument verifiers, the per-family expanders and the `lvx_builtins[]` descriptor table;
`lvx_builtins.h` (392 lines) is the user-facing header and is largely LLVM-emulation macros.
**Audit result: the documented availability rule holds — 0 of 423 builtins name a vector type
other than `V2SF` while tagged `true`.**

## 2. BUGS (reported, not fixed — fixing them changes output)

### B1. Twelve lvx-2-only SIMD patterns with no `LVX_2` gate — `builtin.md`
Condition is `""` on all twelve; every mnemonic they emit is `Opcode-lvx_2` only:

| pattern | line | emits |
|---|---|---|
| `lvx_mul<widenx>` / `lvx_mulu<widenx>` / `lvx_mulsu<widenx>` | 309 / 320 / 331 | `mulxbho`, `mulxhwq`, `mulxwdp` |
| `lvx_muln<widenx>` / `lvx_mulnu<widenx>` / `lvx_mulnsu<widenx>` | 348 / 359 / 370 | `mulnxbho`, `mulnxhwq`, `mulnxwdp` |
| `lvx_madd<widenx>` / `lvx_maddu<widenx>` / `lvx_maddsu<widenx>` | 405 / 417 / 429 | `maddxbho`, `maddxhwq`, `maddxwdp` |
| `lvx_msbf<widenx>` / `lvx_msbfu<widenx>` / `lvx_msbfsu<widenx>` | 606 / 618 / 630 | `msbfxbho`, `msbfxhwq`, `msbfxwdp` |

Their expanders (`lvx_mulx<widenx>` 282, `lvx_maddx<widenx>` 384, `lvx_msbfx<widenx>` 585)
are ungated too. These are **plain RTL** — `(mult (sign_extend) (sign_extend))`,
`(mult (neg (extend)) (extend))`, `(plus (mult …) …)` — not unspecs, and the file's own
comment says combine is expected to reach `lvx_muln*` from `-(a * b)` without any builtin.
What keeps it harmless today is the *mode* gate, not the pattern: `lvx_vector_mode_supported_p`
returns only `V2SF` on lvx-1, so no `V16QI`/`V8HI`/`V4SI` value exists for them to match. That
is defence in one layer where the port's documented invariant asks for two ("No pattern emits
an lvx-2-only mnemonic ungated"), and it is the same shape as the eleven closed on
2026-09-06. Fix is one `"LVX_2"` per pattern; it changes `insn-recog`/`gencondmd` output, so
it wants the owner's eye and a before/after emittable-set diff.

### B2. Splat-register patterns never left — `control.md`, `builtin.md`
A bare 64-bit register printed into an operand slot the ISA declares `pairedReg`. Checked
against `lvx-opc.c`: `compdp`, `compn{bx,ho,wq,dp}`, `fcompn{ho,wq,dp}` and `sbmm8dp` have
**no** format with a `singleReg` source, so gas rejects these.

| pattern | line | template | bad operand |
|---|---|---|---|
| `*compn<suffix>_s2` (V128N) | control.md:410 | `compn<suffix>.%1 %0 = %2, %3` | `%2` is `<CHUNK>` = DI |
| `*compdq_s2` (V4DI) | control.md:448 | `compdp.%1 %L0 = %2, %L3` | `%2` is DI |
| `*compn<suffix>_s2` (V256N) | control.md:535 | `compn<hsuffix>.%1 %L0 = %2, %L3` | `%2` is `<CHUNK>` |
| `*fcompn<V128F:suffix>_s2` | control.md:766 | `fcompn<suffix>.%F1 %0 = %2, %3` | `%2` is `<CHUNK>` |
| `*sbmm8dq_s1` / `_s2` | builtin.md:1709 / 1722 | `sbmm8dp %L0 = %1, %L2` / `= %L1, %2` | `%1` / `%2` is DI |

Plus three `"#"` splitters that bottom out on them: `*compn<suffix>_s2` (control.md:611),
`*fcompn<suffix>_s2` (control.md:864, 986) and `*fcompndq_s2` (control.md:922).
Legitimate by contrast, and deliberately left alone: `*compdp_s2` (379), `*fcompdp_s2` (730),
`*fcompdp_s3` (742), `*sbmm8dp_s1/_s2`, `*sbmmt8d*` — those print into the **scalar**
`compd`/`fcompd`/`sbmm8d`/`sbmmt8d`, whose operands *are* `singleReg`.
Reachability is reasoned, not measured: nothing emits a `vec_duplicate` of a register into a
comparison today, but `*splat128<mode>` exists and combine can propagate it, which is the same
route that made the retired 40 reachable. The ISA has no register-splat encoding at all, so
the right fix is deletion (the `.S`/`SXW` immediate path already covers the useful case), not
a reword.

### B3. `ALLIFV` carries the 512-bit modes into `lsusize` / `lsusizezx`, which have no entry
`*store<ALLIFV:mode>` (control.md:1705) and `*load<ALLIFV:mode>` (1715) iterate over
`V64QI V32HI V32HF V16SI V8DI V16SF V8DF`, and neither `lsusize` nor `lsusizezx` defines a
value for those. `read-rtl.cc:apply_iterator_to_string` leaves an unresolved `<…>` in the
string (`if (v == 0) continue;`) rather than erroring, so `*storev64qi` ships with the literal
template `s<ALLIFV:lsusize>%X0 %0 = %1`. And the 512-bit modes **are** live on lvx-2 —
`lvx_vector_mode_supported_p` accepts `size >= 16 && size <= UNITS_PER_WORD * 8`, i.e. up to
64 bytes. Reasoned mitigation: `*mov<mode>` over `ALL512` (vector.md:248) matches
`(set (mem) (reg))` too and `vector.md` is included before `control.md`, so recog should reach
the splitter first. That is an ordering accident, not a guard. The honest fix is to stop the
load/store patterns at 256 bits (the widest LSU access the ISA has).

### B4. `(type, issue)` pairs with no `define_insn_reservation` — 104 patterns
`issue` defaults to `all` (`scheduling-isa.md`), and 104 `define_insn`s set no `issue`
attribute. `scheduling.md` + `scheduling-isa.md` define 103 reservations covering 81 pairs;
`(alu, all)`, `(load, all)` and `(xload, all)` are not among them, so those insns reserve
nothing in the automaton. The 28 `(load, all)` ones are the real cost — `lvx_ld`, `lvx_lq`,
`lvx_load{bz,hz,wz,d,q,hf,wf,df,128,256}`, `lvx_loadc*`, `lvx_lso<mode>`, `*lso<mode>` — every
one a genuine LSU-slot access with latency 3 (15 uncached) being scheduled as a free 1-cycle
ALU op. `(xload, all)` is 11 more in `extension.md`. Scheduling-only: no wrong code, but the
bundler and `lms` both read this. Also `lvx_dangle` is `(ghost, all)` where the only ghost
reservation is `(ghost, tiny)`.

### B5. Four patterns whose condition cannot be satisfied
`*compndp` (control.md:479), `*compndp_s2` (496), `*fcompndp` (801) and `*fcompndp_s2` (818)
are gated `"!LVX_2"` on `V2DI`/`V2DF` operands. `lvx_vector_mode_supported_p` returns **only
`V2SF`** on lvx-1, so no `V2DI`/`V2DF` value can exist when the condition holds. They are the
lvx-1 lowering of a packed compare and they can never run.

### B6. `H43` is documented as live and is dead
`constraints.md:56` defines `H43`; nothing uses it in any constraint string. `lvx.cc:4809`
says `lvx_float_fits_bits` "stays as it is for the move pattern's H16/H43" — but `lvx.md:281`
spells `I16H16, I32H32` with no `H43`. Either the 43-bit float immediate was dropped from the
mov pattern and the comment is stale, or the alternative is missing. Left alone because the
resolution is in `lvx.cc`, which this session must not touch, and because deleting `H43` while
that comment names it is the "grep cannot see a comment" trap in reverse.

### B7. Three mnemonics the opcode table does not have, outside the gate convention
`dinvalsw`, `dpurgesw`, `dflushsw` (lvx.md:680/691/702) — correctly gated
`HAVE_LVX_CACHE_SETWAY (0)`, so this is the documented "a removed opcode is gated, not
deleted" state and **not** a bug; recorded only because the audit flags them. The other five
absentees (`fmm222w`, `fmma222w`, `fmms222w`, `xcopyx`, `xcopyv`) are likewise `(0)`-gated.
No ungated pattern emits a non-existent mnemonic.

## 3. Ranked refactoring opportunities

| # | what | where | output-preserving | value | risk | done |
|---|---|---|---|---|---|---|
| R1 | Delete 6 iterator/attrs with **zero** `<name>` references: `binshlrl`, `stem`, `vintmode`, `hwide`, `chunk`, `ACSWAP_RET` | iterators.md ×5, atomic.md ×1 | **yes** — nothing expands them, so no generated byte depends on them | med (≈100 lines of false vocabulary; `chunk`/`hwide` shadow the live `CHUNK`/`HWIDE`) | none | **yes** |
| R2 | Delete the dead `V128JB` iterator, keeping the ISA fact its comment records | iterators.md:1234 | **yes** — 0 references | med (it is the last trace of the retired register-splat family) | none | **yes** |
| R3 | Delete two byte-identical duplicate `define_insn`s: a second `*addx32<suffix>…` and `*addx64<suffix>…` | scalar.md (was 313–334) | **yes** — `diff` of the two copies is empty, same condition and template, so recog's first match prints the same string | med | none (renumbers `insn_code` only) | **yes** |
| R4 | Gate B1's twelve patterns `LVX_2` | builtin.md | **no** | high | low | no — BUG, owner's call |
| R5 | Delete B2's six invalid splat-register patterns + three splitters | control.md, builtin.md | **no** | high | med | no — BUG |
| R6 | Give the 28 `(load, all)` / 11 `(xload, all)` patterns an `issue` | builtin.md, extension.md, vector.md | **no** (scheduling) | high | med | no — BUG |
| R7 | Stop `*store<ALLIFV:mode>` / `*load<ALLIFV:mode>` at 256 bits | control.md:1705/1715 | **no** | high | med | no — BUG |
| R8 | Collapse the mode-iterator cross products. 52 patterns name ≥2 mode iterators in their operands; the worst are `*andd` `FITGPR × SCALAR × WI` = **196** insn variants for one `andd`, `*xord` `FITGPR × SCALAR` = 49, and twelve `ALL128 × SIMD128` / `ALL256 × SIMD256` pairs at 56 each (`*adddp`, `*anddp`, `*adddq`, `*anddq`, the `*sbmm*` family). Most variants pair a destination mode with an unrelated source mode | vector.md:1256–1350, builtin.md:1653–1880 | **no** — it removes match-able variants | high (recog bloat, and it lets recog accept mismatched modes) | med-high | no |
| R9 | Two pairs of same-named patterns that are *not* duplicates: `*anddp` (vector.md:1291 and 1315) and `*anddq` (1302 and 1326) — one takes a scalar `DI` mask, the other a full vector. Same name, different contracts; rename so a reader can tell them apart | vector.md | **yes** for a rename of a `*`-prefixed pattern | low-med | low | no |
| R10 | Factor the 91 two-half `%L0/%M0` output templates. 18 are exactly `MN<> %L0 = %L1, %L2\n\tMN<> %M0 = %M1, %M2`, another 18 its `%W2` splat twin, 14 the un-iterated form — a `define_mode_attr`-driven helper or a single C emitter would remove the copy-paste | vector.md, builtin.md, control.md | **yes** if the emitted string is identical | med | med (easy to get one operand wrong, and nothing diagnoses it) | no |
| R11 | `lvx_dangle` reserves nothing (`(ghost, all)` vs the only `(ghost, tiny)` reservation) | lvx.md:476 | **no** | low | low | no |

Not opportunities, checked and clean:
* **Negated multiply shape** — every `MULN*` pattern is `(mult (neg A) B)`; zero occurrences of
  the `(neg (mult …))` shape anywhere in the description, and the 256-bit split twins are
  present (`lvx_muln<widenx>` and the `V256J` forms).
* **Mnemonic glob closing a C comment** — all 18 `A*/B*` globs sit in `;;` md comments, where
  `*/` is inert. None is inside a `/* */` block in a `.md` C body or in `lvx-builtins.cc`.
* **Unused constraints** — only `H43` (see B6). `SYM`, `Cp`, `I16` and `H16` looked unused to a
  word-boundary grep but are live in `lvx.md:281`, the last two concatenated as `I16H16`.
* **Unused predicates** — none; the lowest users have one call site each.
* **Builtin availability** — 0 violations of the "non-`V2SF` vector ⇒ `lvx_2`" rule.
* **`tiny<symlen1>`** as an `issue` value (lvx.md:500) expands to the declared `tiny_x`/`tiny_x2`.

## 4. What changed

* `gcc/config/lvx/iterators.md` — removed the unreferenced `binshlrl`, `stem`, `vintmode`,
  `hwide` and `chunk` attributes and the unreferenced `V128JB` iterator (its comment kept as
  prose, because it records that LVX has no register-splat encoding).
* `gcc/config/lvx/atomic.md` — removed the unreferenced `ACSWAP_RET` attribute.
* `gcc/config/lvx/scalar.md` — removed the two byte-identical duplicate `*addx32…` /
  `*addx64…` `define_insn`s (the copies that sat before `*addx32_m` / `*addx64_m`, restoring
  the file's shift/`_m` pairing).
* `REFACTOR-NOTES-MD.md` — this file.

Verification, short of a build: the expander re-run reports 3,892 template instances against
3,896 before, the difference being exactly the 4 (2 patterns × `SIDI`) the duplicate
`define_insn`s contributed; the mnemonic-existence audit and the lvx-2 gate audit are
byte-identical before and after; no `<name>` reference to any removed definition survives; and
every `.md` still parses into balanced top-level constructs.

`gcc/config/lvx/lms*.cc`, `lms*.h` are another agent's concurrent work in the same worktree.
