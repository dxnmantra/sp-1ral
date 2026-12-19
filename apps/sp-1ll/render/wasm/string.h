/* wasm32 freestanding: the four the engine uses (render.c defines them). Apache-2.0 */
#ifndef SP1LL_WASM_STRING_H_
#define SP1LL_WASM_STRING_H_
#include <stddef.h>
void *memcpy(void *d, const void *s, size_t n);
void *memmove(void *d, const void *s, size_t n);
void *memset(void *d, int c, size_t n);
int memcmp(const void *a, const void *b, size_t n);
#endif
