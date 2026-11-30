#define _XOPEN_SOURCE 700 /* (POSIX 2008 with XSI: realpath) */
#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <elf.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>

#include "project.h"
#include "compile.h"
#include "riscv.h"
#include "mem.h"
#include "ir.h"

#ifndef XCC_LIB_DIR
#define XCC_LIB_DIR "lib"
#endif

#define CACHE ".xcc-cache"
#define OUT "xcc-out"

/* ---------------------------------------------------------------- */
/* Strings, hashing, files                                          */
/* ---------------------------------------------------------------- */

struct strv {
	char **v;
	u32 n, cap;
};

static char *dup_str(const char *s)
{
	size_t n = strlen(s);
	char *d = xmalloc(n + 1);
	memcpy(d, s, n + 1);
	return d;
}

static void strv_add(struct strv *s, const char *x)
{
	if (s->n == s->cap) {
		s->cap = s->cap ? s->cap * 2 : 8;
		s->v = xrealloc(s->v, s->cap * sizeof(*s->v));
	}
	s->v[s->n++] = dup_str(x);
}

static void strv_free(struct strv *s)
{
	for (u32 i = 0; i < s->n; i++)
		free(s->v[i]);
	free(s->v);
	s->v = NULL;
	s->n = s->cap = 0;
}

static char *format(const char *fmt, ...)
{
	va_list ap, ap2;
	va_start(ap, fmt);
	va_copy(ap2, ap);
	int n = vsnprintf(NULL, 0, fmt, ap);
	va_end(ap);
	char *s = xmalloc((size_t)n + 1);
	vsnprintf(s, (size_t)n + 1, fmt, ap2);
	va_end(ap2);
	return s;
}

/* A 128-bit content hash (two independent 64-bit lanes, avalanched): cache keys. */
struct hash {
	u64 a, b;
};

static void hash_init(struct hash *h)
{
	h->a = 0xcbf29ce484222325ull;
	h->b = 0x84222325cbf29ce4ull;
}

static void hash_bytes(struct hash *h, const void *data, size_t n)
{
	const u8 *p = data;
	u64 a = h->a, b = h->b;
	for (size_t i = 0; i < n; i++) {
		a = (a ^ p[i]) * 0x100000001b3ull;
		b = (b + p[i]) * 0x9e3779b97f4a7c15ull;
		b ^= b >> 29;
	}
	h->a = a;
	h->b = b;
}

static void hash_str(struct hash *h, const char *s)
{
	hash_bytes(h, s, strlen(s) + 1); /* (with the NUL: "ab","c" differs from "a","bc") */
}

static u64 mix(u64 x)
{
	x ^= x >> 30;
	x *= 0xbf58476d1ce4e5b9ull;
	x ^= x >> 27;
	x *= 0x94d049bb133111ebull;
	x ^= x >> 31;
	return x;
}

/* The key: 32 hex digits. */
static void hash_hex(const struct hash *h, char out[33])
{
	snprintf(out, 33, "%016" PRIx64 "%016" PRIx64, mix(h->a ^ (h->b << 1)), mix(h->b + h->a * 3));
}

static char *read_all(const char *path, size_t *size)
{
	FILE *f = fopen(path, "rb");
	if (!f)
		return NULL;
	size_t cap = 65536, n = 0;
	char *buf = xmalloc(cap);
	for (size_t got; (got = fread(buf + n, 1, cap - n, f)) > 0;) {
		n += got;
		if (n == cap) {
			cap *= 2;
			buf = xrealloc(buf, cap);
		}
	}
	fclose(f);
	*size = n;
	return buf;
}

static bool hash_file(const char *path, char out[33])
{
	size_t n;
	char *data = read_all(path, &n);
	if (!data)
		return false;
	struct hash h;
	hash_init(&h);
	hash_bytes(&h, data, n);
	free(data);
	hash_hex(&h, out);
	return true;
}

static bool mkdir_p(const char *path)
{
	char *p = dup_str(path);
	for (char *s = p + 1; *s; s++) {
		if (*s != '/')
			continue;
		*s = '\0';
		if (mkdir(p, 0777) != 0 && errno != EEXIST) {
			free(p);
			return false;
		}
		*s = '/';
	}
	bool ok = mkdir(p, 0777) == 0 || errno == EEXIST;
	free(p);
	return ok;
}

static bool exists(const char *path)
{
	struct stat st;
	return stat(path, &st) == 0;
}

/* Write `text` to `path` atomically (a temporary, renamed). */
static bool write_file(const char *path, const char *text)
{
	char *tmp = format("%s.tmp%ld", path, (long)getpid());
	FILE *f = fopen(tmp, "w");
	bool ok = f && fputs(text, f) >= 0;
	if (f)
		ok &= fclose(f) == 0;
	ok = ok && rename(tmp, path) == 0;
	if (!ok)
		remove(tmp);
	free(tmp);
	return ok;
}

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

/* ---------------------------------------------------------------- */
/* What the files were: hashed once per build                       */
/* ---------------------------------------------------------------- */

struct file_info {
	char *path;
	bool ok;
	u64 size;
	i64 sec, nsec;
	char hash[33];
};

static struct {
	pthread_mutex_t lock;
	struct file_info *v;
	u32 n, cap;
	u32 *table;
	u32 table_cap;
} files;

static u32 path_hash(const char *p)
{
	u32 h = 2166136261u;
	for (; *p; p++)
		h = (h ^ (u8)*p) * 16777619u;
	return h;
}

/* The file at `path` now: size, modification time, contents' hash (once per build; thread-safe). */
static struct file_info file_now(const char *path)
{
	pthread_mutex_lock(&files.lock);
	if (files.table_cap) {
		for (u32 i = path_hash(path) & (files.table_cap - 1); files.table[i]; i = (i + 1) & (files.table_cap - 1)) {
			struct file_info *f = &files.v[files.table[i] - 1];
			if (strcmp(f->path, path) == 0) {
				struct file_info r = *f;
				pthread_mutex_unlock(&files.lock);
				return r;
			}
		}
	}
	pthread_mutex_unlock(&files.lock);
	struct file_info r = { 0 };
	struct stat st;
	if (stat(path, &st) == 0 && hash_file(path, r.hash)) {
		r.ok = true;
		r.size = (u64)st.st_size;
		r.sec = st.st_mtim.tv_sec;
		r.nsec = st.st_mtim.tv_nsec;
	}
	pthread_mutex_lock(&files.lock);
	if (2 * (files.n + 1) > files.table_cap) {
		u32 cap = files.table_cap ? files.table_cap * 2 : 256;
		u32 *t = xcalloc(cap, sizeof(*t));
		for (u32 k = 0; k < files.n; k++) {
			u32 i = path_hash(files.v[k].path) & (cap - 1);
			while (t[i])
				i = (i + 1) & (cap - 1);
			t[i] = k + 1;
		}
		free(files.table);
		files.table = t;
		files.table_cap = cap;
	}
	if (files.n == files.cap) {
		files.cap = files.cap ? files.cap * 2 : 256;
		files.v = xrealloc(files.v, files.cap * sizeof(*files.v));
	}
	r.path = dup_str(path);
	files.v[files.n] = r;
	u32 i = path_hash(path) & (files.table_cap - 1);
	while (files.table[i])
		i = (i + 1) & (files.table_cap - 1);
	files.table[i] = ++files.n;
	pthread_mutex_unlock(&files.lock);
	return r;
}

/* ---------------------------------------------------------------- */
/* The object cache                                                 */
/* ---------------------------------------------------------------- */

/*
 * An object is found by a manifest, named by the hash of what is known
 * before compiling: the compiler, the options, the source's name and
 * contents. The manifest lists the files the compilation read (with
 * their size, time and hash) and the object made from all of them: a hit
 * needs every one of them unchanged (the time and size say so, else their
 * contents are hashed again).
 */
static char compiler_id[33];

/*
 * Whole projects: before the objects, each file's summary (front end
 * only): the graphs of its functions other files may inline, and the
 * functions it calls. An artifact's table (its files' and its libraries'
 * graphs, by name) is what its objects are then compiled with; an
 * object's key includes the graphs it may use.
 */
struct export {
	char *name;
	u8 *bytes;                    /* the serialized graph */
	usize size;
	struct ir_saved *graph;       /* (deserialized for the table) */
	char hash[33];
};

/* A definition and what it refers to (refs[ref0 .. ref0 + nrefs)), for building only what is used. */
struct def {
	char *name;
	bool is_static;
	u32 ref0, nrefs;
};

struct ref {
	char *name;
	bool is_static;
};

struct summary {
	struct export *ex;
	u32 nex, capex;
	struct strv calls;
	struct def *defs;
	u32 ndefs, capdefs;
	struct ref *refs;
	u32 nrefs, caprefs;
	struct strv roots;            /* assembly: the symbols it uses (they are used) */
	struct strv imports;          /* the modules it imports (their files: compiled with the artifact) */
	bool linker_refs;             /* inline asm or linker-script entry points */
};

