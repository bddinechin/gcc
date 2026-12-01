/* The checking sink of lms-exit-liveout.c, compiled with it as a second
   source.  On its own it is only compiled.  */

/* { dg-do compile } */
/* { dg-options "-O2" } */

extern void abort (void);

/* It regenerates test_main's sequence itself, so that the loop under test
   carries nothing but the report.  Every other call is harness_report's
   marker; the last report is main's, of test_main's 0.  */
static unsigned long expect = 1;
int digits = 1;
static int calls;

long
sys_write (int fd, const void *p, unsigned long n)
{
  const char *b = (const char *) p;
  unsigned long k = 0, got = 0;

  if (fd != 1 || (calls++ & 1) == 0)
    return (long) n;
  if (digits == 20)
    {
      if (n != 2 || b[0] != '0')
	abort ();
      return (long) n;
    }
  if (n != (unsigned long) digits + 1 || b[n - 1] != '\n')
    abort ();
  for (; k < n - 1; k++)
    got = got * 10 + (unsigned long) (b[k] - '0');
  if (got != expect)
    abort ();
  expect = expect * 10 + (unsigned long) (digits % 10) + 1;
  digits++;
  return (long) n;
}

