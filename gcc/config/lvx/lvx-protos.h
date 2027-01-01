/*

   Copyright (C) 2009-2014 Kalray SA.

This file is part of GCC.

GCC is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 3, or (at your option)
any later version.

GCC is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with GCC; see the file COPYING3.  If not see
<http://www.gnu.org/licenses/>.  */

#ifndef LVX_PROTOS_H
#define LVX_PROTOS_H

void expand_builtin_trap (void);

void lvx_expand_builtin_maddt (rtx operands[], int add);
void lvx_expand_builtin_fmuldc (rtx operands[], int lanes);

#ifdef HAVE_ATTR_arch
extern enum attr_arch lvx_arch_schedule;
#endif /* HAVE_ATTR_arch */

extern bool lvx_is_farcall_p (rtx op);
extern bool lvx_jump_long_offset_p (rtx_insn *insn);

/* Pass management. */

extern rtl_opt_pass *make_pass_lvx_shaker (gcc::context *);

/* lvx-shaker */

void lvx_final_prescan_insn (rtx_insn *insn);
const char * lvx_asm_output_opcode (FILE *stream, const char * code);

#ifdef RTX_CODE
#include "tree-pass.h"

extern void lvx_output_function_profiler (FILE *);
extern HOST_WIDE_INT lvx_first_parm_offset (tree decl);

extern void lvx_output_load_multiple (rtx *operands);

extern void lvx_expand_tablejump (rtx op0, rtx op1);

extern rtx lvx_return_addr_rtx (int count, rtx frameaddr);

extern void lvx_expand_prologue (void);

extern void lvx_expand_epilogue (void);

extern void lvx_emit_set_address (rtx dest, rtx address);
extern rtx lvx_get_mem_rtx (rtx x, int nth);
extern bool lvx_modifier_enabled_p (const char * mod, rtx x);
extern rtx lvx_modifier_rounding (rtx x);

extern void lvx_ifcvt_machdep_init (struct ce_if_block *, bool after_combine);
extern void lvx_ifcvt_modify_tests (ce_if_block *ce_info,  rtx true_expr, rtx false_expr,
				    rtx_insn *then_start, rtx_insn *then_end,
				    rtx_insn *else_start, rtx_insn *else_end);
extern rtx lvx_ifcvt_modify_insn (struct ce_if_block *, rtx, rtx_insn *);

extern void lvx_print_operand (FILE *file, rtx x, int code);

extern void lvx_print_operand_address (FILE *file, rtx x);

extern bool lvx_print_punct_valid_p (unsigned char code);

extern bool lvx_syscall_addrspace_p (rtx op);

/* The four load variants of the ISA.  These mirror, one for one and in order,
   the members of the MDS "variant" modifier (lvx-mds Modifier.yml: members
   [ ., .S, .U, .US ]).  An uncached load is LD.U -- an LD carrying a variant --
   not an "LDU": the variant changes the latency, not the instruction.  That is
   why "variant" is an attribute of its own rather than two extra values of the
   "type" attribute, which says what an instruction IS.  */
enum lvx_variant
{
  LVX_VARIANT_CACHED,		/* ""    generic       -- retained, 3 cycles  */
  LVX_VARIANT_SPECULATE,	/* ".s"  __speculate   -- Dismissible        */
  LVX_VARIANT_NONTEMPORAL,	/* ".u"  __nontemporal -- MemoryLevel=2,
				   LoadedAt=SR: 15 cycles, not retained        */
  LVX_VARIANT_STREAMING		/* ".us" __streaming   -- both of the above:
				   not retained AND may be hoisted above the
				   test that guards it, which is what lets a
				   schedule move data AHEAD of its use        */
};

extern void lvx_expand_widen64 (enum rtx_code, machine_mode, rtx *);
extern void lvx_expand_cvt64 (enum rtx_code, machine_mode, machine_mode, rtx *);
extern enum lvx_variant lvx_mem_variant (rtx mem);
extern enum lvx_variant lvx_insn_variant (rtx_insn *insn);
extern bool lvx_uncached_variant_p (enum lvx_variant variant);
extern const char *lvx_variant_suffix (enum lvx_variant variant);

extern void lvx_split_tca_moves (rtx dst, rtx src);

extern bool lvx_expand_load_multiple (rtx operands[]);
extern bool lvx_expand_store_multiple (rtx operands[]);

extern bool lvx_load_multiple_operation_p (rtx op);
extern bool lvx_expand_unpack (rtx op0, rtx op1, bool signed_p, bool hi_p);

extern bool lvx_store_multiple_operation_p (rtx op);

extern void lvx_init_expanders (void);

extern void lvx_init_cumulative_args (CUMULATIVE_ARGS *cum, const_tree fntype,
				      rtx libname, tree fndecl,
				      int n_named_args);

extern void lvx_expand_mov_constant (rtx operands[]);

extern bool lvx_legitimate_pic_operand_p (rtx x);

extern bool lvx_legitimate_pic_symbolic_ref_p (rtx op);

extern bool lvx_split_mem (rtx x, rtx *base_out, rtx *offset_out, bool strict);

extern bool lvx_pack_load_store (rtx operands[], int nops);

extern bool lvx_is_farcall_p (rtx);

extern bool lvx_expand_memset_mul (rtx *operands, machine_mode mode);

extern void lvx_override_options (void);

