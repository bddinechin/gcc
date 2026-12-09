;; DFA-based pipeline description for the OpenHW CVA6 core in its dual-issue
;; superscalar configuration (SuperscalarEn = 1), as built for the 64-bit
;; performance profile.
;;
;; Copyright (C) 2026 Free Software Foundation, Inc.
;;
;; This file is part of GCC.
;;
;; GCC is free software; you can redistribute it and/or modify it
;; under the terms of the GNU General Public License as published
;; by the Free Software Foundation; either version 3, or (at your
;; option) any later version.

;; GCC is distributed in the hope that it will be useful, but WITHOUT
;; ANY WARRANTY; without even the implied warranty of MERCHANTABILITY
;; or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public
;; License for more details.

;; You should have received a copy of the GNU General Public License
;; along with GCC; see the file COPYING3.  If not see
;; <http://www.gnu.org/licenses/>.

;; ---------------------------------------------------------------------------
;; Two kinds of number appear below, and they are not equally trustworthy.
;;
;;   STRUCTURAL -- the units, the reservations and the co-issue restrictions.
;;     Each is read from the core's RTL and cited to the file it came from.
;;     These are the part of this model worth having.
;;
;;   PROVISIONAL -- latencies marked `;; PROVISIONAL'.  The RTL gives the
;;     structure of these units but not a cycle count usable here: the divider
;;     is iterative with data-dependent duration, and the FPU is a separately
;;     parameterised IP.  Each such value is a placeholder with the measurement
;;     that should replace it named beside it.  They are deliberately visible
;;     rather than quietly plausible.
;;
;; The co-issue restrictions are the substance.  CVA6's second issue slot is
;; not a copy of the first, and which pairs of instructions may issue together
;; is a function of what is in slot 0 -- so a model that gets only the
;; latencies right would describe a machine this is not.
;; ---------------------------------------------------------------------------

(define_automaton "cv64a6s")

;; Two issue ports.  core/include/build_config_pkg.sv sets NrIssuePorts to 2
;; when SuperscalarEn is set; it is not a per-target parameter.
(define_cpu_unit "cv64a6s_issue0, cv64a6s_issue1" "cv64a6s")

;; Two ALUs, and they are not interchangeable.  core/alu_wrapper.sv instantiates
;; the first with HasBranch(1'b1) and the second, under SuperscalarEn, with
;; HasBranch(1'b0).  The asymmetry is expressed by the absence_set below rather
;; than by tying the branch unit to alu0, so that it does not also constrain the
;; FPU through alu1.
(define_cpu_unit "cv64a6s_alu0, cv64a6s_alu1" "cv64a6s")

;; Branch resolution.  One unit, so two branches never pair.
(define_cpu_unit "cv64a6s_branch" "cv64a6s")

;; One multiplier and one divider.  core/mult.sv instantiates a single
;; multiplier and a single serial divider, and gives the multiplier precedence
;; for the shared result bus (`div_ready_i = mul_valid ? 0 : 1').
(define_cpu_unit "cv64a6s_mul, cv64a6s_div" "cv64a6s")

;; ONE load/store unit.  Two memory operations never issue together: with
;; LOAD or STORE in slot 0, core/issue_read_operands.sv sets both
;; fus_busy[1].load and fus_busy[1].store.
(define_cpu_unit "cv64a6s_lsu" "cv64a6s")

;; A marker reserved only by stores, carrying the rule that a branch in one
;; slot blocks a store in the other (fus_busy[1].store under CTRL_FLOW).  It is
;; not a pipeline resource; it exists so the absence_set below can name stores
;; without naming loads, which a branch does not block.
(define_cpu_unit "cv64a6s_st" "cv64a6s")

;; The FPU, and the scalar crypto unit (core/aes.sv, present because ZKN is set).
(define_cpu_unit "cv64a6s_fpu, cv64a6s_aes" "cv64a6s")

