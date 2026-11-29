// xcc-run
#include <stddef.h>
#include <stdio.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

typedef [](const char) text;
static text global = "a\0" "b";
static text chosen = 1 ? "yes" : "no";
static struct { text str; } box = { .str = "box" };

static text echo(text s) { return s; }
static text greeting(void) { return "hey"; }
static int at(text s, int i) { return s[i]; }

static int vla(int n)
{
	int a[n];
	[](int) s = a;
	s[n - 1] = 9;
	return s.len + a[n - 1];
}

static int traps(int which)
{
	pid_t pid = fork();
	if (pid == 0) {
		text s = "abc";
		if (which == 0)
			_exit(at(s, 3));
		if (which == 1)
			_exit(at(s, -1));
		int x[] = { 1, 2, 3 };
		if (which == 2)
			_exit(x[2:1].len);
		_exit(x[:4].len);
	}
	int status;
	return pid > 0 && waitpid(pid, &status, 0) == pid
		&& WIFSIGNALED(status) && WTERMSIG(status) == SIGILL;
}

int main(void)
{
	int a[] = { 1, 2, 3, 4 };
	[](int) s = a;
	s[1] = 7;
	[](int) b = a[1:3];
	[](int) c = s[2:];
	int *p = a;
	[](int) d = p[3:4];
	[](int) empty = a[4:];
	[](int) explicit = { .len = 1, .ptr = &a[3] };
	text t = echo(("text"))[1:];
	printf("%lu %d %lu %d %lu %d %lu %d %lu %d %lu\n",
	       s.len, a[1], b.len, b[1], c.len, c[1], d.len, d[0],
	       empty.len, explicit[0], t.len);

	t = "new";
	text (*pass)(text) = echo;
	text result = pass("test");
	[](const unsigned short) utf16 = u"\U0001f600";
	[](const unsigned char) bytes = "\xff";
	printf("%lu %d %c %c %c %c %lu %lu %lu %d %u\n",
	       global.len, global[1], box.str[0], greeting()[1], t[0], result[0],
	       utf16.len, offsetof(text, len), sizeof(text), vla(3), (unsigned)bytes[0]);

	char original[] = "hi";
	const char *plain = 1 ? "hi" : "bye";
	int len = 0, ptr = 1;
	printf("%lu %lu %d %c %lu %c\n", sizeof("hi"), sizeof original,
	       plain[2], "hi"[ptr ? len : ptr], ((text)"cast").len, ""[0] + '0');

	volatile int pick = 1, inner = 0;
	text choice = (pick ? (inner ? "one" : "four") : "five!");
	text value = pick ? choice : chosen;
	text comma = (len++, "comma");
	printf("%lu %lu %c %lu %d\n", chosen.len, value.len, value[3], comma.len, len);

	struct rlimit no_core = { 0, 0 };
	setrlimit(RLIMIT_CORE, &no_core);
	printf("%d %d %d %d\n", traps(0), traps(1), traps(2), traps(3));
	return 0;
}
