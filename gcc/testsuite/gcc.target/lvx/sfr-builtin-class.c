/* A system builtin must reject an SFR its instruction cannot encode.

   __builtin_lvx_{get,set,wfxl,wfxm} range-checked the index against the
   register file and nothing else, while most of the file is not a legal
   operand of any of them: of the 192 SFRs the back end models, GET encodes
   109, SET 108 and WFXL/WFXM 43.  The rest compiled and then failed in the
   assembler ("Instruction `get' expected one of
   [RegClass_lvx_1_onlygetReg]"), so the index -- still a source-level
   constant here -- was never named in a diagnostic.

   The valid sets come from the MDS description, as the ONLYGET/ONLYSET/
   ONLYRA/ONLYFX/SAB classes of the generated lvx-registers.h; their unions
   match what the assembler accepts register for register.

   The last two also pin the index type: WFXL/WFXM took a UINT8 first
   argument, and a QImode const_int is canonicalized to the signed
   representation of its mode, so 128 and above arrived negative and were
   rejected as not fitting 9 bits -- which put $sps (132), $es (148) and
   $tpcc (168) out of reach although WFXL/WFXM encode all three.  */

/* { dg-do compile } */
/* { dg-options "-O2" } */

void
good (unsigned long v)
{
  __builtin_lvx_get (4);		/* $cs    */
  __builtin_lvx_set (4, v);		/* $cs    */
  __builtin_lvx_set (3, v);		/* $ra, through BCU_SETRA  */
  __builtin_lvx_set (96, v);		/* $syow, through BCU_SETA */
  __builtin_lvx_wfxl (4, v);		/* $cs    */
  __builtin_lvx_wfxl (132, v);		/* $sps: needs the INT32 index */
  __builtin_lvx_wfxm (168, v);		/* $tpcc: likewise */
}

void
bad (unsigned long v)
{
  __builtin_lvx_get (176);	/* { dg-error "'res176' is not a system register that 'get' can name" } */
  __builtin_lvx_get (96);	/* { dg-error "'syow' is not a system register that 'get' can name" } */
  __builtin_lvx_set (0, v);	/* { dg-error "'pc' is not a system register that 'set' can name" } */
  __builtin_lvx_set (176, v);	/* { dg-error "'res176' is not a system register that 'set' can name" } */
  __builtin_lvx_wfxl (3, v);	/* { dg-error "'ra' is not a system register that 'wfxl' can name" } */
  __builtin_lvx_wfxm (176, v);	/* { dg-error "'res176' is not a system register that 'wfxm' can name" } */
  /* GET does encode $res40, but BE/GCC picks the first reserved SFR as
     FRAME_POINTER_REGNUM, so index 40 is the virtual frame pointer and LRA
     eliminates it to $r12 + offset -- the SFR alternative stops matching and
     the insn became an `iget' of that GPR's value.  */
  __builtin_lvx_get (40);	/* { dg-error "'res40' is the virtual frame pointer and cannot be named" } */
}
