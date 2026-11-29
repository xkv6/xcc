// xcc-flags: -Itests/cases/modules
/* Mistakes with modules. */
import geo::vec as vec;
import geo::vec as;
module first;
module second;

int f(void)
{
	return vec::nope(1) + geo::vec::SQUARE(2);
}

vec::v2 ok(void)
{
	return (vec::v2){ 0, 0 };
}
