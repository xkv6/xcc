/* A module: one file. Importers see its declarations; static is private. */
module geo::vec;
#include <stdio.h>          /* (plain C: printf stays printf) */
#define SQUARE(x) ((x) * (x)) /* (a module's macros stay inside it) */

struct v2 { int x, y; };
typedef struct v2 v2;
enum axis { X_AXIS, Y_AXIS };

int calls = 0;

static int count(void) /* geo__vec__count, private */
{
	return ++calls;
}

v2 add(v2 a, v2 b)
{
	count();
	return (v2){ a.x + b.x, a.y + b.y };
}

int dot(v2 a, v2 b)
{
	count();
	return a.x * b.x + a.y * b.y;
}

int norm2(v2 a)
{
	return SQUARE(a.x) + SQUARE(a.y);
}

void print(v2 a)
{
	printf("(%d, %d)", a.x, a.y);
}
