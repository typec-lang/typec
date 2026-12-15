/**
 * tc_conform.c - Native conformance runner. See tc_conform.h.
 */
#define _POSIX_C_SOURCE 200809L   /* strdup, opendir/readdir under strict -std=c11 */

#include "tc_conform.h"

#include "tc_arena.h"
#include "tc_ast.h"
#include "tc_parse.h"
#include "tc_sem.h"
#include "tc_resolve.h"
#include "tc_check.h"
#include "tc_pool.h"

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#else
#  include <dirent.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char *read_all(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 0) { fclose(f); return NULL; }
    char *b = malloc((size_t)n + 1);
    size_t got = fread(b, 1, (size_t)n, f);
    b[got] = '\0';
    *len = got;
    fclose(f);
    return b;
}

enum { A_ERR, A_NOERR, A_WARN, A_TYPE, A_INFO, A_NOWARN };
typedef struct { int kind; int line; char code[16]; char name[64]; char expected[160]; } anno;

/* Scan source for `@Error(...)/@NoError/@Warn(...)/@NoWarn(...)/@Type(...)` annotations. */
static int parse_annos(const char *src, size_t len, anno *out, int cap) {
    int n = 0, line = 1;
    size_t i = 0;
    while (i < len && n < cap) {
        size_t ls = i;
        while (i < len && src[i] != '\n') i++;
        size_t le = i;
        for (size_t k = ls; k + 1 < le; k++) {
            if (src[k] != '@') continue;
            const char *a = src + k + 1;
            size_t rem = le - (k + 1);
            if (rem >= 7 && strncmp(a, "NoError", 7) == 0) {
                out[n].kind = A_NOERR; out[n].line = line; out[n].code[0] = 0; n++;
            } else if (rem >= 6 && strncmp(a, "NoWarn", 6) == 0) {
                out[n].kind = A_NOWARN; out[n].line = line; out[n].code[0] = 0;
                if (a[6] == '(') { const char *c = a + 7; int j = 0; while (*c && *c != ')' && j < 15) out[n].code[j++] = *c++; out[n].code[j] = 0; }
                n++;
            } else if (rem >= 5 && strncmp(a, "Error", 5) == 0) {
                out[n].kind = A_ERR; out[n].line = line; out[n].code[0] = 0;
                if (a[5] == '(') { const char *c = a + 6; int j = 0; while (*c && *c != ')' && j < 15) out[n].code[j++] = *c++; out[n].code[j] = 0; }
                n++;
            } else if (rem >= 4 && strncmp(a, "Warn", 4) == 0) {
                out[n].kind = A_WARN; out[n].line = line; out[n].code[0] = 0;
                if (a[4] == '(') { const char *c = a + 5; int j = 0; while (*c && *c != ')' && j < 15) out[n].code[j++] = *c++; out[n].code[j] = 0; }
                n++;
            } else if (rem >= 4 && strncmp(a, "Info", 4) == 0) {
                out[n].kind = A_INFO; out[n].line = line; out[n].code[0] = 0;
                if (a[4] == '(') { const char *c = a + 5; int j = 0; while (*c && *c != ')' && j < 15) out[n].code[j++] = *c++; out[n].code[j] = 0; }
                n++;
            } else if (rem >= 4 && strncmp(a, "Type", 4) == 0) {
                out[n].kind = A_TYPE; out[n].line = line; out[n].code[0] = 0;
                out[n].name[0] = 0; out[n].expected[0] = 0;
                const char *c = a + 4, *end = src + le;
                if (c < end && *c == '(') { c++; int j = 0; while (c < end && *c != ')' && j < 63) out[n].name[j++] = *c++; out[n].name[j] = 0; if (c < end && *c == ')') c++; }
                while (c < end && (*c == ':' || *c == ' ')) c++;
                int j = 0; while (c < end && *c != '\n' && j < 159) out[n].expected[j++] = *c++;
                while (j > 0 && (out[n].expected[j-1] == ' ' || out[n].expected[j-1] == '\r' || out[n].expected[j-1] == '\t')) j--;
                out[n].expected[j] = 0;
                n++;
            } else {
                continue;
            }
            break;   /* one annotation per line */
        }
        i = le + 1; line++;
    }
    return n;
}

