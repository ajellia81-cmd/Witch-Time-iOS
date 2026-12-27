/* Index buffers written anew for a driver that does badly with the game's own (nvn_vk_draw.c, ib_load): 8-bit indices as 16-bit
 * ones, and quads (NVN primitive 7) as triangle lists. */
#ifndef AG_IB_REWRITE_H
#define AG_IB_REWRITE_H
#include <stdint.h>
/* how many indices come out of n */
static inline uint64_t ib_rewrite_count(uint64_t n, int quads) { return quads ? n / 4 * 6 : n; }
/* the index type that comes out (1 = 16 bits, 2 = 32), t the one that goes in (0 = 8 bits); no indices (a draw of arrays): from the count */
static inline unsigned ib_rewrite_type(int indexed, unsigned t, uint64_t n) { return indexed ? (t == 2 ? 2 : 1) : n > 0xffff ? 2 : 1; }
/* src NULL: 0, 1, 2 ... restart: primitive restart is on for the draw, so 8 bits' 0xff becomes 0xffff; without it it is vertex 255.
 * Quads: the two triangles of a Vulkan triangle fan of the four vertices, each beginning at the same vertex as there (flat shading) */
static inline void ib_rewrite(void *dst, const void *src, unsigned t, uint64_t n, int quads, int restart) {
    static const uint8_t q[6] = {1, 2, 0, 2, 3, 0};
    unsigned out = ib_rewrite_type(src != 0, t, n);
    uint64_t m = ib_rewrite_count(n, quads);
    for (uint64_t i = 0; i < m; i++) {
        uint64_t k = quads ? i / 6 * 4 + q[i % 6] : i;
        uint32_t v = !src ? (uint32_t)k : t == 0 ? ((const uint8_t *)src)[k] : t == 1 ? ((const uint16_t *)src)[k] : ((const uint32_t *)src)[k];
        if (src && t == 0 && restart && v == 0xff) v = 0xffff;
        if (out == 2) ((uint32_t *)dst)[i] = v; else ((uint16_t *)dst)[i] = (uint16_t)v;
    }
}
#endif
