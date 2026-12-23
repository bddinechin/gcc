/* The pipeliner's unfold with a run-time trip: every surplus-capable copy
   outside the hardware loop is guarded by `base + copy * step < limit',
   where BASE is the induction value at the start of the copy's own
   iteration.  PolyBench symm's init_array, the C/B loop, unfolded by 2.

   The guard is not in the dependence graph, so nothing keeps a guarded
   copy after the bump that defines its iteration's base.  Here the copies
   are scheduled at dates 2..8 of a body whose bump is at 19, and the guard
   read the base's register at the copy's iteration regardless: for
   iteration 1 a register not yet written, so on the first row the guard
   switched real copies off and C[0][3], B[0][3] and B[0][7] were never
   stored.  Later rows were right only by accident -- B[i-1][j-1] is
   B[i][j] -- which is why symm itself showed the fault in one column of
   its result and nowhere else.  The guard now reads the instance of the
   base live at its date and corrects it by the trips between.

   The probe line pins that the run-time unfold is what this runs.  */

/* { dg-do run } */
/* { dg-options "-O3 -fno-unroll-loops -mlms-unfold-emit -mlms-unfold-ladder -mlms-unfold-build=3 -fdump-rtl-mach" } */

#include <stdlib.h>

#define M 20
#define N 30

void
init_array (int m, int n, double C[M][N], double B[M][N])
{
  int i, j;

  for (i = 0; i < m; i++)
    for (j = 0; j < n; j++)
      {
	C[i][j] = (double) ((i + j) % 100) / m;
	B[i][j] = (double) ((n + i - j) % 100) / m;
      }
}

int
main (void)
{
  int i, j;
  /* Four sentinels past each array: the surplus copies must not store.  */
  double (*C)[N] = malloc ((M * N + 4) * sizeof (double));
  double (*B)[N] = malloc ((M * N + 4) * sizeof (double));

  for (i = 0; i < M * N + 4; i++)
    (&C[0][0])[i] = (&B[0][0])[i] = -1.0;
  init_array (M, N, C, B);
  for (i = 0; i < M; i++)
    for (j = 0; j < N; j++)
      if (C[i][j] != (double) ((i + j) % 100) / M
	  || B[i][j] != (double) ((N + i - j) % 100) / M)
	abort ();
  for (i = M * N; i < M * N + 4; i++)
    if ((&C[0][0])[i] != -1.0 || (&B[0][0])[i] != -1.0)
      abort ();
  return 0;
}

/* { dg-final { scan-rtl-dump "lvx cms: fn=main loop \\d+ UNFOLDED u=2 trip runtime" "mach" } } */
