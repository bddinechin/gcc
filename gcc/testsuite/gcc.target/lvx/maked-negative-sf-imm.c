/* A negative SF constant is printed sign-extended to 64 bits.  H32
   takes any SF and the scheduler charges it one IMMX, but gas reads the
   operand as a 64-bit value: printed as 0xc10d5555 it does not fit the
   signed 32-bit field and gas gave it two, so a bundle the scheduler had
   filled to the eight IMMX available came out with nine and was rejected
   ("resource IMMX over-used in bundle: 9 used, 8 available").  Rodinia's
   myocyte hit it at -O3.  Only the low bits are an SF register's value,
   so the sign-extended form is the same constant.  A negative HF keeps its
   16-bit spelling: zero-extended it already fits the signed 32-bit field,
   and FCOMPH's field would change (fcomph.c).  */
/* { dg-do assemble } */
/* { dg-options "-O2 -save-temps" } */

float f (void) { return -8.833333f; }
_Float16 h (void) { return (_Float16) -2.5; }
float p (void) { return 2.0f; }

/* { dg-final { scan-assembler "maked \\\$r0 = 0xffffffffc10d5555" } } */
/* { dg-final { scan-assembler "maked \\\$r0 = 0xc100" } } */
/* { dg-final { scan-assembler "maked \\\$r0 = 0x40000000" } } */
