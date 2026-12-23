/* The borrow area of -mlms-borrow-livethrough must not overlap the spill
   slots.  FRAME_GROWS_DOWNWARD puts the locals and the register allocator's
   spill slots at the top of the local region, under the virtual frame
   pointer; the borrow area was placed there too, so a loop that borrowed
   live-through registers parked them over live spills.  Here (validation's
   v_immlane, verbatim) the word-add loop borrows fourteen registers, and the
   32-byte spill slot holding AH[144..159] for the EH loop was two of their
   slots, so EH[144..159] came out wrong.  Every element is checked.  */
/* { dg-do run } */
/* { dg-options "-O3 -march=lvx-2 -fwrapv -mlms-borrow-livethrough -mlms-probe -fdump-rtl-mach" } */

extern void abort (void);

typedef unsigned char  u8;
typedef unsigned short u16;
typedef unsigned int   u32;
typedef unsigned long  u64;

#define N 256

u8  AB[N], DB[N], EB[N];
u16 AH[N], DH[N], EH[N];
u32 AW[N], DW[N], EW[N];
u64 AD[N], DD[N], ED[N];

static void barrier(void *p) { __asm__ volatile("" :: "r"(p) : "memory"); }

static unsigned long mix(unsigned long h, unsigned long i, unsigned long v)
{
    return h * 1000003UL + (i + 1UL) * (v & 0xffffffffUL);
}

/* The constants: chosen so no two lanes of the same vector agree, and so that
   the word constant's four bytes differ from one another. */
#define KB 0x35u
#define KH 0x1234u
#define KW 0x01020304u
#define KD 0x0102030405060708uL

__attribute__ ((noinline)) int
kernel (void)
{
    unsigned long h = 0;

    for (int i = 0; i < N; i++) {
        AB[i] = (u8)(i * 7 + 3);
        AH[i] = (u16)(i * 1013 + 7);
        AW[i] = (u32)(i * 2654435761u + 17u);
        AD[i] = (u64)(i * 0x0123456789abcdefUL + 3);
    }
    barrier(AB); barrier(AH); barrier(AW); barrier(AD);

    /* add with an immediate: addbx / addho / addwq / adddp, each against a
       splatted constant. The word and double cases are the ones that were
       wrong before the encoding fix. */
    for (int i = 0; i < N; i++) DB[i] = (u8) (AB[i] + KB);
    for (int i = 0; i < N; i++) DH[i] = (u16)(AH[i] + KH);
    for (int i = 0; i < N; i++) DW[i] = (u32)(AW[i] + KW);
    for (int i = 0; i < N; i++) DD[i] = (u64)(AD[i] + KD);

    /* and the other direction, so a sign-extend-instead-of-replicate fault
       shows on a constant whose high bit is set as well */
    for (int i = 0; i < N; i++) EB[i] = (u8) (AB[i] - 0x80u);
    for (int i = 0; i < N; i++) EH[i] = (u16)(AH[i] - 0x8000u);
    for (int i = 0; i < N; i++) EW[i] = (u32)(AW[i] - 0x80000000u);
    for (int i = 0; i < N; i++) ED[i] = (u64)(AD[i] - 0x8000000000000000uL);

    barrier(DB); barrier(DH); barrier(DW); barrier(DD);
    barrier(EB); barrier(EH); barrier(EW); barrier(ED);

    /* Every lane is folded, so a constant that reached only lane 0 of each
       128-bit group changes the checksum: with four 32-bit lanes per vector,
       three lanes in four were wrong. */
    for (int i = 0; i < N; i++) {
        h = mix(h, (unsigned long)i, DB[i]);
        h = mix(h, (unsigned long)i, DH[i]);
        h = mix(h, (unsigned long)i, DW[i]);
        h = mix(h, (unsigned long)i, DD[i]);
        h = mix(h, (unsigned long)i, DD[i] >> 32);
        h = mix(h, (unsigned long)i, EB[i]);
        h = mix(h, (unsigned long)i, EH[i]);
        h = mix(h, (unsigned long)i, EW[i]);
        h = mix(h, (unsigned long)i, ED[i]);
        h = mix(h, (unsigned long)i, ED[i] >> 32);
    }

    /* An explicit lane check as well as the checksum: the first vector's worth
       of each width, against the same arithmetic done one element at a time.
       A checksum says "something differs"; this says which width. */
    for (int i = 0; i < 16; i++) if (DB[i] != (u8) (AB[i] + KB)) return -1;
    for (int i = 0; i < 8;  i++) if (DH[i] != (u16)(AH[i] + KH)) return -2;
    for (int i = 0; i < 4;  i++) if (DW[i] != (u32)(AW[i] + KW)) return -3;
    for (int i = 0; i < 2;  i++) if (DD[i] != (u64)(AD[i] + KD)) return -4;

    return (int)(h % 1000003UL);
}

int
main (void)
{
  kernel ();
  for (int i = 0; i < N; i++)
    if (DB[i] != (u8) (AB[i] + KB) || DH[i] != (u16) (AH[i] + KH)
	|| DW[i] != (u32) (AW[i] + KW) || DD[i] != (u64) (AD[i] + KD)
	|| EB[i] != (u8) (AB[i] - 0x80u) || EH[i] != (u16) (AH[i] - 0x8000u)
	|| EW[i] != (u32) (AW[i] - 0x80000000u)
	|| ED[i] != (u64) (AD[i] - 0x8000000000000000uL))
      abort ();
  return 0;
}

/* { dg-final { scan-rtl-dump {fn=kernel loop \d+ BORROW \d+ register\(s\) spilled} "mach" } } */
