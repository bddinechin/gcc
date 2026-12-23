/* The pipeliner's unfold with a partial last trip: 38 iterations unfolded
   by 4 run 10 trips, the last with 2 live copies, the surplus ones guarded
   off.  PolyBench bicg's init_array, inlined into its caller so that the
   trip count is a constant.  Two defects, each wrong code:

   - the guard's invariant bound was given a register free in the LOOP but
     live across the point in the entry block where the bound is written,
     just after the counter's initialisation.  It took the register holding
     `i * 8' for the store of r[i] below it: the definition became dead and
     every r[i] but the first went to a wild address;

   - the static form drops the surplus copies of the exiting iteration,
     numbered in the kernel's and drains' coordinates (here iteration 1),
     and dropped them from the PROLOGUE's iteration 1 as well, which is
     trip 1 and whole: A[i][6] and A[i][7] were never computed.

   The probe line pins that the unfold, and the partial trip, are what this
   runs.  -march=lvx-1 because on lvx-2 the ladder climbs to u = 4 here and
   the unfold is then not applied, with no reason recorded -- a separate open
   question; lvx-1 code runs on either ISS.  */

/* { dg-do run } */
/* { dg-options "-O3 -march=lvx-1 -fno-unroll-loops -mlms-unfold-emit -mlms-unfold-ladder -mlms-unfold-build=3 -fdump-rtl-mach" } */

#include <stdlib.h>

#define M 38
#define N 42

static void
init_array (int m, int n, double A[N][M], double r[N], double p[M])
{
  int i, j;

  for (i = 0; i < m; i++)
    p[i] = (double) (i % m) / m;
  for (i = 0; i < n; i++)
    {
      r[i] = (double) (i % n) / n;
      for (j = 0; j < m; j++)
	A[i][j] = (double) (i * (j + 1) % n) / n;
    }
}

int
main (void)
{
  int i, j;
  /* Four sentinels past A: the surplus copies must not store either.  */
  double (*A)[M] = malloc ((N * M + 4) * sizeof (double));
  double *r = malloc (N * sizeof (double));
  double *p = malloc (M * sizeof (double));
  double *g = &A[0][0] + N * M;

  for (i = 0; i < N * M + 4; i++)
    (&A[0][0])[i] = -1.0;
  init_array (M, N, A, r, p);
  for (i = 0; i < N; i++)
    {
      if (r[i] != (double) (i % N) / N)
	abort ();
      for (j = 0; j < M; j++)
	if (A[i][j] != (double) (i * (j + 1) % N) / N)
	  abort ();
    }
  for (i = 0; i < 4; i++)
    if (g[i] != -1.0)
      abort ();
  return 0;
}

/* { dg-final { scan-rtl-dump "lvx cms: fn=main loop \\d+ UNFOLDED u=4 trip const 38 -> 10 rem=1 R=2" "mach" } } */