static void summary_free(struct summary *s)
{
	for (u32 i = 0; i < s->nex; i++) {
		free(s->ex[i].name);
		free(s->ex[i].bytes);
		ir_saved_free(s->ex[i].graph);
	}
	free(s->ex);
	strv_free(&s->calls);
	for (u32 i = 0; i < s->ndefs; i++)
		free(s->defs[i].name);
	free(s->defs);
	for (u32 i = 0; i < s->nrefs; i++)
		free(s->refs[i].name);
	free(s->refs);
	strv_free(&s->roots);
	strv_free(&s->imports);
	memset(s, 0, sizeof(*s));
}

static void summary_export(struct summary *s, const char *name, u32 length, u8 *bytes, usize size)
{
	if (s->nex == s->capex) {
		s->capex = s->capex ? s->capex * 2 : 16;
		s->ex = xrealloc(s->ex, s->capex * sizeof(*s->ex));
	}
	struct export *e = &s->ex[s->nex++];
	memset(e, 0, sizeof(*e));
	e->name = xmalloc(length + 1);
	memcpy(e->name, name, length);
	e->name[length] = '\0';
	e->bytes = bytes;
	e->size = size;
	struct hash h;
	hash_init(&h);
	hash_bytes(&h, bytes, size);
	hash_hex(&h, e->hash);
}

static char *dup_n(const char *s, u32 n)
{
	char *d = xmalloc(n + 1);
	memcpy(d, s, n);
	d[n] = '\0';
	return d;
}

static void summary_def(struct summary *s, char *name, bool is_static)
{
	if (s->ndefs == s->capdefs) {
		s->capdefs = s->capdefs ? s->capdefs * 2 : 32;
		s->defs = xrealloc(s->defs, s->capdefs * sizeof(*s->defs));
	}
	s->defs[s->ndefs++] = (struct def) { name, is_static, s->nrefs, 0 };
}

static void summary_ref(struct summary *s, char *name, bool is_static)
{
	if (s->nrefs == s->caprefs) {
		s->caprefs = s->caprefs ? s->caprefs * 2 : 64;
		s->refs = xrealloc(s->refs, s->caprefs * sizeof(*s->refs));
	}
	s->refs[s->nrefs++] = (struct ref) { name, is_static };
	s->defs[s->ndefs - 1].nrefs++;
}

struct job;
static struct summary *job_summary(void *ctx);
static const struct table *job_table(void *ctx);
static const struct strv *job_keep(void *ctx);

/* The callbacks of the front end (per job: no locking). */
static void on_export(void *ctx, const char *name, u32 length, const struct ir_saved *graph)
{
	u8 *bytes;
	usize size;
	ir_saved_serialize(graph, &bytes, &size);
	summary_export(job_summary(ctx), name, length, bytes, size);
}

static void on_def(void *ctx, const char *name, u32 length, bool is_static)
{
	summary_def(job_summary(ctx), dup_n(name, length), is_static);
}

static void on_ref(void *ctx, const char *name, u32 length, bool is_static)
{
	struct summary *s = job_summary(ctx);
	struct def *d = &s->defs[s->ndefs - 1];
	for (u32 i = d->ref0; i < d->ref0 + d->nrefs; i++)
		if (s->refs[i].is_static == is_static && strlen(s->refs[i].name) == length && memcmp(s->refs[i].name, name, length) == 0)
			return;
	summary_ref(s, dup_n(name, length), is_static);
}

static void on_call(void *ctx, const char *name, u32 length)
{
	struct summary *s = job_summary(ctx);
	for (u32 i = 0; i < s->calls.n; i++)
		if (strlen(s->calls.v[i]) == length && memcmp(s->calls.v[i], name, length) == 0)
			return;
	char *n = xmalloc(length + 1);
	memcpy(n, name, length);
	n[length] = '\0';
	strv_add(&s->calls, n);
	free(n);
}

/* As a file: counts, then (name length, name, size, bytes) per graph, (length, name) per call. */
static bool summary_write(const char *path, const struct summary *s)
{
	FILE *f = fopen(path, "wb");
	if (!f)
		return false;
	u32 n = s->nex;
	fwrite(&n, 4, 1, f);
	for (u32 i = 0; i < s->nex; i++) {
		u32 len = (u32)strlen(s->ex[i].name);
		u64 size = s->ex[i].size;
		fwrite(&len, 4, 1, f);
		fwrite(s->ex[i].name, 1, len, f);
		fwrite(&size, 8, 1, f);
		fwrite(s->ex[i].bytes, 1, s->ex[i].size, f);
	}
	n = s->calls.n;
	fwrite(&n, 4, 1, f);
	for (u32 i = 0; i < s->calls.n; i++) {
		u32 len = (u32)strlen(s->calls.v[i]);
		fwrite(&len, 4, 1, f);
		fwrite(s->calls.v[i], 1, len, f);
	}
	/* definitions: (static, name length, name, references), each reference (static, length, name) */
	fwrite(&s->ndefs, 4, 1, f);
	for (u32 i = 0; i < s->ndefs; i++) {
		const struct def *d = &s->defs[i];
		u32 v[3] = { d->is_static, (u32)strlen(d->name), d->nrefs };
		fwrite(v, 4, 3, f);
		fwrite(d->name, 1, v[1], f);
		for (u32 k = d->ref0; k < d->ref0 + d->nrefs; k++) {
			u32 w[2] = { s->refs[k].is_static, (u32)strlen(s->refs[k].name) };
			fwrite(w, 4, 2, f);
			fwrite(s->refs[k].name, 1, w[1], f);
		}
	}
	fwrite(&s->imports.n, 4, 1, f);
	for (u32 i = 0; i < s->imports.n; i++) {
		u32 len = (u32)strlen(s->imports.v[i]);
		fwrite(&len, 4, 1, f);
		fwrite(s->imports.v[i], 1, len, f);
	}
	n = s->linker_refs;
	fwrite(&n, 4, 1, f);
	return fclose(f) == 0;
}

static bool summary_read(const char *path, struct summary *s)
{
	size_t size;
	u8 *data = (u8 *)read_all(path, &size);
	if (!data)
		return false;
	usize at = 0;
	bool ok = true;
#define TAKE(dst, n) do { if (size - at < (n)) { ok = false; break; } memcpy((dst), data + at, (n)); at += (n); } while (0)
	u32 n = 0;
	TAKE(&n, 4);
	for (u32 i = 0; ok && i < n; i++) {
		u32 len = 0;
		u64 gsize = 0;
		TAKE(&len, 4);
		if (!ok || len > size - at) {
			ok = false;
			break;
		}
		const char *name = (const char *)data + at;
		at += len;
		TAKE(&gsize, 8);
		if (!ok || gsize > size - at) {
			ok = false;
			break;
		}
		u8 *bytes = xmalloc(gsize + 1);
		memcpy(bytes, data + at, gsize);
		at += gsize;
		summary_export(s, name, len, bytes, gsize);
	}
	if (ok)
		TAKE(&n, 4);
	for (u32 i = 0; ok && i < n; i++) {
		u32 len = 0;
		TAKE(&len, 4);
		if (!ok || len > size - at) {
			ok = false;
			break;
		}
		char *name = xmalloc(len + 1);
		memcpy(name, data + at, len);
		name[len] = '\0';
		at += len;
		strv_add(&s->calls, name);
		free(name);
	}
	if (ok)
		TAKE(&n, 4);
	for (u32 i = 0; ok && i < n; i++) {
		u32 v[3];
		TAKE(v, 12);
		if (!ok || v[1] > size - at) {
			ok = false;
			break;
		}
		summary_def(s, dup_n((const char *)data + at, v[1]), v[0] != 0);
		at += v[1];
		for (u32 k = 0; ok && k < v[2]; k++) {
			u32 w[2];
			TAKE(w, 8);
			if (!ok || w[1] > size - at) {
				ok = false;
				break;
			}
			summary_ref(s, dup_n((const char *)data + at, w[1]), w[0] != 0);
			at += w[1];
		}
	}
	if (ok)
		TAKE(&n, 4);
	for (u32 i = 0; ok && i < n; i++) {
		u32 len = 0;
		TAKE(&len, 4);
		if (!ok || len > size - at) {
			ok = false;
			break;
		}
		char *name = dup_n((const char *)data + at, len);
		at += len;
		strv_add(&s->imports, name);
		free(name);
	}
	if (ok) {
		TAKE(&n, 4);
		s->linker_refs = n != 0;
	}
#undef TAKE
	free(data);
	if (!ok)
		summary_free(s);
	return ok;
}

/* An artifact's graphs by name (a name defined twice: neither). */
struct table {
	struct export **e;
	u32 n;
};

static int export_order(const void *x, const void *y)
{
	return strcmp((*(struct export *const *)x)->name, (*(struct export *const *)y)->name);
}

static const struct export *table_find(const struct table *t, const char *name, u32 length)
{
	u32 lo = 0, hi = t->n;
	while (lo < hi) {
		u32 mid = (lo + hi) / 2;
		const char *m = t->e[mid]->name;
		int c = strncmp(m, name, length);
		if (c == 0)
			c = m[length] ? 1 : 0;
		if (c == 0)
			return t->e[mid];
		if (c < 0)
			lo = mid + 1;
		else
			hi = mid;
	}
	return NULL;
}

