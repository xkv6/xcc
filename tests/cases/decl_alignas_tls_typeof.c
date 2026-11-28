_Alignas(16) int a16;
_Alignas(double) char cd[3];
_Thread_local int tls = 5;
static _Thread_local long stls;
const int ro[2] = { 1, 2 };
struct s { char c; _Alignas(8) int x; };
_Static_assert(sizeof(struct s) == 16 && _Alignof(struct s) == 8, "layout");
typeof(ro) ro2 = { 3, 4 };
typeof_unqual(ro[0]) mut = 7;
int f(int x)
{
	_Alignas(32) int local[4] = { x };
	typeof(x + 1L) wide = x;
	_Static_assert(sizeof(wide) == 8, "typeof long");
	static _Thread_local int counter;
	counter += x;
	int *p = local;
	return p[0] + (int)wide + counter + tls;
}
