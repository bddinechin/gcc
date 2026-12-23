/* Inductive relaxation (PaCT 1997, section 4) at emission.  The pointer
   inductions of a row-times-vector product are read only as load bases, so
   each keeps one register updated in place and every read's displacement
   absorbs how many bumps it sees beyond the one it read.  A wrong
   adjustment reads the neighbouring element, which the reference catches:
   the entries are distinct, so no two neighbours give the same sum.  */
/* { dg-do run } */
/* { dg-options "-O3 -march=lvx-2 -ffp-contract=off -mlms-inductive-relaxation -fdump-rtl-mach" } */

#define N 40

extern void abort (void);

double A[N][N], x1[N], x2[N], v1[N], v2[N];
double r1[N], r2[N];

__attribute__ ((noinline)) void
kernel (void)
{
  for (int i = 0; i < N; i++)
    for (int j = 0; j < N; j++)
      x1[i] = x1[i] + A[i][j] * v1[j];
  for (int i = 0; i < N; i++)
    for (int j = 0; j < N; j++)
      x2[i] = x2[i] + A[j][i] * v2[j];
}

__attribute__ ((noipa, optimize ("O0"))) void
reference (void)
{
  for (int i = 0; i < N; i++)
    for (int j = 0; j < N; j++)
      r1[i] = r1[i] + A[i][j] * v1[j];
  for (int i = 0; i < N; i++)
    for (int j = 0; j < N; j++)
      r2[i] = r2[i] + A[j][i] * v2[j];
}

__attribute__ ((noipa, optimize ("O0"))) int
main (void)
{
  for (int i = 0; i < N; i++)
    {
      x1[i] = r1[i] = (double) (i % N) / N;
      x2[i] = r2[i] = (double) ((i + 1) % N) / N;
      v1[i] = (double) ((i + 3) % N) / N;
      v2[i] = (double) ((i + 4) % N) / N;
      for (int j = 0; j < N; j++)
	A[i][j] = (double) (i * (j + 1) % N) / N + (double) j / 1024;
    }
  kernel ();
  reference ();
  for (int i = 0; i < N; i++)
    if (x1[i] != r1[i] || x2[i] != r2[i])
      abort ();
  return 0;
}

/* { dg-final { scan-rtl-dump "fn=kernel loop \\d+ RELAXED \\d+ read instance\\(s\\) of an induction, \[1-9\]\\d* displacement" "mach" } } */
