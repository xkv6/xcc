/* Bit manipulation: crc32 (table and bitwise), popcount, rotates on unsigned types. */
#include <stdio.h>
#include <stdint.h>
static uint32_t table[256];
static uint32_t crc_bitwise(const uint8_t *p, size_t n)
{
	uint32_t c = 0xffffffffu;
	for (size_t i = 0; i < n; i++) {
		c ^= p[i];
		for (int k = 0; k < 8; k++)
			c = (c >> 1) ^ (0xedb88320u & -(c & 1));
	}
	return ~c;
}
static uint32_t crc_table(const uint8_t *p, size_t n)
{
	uint32_t c = 0xffffffffu;
	for (size_t i = 0; i < n; i++)
		c = table[(c ^ p[i]) & 0xff] ^ (c >> 8);
	return ~c;
}
static int pop(uint64_t x)
{
	int n = 0;
	while (x) { x &= x - 1; n++; }
	return n;
}
int main(void)
{
	static uint8_t buf[1 << 16];
	for (uint32_t i = 0; i < 256; i++) {
		uint32_t c = i;
		for (int k = 0; k < 8; k++) c = c & 1 ? 0xedb88320u ^ (c >> 1) : c >> 1;
		table[i] = c;
	}
	uint64_t x = 0x9e3779b97f4a7c15ull, acc = 0;
	for (size_t i = 0; i < sizeof buf; i++) { x = x * 6364136223846793005ull + 1442695040888963407ull; buf[i] = (uint8_t)(x >> 56); }
	for (int r = 0; r < 40; r++) {
		acc += crc_bitwise(buf, sizeof buf);
		for (int k = 0; k < 20; k++) acc ^= (uint64_t)crc_table(buf, sizeof buf) << (k % 32);
		for (size_t i = 0; i < sizeof buf; i += 8) acc += (uint64_t)pop(acc ^ i) << (i & 7);
		acc = acc << 7 | acc >> 57;
	}
	printf("%llu\n", (unsigned long long)acc);
	return 0;
}
