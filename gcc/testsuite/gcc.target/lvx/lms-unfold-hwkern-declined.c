/* PolyBench symm's init_array kept out of line, so that its loops unfold
   with a run-time trip in a function of their own.  Two faults, each of
   which this test catches on its own.

   - The unfold's dynamic guard needs the hardware loop's exit-free copy,
     and lms_emit_pipeline_pre may decline the hardware loop (here: no free
     register for the trip count).  That refusal was raised by the guards
     phase after lms_make_nodes had built the pipeline's blocks, and the
     rollback left the partial prologue and a LOOPDO naming a deleted
     label: the program failed to link.  It is now asked of the plan
     before the CFG is touched (lms_emit_pipeline_dry).

   - The unfold's bound register came from lms_free_hard_reg, which
     looked only at what the loop touches: it took r14, callee-saved and
     never saved by init's prologue, so main's value in r14 across the
     call was destroyed.  Every value of the result was wrong; here the
     values main holds across the call say so directly.

   On lvx-1 the hardware loop is not declined here, hence -march=lvx-2.
   The reference is the same code at -O0, and contraction is off so that
   the two agree to the bit.  */

/* { dg-do run } */
/* { dg-options "-O3 -march=lvx-2 -ffp-contract=off -fno-unroll-loops -mlms-unfold-emit -mlms-unfold-ladder -mlms-unfold-build=3 -fdump-rtl-mach" } */

#include <stdlib.h>

#define M 20
#define N 30

static double C[M][N], A[M][M], B[M][N];
static double RC[M][N], RA[M][M], RB[M][N];

#define INIT(C, A, B)							\
  for (i = 0; i < m; i++)						\
    for (j = 0; j < n; j++)						\
      {									\
	C[i][j] = (double) ((i + j) % 100) / m;				\
	B[i][j] = (double) ((n + i - j) % 100) / m;			\
      }									\
  for (i = 0; i < m; i++)						\
    {									\
      for (j = 0; j <= i; j++)						\
	A[i][j] = (double) ((i + j) % 100) / m;				\
      for (j = i + 1; j < m; j++)					\
	A[i][j] = -999;							\
    }

#define KERNEL(C, A, B)							\
  for (i = 0; i < m; i++)						\
    for (j = 0; j < n; j++)						\
      {									\
	temp2 = 0;							\
	for (k = 0; k < i; k++)						\
	  {								\
	    C[k][j] += alpha * B[i][j] * A[i][k];			\
	    temp2 += B[k][j] * A[i][k];					\
	  }								\
	C[i][j] = beta * C[i][j] + alpha * B[i][j] * A[i][i]		\
		  + alpha * temp2;					\
      }

__attribute__ ((noinline)) void
init (int m, int n)
{
  int i, j;
  INIT (C, A, B)
}

static void
kernel (int m, int n, double alpha, double beta)
{
  int i, j, k;
  double temp2;
  KERNEL (C, A, B)
}

__attribute__ ((noipa, optimize ("O0"))) void
reference (int m, int n, double alpha, double beta)
{
  int i, j, k;
  double temp2;
  INIT (RC, RA, RB)
  KERNEL (RC, RA, RB)
}

/* Values live across the call to init, enough of them that the
   allocator puts them in the callee-saved registers -- r14 among them.  */
volatile long seed[16] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14,
			   15, 16 };

int
main (void)
{
  int i, j;
  long s0 = seed[0], s1 = seed[1], s2 = seed[2], s3 = seed[3];
  long s4 = seed[4], s5 = seed[5], s6 = seed[6], s7 = seed[7];
  long s8 = seed[8], s9 = seed[9], s10 = seed[10], s11 = seed[11];
  long s12 = seed[12], s13 = seed[13], s14 = seed[14], s15 = seed[15];

  init (M, N);
  if (s0 != 1 || s1 != 2 || s2 != 3 || s3 != 4 || s4 != 5 || s5 != 6
      || s6 != 7 || s7 != 8 || s8 != 9 || s9 != 10 || s10 != 11
      || s11 != 12 || s12 != 13 || s13 != 14 || s14 != 15 || s15 != 16)
    abort ();
  kernel (M, N, 1.5, 1.2);
  reference (M, N, 1.5, 1.2);
  for (i = 0; i < M; i++)
    for (j = 0; j < N; j++)
      if (C[i][j] != RC[i][j])
	abort ();
  return 0;
}

/* { dg-final { scan-rtl-dump "lvx cms: fn=init\[.a-z\]* loop \\d+ UNFOLDED u=2 trip runtime" "mach" } } */
