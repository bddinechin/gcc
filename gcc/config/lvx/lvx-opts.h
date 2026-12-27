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

/* fmulwcp: there is no v4sf complex multiply, only the v2sf fmulwc.  */
#define HAVE_LVX_CPLX_MULT_V4SF (0)

#define HAVE_LVX_MA_M2x2_SF_M2x2_SF_M2x2_SF (0) // fmma222w -- removed from the ISA

#define HAVE_LVX_MS_M2x2_SF_M2x2_SF_M2x2_SF (0) // fmms222w -- removed from the ISA

#define HAVE_LVX_MULT_M2x2_SF_M2x2_SF_M2x2_SF (0) // fmm222w -- removed from the ISA

/* dinvalsw, dpurgesw, dflushsw -- the SET/WAY cache operations, removed from
   the ISA (lvx-mds 16956f1) together with LSU_FXSW, the Format that existed
   solely for them.  What went is addressing by set and WAY INDEX, which is a
   sharper line than "everything but by-line": dinvall, dpurgel, dflushl,
   d1inval, dtouchl, i1inval and i1invals are all untouched, and i1invals still
   acts on a whole SET -- named by an effective address rather than by an
   index.  */
#define HAVE_LVX_CACHE_SETWAY (0)

#define HAVE_LVX_EXT_COPY_V1OI (1)
#define HAVE_LVX_EXT_COPY_V2OI (0) // xcopyx -- removed from the ISA
#define HAVE_LVX_EXT_COPY_V4OI (0) // xcopyv -- removed from the ISA

#endif
