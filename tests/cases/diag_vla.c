int n = 3;
int file_vla[n];
struct s { int a[n]; };
void f(int k)
{
	static int sv[k];
	extern int ev[k];
	int init[k] = { 1 };
	goto inside;
	{
		int v[k];
	inside:
		v[0] = 1;
	}
	switch (k) {
		int w[k];
	case 1:
		w[0] = 2;
	}
	int *lit = (int[k]){ 0 };
	int ok[*];
}
