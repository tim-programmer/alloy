// Functions that Clang calls for copies and for clearing memory, also without
// any call in the source. A C library such as newlib could replace this file.
#include <string.h>

void *memcpy(void *restrict to, const void *restrict from, size_t size) {
  char *t = to;
  const char *f = from;
  while (size--)
    *t++ = *f++;
  return to;
}
void *memset(void *to, int value, size_t size) {
  char *t = to;
  while (size--)
    *t++ = (char)value;
  return to;
}

// The names in the runtime ABI for Arm. The last two arguments of memset are
// the other way round.
void __aeabi_memcpy(void *to, const void *from, size_t size) {
  memcpy(to, from, size);
}
void __aeabi_memset(void *to, size_t size, int value) {
  memset(to, value, size);
}
void __aeabi_memclr(void *to, size_t size) { memset(to, 0, size); }
#define SAME(name, as) __attribute__((alias(#as))) __typeof__(as) name
SAME(__aeabi_memcpy4, __aeabi_memcpy);
SAME(__aeabi_memcpy8, __aeabi_memcpy);
SAME(__aeabi_memset4, __aeabi_memset);
SAME(__aeabi_memset8, __aeabi_memset);
SAME(__aeabi_memclr4, __aeabi_memclr);
SAME(__aeabi_memclr8, __aeabi_memclr);
