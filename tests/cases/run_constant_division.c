// xcc-flags: -fno-inline
// xcc-run
#include <stdint.h>
#include <stdio.h>

/* A volatile divisor gives each constant lowering a hardware-divide reference. */
#define CHECK_DIV(type, name, divisor) \
static int name(type n) { \
	volatile type d = divisor; \
	return n / (divisor) == n / d && n % (divisor) == n % d; \
}

CHECK_DIV(uint32_t, u32_thirds, 3U)
CHECK_DIV(uint32_t, u32_sevenths, 7U)
CHECK_DIV(uint32_t, u32_even, 14U)
CHECK_DIV(uint32_t, u32_large, 0x80000001U)
CHECK_DIV(uint32_t, u32_max, UINT32_MAX)
CHECK_DIV(uint64_t, u64_mask, 1ULL << 45)
CHECK_DIV(uint64_t, u64_thirds, 3ULL)
CHECK_DIV(uint64_t, u64_sevenths, 7ULL)
CHECK_DIV(uint64_t, u64_large, 0x8000000000000001ULL)
CHECK_DIV(uint64_t, u64_max, UINT64_MAX)
CHECK_DIV(int32_t, s32_halves, 2)
CHECK_DIV(int32_t, s32_eighths, 8)
CHECK_DIV(int64_t, s64_halves, 2LL)
CHECK_DIV(int64_t, s64_large, 1LL << 47)

static int check(uint64_t n)
{
	return u32_thirds(n) && u32_sevenths(n) && u32_even(n) && u32_large(n) &&
	       u32_max(n) && u64_mask(n) && u64_thirds(n) && u64_sevenths(n) &&
	       u64_large(n) && u64_max(n) && s32_halves(n) && s32_eighths(n) &&
	       s64_halves(n) && s64_large(n);
}

int main(void)
{
	uint64_t edges[] = { 0, 3, 7, 14, 0x80000000U, UINT32_MAX,
	                     1ULL << 45, 1ULL << 47, 1ULL << 63,
	                     UINT64_MAX - UINT64_MAX % 7, UINT64_MAX };
	for (unsigned i = 0; i < sizeof edges / sizeof edges[0]; i++)
		if (!check(edges[i] - 1) || !check(edges[i]) || !check(edges[i] + 1))
			return 1;
	uint64_t n = 17;
	for (int i = 0; i < 10000; i++) {
		n = n * 6364136223846793005ULL + 1;
		if (!check(n))
			return 2;
	}
	puts("ok");
	return 0;
}