static const struct ir_saved *on_external(void *ctx, const char *name, u32 length)
{
	const struct table *t = job_table(ctx);
	const struct export *e = t ? table_find(t, name, length) : NULL;
	return e ? e->graph : NULL;
}

/* In a sorted list of names? */
static bool strv_find(const struct strv *v, const char *name, u32 length)
{
	u32 lo = 0, hi = v->n;
	while (lo < hi) {
		u32 mid = (lo + hi) / 2;
		const char *m = v->v[mid];
		int c = strncmp(m, name, length);
		if (c == 0)
			c = m[length] ? 1 : 0;
		if (c == 0)
			return true;
		if (c < 0)
			lo = mid + 1;
		else
			hi = mid;
	}
	return false;
}

static bool on_keep(void *ctx, const char *name, u32 length, bool is_static)
{
	(void)is_static;
	return strv_find(job_keep(ctx), name, length);
}

/* The symbols an object file uses without defining them (assembly: what it needs of the C code). */
static void undefined_symbols(const char *path, struct strv *out)
{
	size_t n;
	u8 *d = (u8 *)read_all(path, &n);
	if (!d)
		return;
	Elf64_Ehdr eh;
	if (n < sizeof(eh) || memcmp(d, ELFMAG, SELFMAG) != 0 || d[EI_CLASS] != ELFCLASS64) {
		free(d);
		return;
	}
	memcpy(&eh, d, sizeof(eh));
	for (u32 i = 0; i < eh.e_shnum; i++) {
		Elf64_Shdr sh, str;
		u64 at = eh.e_shoff + (u64)i * sizeof(sh);
		if (at + sizeof(sh) > n)
			break;
		memcpy(&sh, d + at, sizeof(sh));
		if (sh.sh_type != SHT_SYMTAB || sh.sh_link >= eh.e_shnum)
			continue;
		u64 sat = eh.e_shoff + (u64)sh.sh_link * sizeof(str);
		if (sat + sizeof(str) > n)
			break;
		memcpy(&str, d + sat, sizeof(str));
		for (u64 k = 1; k < sh.sh_size / sizeof(Elf64_Sym); k++) {
			Elf64_Sym y;
			u64 yat = sh.sh_offset + k * sizeof(y);
			if (yat + sizeof(y) > n)
				break;
			memcpy(&y, d + yat, sizeof(y));
			if (y.st_shndx != SHN_UNDEF || !y.st_name || str.sh_offset + y.st_name >= n)
				continue;
			const char *name = (const char *)d + str.sh_offset + y.st_name;
			if (memchr(name, '\0', n - (str.sh_offset + y.st_name)))
				strv_add(out, name);
		}
	}
	free(d);
}

struct job {
	/* in */
	u32 artifact;
	const char *src;
	char key[33];                 /* the manifest */
	const struct pp_options *ppo;
	const struct compile_options *co;
	bool frontend;                /* a summary, not an object */
	bool assembly;                /* .s/.S: assembled by the system's cc */
	const struct strv *includes, *defines; /* (for assembly) */
	bool quiet;                   /* its diagnostics were printed by the summary already */
	const struct table *table;    /* the graphs it may inline (objects of whole projects) */
	const struct strv *keep;      /* the definitions to compile (sorted; NULL: all) */
	/* out */
	char *obj;                    /* the cached object's path */
	struct summary sum;           /* (frontend) */
	bool ok, cached;
	char *diagnostics;            /* what the compilation printed */
	size_t ndiag;
};

static struct summary *job_summary(void *ctx)
{
	return &((struct job *)ctx)->sum;
}

static const struct table *job_table(void *ctx)
{
	return ((struct job *)ctx)->table;
}

static const struct strv *job_keep(void *ctx)
{
	return ((struct job *)ctx)->keep;
}

static bool manifest_hit(struct job *j)
{
	char *path = format(CACHE "/m/%s", j->key);
	size_t n;
	char *text = read_all(path, &n);
	free(path);
	if (!text)
		return false;
	text = xrealloc(text, n + 1);
	text[n] = '\0';
	char objkey[33] = "";
	bool ok = true;
	char *save = NULL;
	for (char *line = strtok_r(text, "\n", &save); line && ok; line = strtok_r(NULL, "\n", &save)) {
		if (strncmp(line, "obj ", 4) == 0) {
			snprintf(objkey, sizeof(objkey), "%s", line + 4);
			continue;
		}
		if (strncmp(line, "dep ", 4) != 0)
			continue;
		unsigned long long size;
		long long sec, nsec;
		char hash[33];
		int at = 0;
		if (sscanf(line + 4, "%llu %lld %lld %32s %n", &size, &sec, &nsec, hash, &at) != 4 || !at) {
			ok = false;
			break;
		}
		const char *dep = line + 4 + at;
		struct file_info f = file_now(dep);
		/* (unchanged if its contents are: the time alone may have moved) */
		ok = f.ok && strcmp(f.hash, hash) == 0;
	}
	free(text);
	if (!ok || !objkey[0])
		return false;
	char *obj = j->frontend ? format(CACHE "/s/%s", objkey) : format(CACHE "/o/%s.o", objkey);
	if (!exists(obj) || (j->frontend && !summary_read(obj, &j->sum))) {
		free(obj);
		return false;
	}
	j->obj = obj;
	return true;
}

static bool is_assembly(const char *path)
{
	size_t n = strlen(path);
	return n > 2 && path[n - 2] == '.' && (path[n - 1] == 's' || path[n - 1] == 'S');
}

/*
 * An assembly file, with the system's cc (xcc has no assembler): `.S` is
 * preprocessed by it, with the artifact's -I and -D, and what it included
 * read back from its dependency file.
 */
static bool assemble(struct job *j, const char *tmp, FILE *diag, struct compile_deps *deps, char **depfile_text)
{
	struct strv argv = { 0 };
	strv_add(&argv, j->co->riscv ? "clang" : "cc");
	if (j->co->riscv) {
		strv_add(&argv, j->co->no_os ? "--target=riscv64-none-elf" : "--target=riscv64-linux-gnu");
		char march[RV_ARCH_BUFFER];
		riscv_arch_option(march, j->ppo->riscv_features);
		strv_add(&argv, march);
		strv_add(&argv, "-mabi=lp64");
	}
	strv_add(&argv, "-c");
	for (u32 i = 0; i < j->includes->n; i++) {
		char *f = format("-I%s", j->includes->v[i]);
		strv_add(&argv, f);
		free(f);
	}
	for (u32 i = 0; i < j->defines->n; i++) {
		char *f = format("-D%s", j->defines->v[i]);
		strv_add(&argv, f);
		free(f);
	}
	char *dep = format("%s.d", tmp);
	bool cpp = j->src[strlen(j->src) - 1] == 'S';
	if (cpp) {
		strv_add(&argv, "-MD");
		strv_add(&argv, "-MF");
		strv_add(&argv, dep);
	}
	strv_add(&argv, j->src);
	strv_add(&argv, "-o");
	strv_add(&argv, tmp);
	char **v = xmalloc((argv.n + 1) * sizeof(*v));
	memcpy(v, argv.v, argv.n * sizeof(*v));
	v[argv.n] = NULL;
	bool ok = run_program(v);
	free(v);
	strv_free(&argv);
	if (!ok)
		fprintf(diag, "xcc build: assembling '%s' failed\n", j->src);
	deps->paths = xmalloc(sizeof(char *));
	deps->paths[deps->n++] = j->src;
	deps->cap = 1;
	size_t n;
	char *text = ok && cpp ? read_all(dep, &n) : NULL;
	if (text) {
		/* "obj: a b \\\n c": every name after the colon (the first is the source) */
		text = xrealloc(text, n + 1);
		text[n] = '\0';
		char *p = strchr(text, ':');
		bool first = true;
		while (p) {
			p++;
			while (*p == ' ' || *p == '\t' || *p == '\n' || (*p == '\\' && p[1] == '\n'))
				p += *p == '\\' ? 2 : 1;
			if (!*p)
				break;
			char *e = p;
			while (*e && *e != ' ' && *e != '\t' && *e != '\n' && !(*e == '\\' && e[1] == '\n'))
				e++;
			char c = *e;
			*e = '\0';
			if (!first) {
				if (deps->n == deps->cap) {
					deps->cap *= 2;
					deps->paths = xrealloc(deps->paths, deps->cap * sizeof(char *));
				}
				deps->paths[deps->n++] = p;
			}
			first = false;
			p = c ? e : NULL;
		}
		*depfile_text = text;
	}
	remove(dep);
	free(dep);
	return ok;
}

static void on_linker_refs(void *ctx)
{
	job_summary(ctx)->linker_refs = true;
}

