_Alignas(2) int bad1;
_Alignas(3) int bad2;
_Alignas(16) int fn(void);
_Alignas(8) typedef int T;
struct { _Alignas(8) int b : 3; } bb;
_Thread_local int g1;
int g1;
int h(void)
{
	_Thread_local int t;
	register _Alignas(8) int r = 0;
	return t + r;
}