;; CSR access.
(define_cpu_unit "cv64a6s_csr" "cv64a6s")

(define_reservation "cv64a6s_issue" "cv64a6s_issue0 | cv64a6s_issue1")
(define_reservation "cv64a6s_alu"   "cv64a6s_alu0 | cv64a6s_alu1")

;; The three co-issue restrictions that are not expressible as a shared unit.
;;
;; A branch blocks an ALU operation in the other slot.  With CTRL_FLOW in
;; slot 0 and SpeculativeSb set -- which build_config_pkg.sv ties to
;; SuperscalarEn, so it holds here -- issue_read_operands.sv sets
;; fus_busy[1].alu, .ctrl_flow, .csr and .store.  A load, a multiply or an FP
;; operation may still pair with a branch, and does, so this names the ALUs and
;; the store marker only.
(absence_set "cv64a6s_alu0, cv64a6s_alu1" "cv64a6s_branch")
(absence_set "cv64a6s_st" "cv64a6s_branch")

;; The second ALU has no writeback port of its own: core/ex_stage.sv drives it
;; through the FPU's (`fpu_valid_o = fpu_valid || |alu2_valid_i'), and
;; fpu_early_valid_i sets fus_busy[0].alu2.  So an FP result in flight takes
;; the second ALU away, and integer work in an FP region goes to alu0 alone.
(exclusion_set "cv64a6s_fpu" "cv64a6s_alu1")

;; ---------------------------------------------------------------------------
;; Integer
;; ---------------------------------------------------------------------------

(define_insn_reservation "cv64a6s_alu_op" 1
  (and (eq_attr "tune" "openhw_cv64a6s")
       (eq_attr "type" "unknown,const,arith,logical,shift,slt,move,fmove,\
			auipc,bitmanip,rotate,min,max,minu,maxu,clz,ctz,\
			condmove,zicond,mvpair,multi,sfb_alu"))
  "cv64a6s_issue, cv64a6s_alu")

;; MEASURED, and it raises the stakes on the bypass: a chain of DEPENDENT addi
;; costs 0.50 cycles per instruction on the RTL, the same as an independent one
;; at 0.53, with 180 of 183 occupied cycles retiring two instructions.  So the
;; ALU0-to-ALU1 operand bypass fires, and it makes a dependent ALU chain twice
;; as cheap as this model currently believes -- the model has no bypass, so the
;; scheduler costs such a chain at 1 cycle per operation.  Representing it is
;; worth a factor of two on dependent integer code, and is the open question in
;; docs/gcc-deliverable.md section 4 rather than an oversight.

;; cpop and cpopw have their own reservation although the latency matches the
;; group above.  They are the one pair of operations excluded from the
;; ALU0-to-ALU1 operand bypass: core/alu_wrapper.sv wires alu2's
;; fu_data_cpop_i to the *unbypassed* operand, and
;; issue_read_operands.sv:311 names them explicitly.  Keeping them separate
;; means that when the bypass is modelled it cannot be modelled as applying to
;; them.
(define_insn_reservation "cv64a6s_cpop" 1
  (and (eq_attr "tune" "openhw_cv64a6s")
       (eq_attr "type" "cpop"))
  "cv64a6s_issue, cv64a6s_alu")

(define_insn_reservation "cv64a6s_nop" 0
  (and (eq_attr "tune" "openhw_cv64a6s")
       (eq_attr "type" "nop"))
  "cv64a6s_issue, cv64a6s_alu")

;; core/multiplier.sv has a single register stage and mult_ready_o is
;; unconditional -- "just a dumb pipelined multiplier" (core/mult.sv).  So the
;; result is available in the next cycle and the unit accepts one per cycle.
(define_insn_reservation "cv64a6s_imul" 2
  (and (eq_attr "tune" "openhw_cv64a6s")
       (eq_attr "type" "imul,clmul"))
  "cv64a6s_issue, cv64a6s_mul")