static void compile_job(struct job *j, struct pp_cache *cache, u32 index)
{
	if (manifest_hit(j)) {
		j->ok = j->cached = true;
		if (j->assembly)
			undefined_symbols(j->obj, &j->sum.roots);
		return;
	}
	FILE *diag = open_memstream(&j->diagnostics, &j->ndiag);
	char *tmp = format(CACHE "/tmp/%s-%u.o", j->key, index);
	struct compile_deps deps = { 0 };
	char *depfile_text = NULL;
	struct compile_project proj = { .ctx = j };
	if (j->frontend) {
		proj.export_graph = on_export;
		proj.note_call = on_call;
		proj.note_def = on_def;
		proj.note_ref = on_ref;
		proj.note_linker_refs = on_linker_refs;
		proj.frontend_only = true;
	} else {
		proj.external_graph = j->table ? on_external : NULL;
		proj.keep = j->keep ? on_keep : NULL;
	}
	if (j->assembly)
		j->ok = assemble(j, tmp, diag ? diag : stderr, &deps, &depfile_text);
	else
		j->ok = compile_file(cache, j->ppo, j->co, j->src, tmp, diag ? diag : stderr, &deps,
				     j->frontend || j->table || j->keep ? &proj : NULL);
	for (u32 i = 1; j->ok && j->frontend && i < deps.n; i++) {
		usize n = strlen(deps.paths[i]);
		if (n > 3 && strcmp(deps.paths[i] + n - 3, ".xc") == 0)
			strv_add(&j->sum.imports, deps.paths[i]);
	}
	if (j->ok && j->frontend && !summary_write(tmp, &j->sum))
		j->ok = false;
	if (diag)
		fclose(diag);
	if (j->ok) {
		/* the object's key: the manifest's and every file read */
		struct hash h;
		hash_init(&h);
		hash_str(&h, j->key);
		size_t cap = 256, len = 0;
		char *m = xmalloc(cap);
		len += (size_t)snprintf(m, cap, "xcc-manifest 1\n");
		for (u32 i = 0; i < deps.n; i++) {
			struct file_info f = file_now(deps.paths[i]);
			hash_str(&h, deps.paths[i]);
			hash_str(&h, f.hash);
			char *line = format("dep %" PRIu64 " %" PRId64 " %" PRId64 " %s %s\n", f.size, f.sec, f.nsec, f.ok ? f.hash : "-",
					    deps.paths[i]);
			size_t ln = strlen(line);
			while (len + ln + 64 > cap) {
				cap *= 2;
				m = xrealloc(m, cap);
			}
			memcpy(m + len, line, ln + 1);
			len += ln;
			free(line);
		}
		char objkey[33];
		hash_hex(&h, objkey);
		snprintf(m + len, cap - len, "obj %s\n", objkey);
		j->obj = j->frontend ? format(CACHE "/s/%s", objkey) : format(CACHE "/o/%s.o", objkey);
		char *mpath = format(CACHE "/m/%s", j->key);
		if (j->assembly)
			undefined_symbols(tmp, &j->sum.roots);
		if (rename(tmp, j->obj) != 0 || !write_file(mpath, m)) {
			fprintf(stderr, "xcc build: cannot write the cache (%s): %s\n", j->obj, strerror(errno));
			j->ok = false;
		}
		free(mpath);
		free(m);
	} else {
		remove(tmp);
	}
	free(tmp);
	free(deps.paths);
	free(depfile_text);
}

/* ---------------------------------------------------------------- */
/* The graph                                                        */
/* ---------------------------------------------------------------- */

struct artifact {
	char *name;
	bool exe, install, needed;
	struct strv sources, includes, defines, flags, libs, linkflags;
	u32 *links, nlinks;        /* libraries of this build it links */
	struct compile_options co;
	struct pp_options ppo;
	char **objs;               /* per source */
	struct summary *sums;      /* per source (whole projects) */
	u8 *summarized;            /* per source: 1 summary cached, 2 made now */
	struct table table;        /* its graphs and its libraries' */
	u8 *pkg;                   /* per source: library code (xcc_package): built only as used */
	struct strv *keeps;        /* per source: the definitions used (if filtered) */
	u8 *filtered;              /* per source: only the definitions in keeps are built */
	u32 summarized_to;         /* sources summarized so far (imports add more) */
	bool linked_by_program;    /* (a library: some program of the build links it) */
	bool vetoed;               /* (a library: something links it whose use is unknown) */
	char *output;
	bool failed;
};

struct run {
	u32 artifact;              /* UINT32_MAX: a command (args[0] the program) */
	struct strv args;
};

struct step {
	char *name, *description;
	u32 *builds, nbuilds;
	u32 *deps, ndeps;
	struct run *runs;
	u32 nruns;
	bool selected;
};

struct option {
	char *name, *description, *fallback, *value;
};

struct graph {
	struct artifact *a;
	u32 na;
	struct step *s;
	u32 ns;
	struct option *o;
	u32 no;
};

static void unescape(char *s)
{
	char *w = s;
	for (char *r = s; *r; r++) {
		if (*r == '\\' && r[1]) {
			r++;
			*w++ = *r == 't' ? '\t' : *r == 'n' ? '\n' : *r;
		} else {
			*w++ = *r;
		}
	}
	*w = '\0';
}

#define GROW_ONE(arr, n) ((arr) = xrealloc((arr), ((n) + 1) * sizeof(*(arr))), &(arr)[(n)++])

static bool read_graph(const char *path, struct graph *g)
{
	size_t n;
	char *text = read_all(path, &n);
	if (!text)
		return false;
	text = xrealloc(text, n + 1);
	text[n] = '\0';
	memset(g, 0, sizeof(*g));
	char *save = NULL;
	for (char *line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
		char *f[64];
		u32 nf = 0;
		for (char *p = line; nf < 64;) {
			f[nf++] = p;
			char *t = strchr(p, '\t');
			if (!t)
				break;
			*t = '\0';
			p = t + 1;
		}
		for (u32 i = 0; i < nf; i++)
			unescape(f[i]);
		const char *k = f[0];
		u32 idx = nf > 1 ? (u32)strtoul(f[1], NULL, 10) : 0;
		if (strcmp(k, "option") == 0 && nf >= 5) {
			struct option *o = GROW_ONE(g->o, g->no);
			o->name = dup_str(f[1]);
			o->description = dup_str(f[2]);
			o->fallback = dup_str(f[3]);
			o->value = dup_str(f[4]);
			continue;
		}
		if (strcmp(k, "artifact") == 0 && nf >= 4) {
			struct artifact *a = GROW_ONE(g->a, g->na);
			memset(a, 0, sizeof(*a));
			a->name = dup_str(f[3]);
			a->exe = strcmp(f[2], "exe") == 0;
			continue;
		}
		if (strcmp(k, "step") == 0 && nf >= 4) {
			struct step *s = GROW_ONE(g->s, g->ns);
			memset(s, 0, sizeof(*s));
			s->name = dup_str(f[2]);
			s->description = dup_str(f[3]);
			continue;
		}
		if (strncmp(k, "step", 4) == 0) {
			if (idx >= g->ns || nf < 3)
				continue;
			struct step *s = &g->s[idx];
			u32 x = (u32)strtoul(f[2], NULL, 10);
			if (strcmp(k, "stepbuild") == 0 && x < g->na)
				*GROW_ONE(s->builds, s->nbuilds) = x;
			else if (strcmp(k, "stepdep") == 0 && x < g->ns)
				*GROW_ONE(s->deps, s->ndeps) = x;
			else if (strcmp(k, "steprun") == 0 && x < g->na) {
				struct run *r = GROW_ONE(s->runs, s->nruns);
				memset(r, 0, sizeof(*r));
				r->artifact = x;
				for (u32 i = 3; i < nf; i++)
					strv_add(&r->args, f[i]);
			} else if (strcmp(k, "stepcmd") == 0) {
				struct run *r = GROW_ONE(s->runs, s->nruns);
				memset(r, 0, sizeof(*r));
				r->artifact = UINT32_MAX;
				for (u32 i = 2; i < nf; i++)
					strv_add(&r->args, f[i]);
			}
			continue;
		}
		if (idx >= g->na)
			continue;
		struct artifact *a = &g->a[idx];
		if (strcmp(k, "pkgsource") == 0 && nf >= 3) {
			strv_add(&a->sources, f[2]);
			a->pkg = xrealloc(a->pkg, a->sources.n);
			a->pkg[a->sources.n - 1] = 1;
			continue;
		}
		if (strcmp(k, "source") == 0 && nf >= 3) {
			strv_add(&a->sources, f[2]);
			a->pkg = xrealloc(a->pkg, a->sources.n);
			a->pkg[a->sources.n - 1] = 0;
			continue;
		}
		if (strcmp(k, "install") == 0)
			a->install = true;
		else if (nf < 3)
			continue;
		else if (strcmp(k, "include") == 0)
			strv_add(&a->includes, f[2]);
		else if (strcmp(k, "define") == 0)
			strv_add(&a->defines, f[2]);
		else if (strcmp(k, "flag") == 0)
			strv_add(&a->flags, f[2]);
		else if (strcmp(k, "lib") == 0)
			strv_add(&a->libs, f[2]);
		else if (strcmp(k, "linkflag") == 0)
			strv_add(&a->linkflags, f[2]);
		else if (strcmp(k, "script") == 0) {
			strv_add(&a->linkflags, "-T");
			strv_add(&a->linkflags, f[2]); /* (a file argument: its contents are in the link's key) */
		}
		else if (strcmp(k, "linkart") == 0) {
			u32 x = (u32)strtoul(f[2], NULL, 10);
			if (x < g->na)
				*GROW_ONE(a->links, a->nlinks) = x;
		}
	}
	free(text);
	return true;
}

