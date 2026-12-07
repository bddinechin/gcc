/* A tie that wraps the back edge must refuse the loop, not abort.

   Validation's v_divqi.c (byte-lane vector divide and modulo, with libgcc's
   divv.c and divmodvxqi.c included rather than linked).  At -O3 -march=lvx-2
   one loop of test_main has an insn at the top of its body that reads r21
   and writes it through a tied operand, reading the value the bottom of the
   previous iteration defined.  The tie joins the first live-range part of
   r21 to the last, around two other values of r21: consecutive around the
   iteration, a hole in program order.  lvx_lms_verify_lranges asserted that
   no union has a hole and the compiler aborted; it now refuses the loop,
   which the probe reports as hole=1.  TSVC2's s275 and s323 hit the same
   assertion.  §7tricies.248.  */

/* { dg-do compile } */
/* The wrapping tie is lvx-2 code: on lvx-1 the loop no longer reaches LMS
   with it since the trunk rebase, so there is no hole to refuse.  */
/* { dg-skip-if "lvx-2 only" { *-*-* } { "-march=lvx-1" } { "" } } */
/* { dg-options "-O3 -march=lvx-2 -ffreestanding -fno-strict-aliasing -fwrapv -mlms-probe -fdump-rtl-mach" } */

#pragma GCC optimize ("no-tree-vectorize")

#include "../../../../libgcc/config/lvx/divv.c"
#include "../../../../libgcc/config/lvx/divmodvxqi.c"
typedef signed char   s8x16 __attribute__((vector_size(16)));
typedef unsigned char u8x16 __attribute__((vector_size(16)));
typedef signed char   s8x32 __attribute__((vector_size(32)));
typedef unsigned char u8x32 __attribute__((vector_size(32)));

static unsigned h = 0x811c9dc5u;
static void fold(long v){ for (int i=0;i<8;i++){ h ^= (v>>(8*i))&0xff; h *= 0x01000193u; } }

/* Every interesting magnitude, and no zero divisor: these helpers return zero
   for it rather than trapping, but the x86 reference would fault.  */
static const signed char   SV[] = { 1, -1, 127, -128, 7, -7, 64, -64, 3, -3, 100, -100, 2, -2, 5, -5 };
static const unsigned char UV[] = { 1, 255, 128, 127, 7, 200, 64, 3, 100, 2, 5, 17, 250, 9, 33, 129 };

int test_main(void)
{
	for (int rot = 0; rot < 16; rot++) {
		s8x16 a, b;  u8x16 ua, ub;
		s8x32 wa, wb; u8x32 wua, wub;

		for (int k = 0; k < 16; k++) {
			a[k]  = SV[k];                b[k]  = SV[(k + rot) % 16];
			ua[k] = UV[k];                ub[k] = UV[(k + rot) % 16];
		}
		for (int k = 0; k < 32; k++) {
			wa[k]  = SV[k % 16];          wb[k]  = SV[(k + rot) % 16];
			wua[k] = UV[k % 16];          wub[k] = UV[(k + rot) % 16];
		}

		{
			s8x16 q = __divv16qi3 (a, b), r = __modv16qi3 (a, b);
			u8x16 uq = __udivv16qi3 (ua, ub), ur = __umodv16qi3 (ua, ub);
			for (int k = 0; k < 16; k++) {
				fold ((signed char) q[k]);    fold ((signed char) r[k]);
				fold ((unsigned char) uq[k]); fold ((unsigned char) ur[k]);
				/* and the identity a == b*q + r, lane by lane */
				if ((signed char) (b[k] * q[k] + r[k]) != a[k])        return 1000 + k;
				if ((unsigned char) (ub[k] * uq[k] + ur[k]) != ua[k])  return 2000 + k;
			}
		}
		{
			s8x32 q = __divv32qi3 (wa, wb), r = __modv32qi3 (wa, wb);
			u8x32 uq = __udivv32qi3 (wua, wub), ur = __umodv32qi3 (wua, wub);
			for (int k = 0; k < 32; k++) {
				fold ((signed char) q[k]);    fold ((signed char) r[k]);
				fold ((unsigned char) uq[k]); fold ((unsigned char) ur[k]);
				if ((signed char) (wb[k] * q[k] + r[k]) != wa[k])         return 3000 + k;
				if ((unsigned char) (wub[k] * uq[k] + ur[k]) != wua[k])   return 4000 + k;
			}
		}
		{
			u8x16 c;  u8x16 q = __udivmodv16qi4 (ua, ub, &c);
			for (int k = 0; k < 16; k++) { fold (q[k]); fold (c[k]); }
			u8x32 wc; u8x32 wq = __udivmodv32qi4 (wua, wub, &wc);
			for (int k = 0; k < 32; k++) { fold (wq[k]); fold (wc[k]); }
		}
	}
	return (int) (h & 0x7fffffff);
}

/* { dg-final { scan-rtl-dump "lvx cms: fn=test_main loop \\d+ lranges BAD .* hole=1" "mach" } } */
