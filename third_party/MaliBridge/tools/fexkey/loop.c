/* vmkey test: a loop shaped like The Witcher 3's vertex interleave (per 40-byte element 3 dwords from A, 3 from B, 4 from C,
 * each a 32-bit store), and a function without a loop */
#include <stdint.h>
__attribute__((noinline)) void interleave(uint32_t *restrict dst, const uint32_t *restrict a, const uint32_t *restrict b,
                                          const uint32_t *restrict c, int n)
{
    for (int i = 0; i < n; i++) {
        volatile uint32_t *o = dst + i * 10;
        o[0] = a[3 * i]; o[1] = a[3 * i + 1]; o[2] = a[3 * i + 2];
        o[3] = b[3 * i]; o[4] = b[3 * i + 1]; o[5] = b[3 * i + 2];
        o[6] = c[4 * i]; o[7] = c[4 * i + 1]; o[8] = c[4 * i + 2]; o[9] = c[4 * i + 3];
    }
}
__attribute__((noinline)) int flat(int x) { return x * 3 + 1; }
int main(int argc, char **argv) { static uint32_t d[100], s[100]; interleave(d, s, s, s, argc); return flat(argc) + (int)d[3]; }