static void free_graph(struct graph *g)
{
	for (u32 i = 0; i < g->na; i++) {
		struct artifact *a = &g->a[i];
		free(a->name);
		for (u32 k = 0; a->objs && k < a->sources.n; k++)
			free(a->objs[k]);
		for (u32 k = 0; a->sums && k < a->sources.n; k++)
			summary_free(&a->sums[k]);
		for (u32 k = 0; a->keeps && k < a->sources.n; k++)
			strv_free(&a->keeps[k]);
		free(a->keeps);
		free(a->filtered);
		free(a->pkg);
		strv_free(&a->sources); /* (after what is per source) */
		strv_free(&a->includes);
		strv_free(&a->defines);
		strv_free(&a->flags);
		strv_free(&a->libs);
		strv_free(&a->linkflags);
		free(a->links);
		free(a->objs);
		free(a->sums);
		free(a->summarized);
		free(a->table.e);
		free(a->output);
	}
	free(g->a);
	for (u32 i = 0; i < g->ns; i++) {
		free(g->s[i].name);
		free(g->s[i].description);
		free(g->s[i].builds);
		free(g->s[i].deps);
		for (u32 k = 0; k < g->s[i].nruns; k++)
			strv_free(&g->s[i].runs[k].args);
		free(g->s[i].runs);
	}
	free(g->s);
	for (u32 i = 0; i < g->no; i++) {
		free(g->o[i].name);
		free(g->o[i].description);
		free(g->o[i].fallback);
		free(g->o[i].value);
	}
	free(g->o);
}

/* ---------------------------------------------------------------- */
/* Compiling in parallel                                            */
/* ---------------------------------------------------------------- */

struct pool {
	struct job *jobs;
	u32 njobs, next;
	pthread_mutex_t lock;                   /* next, and printing */
	struct pp_cache *cache;
	bool verbose;
};

static void report(struct pool *p, struct job *j)
{
	pthread_mutex_lock(&p->lock);
	if (p->verbose && !j->cached)
		fprintf(stderr, "xcc: compiled %s\n", j->src);
	if (j->ndiag && !j->quiet)
		fwrite(j->diagnostics, 1, j->ndiag, stderr);
	pthread_mutex_unlock(&p->lock);
}

static void *worker(void *arg)
{
	struct pool *p = arg;
	for (;;) {
		pthread_mutex_lock(&p->lock);
		u32 i = p->next < p->njobs ? p->next++ : UINT32_MAX;
		pthread_mutex_unlock(&p->lock);
		if (i == UINT32_MAX) {
			ir_thread_cleanup(); /* (what the IR keeps per thread) */
			return NULL;
		}
		compile_job(&p->jobs[i], p->cache, i);
		report(p, &p->jobs[i]);
	}
}

static void run_jobs(struct pool *p, u32 nthreads)
{
	if (nthreads > p->njobs)
		nthreads = p->njobs;
	if (nthreads <= 1) {
		worker(p);
		return;
	}
	pthread_t *t = xmalloc(nthreads * sizeof(*t));
	/* (the parser recurses deeply: the stack of the main thread) */
	pthread_attr_t attr;
	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, 8u << 20);
	u32 started = 0;
	for (u32 i = 0; i < nthreads; i++)
		if (pthread_create(&t[started], &attr, worker, p) == 0)
			started++;
	pthread_attr_destroy(&attr);
	if (!started)
		worker(p);
	for (u32 i = 0; i < started; i++)
		pthread_join(t[i], NULL);
	free(t);
}

/* The manifest key of compiling `src` with `a`'s options. */
static void job_key(const struct artifact *a, const char *src, char out[33])
{
	struct hash h;
	hash_init(&h);
	hash_str(&h, compiler_id);
	hash_str(&h, "flags");
	for (u32 i = 0; i < a->flags.n; i++)
		hash_str(&h, a->flags.v[i]);
	hash_str(&h, "includes");
	for (u32 i = 0; i < a->includes.n; i++)
		hash_str(&h, a->includes.v[i]);
	hash_str(&h, "defines");
	for (u32 i = 0; i < a->defines.n; i++)
		hash_str(&h, a->defines.v[i]);
	hash_str(&h, "source");
	hash_str(&h, src);
	struct file_info f = file_now(src);
	hash_str(&h, f.ok ? f.hash : "missing");
	hash_hex(&h, out);
}

/* A summary's manifest key: the object's plain key, as a summary. */
static void summary_key(const struct artifact *a, const char *src, char out[33])
{
	char k[33];
	job_key(a, src, k);
	struct hash h;
	hash_init(&h);
	hash_str(&h, k);
	hash_str(&h, "summary");
	hash_hex(&h, out);
}

/* An object's key: the plain one, with the graphs of the table it calls (if any: else the plain key). */
static void object_key(const struct artifact *a, u32 k, char out[33])
{
	job_key(a, a->sources.v[k], out);
	if (!a->sums || a->co.no_whole_project || is_assembly(a->sources.v[k]))
		return;
	const struct summary *s = &a->sums[k];
	struct hash h;
	hash_init(&h);
	hash_str(&h, out);
	hash_str(&h, "whole project");
	bool any = false;
	if (a->filtered && a->filtered[k]) {
		/* (what is built of it: another program starting to use a function rebuilds it) */
		hash_str(&h, "keep");
		for (u32 i = 0; i < a->keeps[k].n; i++)
			hash_str(&h, a->keeps[k].v[i]);
		any = true;
	}
	for (u32 i = 0; i < s->calls.n; i++) {
		const struct export *e = table_find(&a->table, s->calls.v[i], (u32)strlen(s->calls.v[i]));
		if (e) {
			hash_str(&h, e->name);
			hash_str(&h, e->hash);
			any = true;
		}
	}
	if (any)
		hash_hex(&h, out);
}

static void collect_links(const struct graph *g, u32 a, u32 *order, u32 *n, u8 *seen);

/* Artifact `ai`'s table: the graphs of its files and of the libraries it links (a name defined twice: none). */
static void make_table(struct graph *g, u32 ai)
{
	struct artifact *a = &g->a[ai];
	u32 *order = xmalloc((g->na + 1) * sizeof(u32));
	u8 *seen = xcalloc(g->na + 1, 1);
	u32 nl = 0;
	order[nl++] = ai;
	seen[ai] = 1;
	collect_links(g, ai, order, &nl, seen);
	struct table *t = &a->table;
	for (u32 i = 0; i < nl; i++) {
		struct artifact *x = &g->a[order[i]];
		for (u32 k = 0; x->sums && k < x->sources.n; k++) {
			for (u32 e = 0; e < x->sums[k].nex; e++) {
				struct export *ex = &x->sums[k].ex[e];
				if (!ex->graph) {
					usize used;
					ex->graph = ir_saved_deserialize(ex->bytes, ex->size, &used);
					if (!ex->graph)
						continue;
				}
				t->e = xrealloc(t->e, (t->n + 1) * sizeof(*t->e));
				t->e[t->n++] = ex;
			}
		}
	}
	free(order);
	free(seen);
	if (t->n)
		qsort(t->e, t->n, sizeof(*t->e), export_order);
	u32 w = 0;
	for (u32 i = 0; i < t->n;) {
		u32 j = i + 1;
		while (j < t->n && strcmp(t->e[j]->name, t->e[i]->name) == 0)
			j++;
		if (j == i + 1)
			t->e[w++] = t->e[i];
		i = j;
	}
	t->n = w;
}

/*
 * Building only what is used. Per executable: its own sources are built
 * whole (any of their external definitions may be what the system or a
 * linker script expects: they are the roots, with what assembly files
 * use); library code (its libraries' sources, its packages) only as far
 * as the roots reach through the definitions' references. A library's
 * keep set is the union over the programs linking it; one installed,
 * linked by a program whose code is not summarized, or by no program, is
 * built whole.
 */
struct node {
	char *key;                 /* name, or "\1artifact:source\1name" for a static */
	u32 a, k, d;               /* artifact, source, definition */
};

static int node_order(const void *x, const void *y)
{
	return strcmp(((const struct node *)x)->key, ((const struct node *)y)->key);
}

static char *node_key(u32 a, u32 k, const char *name, bool is_static)
{
	return is_static ? format("\1%u:%u\1%s", a, k, name) : dup_str(name);
}

