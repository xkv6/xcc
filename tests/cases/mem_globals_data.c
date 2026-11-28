struct pair { char c; long l; };
int counter = 3;
int table[4] = { 1, 2, [3] = 9 };
const char *greeting = "hi";
int *middle = &table[2];
struct pair pairs[2] = { { 1, 2 }, 3, 4 };
char name[] = "xcc";
static long zeroed;
int (*fp)(int) = 0;

int get(int i) { return table[i] + counter + name[1]; }
