/* RTL unrolling must not leave a hammock that ce3 cannot convert.

   At -O3 this loop is unrolled four times before ce3, and in one unrolled
   copy the conditional code is laid out away from its test: past the
   function's return block, reached through an empty block that only jumps.
   cond_exec_find_if_block required the blocks of a diamond to be adjacent,
   so it converted seven of the eight hammocks, and the one join left in the
   body made late modulo scheduling refuse the loop with "a body block has
   two in-loop predecessors".  ifcvt now moves the out-of-line block
   (cond_exec_move_block_after), so all eight convert and the loop is
   pipelined.  This is TSVC's s271.  */

/* { dg-do compile } */
/* { dg-options "-O3 -march=lvx-2 -fdump-rtl-ce3-details -fdump-rtl-mach" } */

#define N 32000
float a[N], b[N], c[N];

void
s271 (void)
{
  for (int i = 0; i < N; i++)
    if (b[i] > 0.f)
      a[i] += b[i] * c[i];
}

/* { dg-final { scan-rtl-dump "Moving block" "ce3" } } */
/* { dg-final { scan-rtl-dump-not "two in-loop predecessors" "mach" } } */
/* { dg-final { scan-rtl-dump "lvx cms: fn=s271 loop 1 II=" "mach" } } */
