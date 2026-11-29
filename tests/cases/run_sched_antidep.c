// xcc-run
/* A load whose address comes after stores to a struct that escapes later: it must not be ordered before their Clear. */
#include <stdio.h>
struct diag { int warnings, errors; };
struct info { const char *name; unsigned len, size; _Bool a, ro; };
struct sym { const char *name; unsigned len; };
struct g { unsigned size; _Bool a, s; };
struct p { struct g *gs; struct sym *syms; unsigned n; struct diag *d; void (*emit)(void *, const struct info *); void *ctx; };
static void show(void *ctx, const struct info *i) { (void)ctx; printf("%s %u %u %d %d\n", i->name ? i->name : "(null)", i->len, i->size, i->a, i->ro); }
static void emit(struct p *p)
{
	for (unsigned k = 0; k < p->n; k++) {
		struct g *gl = &p->gs[k];
		struct info info = {
			.name = p->syms[k].name, .len = p->syms[k].len, .size = gl->size, .a = gl->a,
			.ro = gl->s || (gl->size & 1),
		};
		if (p->d->errors == 0 && p->emit)
			p->emit(p->ctx, &info);
	}
}
int main(void)
{
	struct g gs[3] = { { 4, 1, 0 }, { 8, 0, 1 }, { 17, 0, 0 } };
	struct sym ss[3] = { { "x", 1 }, { "yy", 2 }, { "zzz", 3 } };
	struct diag d = { 0, 0 };
	struct p p = { gs, ss, 3, &d, show, 0 };
	emit(&p);
	return 0;
}
