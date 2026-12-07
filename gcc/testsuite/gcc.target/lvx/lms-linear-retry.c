/* An interval at which no colouring model can be emitted is searched past.

   TSVC2's s314, a max reduction through a conditional.  Unrolling off, the
   loop schedules at II 2 in sixteen stages, but no claim model both
   linearises the cycle's reads and writes and survives the rename dry-run,
   so emission refused it: "a cycle's reads and writes cannot be linearised",
   and the pipeline was lost.  The negotiation now detects that before
   anything is built and the loop is analysed again from II 3, where it
   pipelines.  The retry must see the body it was first given: the first
   attempt had already promoted the loads to the speculative address space,
   and a MEM in another space aliases every store, which would raise the
   recurrence bound of the reanalysis (s211: 23 to 47).  §7tricies.262.  */

/* { dg-do compile } */
/* { dg-skip-if "lvx-2 only" { *-*-* } { "-march=lvx-1" } { "" } } */
/* { dg-options "-O3 -march=lvx-2 -fno-tree-vectorize -fno-unroll-loops -mlms-probe -fdump-rtl-mach" } */

#define L 32000
__attribute__((aligned(64))) double a[L];
__attribute__((noinline)) void dummy (double *p, double x) { __asm__ volatile ("" :: "r" (p), "r" (&x) : "memory"); }

double
s314 (int reps)
{
  double x = 0.0;
  for (int nl = 0; nl < reps; nl++)
    {
      x = a[0];
      for (int i = 0; i < L; i++)
	if (a[i] > x)
	  x = a[i];
      dummy (a, x);
    }
  return x;
}

/* { dg-final { scan-rtl-dump "lvx cms: fn=s314 loop \\d+ II=\\d+ no colouring model can be emitted .* search again from II=" "mach" } } */
/* { dg-final { scan-rtl-dump "lvx cms: fn=s314 loop \\d+ pipeline built" "mach" } } */
/* { dg-final { scan-rtl-dump-not "lvx cms: fn=s314 loop \\d+ pipeline a cycle's reads and writes cannot be linearised" "mach" } } */
