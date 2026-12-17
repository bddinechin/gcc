/* A system builtin must reject an SFR its instruction cannot encode.

   __builtin_lvx_{get,set} range-check the index against the register file and
   against the class the instruction encodes: of the 64 SFRs the back end
   models, GET encodes 17 and SET 16, and the rest compiled and then failed in
   the assembler ("Instruction `get' expected one of
   [RegClass_lvx_1_onlygetReg]"), so the index -- still a source-level constant
   here -- was never named in a diagnostic.

   The valid sets come from the MDS description, as the ONLYGET/ONLYSET
   classes of the generated lvx-registers.h; their unions match what the
   assembler accepts register for register.

   UPDATED 2026-12-17 for the RISC-V privileged rework (ADR 0008).  Two things
   changed:

     - WFXL and WFXM are gone, with SLEEP, STOP, WAITIT, the five TLB*,
       SYNCGROUP, IGET and RSWAP, so __builtin_lvx_wfxl/wfxm are gone too and
       the ONLYRA/ONLYFX/SAB register classes with them;
     - the SFR file is now a 64-entry window aliasing the CSRs, dense in
       ADDRESS order, so an index is the register's SRS address again:
       pc = 0, ra = 3, cs = 4, res40 = 40.  The M-mode CSRs left the register
       file altogether and are reached by csrrw/csrrs/csrrc, so a case
       asserting get/set on one of them no longer reproduces.

   (Between those two states the file was briefly sparse and indexed by
   position, which put ra at 1 and cs at 2 and res40 at 17.  Noted because a
   test asserting a register NAME in a diagnostic passes for the wrong
   register under the other numbering, and both numberings look equally
   plausible from the source.)  */

/* { dg-do compile } */
/* { dg-options "-O2" } */

void
good (unsigned long v)
{
  __builtin_lvx_get (4);		/* $cs    */
  __builtin_lvx_set (4, v);		/* $cs    */
  __builtin_lvx_set (3, v);		/* $ra, through BCU_SETRA  */
}

void
bad (unsigned long v)
{
  __builtin_lvx_set (0, v);	/* { dg-error "'pc' is not a system register that 'set' can name" } */
  /* A reserved SFR: it exists, so the index is in range and reg_names has a
     name for it, but it is in neither ONLYGET_REGS nor ONLYSET_REGS, so
     neither accessor can name it.  BE/GCC pins RES40 by name with a die
     behind it -- it is FRAME_POINTER_VIRT_REGNO's register -- so this one is
     guaranteed to keep existing.  */
  __builtin_lvx_get (40);	/* { dg-error "'res40' is not a system register that 'get' can name" } */
  __builtin_lvx_set (40, v);	/* { dg-error "'res40' is not a system register that 'set' can name" } */
}
