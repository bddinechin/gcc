/*

   Copyright (C) 2009-2018 Kalray SA.

This file is part of GCC.

GCC is free software; you can redistribute it and/or modify it
under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 3, or (at your option)
any later version.

GCC is distributed in the hope that it will be useful, but WITHOUT
ANY WARRANTY; without even the implied warranty of MERCHANTABILITY
or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public
License for more details.

You should have received a copy of the GNU General Public License
along with GCC; see the file COPYING3.  If not see
<http://www.gnu.org/licenses/>.  */

#ifndef LVX_OPTS_H
#define LVX_OPTS_H

enum lvx_arch_type
{
  LVX_ARCH_LVX_1,
  LVX_ARCH_LVX_2
};

/* lvx-2 is a strict extension of lvx-1: every lvx-1 instruction exists on
   lvx-2 (checked against opcodes/lvx-opc.c -- 0 mnemonics are lvx_1-only,
   293 are lvx_2-only).  So LVX is "any LVX", LVX_1 means "exactly lvx-1"
   and LVX_2 gates everything the SIMD surface needs.  */
#define LVX (1)
#define LVX_1 (lvx_arch_name == LVX_ARCH_LVX_1)
#define LVX_2 (lvx_arch_name == LVX_ARCH_LVX_2)

/* FNARROWWHO and FNARROWDWQ, the vector narrowings: one instruction for a
   128-bit result, where the scalar FNARROWWH / FNARROWDW take one per lane.
   Three ISA-description bugs held this at (0) until 2026-09-11 -- a 64-bit
   destination class for a 128-bit result, a shared encoding, and an
   execution block that converted lanes 0..3 of eight -- each found by
   validation/tests/micro/simdfp.c's narrow/widen round trip on the ISS, and
   each fixed in lvx-mds.  Put this back to (0) and the lane-at-a-time path
   in trunc<wide><mode>2 takes over.  */
#define HAVE_LVX_FP_NARROW_VECTOR (1) // fnarrowwho, fnarrowdwq

#define HAVE_LVX_ADDRESSING_XS (0)

/* ABDD/ABDW take registerY or upper27_lower5 and nothing wider, on both
   cores, so this is unconditional like MULD below.  It used to be (LVX_1),
   which is how -march=lvx-2 reached the s10/s37/s64 abd patterns.  */
#define HAVE_LVX_ABD_ONLY_I32_IMMEDIATE (1)
#define HAVE_LVX_MULD_ONLY_I32_IMMEDIATE (1)
/* COMPD and CMOVED take one immediate form, upper27_lower5, and they take it
   on both cores -- Opcode.table has COMPD/CMOVED _registerY_ and
   _upper27_lower5_ and nothing wider for either lvx_1 or lvx_2.  Gating
   these on LVX_1 let -march=lvx-2 select the 64-bit-immediate alternatives,
   which gas rejects ("expected one of [Immediate_lvx_2_wrapped32,
   RegClass_lvx_2_singleReg]").  */
#define HAVE_LVX_COMPD_ONLY_I32_IMMEDIATE (1)
#define HAVE_LVX_COMPD_MAX_IMMEDIATE_I32 (1)
#define HAVE_LVX_CMOVED_MAX_IMMEDIATE_I32 (1)

/* The two CPLX macros a pattern still names: the v2sf complex multiply,
   which is scalar and real (fmulwc), and the v4sf one whose (0) tells its
   pattern the ISA no longer has it.  The other CPLX macros went with the
   64-bit SIMD family or were never read.  */
#define HAVE_LVX_CPLX_MULT_V2SF (1)
#define HAVE_LVX_CPLX_MULT_V4SF (0)

#define HAVE_LVX_FDMAS_SF_V2SF_V2SF (1)
#define HAVE_LVX_FDMAS_V2SF_V4SF_V4SF (1)

#define HAVE_LVX_FDMDA_SF_V2SF_V2SF (1)
#define HAVE_LVX_FDMDA_V2SF_V4SF_V4SF (1)

#define HAVE_LVX_FDMDS_SF_V2SF_V2SF (1)
#define HAVE_LVX_FDMDS_V2SF_V4SF_V4SF (1)

#define HAVE_LVX_FDMSA_SF_V2SF_V2SF (1)
#define HAVE_LVX_FDMSA_V2SF_V4SF_V4SF (1)

#define HAVE_LVX_FDMS_SF_V2SF_V2SF (1)
#define HAVE_LVX_FDMS_V2SF_V4SF_V4SF (1)

