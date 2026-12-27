/* The C side of co_c.xe. */
#include <stdbool.h>
typedef struct { char c; float f; } Little;
typedef struct { double x; long n; } Mixed;
typedef struct { int v[6]; } Big;
typedef struct { int a : 5; unsigned b : 11; bool c : 1; } Bits;
int shared = 5;

Mixed c_mix(Little l, Mixed m, Big b, short s, Bits bits) {
  Mixed r = {l.c + l.f + m.x, m.n + b.v[5] + s + bits.a * 1000 + bits.b + bits.c};
  b.v[0] = -1; /* a private copy */
  return r;
}
extern Big xe_big(Mixed m, Little l, unsigned char u);
int c_calls_xe(int (*f)(Little, Big)) {
  Big b = xe_big((Mixed){1.5, 2}, (Little){'a', 0.5f}, 255);
  return f((Little){1, 2.0f}, b) + shared;
}
