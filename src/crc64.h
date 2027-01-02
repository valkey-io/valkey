#ifndef CRC64_H
#define CRC64_H

#include <stdbool.h>
#include <stdint.h>

void crc64_init(void);
uint64_t crc64(uint64_t crc, const unsigned char *s, uint64_t l);
int crc64_clmul_available(void);
void crc64_clmul_enable(int enable);

/* CPU and OS support before the startup self-checks, also used by unit tests. */
typedef uint64_t (*crc64Func)(uint64_t, const unsigned char *, uint64_t);
typedef struct crc64ClmulTiers {
    crc64Func pclmul;
    crc64Func vpclmul256;
    crc64Func vpclmul512;
} crc64ClmulTiers;

crc64ClmulTiers crc64_clmul_tiers(void);
int crc64_select_vpclmul_width(bool avx2, bool vpclmulqdq, bool avx512f, bool avx512vl, unsigned int xcr0);

#endif
