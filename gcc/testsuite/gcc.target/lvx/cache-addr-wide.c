/* The cache-line operations encode reg[reg] and a signed 32-bit offset off a
   register, and nothing wider.  A 64-bit offset used to match a third pattern
   alternative and print as `dtouchl 4886718345[$r0]', which gas rejects;
   assembling is the test.  */
/* { dg-do assemble } */
/* { dg-options "-O2" } */

void
wide (char *p)
{
  __builtin_lvx_dflushl (p + 0x123456789L);
  __builtin_lvx_dinvall (p + 0x100000000L);
  __builtin_lvx_dpurgel (p - 0x80000001L);
  __builtin_lvx_dtouchl (p + 0x123456789L);
  __builtin_lvx_i1invals (p + 0x123456789L);
  __builtin_prefetch (p + 0x123456789L);
}

void
fits (char *p, long i)
{
  __builtin_lvx_dflushl (p + i);
  __builtin_lvx_dflushl (p + 0x7fffffffL);
  __builtin_lvx_dflushl (p - 0x80000000L);
}
