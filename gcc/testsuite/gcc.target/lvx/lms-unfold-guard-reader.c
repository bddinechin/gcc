/* The run-time unfold guards each surplus copy with a condition on the
   base at the start of its iteration, read from whichever instance of the
   base is live at the copy's date.  In PolyBench symm's main the index of
   this nest is read only through reg+reg addresses, its live range ended
   before the copies were scheduled, no instance was live there, and the
   unfold was rolled back.  Each guarded copy is now a reader of the base
   when the live ranges are built (an effect at LMS_SLOT_GUARD, -3 in the
   probe's effect list), which keeps an instance live for it.

   The rollback itself needs symm's whole main to reproduce, so this pins
   the mechanism: the readers are on the base's range, and the unfolded,
   guarded loop computes the right values.  */
/* { dg-do run } */
/* { dg-options "-O3 -march=lvx-2 -ffp-contract=off -fno-unroll-loops -mlms-unfold-emit -mlms-unfold-ladder -mlms-unfold-build=3 -mlms-probe -fdump-rtl-mach" } */

#define M 20
#define N 30

extern void abort (void);

/* symm's init_array, first nest: C and B share one index, read only as the
   register half of reg+reg addresses.  */
#define INIT(C, B)							\
  for (int i = 0; i < m; i++)						\
    for (int j = 0; j < n; j++)						\
      {									\
	C[i][j] = (double) ((i + j) % 100) / m;				\
	B[i][j] = (double) ((n + i - j) % 100) / m;			\
      }

double C[M][N], B[M][N], RC[M][N], RB[M][N];

__attribute__ ((noinline)) void
init (void)
{
  const int m = M, n = N;

  INIT (C, B)
}

__attribute__ ((noipa, optimize ("O0"))) void
reference (int m, int n)
{
  INIT (RC, RB)
}

__attribute__ ((noipa, optimize ("O0"))) int
main (void)
{
  for (int i = 0; i < M; i++)
    for (int j = 0; j < N; j++)
      C[i][j] = B[i][j] = RC[i][j] = RB[i][j] = -1.0;
  init ();
  reference (M, N);
  for (int i = 0; i < M; i++)
    for (int j = 0; j < N; j++)
      if (C[i][j] != RC[i][j] || B[i][j] != RB[i][j])
	abort ();
  return 0;
}

/* { dg-final { scan-rtl-dump "fn=init\[.a-z\]* loop \\d+ UNFOLDED u=2 trip runtime" "mach" } } */
/* { dg-final { scan-rtl-dump-not "UNFOLD ROLLED BACK" "mach" } } */
/* { dg-final { scan-rtl-dump "lvx cms:   cg lr\\d+ r\\d+\\+1 \[^\n\]* eff=\[^ \]+/-3U" "mach" } } */
