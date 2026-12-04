/* An index induction variable must not close a recurrence.

   With base[index] addresses the increment is the last instruction of the
   body, `ld r0 = r7[r2]; fmuld r6 = r0, r1; sd r7[r3] = r6; r7 = r7 + 8',
   so the load and the store read the PREVIOUS iteration's r7 (delayed
   reads).  lvx_lms_antidep_real_p kept the store -> increment WAR at omega
   0 as if both ends were one instance, which closed a 19-cycle circuit
   (RecMII 19, ResMII 1) and left the loop unpipelined.  The two ends are
   one iteration apart and the expansion separates them; the loop now
   pipelines at II 2.  §7tricies.250.  */

/* { dg-do compile } */
/* { dg-options "-O3 -march=lvx-2 -ffreestanding -fno-unroll-loops -fno-tree-vectorize -mlms-probe -fdump-rtl-mach" } */

void
scal (long n, double a, const double *restrict x, double *restrict y)
{
  for (long i = 0; i < n; i++)
    y[i] = a * x[i];
}

/* { dg-final { scan-rtl-dump "lvx cms: fn=scal loop \\d+ II=2 .* RecMII=1 .*-- PIPELINES" "mach" } } */