#define HAVE_LVX_FMA_DF_DF_DF (1) // ffmad
#define HAVE_LVX_FMA_SF_SF_SF (1) // ffmaw
#define HAVE_LVX_FMA_V2DF_V2DF_V2DF (1) // ffmadp
#define HAVE_LVX_FMA_V2DF_V2SF_V2SF (1) // ffmawp
#define HAVE_LVX_FMA_V4HF_V4HF_V4HF (1) // ffmahq
#define HAVE_LVX_FMA_V4SF_V4HF_V4HF (0) // ffmahwq
#define HAVE_LVX_FMA_V4SF_V4SF_V4SF (1) // ffmawq
#define HAVE_LVX_FMA_V4SI (1) // maddwq; unreferenced, the V128M/V256M patterns are ungated
#define HAVE_LVX_FMA_V8HF_V8HF_V8HF (1) // ffmaho

#define HAVE_LVX_FMS_DF_DF_DF (1) // ffmsd
#define HAVE_LVX_FMS_SF_SF_SF (1) // ffmsw
#define HAVE_LVX_FMS_V2DF_V2DF_V2DF (1) // ffmsdp
#define HAVE_LVX_FMS_V2DF_V2SF_V2SF (1) // ffmswp
#define HAVE_LVX_FMS_V4HF_V4HF_V4HF (1) // ffmshq
#define HAVE_LVX_FMS_V4SF_V4HF_V4HF (0) // ffmshwq
#define HAVE_LVX_FMS_V4SF_V4SF_V4SF (1) // ffmswq
#define HAVE_LVX_FMS_V4SI (1) // msbfwq; unreferenced, the V128M/V256M patterns are ungated
#define HAVE_LVX_FMS_V8HF_V8HF_V8HF (1) // ffmsho

#define HAVE_LVX_MA_M2x2_SF_M2x2_SF_M2x2_SF (0) // fmma222w -- removed from the ISA

#define HAVE_LVX_MS_M2x2_SF_M2x2_SF_M2x2_SF (0) // fmms222w -- removed from the ISA

#define HAVE_LVX_MULT_M2x2_SF_M2x2_SF_M2x2_SF (0) // fmm222w -- removed from the ISA
#define HAVE_LVX_MULT_V16QI (1)
#define HAVE_LVX_MULT_V2DF (1) // fmuldp
#define HAVE_LVX_MULT_V2SF (1)
#define HAVE_LVX_MULT_V32QI (1)
#define HAVE_LVX_MULT_V4SF (1) // fmulwq
#define HAVE_LVX_MULT_V8HF (1) // fmulho
#define HAVE_LVX_MULT_V8QI (1)

#define HAVE_LVX_EXT_CACHED_LOAD (1)

#define HAVE_LVX_EXT_COPY_V1OI (1)
#define HAVE_LVX_EXT_COPY_V2OI (0) // xcopyx -- removed from the ISA
#define HAVE_LVX_EXT_COPY_V4OI (0) // xcopyv -- removed from the ISA

/* On the kv3-1 (not applicable to LVX), the instruction fmin/fmax and its derivatives are not compliant
   with the IEEE-754-2008 definition and should be avoided unless the code does
   not care about signaling NaNs.

   OpenCL:
    - fmax: Returns y if x < y, otherwise it returns x. If one
            argument is a NaN, fmax() returns the other
            argument. If both arguments are NaNs, fmax()
            returns a NaN.

    - fmin: Returns y if y < x, otherwise it returns x. If one
            argument is a NaN, fmin() returns the other argument.
            If both arguments are NaNs, fmin() returns a NaN.

The implementation guarantees:
  fmin(sNaN1, sNaN2) = sNaN1
  fmin(qNaN1, qNaN2) = qNaN1
  fmin(sNaN, qNaN) = fmin(qNaN, sNaN) = sNaN
  fmin(sNaN, x) = fmin(x, sNaN) = sNaN
  fmin(qNaN, x) = fmin(x, qNaN) = x
  fmin(+0, -0) = fmin(-0, +0) = -0
  if (x, y) != (0, 0), then fmin(x, y) = fmin(y, x) = (x < y) ? x : y
which means that unless compliance with signaling NaNs is required we can select
the instruction.  */
#define HAVE_LVX_BUG_FMIN (0)
#define HAVE_LVX_BUG_FMAX (0)

#endif
