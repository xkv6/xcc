/* Strings, a hash table with chaining, pointer chasing, calls. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
struct entry { struct entry *next; unsigned hash; int count; char key[24]; };
static struct entry *table[1 << 16];
static unsigned fnv(const char *s, size_t n)
{
	unsigned h = 2166136261u;
	for (size_t i = 0; i < n; i++)
		h = (h ^ (unsigned char)s[i]) * 16777619u;
	return h;
}
static struct entry *lookup(const char *s, size_t n)
{
	unsigned h = fnv(s, n);
	struct entry **p = &table[h & 0xffff];
	for (struct entry *e = *p; e; e = e->next)
		if (e->hash == h && !strncmp(e->key, s, n) && !e->key[n])
			return e;
	struct entry *e = calloc(1, sizeof(*e));
	e->hash = h;
	memcpy(e->key, s, n);
	e->next = *p;
	*p = e;
	return e;
}
int main(void)
{
	char word[24];
	unsigned long long x = 88172645463325252ull, total = 0;
	for (int i = 0; i < 1000000; i++) {
		x ^= x << 13; x ^= x >> 7; x ^= x << 17;
		int n = 3 + (int)(x % 6);
		for (int k = 0; k < n; k++)
			word[k] = 'a' + (char)((x >> (5 * k)) % 7);
		word[n] = 0;
		total += ++lookup(word, (size_t)n)->count;
	}
	unsigned distinct = 0;
	for (int i = 0; i < 1 << 16; i++)
		for (struct entry *e = table[i]; e; e = e->next)
			distinct++;
	printf("%llu %u\n", total, distinct);
	return 0;
}