typedef struct {
    int files, parsefail;
    int pos, pos_clean;     /* positive tests (should be clean) */
    int neg, neg_ok;        /* negative tests (@Error expected) */
    int err_annos, err_matched;   /* per-annotation @Error detection */
    int ntype;
    int type_annos, type_matched; /* @Type(name): T inference checks */
    int missing, unexpected;      /* line-exact: an annotated line without its code; an error on no annotated line */
} stats;

/* Line classes of the source, for placing annotations: 1 = blank or comment-only, 0 = code. */
static unsigned char *line_classes(const char *src, size_t len, int *nlines) {
    int n = 1;
    for (size_t i = 0; i < len; i++) if (src[i] == '\n') n++;
    unsigned char *cls = calloc((size_t)n + 2, 1);
    int line = 1; size_t i = 0;
    while (i <= len && line <= n) {
        size_t ls = i;
        while (i < len && src[i] != '\n') i++;
        size_t k = ls;
        while (k < i && (src[k] == ' ' || src[k] == '\t' || src[k] == '\r')) k++;
        cls[line] = (k == i || (k + 1 < i && src[k] == '/' && src[k + 1] == '/')) ? 1 : 0;
        i++; line++;
    }
    *nlines = n;
    return cls;
}

/* An annotation's target: its own line when it trails code (`x = 1  //@Error(…)`), otherwise the
 * next code line (annotations stack above the line they describe). The match is exact: `*last`
 * is the target itself (an out parameter so a span rule can be added if one is ever needed). */
static int anno_target(const unsigned char *cls, int nlines, int aline, int *last) {
    int t = aline;
    if (aline >= 1 && aline <= nlines && cls[aline] == 1) {
        t = aline + 1;
        while (t <= nlines && cls[t] == 1) t++;
    }
    *last = t;
    return t;
}

static int diag_in_file(const tc_diag *d, const char *path) {
    if (!d->path) return 1;
    size_t a = strlen(d->path), b = strlen(path);
    const char *pa = d->path, *pb = path;
    while (a && b && pa[a - 1] == pb[b - 1]) { a--; b--; }   /* same tail: `./x.tc` vs `x.tc` */
    return (a == 0 || pa[a - 1] == '/') && (b == 0 || pb[b - 1] == '/');
}

/* Is there a diagnostic of severity `warn` (and code, if given) on lines [lo, hi] of this file? */
static int has_diag_at(tc_check *cc, const char *path, int warn, const char *code, int lo, int hi) {
    for (int i = 0; i < cc->ndiags; i++) {
        const tc_diag *d = &cc->diags[i];
        if (d->warn != warn || !diag_in_file(d, path)) continue;
        if ((int)d->line < lo || (int)d->line > hi) continue;
        if (!code || strcmp(d->code, code) == 0) return 1;
    }
    return 0;
}

static tc_conform_loader conform_loader;
void tc_conform_set_loader(tc_conform_loader loader) { conform_loader = loader; }

static tc_conform_reporter conform_reporter;
void tc_conform_set_reporter(tc_conform_reporter reporter) { conform_reporter = reporter; }

