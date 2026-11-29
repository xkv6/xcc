#include <stdint.h>
#include <limits.h>
#include "sys.h"

_Static_assert(__STDC_HOSTED__ == 0 && CHAR_BIT == 8, "freestanding");

struct big { uint64_t v[16]; };

static size_t len(const char *s)
{
	size_t n = 0;
	while (s[n])
		n++;
	return n;
}

static void put(const char *s)
{
	sys_write(1, s, len(s));
}

static void put_u(uint64_t v)
{
	char b[21];
	int i = 20;
	b[i] = 0;
	do
		b[--i] = (char)('0' + v % 10);
	while (v /= 10);
	put(b + i);
}

static struct big table;

int kmain(void)
{
	for (int i = 0; i < 16; i++)
		table.v[i] = (uint64_t)i * i;
	struct big copy = table; /* (inline: no memcpy) */
	uint64_t s = 0;
	for (int i = 0; i < 16; i++)
		s += copy.v[i];
	put("bare ");
	put_u(s);
	put("\n");
	return 0;
}