static i64 node_find(const struct node *v, u32 n, const char *key)
{
	u32 lo = 0, hi = n;
	while (lo < hi) {
		u32 mid = (lo + hi) / 2;
		int c = strcmp(v[mid].key, key);
		if (c == 0)
			return mid;
		if (c < 0)
			lo = mid + 1;
		else
			hi = mid;
	}
	return -1;
}

static int cmp_str(const void *x, const void *y)
{
	return strcmp(*(char *const *)x, *(char *const *)y);
}

static void reach_program(struct graph *g, u32 xi)
{
	u32 *order = xmalloc((g->na + 1) * sizeof(u32));
	u8 *seen = xcalloc(g->na + 1, 1);
	u32 nl = 0;
	order[nl++] = xi;
	seen[xi] = 1;
	collect_links(g, xi, order, &nl, seen);
	bool known = true;
	for (u32 i = 0; known && i < nl; i++) {
		const struct artifact *a = &g->a[order[i]];
		known = !a->co.no_whole_project && a->sums != NULL;
		for (u32 k = 0; known && k < a->sources.n; k++)
			known = !a->sums[k].linker_refs;
	}
	if (!known) {
		for (u32 i = 1; i < nl; i++)
			g->a[order[i]].vetoed = true;
		free(order);
		free(seen);
		return;
	}
	struct node *v = NULL;
	u32 nv = 0;
	for (u32 i = 0; i < nl; i++) {
		struct artifact *a = &g->a[order[i]];
		for (u32 k = 0; k < a->sources.n; k++)
			for (u32 d = 0; d < a->sums[k].ndefs; d++) {
				const struct def *df = &a->sums[k].defs[d];
				*GROW_ONE(v, nv) = (struct node) { node_key(order[i], k, df->name, df->is_static), order[i], k, d };
			}
	}
	if (nv)
		qsort(v, nv, sizeof(*v), node_order);
	u8 *mark = xcalloc(nv + 1, 1);
	u32 *work = xmalloc((nv + 1) * sizeof(u32)), nw = 0;
#define REACH(idx) do { i64 r_ = (idx); if (r_ >= 0 && !mark[r_]) { mark[r_] = 1; work[nw++] = (u32)r_; } } while (0)
	for (u32 i = 0; i < nv; i++) {
		const struct artifact *a = &g->a[v[i].a];
		const struct def *df = &a->sums[v[i].k].defs[v[i].d];
		if (v[i].a == xi && !a->pkg[v[i].k] && !df->is_static)
			REACH(i);
	}
	for (u32 i = 0; i < nl; i++) {
		const struct artifact *a = &g->a[order[i]];
		for (u32 k = 0; k < a->sources.n; k++)
			for (u32 r = 0; r < a->sums[k].roots.n; r++)
				REACH(node_find(v, nv, a->sums[k].roots.v[r]));
	}
	while (nw) {
		const struct node *nd = &v[work[--nw]];
		const struct summary *s = &g->a[nd->a].sums[nd->k];
		const struct def *df = &s->defs[nd->d];
		for (u32 r = df->ref0; r < df->ref0 + df->nrefs; r++) {
			char *key = node_key(nd->a, nd->k, s->refs[r].name, s->refs[r].is_static);
			REACH(node_find(v, nv, key));
			free(key);
		}
	}
#undef REACH
	for (u32 i = 0; i < nv; i++) {
		struct artifact *a = &g->a[v[i].a];
		if (mark[i] && (v[i].a != xi || a->pkg[v[i].k]))
			strv_add(&a->keeps[v[i].k], a->sums[v[i].k].defs[v[i].d].name);
		free(v[i].key);
	}
	/* (its packages are filtered; its libraries are, unless something else vetoes) */
	struct artifact *x = &g->a[xi];
	for (u32 k = 0; k < x->sources.n; k++)
		if (x->pkg[k] && !is_assembly(x->sources.v[k]))
			x->filtered[k] = 1;
	for (u32 i = 1; i < nl; i++)
		g->a[order[i]].linked_by_program = true;
	free(v);
	free(mark);
	free(work);
	free(order);
	free(seen);
}

static void reach(struct graph *g)
{
	for (u32 i = 0; i < g->na; i++) {
		struct artifact *a = &g->a[i];
		if (!a->needed)
			continue;
		a->keeps = xcalloc(a->sources.n + 1, sizeof(*a->keeps));
		a->filtered = xcalloc(a->sources.n + 1, 1);
	}
	for (u32 i = 0; i < g->na; i++)
		if (g->a[i].needed && g->a[i].exe)
			reach_program(g, i);
	for (u32 i = 0; i < g->na; i++) {
		struct artifact *a = &g->a[i];
		if (!a->needed)
			continue;
		if (!a->exe && !a->install && !a->vetoed && a->linked_by_program && !a->co.no_whole_project)
			for (u32 k = 0; k < a->sources.n; k++)
				a->filtered[k] = !is_assembly(a->sources.v[k]);
		for (u32 k = 0; k < a->sources.n; k++) {
			struct strv *s = &a->keeps[k];
			if (s->n)
				qsort(s->v, s->n, sizeof(*s->v), cmp_str);
			u32 w = 0;
			for (u32 r = 0; r < s->n; r++) {
				if (w && strcmp(s->v[w - 1], s->v[r]) == 0) {
					free(s->v[r]);
					continue;
				}
				s->v[w++] = s->v[r];
			}
			s->n = w;
		}
	}
}

/*
 * The modules the artifact's files import that no source of it (or of a
 * library it links) is: they become its sources, as library code (built
 * only as used). Returns how many were added (they need summaries too).
 */
static u32 add_imports(struct graph *g)
{
	u32 added = 0;
	for (u32 i = 0; i < g->na; i++) {
		struct artifact *a = &g->a[i];
		if (!a->needed || a->co.no_whole_project)
			continue;
		u32 *order = xmalloc((g->na + 1) * sizeof(u32));
		u8 *seen = xcalloc(g->na + 1, 1);
		u32 nl = 0;
		order[nl++] = i;
		seen[i] = 1;
		collect_links(g, i, order, &nl, seen);
		u32 n = a->sources.n;
		for (u32 k = a->summarized_to; k < n; k++) {
			for (u32 m = 0; m < a->sums[k].imports.n; m++) {
				const char *path = a->sums[k].imports.v[m];
				char *real = realpath(path, NULL);
				bool known = false;
				for (u32 l = 0; l < nl && !known; l++) {
					const struct artifact *x = &g->a[order[l]];
					for (u32 s = 0; s < x->sources.n && !known; s++) {
						char *other = realpath(x->sources.v[s], NULL);
						known = real && other && strcmp(real, other) == 0;
						free(other);
					}
				}
				free(real);
				if (known)
					continue;
				strv_add(&a->sources, path);
				a->pkg = xrealloc(a->pkg, a->sources.n);
				a->pkg[a->sources.n - 1] = 1;
				added++;
			}
		}
		a->summarized_to = n;
		if (a->sources.n != n) {
			a->objs = xrealloc(a->objs, (a->sources.n + 1) * sizeof(char *));
			a->sums = xrealloc(a->sums, (a->sources.n + 1) * sizeof(*a->sums));
			a->summarized = xrealloc(a->summarized, a->sources.n + 1);
			for (u32 k = n; k <= a->sources.n; k++) {
				a->objs[k] = NULL;
				memset(&a->sums[k], 0, sizeof(a->sums[k]));
				a->summarized[k] = 0;
			}
		}
		free(order);
		free(seen);
	}
	return added;
}

static bool prepare(struct artifact *a)
{
	memset(&a->co, 0, sizeof(a->co));
	for (u32 i = 0; i < a->flags.n; i++) {
		if (!compile_option(&a->co, a->flags.v[i])) {
			fprintf(stderr, "xcc build: unknown compiler option '%s' for '%s' (in build.c)\n", a->flags.v[i], a->name);
			return false;
		}
	}
	u32 features;
	if (!compile_target_features(&a->co, &features)) {
		fprintf(stderr, "xcc build: unknown processor '%s' for '%s' (in build.c)\n", a->co.cpu, a->name);
		return false;
	}
	u32 nsys;
	const char *const *sys = compile_system_dirs(&a->co, &nsys);
	a->ppo = (struct pp_options) {
		.include_dirs = (const char *const *)a->includes.v, .ninclude = a->includes.n,
		.system_dirs = sys, .nsystem = nsys,
		.riscv = a->co.riscv, .riscv_features = features,
		.defines = (const char *const *)a->defines.v, .ndefines = a->defines.n,
	};
	return true;
}

/* ---------------------------------------------------------------- */
/* Archives and links                                               */
/* ---------------------------------------------------------------- */

/* The libraries of this build `a` needs, in link order (each before what it needs), deduplicated. */
static void collect_links(const struct graph *g, u32 a, u32 *order, u32 *n, u8 *seen)
{
	for (u32 i = 0; i < g->a[a].nlinks; i++) {
		u32 l = g->a[a].links[i];
		if (seen[l])
			continue;
		seen[l] = 1;
		order[(*n)++] = l;
		collect_links(g, l, order, n, seen);
	}
}