;; MEASURED, and the latency is DATA DEPENDENT rather than a constant.
;; core/serdiv.sv is iterative, with `cnt_d = (load_en) ? div_shift : cnt_q - 1'
;; (line 165), and div_shift is driven by the difference in leading zeros between
;; the operands -- so the cost scales with the QUOTIENT's bit length, not with
;; the operand width.  micro/muldivbr.c measures that law directly, taking
;; differences against a trivial quotient so the loop overhead cancels:
;;
;;     quotient bits      0     8    29    63
;;     cycles per div   ~2.7   7.9  28.9  62.9
;;
;; One cycle per quotient bit on a base of about 2.7, linear across the range,
;; so 3 to 66 cycles end to end.  Divide by zero is short-circuited (op_b_zero,
;; line 103, handled in the FSM at lines 192 and 198) and costs the base.
;; Independent divides cost the same as dependent ones, so the divider has no
;; overlap at all and throughput equals latency -- one serial unit, as
;; core/mult.sv's `div_ready_i = mul_valid ? 0 : 1' implies.
;;
;; A define_insn_reservation needs one number.  34 is kept because it is the
;; cost of a 31-bit quotient, which is what ordinary 32-bit integer division
;; produces; it was a guess before and is now a derivation.  It is wrong by a
;; factor of ten for a division whose quotient is tiny, and that is a limit of
;; the DFA rather than of the measurement -- genautomata fixes occupancy at
;; build time and no hook varies it per operand.
(define_insn_reservation "cv64a6s_idiv" 34
  (and (eq_attr "tune" "openhw_cv64a6s")
       (eq_attr "type" "idiv"))
  "cv64a6s_issue, cv64a6s_div * 34")

;; PROVISIONAL (2).  core/aes.sv is instantiated because ZKN is set, but its
;; latency has not been read out.
(define_insn_reservation "cv64a6s_crypto" 2
  (and (eq_attr "tune" "openhw_cv64a6s")
       (eq_attr "type" "crypto"))
  "cv64a6s_issue, cv64a6s_aes")

;; The ALU0-to-ALU1 operand bypass, modelled OPTIMISTICALLY.
;;
;; A dependent ALU pair that co-issues costs nothing for the dependence: ALU0's
;; result reaches ALU1's operand mux combinationally, within the cycle
;; (docs/microarchitecture.md section 2).  Measured at 0.50 cycles per operation
;; over a dependent addi chain, against 0.53 for an independent one.
;;
;; Note what the reservation split buys here: cpop and cpopw are excluded from
;; the bypass in hardware, and because they have their own insn_reservation this
;; bypass cannot reach them.  The exclusion is structural rather than a guard
;; function that could drift from it.
;;
;; This is optimistic in the sense the LVX pipeliner's RecMII constraint names:
;; the bypass only fires when the pair actually co-issues, producer in slot 0,
;; and this tells the scheduler the dependence is free unconditionally.  Where
;; the pair does not co-issue the true cost is 1 cycle and the model understates
;; it by one.  The alternative -- pessimistic arcs plus a bonus collected at
;; emission -- cannot be expressed in a define_bypass at all, and the adjacency
;; half would need TARGET_SCHED_MACRO_FUSION_PAIR_P.  Measure this first,
;; because without any bypass the model manufactures stalls: it was costing a
;; dependent pair at 1.0 and the scheduler was trying to fill a gap that does
;; not exist.
(define_bypass 0 "cv64a6s_alu_op" "cv64a6s_alu_op")

;; ---------------------------------------------------------------------------
;; Memory -- one unit, so never two at once
;; ---------------------------------------------------------------------------

