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

#define HAVE_LVX_ADDRESSING_XS (0)

/* fmulwcp: there is no v4sf complex multiply, only the v2sf fmulwc.  */
#define HAVE_LVX_CPLX_MULT_V4SF (0)

#define HAVE_LVX_MA_M2x2_SF_M2x2_SF_M2x2_SF (0) // fmma222w -- removed from the ISA

#define HAVE_LVX_MS_M2x2_SF_M2x2_SF_M2x2_SF (0) // fmms222w -- removed from the ISA

#define HAVE_LVX_MULT_M2x2_SF_M2x2_SF_M2x2_SF (0) // fmm222w -- removed from the ISA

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