/* Archive or link `a` (if its inputs changed). */
static bool produce(struct graph *g, u32 ai, bool verbose, u32 *nlinked)
{
	struct artifact *a = &g->a[ai];
	u32 *order = xmalloc((g->na + 1) * sizeof(u32));
	u8 *seen = xcalloc(g->na + 1, 1);
	u32 nl = 0;
	if (a->exe)
		collect_links(g, ai, order, &nl, seen);
	struct strv argv = { 0 };
	if (a->exe) {
		mkdir_p(OUT "/bin");
		a->output = format(OUT "/bin/%s", a->name);
		strv_add(&argv, a->co.riscv ? "clang" : "cc");
		if (a->co.riscv) {
			strv_add(&argv, a->co.no_os ? "--target=riscv64-none-elf" : "--target=riscv64-linux-gnu");
			strv_add(&argv, "-fuse-ld=lld");
			char march[RV_ARCH_BUFFER];
			riscv_arch_option(march, a->ppo.riscv_features);
			strv_add(&argv, march);
			strv_add(&argv, "-mabi=lp64");
		}
		strv_add(&argv, "-o");
		strv_add(&argv, a->output);
	} else {
		mkdir_p(OUT "/lib");
		a->output = format(OUT "/lib/lib%s.a", a->name);
		strv_add(&argv, "ar");
		strv_add(&argv, "rcs");
		strv_add(&argv, a->output);
	}
	for (u32 i = 0; i < a->sources.n; i++)
		strv_add(&argv, a->objs[i]);
	for (u32 i = 0; i < nl; i++) {
		if (g->a[order[i]].exe || !g->a[order[i]].output) {
			fprintf(stderr, "xcc build: '%s' links '%s', which is not a library of this build\n", a->name, g->a[order[i]].name);
			free(order);
			free(seen);
			strv_free(&argv);
			return false;
		}
		strv_add(&argv, g->a[order[i]].output);
	}
	if (a->exe) {
		/* system libraries: its own, then its libraries' */
		for (u32 k = 0; k <= nl; k++) {
			const struct artifact *l = k == 0 ? a : &g->a[order[k - 1]];
			for (u32 i = 0; i < l->libs.n; i++) {
				char *f = format("-l%s", l->libs.v[i]);
				strv_add(&argv, f);
				free(f);
			}
		}
		/* no operating system: no C library, no start files, nothing dynamic */
		if (a->co.no_os || a->co.riscv) {
			strv_add(&argv, "-nostdlib");
			strv_add(&argv, "-static");
			strv_add(&argv, "-Wl,--build-id=none");
		}
		for (u32 i = 0; i < a->linkflags.n; i++)
			strv_add(&argv, a->linkflags.v[i]);
	}
	free(order);
	free(seen);

	/* unchanged inputs (the command, each object, each library's contents): nothing to do */
	struct hash h;
	hash_init(&h);
	for (u32 i = 0; i < argv.n; i++) {
		hash_str(&h, argv.v[i]);
		if (i >= 3 && argv.v[i][0] != '-') {
			struct file_info f = file_now(argv.v[i]);
			hash_str(&h, f.ok ? f.hash : "missing");
		}
	}
	char key[33];
	hash_hex(&h, key);
	char *kpath = format(CACHE "/link/%s%s", a->exe ? "bin-" : "lib-", a->name);
	size_t kn;
	char *old = read_all(kpath, &kn);
	bool same = old && kn == 32 && memcmp(old, key, 32) == 0 && exists(a->output);
	free(old);
	bool ok = true;
	if (!same) {
		if (verbose)
			fprintf(stderr, "xcc: %s %s\n", a->exe ? "linking" : "archiving", a->output);
		if (!a->exe)
			remove(a->output); /* (ar adds to an archive: start anew) */
		char **v = xmalloc((argv.n + 1) * sizeof(*v));
		memcpy(v, argv.v, argv.n * sizeof(*v));
		v[argv.n] = NULL;
		ok = run_program(v);
		free(v);
		if (ok) {
			mkdir_p(CACHE "/link");
			write_file(kpath, key);
			(*nlinked)++;
		} else {
			fprintf(stderr, "xcc build: %s '%s' failed\n", a->exe ? "linking" : "archiving", a->output);
		}
	}
	free(kpath);
	strv_free(&argv);
	return ok;
}

/* ---------------------------------------------------------------- */
/* The runner: build.c, compiled with the runtime                   */
/* ---------------------------------------------------------------- */

static bool compile_one(struct pp_cache *cache, const struct artifact *a, const char *src, char **obj)
{
	struct job j = { 0 };
	j.src = src;
	j.ppo = &a->ppo;
	j.co = &a->co;
	job_key(a, src, j.key);
	compile_job(&j, cache, 0);
	if (j.ndiag)
		fwrite(j.diagnostics, 1, j.ndiag, stderr);
	free(j.diagnostics);
	*obj = j.obj;
	return j.ok;
}

/* The runner's path (built if needed). */
static char *make_runner(struct pp_cache *cache)
{
	struct artifact r = { 0 };
	r.name = "build.c runner";
	if (!prepare(&r))
		return NULL;
	char *build_obj = NULL, *rt_obj = NULL;
	bool ok = compile_one(cache, &r, "build.c", &build_obj) & compile_one(cache, &r, XCC_LIB_DIR "/xcc_build.c", &rt_obj);
	char *exe = NULL;
	if (ok) {
		struct hash h;
		hash_init(&h);
		hash_str(&h, build_obj);
		hash_str(&h, rt_obj);
		char key[33];
		hash_hex(&h, key);
		mkdir_p(CACHE "/runner");
		exe = format(CACHE "/runner/%s", key);
		if (!exists(exe)) {
			char *argv[] = { "cc", "-o", exe, build_obj, rt_obj, NULL };
			if (!run_program(argv)) {
				fprintf(stderr, "xcc build: cannot link the build.c runner\n");
				free(exe);
				exe = NULL;
			}
		}
	}
	free(build_obj);
	free(rt_obj);
	return exe;
}

/* ---------------------------------------------------------------- */
/* xcc build                                                        */
/* ---------------------------------------------------------------- */

static void usage(const struct graph *g)
{
	fputs("usage: xcc build [step...] [-Dname=value...] [-j N] [-v] [--clean]\n"
	      "Build the project described by ./build.c (see <xcc/build.h>): xcc-out/, cached in .xcc-cache/.\n"
	      "\n"
	      "  -Dname=value  an option of build.c\n"
	      "  -j N          compile N files at once (default: one per processor)\n"
	      "  -v            say what is compiled and linked\n"
	      "  --clean       remove .xcc-cache/ and xcc-out/\n", stdout);
	if (!g)
		return;
	fputs("\nsteps:\n  (default)     the installed artifacts\n", stdout);
	for (u32 i = 0; i < g->ns; i++)
		printf("  %-13s %s\n", g->s[i].name, g->s[i].description);
	if (g->no) {
		fputs("\noptions:\n", stdout);
		for (u32 i = 0; i < g->no; i++)
			printf("  -D%-11s %s (default: %s)\n", g->o[i].name, g->o[i].description,
			       g->o[i].fallback[0] ? g->o[i].fallback : "none");
	}
}

static void select_step(struct graph *g, u32 s)
{
	if (g->s[s].selected)
		return;
	g->s[s].selected = true;
	for (u32 i = 0; i < g->s[s].ndeps; i++)
		select_step(g, g->s[s].deps[i]);
	for (u32 i = 0; i < g->s[s].nbuilds; i++)
		g->a[g->s[s].builds[i]].needed = true;
	for (u32 i = 0; i < g->s[s].nruns; i++)
		if (g->s[s].runs[i].artifact != UINT32_MAX) /* (not a command) */
			g->a[g->s[s].runs[i].artifact].needed = true;
}

static void need(struct graph *g, u32 a)
{
	for (u32 i = 0; i < g->a[a].nlinks; i++) {
		u32 l = g->a[a].links[i];
		if (!g->a[l].needed) {
			g->a[l].needed = true;
			need(g, l);
		}
	}
}

static bool remove_tree(const char *dir)
{
	char *argv[] = { "rm", "-rf", (char *)dir, NULL };
	return run_program(argv);
}

/* The compiler itself, for the cache keys: its own contents. */
static void identify_compiler(void)
{
	if (!hash_file("/proc/self/exe", compiler_id))
		snprintf(compiler_id, sizeof(compiler_id), "unknown");
}

