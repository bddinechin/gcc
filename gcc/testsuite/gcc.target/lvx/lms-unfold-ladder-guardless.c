/* The unfold ladder must choose a factor the loop can take.  PolyBench
   2mm's first product, a reduction over K = 22: the ladder measured u = 4
   best (II 5 per 4 iterations against 3 per 2 and 2 per 1), but 22 is not
   a multiple of 4, so u = 4 needs the guard on the last trip's surplus
   copies -- and a reduction cannot have one, its result being live at the
   exit.  The apply declined it and the loop ran at u = 1, although u = 2
   divides 22 and needs no guard.  The ladder now prefers the best rung the
   trip admits.  */

/* { dg-do run } */
/* { dg-options "-O3 -march=lvx-2 -ffp-contract=off -fno-unroll-loops -mlms-unfold-emit -mlms-unfold-ladder -mlms-unfold-build=3 -fdump-rtl-mach" } */

#include <stdlib.h>

#define NI 16
#define NJ 18
#define NK 22

__attribute__ ((noipa, optimize ("O0"))) double
reference (double (*A)[NK], double (*B)[NJ], double alpha, int i, int j)
{
  double s = 0.0;
  int k;

  for (k = 0; k < NK; k++)
    s += alpha * A[i][k] * B[k][j];
  return s;
}

int
main (void)
{
  double (*A)[NK] = malloc (NI * NK * sizeof (double));
  double (*B)[NJ] = malloc (NK * NJ * sizeof (double));
  double (*T)[NJ] = malloc (NI * NJ * sizeof (double));
  double alpha = 1.5;
  int i, j, k;

  for (i = 0; i < NI; i++)
    for (k = 0; k < NK; k++)
      A[i][k] = (double) ((i * k + 1) % NI) / NI;
  for (k = 0; k < NK; k++)
    for (j = 0; j < NJ; j++)
      B[k][j] = (double) (k * (j + 1) % NJ) / NJ;
  for (i = 0; i < NI; i++)
    for (j = 0; j < NJ; j++)
      {
	T[i][j] = 0.0;
	for (k = 0; k < NK; k++)
	  T[i][j] += alpha * A[i][k] * B[k][j];
      }
  /* The same sums, in the same order, at -O0: contraction is off, so the
     two agree to the bit.  */
  for (i = 0; i < NI; i++)
    for (j = 0; j < NJ; j++)
      if (T[i][j] != reference (A, B, alpha, i, j))
	abort ();
  return 0;
}

/* { dg-final { scan-rtl-dump "lvx cms: fn=main loop \\d+ UNFOLDED u=2 trip const 22" "mach" } } */