extern bool lvx_hardreg_aligned_p (rtx op, machine_mode mode);
extern void lvx_split_128bits_move (rtx dst, rtx src);
extern void lvx_split_256bits_move (rtx dst, rtx src);
extern void lvx_make_128bit_const (rtx dst, rtx src);
extern void lvx_make_256bit_const (rtx dst, rtx src);
extern void lvx_make_512bit_const (rtx dst, rtx src);

extern bool lvx_has_10bit_imm_or_reg_p (rtx x);
extern bool lvx_has_10bit_immediate_p (rtx x);
extern bool lvx_has_32bit_immediate_p (rtx x);
extern bool lvx_cacheaddr_regreg_p (rtx x);
extern bool lvx_cacheaddr_s32_p (rtx x);
extern bool lvx_has_64bit_immediate_p (rtx x);
extern bool lvx_has_27bit_immediate_p (rtx x);

extern HOST_WIDE_INT lvx_const_vector_value (rtx x, int index);

extern bool lvx_uniform_lane_imm_p (rtx x);
extern HOST_WIDE_INT lvx_uniform_lane_imm_value (rtx x);

extern enum machine_mode lvx_get_predicate_mode (enum machine_mode mode);

extern void lvx_lower_comparison (rtx pred, rtx comp, enum machine_mode mode);

extern void lvx_expand_conditional_move (rtx target, rtx select1, rtx select2, rtx cmp);

extern void lvx_expand_masked_move (rtx target, rtx select1, rtx select2,
				    rtx mask);

extern void lvx_expand_256_blend (rtx dst, rtx op1, rtx op2, rtx mask);
extern void lvx_expand_blendz (rtx dst, rtx src, rtx mask);
extern const char *lvx_taild_lanecount (unsigned HOST_WIDE_INT);
extern bool lvx_reduction_p (enum rtx_code, machine_mode);
extern rtx lvx_vsel_parallel (machine_mode, bool);
extern void lvx_expand_reduction (enum rtx_code, rtx, rtx);
extern void lvx_expand_vcond_mask (rtx dst, rtx t, rtx f, rtx mask);
extern void lvx_record_packcmp (rtx mask, rtx cmp);
extern void lvx_emit_packed_mask (rtx, rtx);
extern void lvx_record_mask_wide (rtx, rtx);
extern rtx lvx_mask_wide (rtx);
extern void lvx_expand_narrow_cbranch (rtx *, machine_mode);

extern void lvx_expand_vector_insert (rtx target, rtx source, rtx where);

extern void lvx_expand_vector_extract (rtx target, rtx source, rtx where);

extern void lvx_expand_chunk_splat (rtx target, rtx source,
				    enum machine_mode inner_mode);

extern void lvx_expand_vector_init (rtx target, rtx source);

extern void lvx_expand_vector_duplicate (rtx target, rtx source);

extern bool lvx_expand_vec_perm_const (rtx target, rtx source1, rtx source2, rtx selector);

extern void lvx_expand_vector_shift (rtx target, rtx source, rtx chunk,
				     unsigned bits, int left);

extern void lvx_expand_any64_eqz (rtx target, rtx source, enum machine_mode mode);

extern void lvx_emit_pre_barrier (rtx);
extern void lvx_emit_post_barrier (rtx);
extern void lvx_expand_compare_and_swap (rtx, rtx, rtx, rtx, rtx, rtx, rtx, rtx);
extern bool lvx_expand_atomic_op (enum rtx_code, rtx, bool, rtx, rtx, rtx);
extern void lvx_expand_atomic_test_and_set (rtx op[]);

extern int lvx_branch_tested_bypass_p (rtx_insn *prod_insn, rtx_insn *cons_insn);
extern int lvx_stored_value_bypass_p (rtx_insn *prod_insn, rtx_insn *cons_insn);
extern int lvx_accumulator_bypass_p (rtx_insn *prod_insn, rtx_insn *cons_insn);

extern int lvx_has_tls_reference (rtx x);

extern bool lvx_extract_field_ok_p (rtx src, HOST_WIDE_INT width,
				    HOST_WIDE_INT pos);

extern bool lvx_insf_mask_p (machine_mode mode, rtx basemask, rtx insmask,
			     rtx shift);
extern bool lvx_insf_topmask_p (machine_mode mode, rtx basemask, rtx shift);
extern const char *lvx_output_extf (bool sign, int width, int pos);
extern const char *lvx_output_insv (int valop, int width, int pos);
extern const char *lvx_output_insf (unsigned HOST_WIDE_INT mask,
				    machine_mode mode, int valop);

extern bool lvx_float_fits_imm32 (const REAL_VALUE_TYPE *r, machine_mode mode);
extern bool lvx_float_fits_bits (const REAL_VALUE_TYPE *r, unsigned bitsz,
				 enum machine_mode mode);

extern poly_int64 lvx_initial_elimination_offset (int, int);


/*
 */
enum lvx_symbol_type
{
  SYMBOL_UNKNOWN,
  LABEL_PCREL_ABSOLUTE,
  LABEL_ABSOLUTE,
  SYMBOL_ABSOLUTE,
  SYMBOL_GOT,
  SYMBOL_GOTOFF,

  SYMBOL_TLSGD,
  SYMBOL_TLSLD,
  SYMBOL_TLSIE,
  SYMBOL_TLSLE
};

extern GTY (()) rtx lvx_link_reg_rtx;

extern GTY (()) rtx lvx_divmod_zero;
extern void lvx_expand_divmod (rtx, rtx, rtx, rtx, machine_mode, bool);

extern GTY (()) unsigned long lvx_builtin_undef_counter;

#endif /* RTX_CODE */
#endif /* lvx-protos.h */
