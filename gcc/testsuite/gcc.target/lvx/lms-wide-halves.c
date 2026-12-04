/* A 256-bit value loaded, operated on in its two 128-bit halves and stored
   must not hold its register: the store's read of iteration I would stay
   ordered before iteration I+1's load, a circuit through the load latency
   (RecMII 19).  cms-foundations §7tricies.252.  */
/* { dg-do compile } */
/* { dg-options "-O3 -march=lvx-2 -ffreestanding -fno-unroll-loops -mlms-probe -fdump-rtl-mach" } */

void
saxpyf (long n, float a, const float *restrict x, const float *restrict y,
	float *restrict z)
{
  for (long i = 0; i < n; i++)
    z[i] = a * x[i] + y[i];
}

/* { dg-final { scan-rtl-dump "lvx cms: fn=saxpyf loop 1 II=\\d+ .* RecMII=1 .*-- PIPELINES" "mach" } } */
/* { dg-final { scan-rtl-dump-not "lvx cms: fn=saxpyf loop \\d+ II=\\d+ .* RecMII=19 " "mach" } } */
