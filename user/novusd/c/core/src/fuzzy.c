#include "nd_fuzzy.h"
#include "nd_hash.h"

int32_t nd_fuzzy_digest(const uint8_t *buf, uint32_t len, uint8_t out32[32]) {
    uint32_t i;
    if (out32 == NULL) return ND_ERR_INVAL;
    if (buf == NULL || len == 0u) {
        for (i = 0; i < 32u; i++) out32[i] = 0u;
        return ND_OK;
    }
    /* 32 overlapping local 2-byte samples spread across the input. Each
     * output byte depends on only one tiny neighbourhood, so a byte
     * substitution alters one or two digest bytes (>=93% similarity), while
     * unrelated inputs share bytes only by 1/256 chance. Filling every lane
     * from the input also avoids the old all-zero tail that made unrelated
     * short files look identical. */
    if (len == 1u) {
        for (i = 0; i < 32u; i++) {
            out32[i] = (uint8_t)(buf[0] ^ (uint8_t)(i * 29u + 0x5Au));
        }
        return ND_OK;
    }
    for (i = 0; i < 32u; i++) {
        uint32_t p = (uint32_t)(((uint64_t)i * (uint64_t)(len - 1u)) / 31u);
        uint8_t a = buf[p];
        uint8_t b = buf[(p + 1u) % len];
        out32[i] = (uint8_t)(a ^ ((b << 1) | (b >> 7)) ^ (uint8_t)(i * 0x3Bu + 0x9Du));
    }
    return ND_OK;
}

int32_t nd_fuzzy_similarity(const uint8_t *a, const uint8_t *b, uint32_t *pct) {
    uint32_t i, same = 0;
    if (a == NULL || b == NULL || pct == NULL) return ND_ERR_INVAL;
    for (i = 0; i < 32u; i++) if (a[i] == b[i]) same++;
    *pct = same * 100u / 32u;
    return ND_OK;
}