;; MEASURED (2), not estimated.  A dependent load chain -- each ld taking the
;; previous ld's result as its address -- costs 1.91 cycles per load on the RTL
;; once the loop overhead is subtracted, so the load-to-use latency is 2.  An
;; earlier version of this file said 3, which told the scheduler to separate a
;; load from its use by one cycle more than the hardware needs.
;;
;; Throughput is one load per cycle, measured at 0.93 cycles per load over
;; independent loads to distinct cache lines, so the single LSU unit held for
;; one cycle is right.
(define_insn_reservation "cv64a6s_load" 2
  (and (eq_attr "tune" "openhw_cv64a6s")
       (eq_attr "type" "load,fpload"))
  "cv64a6s_issue, cv64a6s_lsu")

;; MEASURED.  Stores are slower than loads here: 1.81 cycles each over a stream
;; of independent stores to distinct lines, against 0.93 for loads.  So the LSU
;; is held for two cycles rather than one, which is what stops a store stream
;; issuing at one per cycle.  The latency stays 1 because a store produces no
;; result -- it is the occupancy that was wrong, not the latency.
(define_insn_reservation "cv64a6s_store" 1
  (and (eq_attr "tune" "openhw_cv64a6s")
       (eq_attr "type" "store,fpstore"))
  "cv64a6s_issue, cv64a6s_lsu + cv64a6s_st, cv64a6s_lsu")

;; PROVISIONAL (16).  MaxOutstandingStores is 7 and the atomics go through the
;; same LSU; the round trip is a memory-system property this model cannot see.
(define_insn_reservation "cv64a6s_atomic" 16
  (and (eq_attr "tune" "openhw_cv64a6s")
       (eq_attr "type" "atomic"))
  "cv64a6s_issue, cv64a6s_lsu * 16")

;; ---------------------------------------------------------------------------
;; Control flow
;; ---------------------------------------------------------------------------

(define_insn_reservation "cv64a6s_branch" 1
  (and (eq_attr "tune" "openhw_cv64a6s")
       (eq_attr "type" "branch,jump,jalr,ret,call,trap"))
  "cv64a6s_issue, cv64a6s_branch")

;; A CSR access reserves BOTH issue ports.  issue_read_operands.sv never allows
;; CSR in slot 1, and with CSR in slot 0 it sets fus_busy[1] to all ones -- so a
;; CSR access is a one-wide region in both directions.  This is why bracketing a
;; short region of interest with csrr costs more than its latency suggests.
(define_insn_reservation "cv64a6s_csr" 1
  (and (eq_attr "tune" "openhw_cv64a6s")
       (eq_attr "type" "rdvlenb,rdvl,wrvxrm,wrfrm,rdfrm"))
  "cv64a6s_issue0 + cv64a6s_issue1, cv64a6s_csr")

;; ---------------------------------------------------------------------------
;; Floating point -- one FPU (cvfpu), so never two at once, and it takes the
;; second ALU with it (see the exclusion_set above)
;; ---------------------------------------------------------------------------

;; PROVISIONAL (4, 4, 4, 2).  The FPU is cvfpu, pinned by the core's own
;; Bender.yml rather than configured here, and its latencies are parameters of
;; that IP.  Read them out of the pinned cvfpu revision; the values below are
;; the common cvfpu configuration and are not a measurement of this one.
(define_insn_reservation "cv64a6s_fadd" 4
  (and (eq_attr "tune" "openhw_cv64a6s")
       (eq_attr "type" "fadd,fmul,fmadd"))
  "cv64a6s_issue, cv64a6s_fpu")

(define_insn_reservation "cv64a6s_fcvt" 4
  (and (eq_attr "tune" "openhw_cv64a6s")
       (eq_attr "type" "fcvt,fcvt_i2f,fcvt_f2i"))
  "cv64a6s_issue, cv64a6s_fpu")

(define_insn_reservation "cv64a6s_fcmp" 2
  (and (eq_attr "tune" "openhw_cv64a6s")
       (eq_attr "type" "fcmp,fminmax"))
  "cv64a6s_issue, cv64a6s_fpu")

