/* A pipelined loop with several exits must leave each exit with the values
   live on THAT exit, and must leave through the right one.

   This is validation/lib/harness.h around a test_main that reports every
   length from 1 to 19 digits.  At -O3 harness_report's digit loop is
   unrolled four times, so the index `i' is decremented once per copy and
   the body has four exits, each with its own live value of `i'.  Late modulo
   scheduling got both wrong:

   - every drain copied all four live-out ranges of `i' back into the one
     architectural register, and the last copy pushed won, so a number of
     4-6 digits printed as its last three;

   - the latch of iteration J and the first exit of iteration J+1 could take
     one date, and the kernel, rotated to end on its closing branch, took the
     next iteration's exit first: a number of 8, 12 or 16 digits gained a
     leading zero.

   Validation printed the answer of 42 of its 74 programs wrongly at -O3.
   §7tricies.247.  */

/* { dg-do run } */
/* { dg-options "-O3 -fno-strict-aliasing -fwrapv -fdump-rtl-mach" } */
/* { dg-additional-sources "lms-exit-liveout-sink.c" } */

extern void abort (void);

/* The checker, lms-exit-liveout-sink.c, stands where harness.h's sys_write
   does, and is external as that is.  */
extern long sys_write (int, const void *, unsigned long);

static long
harness_write (const char *b, unsigned long n)
{
  return sys_write (1, b, n);
}

/* validation/lib/harness.h's harness_report, verbatim.  */
static void
harness_report (long v)
{
  char buf[32];
  unsigned i = sizeof buf;
  int neg = v < 0;
  unsigned long u = neg ? (unsigned long) (-(v + 1)) + 1UL : (unsigned long) v;
  buf[--i] = '\n';
  if (!u) buf[--i] = '0';
  while (u) { buf[--i] = (char) ('0' + u % 10); u /= 10; }
  if (neg) buf[--i] = '-';
  {
    static const char mark[] = "__LVXR__ ";
    harness_write (mark, sizeof mark - 1);
  }
  harness_write (&buf[i], sizeof buf - i);
}

/* harness.h's main, around a test_main that reports in a loop.  */
int
test_main (void)
{
  volatile long v = 1;

  for (int k = 1; k <= 19; k++)
    {
      harness_report (v);
      v = v * 10 + (k % 10) + 1;
    }
  return 0;
}

int
main (void)
{
  long r = test_main ();
  harness_report (r);
  return (int) (r & 0xff);
}

/* { dg-final { scan-rtl-dump "lvx cms: fn=test_main loop \\d+ II=" "mach" } } */
