struct two { long a, b; };
struct big { long a, b, c; };
extern long run(long, ...);
extern unsigned char narrow(unsigned char, unsigned short);
extern struct two pair(long, long);
extern float mix(float, double);

int main(void)
{
	if (run(9, 1L, 2L, 3L, 4L, 5L, 6L, 7L, 8L, 9L,
	        (struct two){ 1, 2 }, (struct big){ 3, 4, 5 }, 7.0) != 67)
		return 1;
	if (narrow(240, 532) != 4)
		return 2;
	struct two t = pair(11, 19);
	if (t.a != 30 || t.b != 8)
		return 3;
	if (mix(1.75f, 3.125) != 4.34375f)
		return 4;
	return 0;
}