static void run_file(const char *path, stats *st, int verbose) {
    size_t len = 0;
    char *src = read_all(path, &len);
    if (!src) return;
    {   /* an empty / whitespace-only file asserts nothing — skip it (the corpus has two 0-byte incorrect/ files) */
        size_t w = 0; while (w < len && (src[w] == ' ' || src[w] == '\t' || src[w] == '\n' || src[w] == '\r')) w++;
        if (w == len) { free(src); return; }
    }
    st->files++;

    tc_arena a; tc_arena_init(&a, 0);
    tc_module *m; int perrors = 0;
    if (conform_loader) {                                 /* the file + its imports, as `typec check` sees them */
        int nfiles = 0;
        m = conform_loader(&a, path, &perrors, &nfiles);
        if (!m) { free(src); tc_arena_destroy(&a); return; }
    } else {
        tc_parser p; tc_parser_init(&p, &a, path, src, len);
        p.quiet = 1;
        m = tc_parse_module(&p);
        perrors = p.errors;
    }

    anno annos[512];
    int na = parse_annos(src, len, annos, 512);

    tc_sem_ctx sc; tc_sem_ctx_init(&sc, &a);
    tc_scope *g = tc_resolve_module(&a, m);
    tc_check cc; tc_check_init(&cc, &sc, g, path);
    cc.no_analysis = conform_reporter != NULL;
    tc_check_module(&cc, m);
    if (conform_reporter) conform_reporter(&cc, m);
    for (int i = 0; i < m->ndiags; i++) {                 /* the load's records are matched like the checker's */
        if (cc.ndiags == cc.diag_cap) { cc.diag_cap = cc.diag_cap ? cc.diag_cap * 2 : 32; cc.diags = realloc(cc.diags, sizeof(tc_diag) * (size_t)cc.diag_cap); }
        cc.diags[cc.ndiags++] = m->diags[i];
        if (m->diags[i].warn) cc.warnings++; else cc.errors++;
    }

    int nlines = 0;
    unsigned char *cls = line_classes(src, len, &nlines);
    int n_err = 0, n_err_ok = 0, n_unexpected = 0, n_own_errors = 0;
    for (int i = 0; i < na; i++) {
        if (annos[i].kind == A_TYPE) {
            st->ntype++;
            if (!annos[i].name[0]) continue;
            st->type_annos++;
            /* `@Type(name): T` matches the binding `name`; `@Type(T)` (no colon) matches the next
             * declaration's type by line (e.g. a fn's inferred return type). */
            const char *exp = annos[i].expected; const char *nm = annos[i].name; int by_line = 0, nl = 0;
            if (!exp[0]) { exp = annos[i].name; by_line = 1; } else nl = (int)strlen(nm);
            const char *got_first = NULL; int ok = 0;
            for (int r = 0; r < cc.ntrecs; r++) {
                tc_typerec *tr = &cc.trecs[r];
                if ((int)tr->line != annos[i].line + 1) continue;
                if (!by_line && (tr->namelen != nl || memcmp(tr->name, nm, (size_t)nl) != 0)) continue;
                char buf[160]; tc_sem_to_string((tc_sem *)tr->type, buf, sizeof buf);
                const char *got = tr->display ? tr->display : buf;
                if (!got_first) got_first = got;
                if (strcmp(got, exp) == 0) { ok = 1; break; }
                if (!by_line) break;                       /* named: the first (line, name) match is definitive */
                /* by-line: a decl exposes several types (fn signature + return); keep scanning for one that matches */
            }
            if (ok) st->type_matched++;
            else if (got_first && verbose)
                fprintf(stderr, "[type-miss] %s:%d %s got '%s' want '%s'\n", path, annos[i].line + 1, annos[i].name, got_first, exp);
            else if (!got_first && verbose)
                fprintf(stderr, "[no-trec] %s:%d %s want '%s'\n", path, annos[i].line + 1, annos[i].name, exp);
            continue;
        }
        int last, tgt = anno_target(cls, nlines, annos[i].line, &last);
        int is_code = annos[i].code[0] == 'T' && annos[i].code[1] == 'C' &&
                      (annos[i].code[2] == 'E' || annos[i].code[2] == 'W');
        if (annos[i].kind == A_NOWARN) {
            if (has_diag_at(&cc, path, 1, is_code ? annos[i].code : NULL, tgt, last)) {
                n_unexpected++;
                if (verbose) fprintf(stderr, "[unexpected] %s:%d warning %s\n", path, tgt, is_code ? annos[i].code : "(any warning)");
            }
            continue;
        }
        if (annos[i].kind == A_INFO || annos[i].kind == A_WARN) {   /* `@Info`/`@Warning` — warning-class diags */
            n_err++;
            if (has_diag_at(&cc, path, 1, is_code ? annos[i].code : NULL, tgt, last)) n_err_ok++;
            else if (verbose) fprintf(stderr, "[missing] %s:%d %s\n", path, tgt, annos[i].code);
            continue;
        }
        if (annos[i].kind == A_ERR) {
            n_err++;
            /* `@Error(TCEnnn)` matches that exact code ON ITS LINE (the line it trails, or the next
             * code line); a bare `@Error:` or a prose `@Error(some message)` (the corpus uses both)
             * asserts that *some* error occurs there. */
            if (has_diag_at(&cc, path, 0, is_code ? annos[i].code : NULL, tgt, last)) n_err_ok++;
            else if (verbose) fprintf(stderr, "[missing] %s:%d %s\n", path, tgt, is_code ? annos[i].code : "(any error)");
        }
    }
    /* files under an /incorrect/ dir with no @Error annotation are negative tests
     * that use plain `// ERROR:` comments — expect at least one diagnostic. */
    int incorrect_dir = strstr(path, "/incorrect/") != NULL;

    /* Every error of this file must sit on a line some `@Error` claims — including inside a
     * `@NoError` function of a mixed file, and every error of a positive file. */
    for (int k = 0; k < cc.ndiags; k++) {
        const tc_diag *d = &cc.diags[k];
        if (d->warn || !diag_in_file(d, path)) continue;
        n_own_errors++;
        int claimed = 0;
        for (int i = 0; i < na && !claimed; i++) {
            if (annos[i].kind != A_ERR) continue;
            int last, tgt = anno_target(cls, nlines, annos[i].line, &last);
            claimed = (int)d->line >= tgt && (int)d->line <= last;
        }
        if (!claimed && (n_err > 0 || !incorrect_dir)) {
            n_unexpected++;
            if (verbose) fprintf(stderr, "[unexpected] %s:%u %s %s\n", path, d->line, d->code, d->msg);
        }
    }
    free(cls);
    st->missing += n_err - n_err_ok;
    st->unexpected += n_unexpected;

    if (perrors && n_err == 0) st->parsefail++;        /* a parse error an `@Error` claims is the test */
    st->err_annos += n_err;
    st->err_matched += n_err_ok;

    if (n_err > 0) {
        st->neg++;
        if (n_err_ok == n_err && n_unexpected == 0) st->neg_ok++;
        else if (verbose) fprintf(stderr, "[neg-miss] %s: %d/%d @Error matched\n", path, n_err_ok, n_err);
    } else if (incorrect_dir) {
        st->neg++;
        if (cc.errors > 0 || cc.warnings > 0) st->neg_ok++;
        else if (verbose) fprintf(stderr, "[neg-miss] %s: incorrect-dir but 0 errors\n", path);
    } else {
        st->pos++;
        /* only this file's errors: an imported file's errors are its own test's business */
        if (n_own_errors == 0) st->pos_clean++;
        else if (verbose) fprintf(stderr, "[false-pos] %s: %d error(s)\n", path, n_own_errors);
    }

    tc_check_dispose(&cc);
    tc_sem_ctx_destroy(&sc);
    tc_arena_destroy(&a);
    free(src);
}