;; PROVISIONAL (12 / 20).  Divide and square root are the long poles in cvfpu
;; and are not pipelined, hence the repeated reservation.
(define_insn_reservation "cv64a6s_fdiv_s" 12
  (and (eq_attr "tune" "openhw_cv64a6s")
       (eq_attr "type" "fdiv,fsqrt")
       (eq_attr "mode" "SF"))
  "cv64a6s_issue, cv64a6s_fpu * 12")

(define_insn_reservation "cv64a6s_fdiv_d" 20
  (and (eq_attr "tune" "openhw_cv64a6s")
       (eq_attr "type" "fdiv,fsqrt")
       (eq_attr "mode" "DF"))
  "cv64a6s_issue, cv64a6s_fpu * 20")

;; PROVISIONAL (2).  Transfers between the integer and floating-point register
;; files.
(define_insn_reservation "cv64a6s_mtc" 2
  (and (eq_attr "tune" "openhw_cv64a6s")
       (eq_attr "type" "mtc"))
  "cv64a6s_issue, cv64a6s_alu")

(define_insn_reservation "cv64a6s_mfc" 2
  (and (eq_attr "tune" "openhw_cv64a6s")
       (eq_attr "type" "mfc"))
  "cv64a6s_issue, cv64a6s_fpu")

;; ---------------------------------------------------------------------------
;; Not implemented by this configuration
;;
;; RVV is 0 for this core, so every vector type is unreachable.  They are
;; mapped to a reservation that consumes an issue slot and nothing else, so the
;; model is complete for the pipeline checker without pretending to describe
;; hardware that is not there.  `ghost' emits nothing at all.
;; ---------------------------------------------------------------------------

(define_insn_reservation "cv64a6s_unsupported" 1
  (and (eq_attr "tune" "openhw_cv64a6s")
       (eq_attr "type" "ghost,vsetvl,vsetvl_pre,vlde,vste,vldm,vstm,vlds,vsts,
   vldux,vldox,vstux,vstox,vldff,vldr,vstr,
   vlsegde,vssegte,vlsegds,vssegts,vlsegdux,vlsegdox,vssegtux,vssegtox,vlsegdff,
   vialu,viwalu,vext,vicalu,vshift,vnshift,vicmp,viminmax,
   vimul,vidiv,viwmul,vimuladd,sf_vqmacc,viwmuladd,vimerge,vimov,
   vsalu,vaalu,vsmul,vsshift,vnclip,sf_vfnrclip,
   vfalu,vfwalu,vfmul,vfdiv,vfwmul,vfmuladd,vfwmuladd,vfsqrt,vfrecp,
   vfcmp,vfminmax,vfsgnj,vfclass,vfmerge,vfmov,
   vfcvtitof,vfcvtftoi,vfwcvtitof,vfwcvtftoi,
   vfwcvtftof,vfncvtitof,vfncvtftoi,vfncvtftof,
   vired,viwred,vfredu,vfredo,vfwredu,vfwredo,
   vmalu,vmpop,vmffs,vmsfs,vmiota,vmidx,vimovvx,vimovxv,vfmovvf,vfmovfv,
   vslideup,vslidedown,vislide1up,vislide1down,vfslide1up,vfslide1down,
   vgather,vcompress,vmov,vector,vandn,vbrev,vbrev8,vrev8,vclz,vctz,vcpop,vrol,vror,vwsll,
   vclmul,vclmulh,vghsh,vgmul,vaesef,vaesem,vaesdf,vaesdm,vaeskf1,vaeskf2,vaesz,
   vsha2ms,vsha2ch,vsha2cl,vsm4k,vsm4r,vsm3me,vsm3c,vfncvtbf16,vfwcvtbf16,vfwmaccbf16,
   vidota,vfdota,vibdota,vfbdota,
   sf_vc,sf_vc_se,xt_vgmulxor,xt_vcrcfold,xt_vile,xt_vilo"))
  "cv64a6s_issue")
