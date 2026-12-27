/* runtime/ib_rewrite.h: 8-bit indices as 16-bit ones, quads as triangle lists (Hotel Luigi issue 249). */
#include <stdio.h>
#include <string.h>
#include "../runtime/ib_rewrite.h"

static int bad;
static void check(const char *what, const void *src, unsigned t, uint64_t n, int quads, int restart, unsigned type, uint64_t m, const uint32_t *want) {
    uint32_t buf[32]; memset(buf, 0xcd, sizeof buf);
    int ok = ib_rewrite_type(src != NULL, t, n) == type && ib_rewrite_count(n, quads) == m;
    if (ok) {
        ib_rewrite(buf, src, t, n, quads, restart);
        for (uint64_t i = 0; i < m; i++) ok &= (type == 2 ? buf[i] : ((uint16_t *)buf)[i]) == want[i];
        ok &= ((uint8_t *)buf)[m << type] == 0xcd;      /* nothing past the end */
    }
    printf("ib_rewrite_test: %s: %s\n", what, ok ? "ok" : "FAILED");
    bad |= !ok;
}
int main(void) {
    static const uint8_t b[8] = {0, 1, 254, 255, 9, 8, 7, 6};
    static const uint16_t h[4] = {10, 11, 12, 0xffff};
    static const uint32_t w[4] = {70000, 1, 2, 3};
    check("8 bits", b, 0, 4, 0, 0, 1, 4, (uint32_t[]){0, 1, 254, 255});
    check("8 bits with restart", b, 0, 4, 0, 1, 1, 4, (uint32_t[]){0, 1, 254, 0xffff});
    check("8-bit quads", b, 0, 8, 1, 0, 1, 12, (uint32_t[]){1, 254, 0, 254, 255, 0, 8, 7, 9, 7, 6, 9});
    check("16-bit quads", h, 1, 4, 1, 0, 1, 6, (uint32_t[]){11, 12, 10, 12, 0xffff, 10});
    check("32-bit quads", w, 2, 4, 1, 0, 2, 6, (uint32_t[]){1, 2, 70000, 2, 3, 70000});
    check("arrays quads, the last one not whole", NULL, 0, 10, 1, 0, 1, 12, (uint32_t[]){1, 2, 0, 2, 3, 0, 5, 6, 4, 6, 7, 4});
    if (ib_rewrite_type(0, 0, 65535) != 1 || ib_rewrite_type(0, 0, 65536) != 2) { printf("ib_rewrite_test: FAILED: type of a large draw of arrays\n"); bad = 1; }
    return bad;
}