/* The leaf case, shared by both arms: the path was not a directory, so keep it
   if it is a `.tc` file and drop it otherwise. */
static void collect_leaf(const char *path, char ***paths, int *n, int *cap) {
    size_t l = strlen(path);
    if (l > 3 && strcmp(path + l - 3, ".tc") == 0) {
        if (*n == *cap) { *cap = *cap ? *cap * 2 : 64; *paths = realloc(*paths, sizeof(char *) * (size_t)*cap); }
        (*paths)[(*n)++] = strdup(path);
    }
}

/* Recursively gather every `.tc` file path under `path` (heap-owned strings). */
#if defined(_WIN32)
/* Windows has no dirent. FindFirstFile takes a pattern rather than a directory,
   and fails on a path that is not one, which is the same signal opendir gives by
   returning NULL. Forward slashes are accepted throughout, so the joined path
   keeps the POSIX spelling the rest of this file uses. */
static void collect(const char *path, char ***paths, int *n, int *cap) {
    char pattern[4096];
    snprintf(pattern, sizeof pattern, "%s\\*", path);

    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) { collect_leaf(path, paths, n, cap); return; }

    char buf[4096];
    do {
        if (fd.cFileName[0] == '.') continue;    /* . .. and hidden, as on POSIX */
        snprintf(buf, sizeof buf, "%s/%s", path, fd.cFileName);
        collect(buf, paths, n, cap);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
}
#else
static void collect(const char *path, char ***paths, int *n, int *cap) {
    DIR *d = opendir(path);
    if (!d) { collect_leaf(path, paths, n, cap); return; }

    struct dirent *e;
    char buf[4096];
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        snprintf(buf, sizeof buf, "%s/%s", path, e->d_name);
        collect(buf, paths, n, cap);
    }
    closedir(d);
}
#endif

