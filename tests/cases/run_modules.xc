// xcc-flags: -Itests/cases/modules
// xcc-run
/* eXtended C modules: qualified names, aliases, nested and repeated imports, no macro leaks; the imported modules are compiled and linked with the program. */
import geo::vec as vec;
import geo::shape;
import geo::vec;
#include <stdio.h>

static int add(int a, int b) /* no clash with vec::add */
{
	return a + b + 1000;
}

#ifdef SQUARE
#error "a module's macro leaked"
#endif

int main(void)
{
	vec::v2 a = { 1, 2 }, b = { 3, 4 };
	struct vec::v2 c = vec::add(a, b);
	geo::vec::print(c);
	enum vec::axis ax = vec::Y_AXIS;
	int (*f)(vec::v2, vec::v2) = geo::vec::dot;
	printf(" dot %d norm2 %d add %d axis %d\n", f(a, b), geo::vec::norm2(c), add(1, 2), ax);
	struct geo::shape::rect r = { { 1, 1 }, { 4, 3 } };
	printf("area %d corner ", geo::shape::area(r));
	vec::print(geo::shape::corner(r));
	printf(" calls %d\n", vec::calls);
	return 0;
}

int private_use(void)
{
	return 0; /* (geo::shape::unit and geo::vec::count are private: see diag_modules) */
}