int project_main(int argc, char **argv)
{
	double t0 = now();
	struct strv steps = { 0 }, values = { 0 };
	u32 jobs = 0;
	bool verbose = false, help = false;
	for (int i = 1; i < argc; i++) {
		const char *a = argv[i];
		if (strncmp(a, "-D", 2) == 0 && a[2]) {
			strv_add(&values, a + 2);
		} else if (strcmp(a, "-j") == 0 && i + 1 < argc) {
			jobs = (u32)atoi(argv[++i]);
		} else if (strncmp(a, "-j", 2) == 0 && a[2]) {
			jobs = (u32)atoi(a + 2);
		} else if (strcmp(a, "-v") == 0) {
			verbose = true;
		} else if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
			help = true;
		} else if (strcmp(a, "--clean") == 0) {
			bool ok = remove_tree(CACHE) && remove_tree(OUT);
			return ok ? 0 : 1;
		} else if (a[0] == '-') {
			fprintf(stderr, "xcc build: unknown option '%s'\n", a);
			usage(NULL);
			return 1;
		} else {
			strv_add(&steps, a);
		}
	}
	if (!exists("build.c")) {
		if (help) {
			usage(NULL);
			return 0;
		}
		fprintf(stderr, "xcc build: no build.c in this directory\n");
		return 1;
	}
	if (!jobs) {
		long n = sysconf(_SC_NPROCESSORS_ONLN);
		jobs = n > 0 ? (u32)n : 1;
	}
	pthread_mutex_init(&files.lock, NULL);
	identify_compiler();
	if (!mkdir_p(CACHE "/o") || !mkdir_p(CACHE "/m") || !mkdir_p(CACHE "/s") || !mkdir_p(CACHE "/tmp")) {
		fprintf(stderr, "xcc build: cannot create " CACHE "/: %s\n", strerror(errno));
		return 1;
	}
	struct pp_cache cache;
	pp_cache_init(&cache);
	int status = 1;
	struct graph g = { 0 };

	/* 1. the graph, from build.c */
	char *runner = make_runner(&cache);
	if (!runner)
		goto done;
	{
		char *gpath = format(CACHE "/graph.%ld", (long)getpid());
		struct strv rargv = { 0 };
		strv_add(&rargv, runner);
		strv_add(&rargv, gpath);
		for (u32 i = 0; i < values.n; i++)
			strv_add(&rargv, values.v[i]);
		char **v = xmalloc((rargv.n + 1) * sizeof(*v));
		memcpy(v, rargv.v, rargv.n * sizeof(*v));
		v[rargv.n] = NULL;
		bool ok = run_program(v) && read_graph(gpath, &g);
		free(v);
		strv_free(&rargv);
		remove(gpath);
		free(gpath);
		free(runner);
		if (!ok) {
			fprintf(stderr, "xcc build: build.c failed\n");
			goto done;
		}
	}
	if (help) {
		usage(&g);
		status = 0;
		goto done;
	}

	/* 2. what to build */
	for (u32 i = 0; i < steps.n; i++) {
		u32 s = 0;
		while (s < g.ns && strcmp(g.s[s].name, steps.v[i]) != 0)
			s++;
		if (s == g.ns) {
			fprintf(stderr, "xcc build: no step '%s' in build.c (xcc build --help lists them)\n", steps.v[i]);
			goto done;
		}
		select_step(&g, s);
	}
	if (!steps.n) {
		bool any = false;
		for (u32 i = 0; i < g.na; i++)
			any |= g.a[i].install;
		for (u32 i = 0; i < g.na; i++)
			g.a[i].needed = any ? g.a[i].install : true;
	}
	for (u32 i = 0; i < g.na; i++)
		if (g.a[i].needed)
			need(&g, i);

	/*
	 * 3. The compilations, all at once, in two phases for whole projects:
	 * every file's summary (front end only: the graphs it exports, the
	 * functions it calls), then the objects, each with its artifact's
	 * table of graphs.
	 */
	u32 ncompiled = 0, ncached = 0, nfailed = 0;
	for (u32 i = 0; i < g.na; i++) {
		struct artifact *a = &g.a[i];
		if (!a->needed)
			continue;
		if (!prepare(a))
			goto done;
		if (!a->sources.n)
			fprintf(stderr, "xcc build: warning: '%s' has no sources\n", a->name);
		a->objs = xcalloc(a->sources.n + 1, sizeof(char *));
		a->sums = xcalloc(a->sources.n + 1, sizeof(*a->sums));
		a->summarized = xcalloc(a->sources.n + 1, 1);
	}
	for (int phase = 0; phase < 2; phase++) {
		struct pool pool = { .cache = &cache, .verbose = verbose && phase == 1 };
		pthread_mutex_init(&pool.lock, NULL);
		for (u32 i = 0; i < g.na; i++) {
			struct artifact *a = &g.a[i];
			if (!a->needed || (phase == 0 && a->co.no_whole_project))
				continue;
			if (phase == 1 && !a->co.no_whole_project)
				make_table(&g, i);
			for (u32 k = phase == 0 ? a->summarized_to : 0; k < a->sources.n; k++) {
				struct job *j = GROW_ONE(pool.jobs, pool.njobs);
				memset(j, 0, sizeof(*j));
				j->artifact = i;
				j->src = a->sources.v[k];
				j->ppo = &a->ppo;
				j->co = &a->co;
				j->assembly = is_assembly(j->src);
				j->frontend = phase == 0 && !j->assembly; /* (assembly: the object at once, for what it uses) */
				j->includes = &a->includes;
				j->defines = &a->defines;
				j->quiet = phase == 1 && a->summarized[k] == 2; /* (what the summary printed) */
				if (j->assembly)
					job_key(a, j->src, j->key);
				else if (phase == 0)
					summary_key(a, j->src, j->key);
				else
					object_key(a, k, j->key);
				j->table = phase == 1 && !a->co.no_whole_project ? &a->table : NULL;
				j->keep = phase == 1 && a->filtered && a->filtered[k] ? &a->keeps[k] : NULL;
			}
		}
		run_jobs(&pool, jobs);
		u32 n = 0;
		for (u32 i = 0; i < g.na; i++) {
			struct artifact *a = &g.a[i];
			if (!a->needed || (phase == 0 && a->co.no_whole_project))
				continue;
			for (u32 k = phase == 0 ? a->summarized_to : 0; k < a->sources.n; k++, n++) {
				struct job *j = &pool.jobs[n];
				if (!j->ok) {
					nfailed++;
					a->failed = true;
				}
				if (phase == 0) {
					a->sums[k] = j->sum;
					a->summarized[k] = j->cached ? 1 : 2;
					free(j->obj);
				} else {
					/* (assembly was assembled with the summaries) */
					bool made = j->assembly && a->summarized && a->summarized[k] ? a->summarized[k] == 2 : !j->cached;
					made ? ncompiled++ : ncached++;
					a->objs[k] = j->obj;
					summary_free(&j->sum);
				}
				free(j->diagnostics);
			}
		}
		free(pool.jobs);
		pthread_mutex_destroy(&pool.lock);
		if (nfailed) {
			fprintf(stderr, "xcc build: %u file%s failed to compile\n", nfailed, nfailed == 1 ? "" : "s");
			goto done;
		}
		if (phase == 0 && add_imports(&g)) {
			phase = -1; /* (summaries of the modules found) */
			continue;
		}
		if (phase == 0)
			reach(&g);
	}

	/* 4. archives, then links (a library before what links it: the graph's order is the order of definition) */
	u32 nlinked = 0;
	for (u32 pass = 0; pass < 2; pass++)
		for (u32 i = 0; i < g.na; i++)
			if (g.a[i].needed && g.a[i].exe == (pass == 1) && !produce(&g, i, verbose, &nlinked))
				goto done;
	fprintf(stderr, "xcc build: %u compiled, %u cached, %u linked (%.2f s)\n", ncompiled, ncached, nlinked, now() - t0);

	/* 5. the steps that run something */
	status = 0;
	for (u32 s = 0; s < g.ns && !status; s++) {
		if (!g.s[s].selected)
			continue;
		for (u32 r = 0; r < g.s[s].nruns && !status; r++) {
			const struct run *run = &g.s[s].runs[r];
			if (run->artifact == UINT32_MAX) {
				char **v = xmalloc((run->args.n + 1) * sizeof(*v));
				memcpy(v, run->args.v, run->args.n * sizeof(*v));
				v[run->args.n] = NULL;
				if (verbose)
					fprintf(stderr, "xcc: running %s\n", v[0]);
				if (!run_program(v)) {
					fprintf(stderr, "xcc build: step '%s': '%s' failed\n", g.s[s].name, v[0]);
					status = 1;
				}
				free(v);
				continue;
			}
			const struct artifact *a = &g.a[run->artifact];
			if (!a->exe) {
				fprintf(stderr, "xcc build: step '%s' runs '%s', which is not an executable\n", g.s[s].name, a->name);
				status = 1;
				break;
			}
			char *path = format("./%s", a->output);
			char **v = xmalloc((run->args.n + 2) * sizeof(*v));
			v[0] = path;
			if (run->args.n)
				memcpy(v + 1, run->args.v, run->args.n * sizeof(*v));
			v[run->args.n + 1] = NULL;
			if (!run_program(v)) {
				fprintf(stderr, "xcc build: step '%s': '%s' failed\n", g.s[s].name, a->output);
				status = 1;
			}
			free(v);
			free(path);
		}
	}
done:
	free_graph(&g);
	pp_cache_free(&cache);
	strv_free(&steps);
	strv_free(&values);
	return status;
}