/* Each file's CHECK is independent (its own arena + sem context) and writes its own `stats`
 * slot. The LOAD is not: every worker enters the CLI loader, whose registries and manifest are
 * process-global -- load_program serialises itself on g_loader_lock (cli.c). Before it did, this
 * comment was the reason nobody looked there: TSan found 17-30 races per run and glibc aborted
 * the suite once with a corrupted heap (2026-08-28). */
typedef struct { char **paths; stats *results; int verbose; } pf_ctx;
static void run_one(void *ctx, int i) {
    pf_ctx *c = (pf_ctx *)ctx;
    run_file(c->paths[i], &c->results[i], c->verbose);
}

int tc_conform_run(const char *path, int verbose) {
    char **paths = NULL; int n = 0, cap = 0;
    collect(path, &paths, &n, &cap);

    stats *results = (stats *)calloc((size_t)(n > 0 ? n : 1), sizeof(stats));
    pf_ctx ctx = { paths, results, verbose };
    int nthreads = 0;                           /* 0 → default (CPU count); TYPEC_THREADS overrides (1 = serial) */
    const char *env = getenv("TYPEC_THREADS");
    if (env && *env) nthreads = atoi(env);
    tc_pool_parallel_for(nthreads, n, run_one, &ctx);

    stats st; memset(&st, 0, sizeof st);         /* merge per-file slots (order-independent integer sums) */
    int *acc = (int *)&st;
    for (int i = 0; i < n; i++) {
        int *r = (int *)&results[i];
        for (size_t k = 0; k < sizeof(stats) / sizeof(int); k++) acc[k] += r[k];
    }
    for (int i = 0; i < n; i++) free(paths[i]);
    free(paths); free(results);

    printf("=== conformance: %s ===\n", path);
    printf("files: %d   (parse-failed: %d)\n", st.files, st.parsefail);
    printf("positive (should be clean): %4d   clean: %4d   (%.1f%% — false-positive guard)\n",
           st.pos, st.pos_clean, st.pos ? 100.0 * st.pos_clean / st.pos : 0.0);
    printf("negative (@Error files):    %4d   all-detected: %4d   (%.1f%% — full-file detection)\n",
           st.neg, st.neg_ok, st.neg ? 100.0 * st.neg_ok / st.neg : 0.0);
    printf("@Error annotations:         %4d   matched: %4d   (%.1f%% — per-assertion detection)\n",
           st.err_annos, st.err_matched, st.err_annos ? 100.0 * st.err_matched / st.err_annos : 0.0);
    printf("@Type annotations:          %4d   matched: %4d   (%.1f%% — inference correctness)\n",
           st.type_annos, st.type_matched, st.type_annos ? 100.0 * st.type_matched / st.type_annos : 0.0);
    printf("line-exact:                 missing: %4d   unexpected errors: %4d   (both must be 0; -v lists them)\n",
           st.missing, st.unexpected);
    return (st.pos_clean == st.pos && st.neg_ok == st.neg && st.missing == 0 && st.unexpected == 0) ? 0 : 1;
}
