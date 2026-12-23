/* A BUNDLE BOUNDARY IS CARRIED BY AN INSN, SO DELETING THAT INSN DELETES THE
   BOUNDARY.  lms_own_blocks puts TImode on the first insn of each (node,
   date) group of the plan, and lms_verify_bundles confirms the marks against
   the plan -- both before the rest of the reorg, which then unlinks a grouped
   insn.  The following bundle merges into the one before it, and a producer
   lands in the same bundle as its consumer, which therefore reads the
   previous value.

   Here (validation's linretry, reduced: the loop is main's inlined array
   initialisation, not the reduction the original test is about) the first
   insn of two bundles went, putting `zxwd r3 = r40' and `mulxdq.u r6r7 = r3'
   in one bundle: the multiply took the previous iteration's value, the
   modulo reduction was computed from the wrong quotient, and every element
   at index == 1 (mod 4) came out wrong -- a[5] = 39595, which is 5 * 7919,
   the product with no reduction at all.  The checksum was -52726 instead of
   17398.  Fixed by lms_remark_bundles, which re-derives the marks at the end
   of the reorg from the group table, that being keyed by uid and so
   unaffected by a deletion.

   The fault needs the loop inlined into main: making test_main noinline, or
   adding a checking loop, moves the register allocation and hides it.  So
   the check is a checksum computed in the same function, as in the original.  */
/* { dg-do run } */
/* { dg-options "-O3 -march=lvx-1 -fwrapv -mlms-pipeline -fno-strict-aliasing" } */

extern void abort (void);

#define L 4000
__attribute__((aligned(64))) double a[L];

int
main (void)
{
  long s = 0;
  int k;

  for (k = 0; k < L; k++)
    a[k] = (double) ((k * 7919) % 1009) + (k % 97 == 0 ? k * 0.5 : 0.0);
  for (k = 0; k < L; k++)
    s += (long) (a[k] * 2.0);
  if (s % 100003 != 17398)
    abort ();
  return 0;
}
