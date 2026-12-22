/* cli.c — everything both front ends need: the module loader, the compile pipeline, the
 * in-process VM boot, and the harnesses. Neither main() lives here. See cli.h. */

/* _GNU_SOURCE, not _POSIX_C_SOURCE: the VM headers included below reach for syscall(),
 * which a strict POSIX namespace hides. The seam is the one place that needs both. */
#define _GNU_SOURCE

#include <stdio.h>
#include <errno.h>
#include <stdarg.h>
#include <stdlib.h>
#include <time.h>
#include <string.h>
#include <limits.h>
#include "vendor/subprocess/subprocess.h"
#include "tc_compat.h"
#include <signal.h>
#include <sys/stat.h>
#if defined(_WIN32)
#  include <windows.h>
#  include <io.h>        /* access, close, read */
#  include <fcntl.h>     /* _O_* for the e2e capture file */
#  include <sys/types.h>
#  include <process.h>   /* getpid */
#  define getpid  _getpid
#  define access  _access
#  ifndef R_OK
#  define R_OK 4        /* _access read-permission mode */
#  endif
#else
#  include <unistd.h>
#  include <fcntl.h>
#  include <sys/wait.h>
#  include <sys/select.h>
#  include <dirent.h>
#endif

/* The VM half: `typec` hosts it rather than shelling out to the typev binary. */
#include "typev.h"
#include "tv_time.h"
#include "tvgc.h"
#include "tvloader.h"
#include "tv_runtime.h"
#include "env/env.h"

#include "cli.h"
#include "tc_arena.h"
#include "tc_ast.h"
#include "tc_lexer.h"
#include "tc_parse.h"
#include "tc_sem.h"
#include "tc_lower.h"
#include "tc_rel.h"
#include "tc_resolve.h"
#include "tc_flow.h"
#include "tc_check.h"
#include "tc_ops.h"
#include "tc_an.h"
#include "tc_ir.h"
#include "tc_codegen.h"
#include "tc_pool.h"
#include "tc_manifest.h"
#include "tc_regalloc.h"
#include "tc_emit.h"
#include "tc_tvbc.h"
#include "tc_conform.h"
#include "tc_subtype.h"

static void release_module_memory(void);   /* defined with the module loader below */

static char *read_file(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "typec: cannot open '%s'\n", path); return NULL; }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 0) { fclose(f); return NULL; }
    char *buf = malloc((size_t)n + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t got = fread(buf, 1, (size_t)n, f);
    fclose(f);
    buf[got] = '\0';
    *out_len = got;
    return buf;
}

int cmd_lex(const char *path) {
    size_t len = 0;
    char *src = read_file(path, &len);
    if (!src) return 1;
    tc_lexer lx;
    tc_lexer_init(&lx, src, len);
    for (;;) {
        tc_token t = tc_lexer_next(&lx);
        printf("%4u:%-3u  %-12s  '%.*s'\n", t.line, t.col,
               tc_token_kind_name(t.kind), (int)t.len, t.start);
        if (t.kind == TC_TOK_EOF) break;
    }
    free(src);
    return 0;
}

int cmd_parse_expr(const char *path) {
    size_t len = 0;
    char *src = read_file(path, &len);
    if (!src) return 1;
    tc_arena a; tc_arena_init(&a, 0);
    tc_parser p; tc_parser_init(&p, &a, path, src, len);
    tc_expr *e = tc_parse_expr(&p);
    tc_expr_print(e, 0);
    int rc = p.errors ? 1 : 0;
    tc_arena_destroy(&a);
    free(src);
    return rc;
}

int cmd_parse(const char *path) {
    size_t len = 0;
    char *src = read_file(path, &len);
    if (!src) return 1;
    tc_arena a; tc_arena_init(&a, 0);
    tc_parser p; tc_parser_init(&p, &a, path, src, len);
    tc_module *m = tc_parse_module(&p);
    tc_module_print(m);
    int rc = p.errors ? 1 : 0;
    tc_arena_destroy(&a);
    free(src);
    return rc;
}

int cmd_parse_type(const char *path) {
    size_t len = 0;
    char *src = read_file(path, &len);
    if (!src) return 1;
    tc_arena a; tc_arena_init(&a, 0);
    tc_parser p; tc_parser_init(&p, &a, path, src, len);
    tc_type *t = tc_parse_type_toplevel(&p);
    tc_type_print(t); printf("\n");
    int rc = p.errors ? 1 : 0;
    tc_arena_destroy(&a);
    free(src);
    return rc;
}

tc_module *load_program(tc_arena *a, const char *path, int *errors, int *out_nfiles);
static tc_module *load_program_n(tc_arena *a, const char *path, int *errors, int *out_nfiles, int nthreads);
static int resolve_entry(const char *path, char *out, size_t cap);

/* module.json classification for the TCE01010 family — loaded per load_program root,
 * read-only during the (possibly parallel) load. NOT a package manager. */
static tc_manifest g_manifest;
static char g_stdlib_real[2048];
typedef struct { char key[256]; tc_manifest m; } tc_dependency;
static tc_dependency *g_deps; static int g_ndeps, g_cap_deps;   /* every package the project reaches, read-only while parsing */

/* Messages a parse job produces, kept per module and printed serially after the join so the order
 * does not depend on thread timing; NULL means print now (the serial loader). */
typedef struct { char *s; size_t len, cap; } tc_msgbuf;

static void msg_out(tc_msgbuf *b, const char *fmt, ...) {
    va_list ap;
    if (!b) { va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap); return; }
    va_start(ap, fmt);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (b->len + (size_t)n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap * 2 : 256;
        while (cap < b->len + (size_t)n + 1) cap *= 2;
        char *ns = (char *)realloc(b->s, cap);
        if (!ns) return;
        b->s = ns; b->cap = cap;
    }
    va_start(ap, fmt);
    vsnprintf(b->s + b->len, b->cap - b->len, fmt, ap);
    va_end(ap);
    b->len += (size_t)n;
}

/* Where a load's reports go: the module's records and the job's messages. `m` NULL is the
 * project itself (a manifest or folder finding), recorded on g_project and printed now. */
typedef struct { tc_arena *a; tc_module *m; tc_msgbuf *msgs; } load_sink;
static tc_arena *g_project_arena;
static tc_module g_project;
static int g_load_quiet;                 /* the conformance runner reads the records instead */

static int suppress_style;
void cli_suppress_style_warnings(void) { suppress_style = 1; }

static int suppressed(const tc_diag *d) {
    return suppress_style && d->warn && !strncmp(tc_rule_name(d->rule), "style.", 6);
}

static void load_print(tc_msgbuf *msgs, const tc_diag *d) {
    if (g_load_quiet || suppressed(d)) return;
    char line[3072];
    tc_diag_format(d, line, sizeof line);
    msg_out(msgs, "%s", line);
}

static void load_report(const load_sink *s, const char *path, uint32_t line, tc_rule rule, const char *fmt, ...) {
    tc_diag d;
    memset(&d, 0, sizeof d);
    d.line = line; d.rule = rule; d.code = tc_rule_code(rule); d.path = path;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(d.msg, sizeof d.msg, fmt, ap);
    va_end(ap);
    if (s) tc_module_add_diag(s->a, s->m, &d); else tc_module_add_diag(g_project_arena, &g_project, &d);
    load_print(s ? s->msgs : NULL, &d);
}

/* checker thread count: TYPEC_THREADS, else online CPUs (1 forces the serial path) */
static int check_nthreads(void) {
    const char *e = getenv("TYPEC_THREADS");
    if (e && *e) { int v = atoi(e); return v > 0 ? v : 1; }
    return tc_pool_default_threads();
}

int cmd_check(const char *arg) {
    char path[2048];
    if (!resolve_entry(arg, path, sizeof path)) return 1;   /* a project folder checks its entry file */
    tc_arena a; tc_arena_init(&a, 0);
    int perrors = 0, nfiles = 0;
    tc_module *m = load_program(&a, path, &perrors, &nfiles);   /* multi-file: root + imports, merged */
    if (!m) { tc_arena_destroy(&a); return 1; }
    tc_sem_ctx sc; tc_sem_ctx_init(&sc, &a);
    tc_scope *g = tc_resolve_module(&a, m);
    tc_check cc; tc_check_init(&cc, &sc, g, path);
    tc_check_module_mt(&cc, m, check_nthreads());
    tc_check_print_diags(&cc, 0, stderr);
    /* parse errors are real errors: count them in the summary too, else a file with a
     * parse error reports "0 error(s)" right after printing one */
    int warnings = cc.warnings;
    for (int i = 0; i < m->ndiags; i++) warnings += m->diags[i].warn && !suppressed(&m->diags[i]);
    printf("check: %d error(s), %d warning(s)%s\n", cc.errors + perrors, warnings,
           nfiles > 1 ? " (multi-module)" : "");
    /* Release the check's own allocations BEFORE reporting memory, so the report reflects what
     * a long-lived host would actually be left holding — including the per-decl job arenas,
     * which now have an owner rather than being dropped. */
    tc_check_dispose(&cc);
    release_module_memory();     /* the module ASTs and their sources, too */
    if (getenv("TYPEC_MEM")) {
        double MB = 1024.0 * 1024.0;
        fprintf(stderr, "[mem] arenas created           = %zu\n", tc_arena_count);
        fprintf(stderr, "[mem] bytes actually USED     = %.1f MB (this arena: %.1f MB)\n",
                (double)tc_arena_used_total / MB, (double)a.total / MB);
        fprintf(stderr, "[mem] ALL arenas reserved     = %.1f MB in %zu blocks\n",
                (double)tc_arena_reserved_total / MB, tc_arena_blocks_total);
        fprintf(stderr, "[mem] peak live at once       = %.1f MB\n", (double)tc_arena_reserved_peak / MB);
        fprintf(stderr, "[mem] still live at exit      = %.1f MB in %zu blocks (never destroyed)\n",
                (double)tc_arena_reserved_live / MB, tc_arena_blocks_live);
        fprintf(stderr, "[mem]   by source: 4KiB check-job %.1f MB | 64KiB codegen-job %.1f MB | >=1MiB module %.1f MB\n",
                (double)tc_arena_res_small / MB, (double)tc_arena_res_mid / MB, (double)tc_arena_res_big / MB);
    }
    int rc = (perrors || cc.errors) ? 1 : 0;
    tc_sem_ctx_destroy(&sc);
    tc_arena_destroy(&a);
    return rc;
}

/* Determinism harness: run the checker serially and in parallel over the same
 * program; the collected diagnostics + @Type records must be BYTE-IDENTICAL. */
int cmd_check_mt(const char *arg) {
    char path[2048];
    if (!resolve_entry(arg, path, sizeof path)) return 1;
    tc_arena a1; tc_arena_init(&a1, 0);
    int pe1 = 0, nf1 = 0;
    tc_module *m1 = load_program_n(&a1, path, &pe1, &nf1, 1);      /* serial loader + serial check */
    if (!m1) { tc_arena_destroy(&a1); return 1; }
    tc_sem_ctx s1; tc_sem_ctx_init(&s1, &a1);
    tc_check c1; tc_check_init(&c1, &s1, tc_resolve_module(&a1, m1), path);
    tc_check_module(&c1, m1);

    tc_arena a2; tc_arena_init(&a2, 0);
    int pe2 = 0, nf2 = 0;
    tc_module *m2 = load_program_n(&a2, path, &pe2, &nf2, 16);     /* parallel loader + parallel check */
    tc_sem_ctx s2; tc_sem_ctx_init(&s2, &a2);
    tc_check c2; tc_check_init(&c2, &s2, tc_resolve_module(&a2, m2), path);
    tc_check_module_mt(&c2, m2, 16);

    int ok = c1.ndiags == c2.ndiags && c1.ntrecs == c2.ntrecs &&
             c1.errors == c2.errors && c1.warnings == c2.warnings;
    for (int i = 0; ok && i < c1.ndiags; i++)
        ok = c1.diags[i].line == c2.diags[i].line && c1.diags[i].col == c2.diags[i].col &&
             c1.diags[i].warn == c2.diags[i].warn && strcmp(c1.diags[i].code, c2.diags[i].code) == 0 &&
             strcmp(c1.diags[i].msg, c2.diags[i].msg) == 0;
    for (int i = 0; ok && i < c1.ntrecs; i++) {
        char b1[160], b2[160];
        tc_sem_to_string((tc_sem *)c1.trecs[i].type, b1, sizeof b1);
        tc_sem_to_string((tc_sem *)c2.trecs[i].type, b2, sizeof b2);
        ok = c1.trecs[i].line == c2.trecs[i].line && c1.trecs[i].namelen == c2.trecs[i].namelen &&
             memcmp(c1.trecs[i].name, c2.trecs[i].name, (size_t)c1.trecs[i].namelen) == 0 && strcmp(b1, b2) == 0;
    }
    printf("check-mt: %s (serial %d diags/%d trecs vs parallel %d/%d)\n",
           ok ? "identical" : "MISMATCH", c1.ndiags, c1.ntrecs, c2.ndiags, c2.ntrecs);
    tc_check_dispose(&c1); tc_check_dispose(&c2);
    tc_sem_ctx_destroy(&s1); tc_arena_destroy(&a1);
    tc_sem_ctx_destroy(&s2); tc_arena_destroy(&a2);
    return ok ? 0 : 1;
}

int cmd_type_expr(const char *path) {
    size_t len = 0;
    char *src = read_file(path, &len);
    if (!src) return 1;
    tc_arena a; tc_arena_init(&a, 0);
    tc_parser p; tc_parser_init(&p, &a, path, src, len);
    tc_expr *e = tc_parse_expr(&p);
    tc_sem_ctx sc; tc_sem_ctx_init(&sc, &a);
    tc_scope *scope = tc_scope_new(&a, NULL);
    tc_check cc; tc_check_init(&cc, &sc, scope, path);
    tc_sem *t = tc_type_of(&cc, e);
    tc_check_print_diags(&cc, 0, stderr);
    char buf[256]; tc_sem_to_string(t, buf, sizeof buf);
    printf("type: %s  (errors=%d warnings=%d)\n", buf, cc.errors, cc.warnings);
    int rc = (p.errors || cc.errors) ? 1 : 0;
    tc_check_dispose(&cc);
    tc_sem_ctx_destroy(&sc);
    tc_arena_destroy(&a);
    free(src);
    return rc;
}

/* Print the binder's control-flow graph: every trackable use, its reference id, and
 * the flow node in effect there. The debugging tool for narrowing/move questions. */
int cmd_flow_dump(const char *path) {
    size_t len = 0;
    char *src = read_file(path, &len);
    if (!src) return 1;
    tc_arena a; tc_arena_init(&a, 0);
    tc_parser p; tc_parser_init(&p, &a, path, src, len);
    tc_module *m = tc_parse_module(&p);
    tc_resolve_module(&a, m);        /* builds the flow graph */
    tc_flow_dump_module(m);
    tc_arena_destroy(&a);
    free(src);
    return 0;
}

int cmd_symbols(const char *path) {
    size_t len = 0;
    char *src = read_file(path, &len);
    if (!src) return 1;
    tc_arena a; tc_arena_init(&a, 0);
    tc_parser p; tc_parser_init(&p, &a, path, src, len);
    tc_module *m = tc_parse_module(&p);
    tc_scope *top = tc_resolve_module(&a, m);
    tc_scope_print(top);
    int unresolved = tc_resolve_check(top, m, path);
    printf("unresolved type references: %d\n", unresolved);

    tc_sem_ctx sc; tc_sem_ctx_init(&sc, &a);
    printf("lowered top-level types:\n");
    for (int i = 0; i < m->ndecls; i++) {
        tc_decl *d = m->decls[i];
        if (!d || d->kind != TC_D_TYPE || !d->name) continue;
        tc_type ref; memset(&ref, 0, sizeof ref);
        ref.kind = TC_T_NAME; ref.name = d->name; ref.namelen = d->namelen;
        tc_sem *s = tc_lower_type_scoped(&sc, top, &ref);
        char buf[512]; tc_sem_to_string(s, buf, sizeof buf);
        printf("  %.*s => %s\n", d->namelen, d->name, buf);
    }
    tc_sem_ctx_destroy(&sc);

    int rc = (p.errors || unresolved) ? 1 : 0;
    tc_arena_destroy(&a);
    free(src);
    return rc;
}

int cmd_lower_type(const char *path) {
    size_t len = 0;
    char *src = read_file(path, &len);
    if (!src) return 1;
    tc_arena a; tc_arena_init(&a, 0);
    tc_parser p; tc_parser_init(&p, &a, path, src, len);
    tc_type *t = tc_parse_type_toplevel(&p);
    tc_sem_ctx c; tc_sem_ctx_init(&c, &a);
    tc_sem *s = tc_lower_type(&c, t);
    char buf[512]; tc_sem_to_string(s, buf, sizeof buf);
    printf("%s\n", buf);
    tc_sem_ctx_destroy(&c);
    tc_arena_destroy(&a);
    free(src);
    return p.errors ? 1 : 0;
}




/* Smoke test for the IR data model + dumper: hand-build `fn add3(a,b: i64) -> i64`
 * computing `(a + b) + 3`, and `fn pick(c: bool) -> i64` with a branch. */

/* Parse → check → lower to IR, dump the IR (LIR text). */
int cmd_codegen(const char *arg) {
    char path[2048];
    if (!resolve_entry(arg, path, sizeof path)) return 1;
    size_t len = 0;
    char *src = read_file(path, &len);
    if (!src) return 1;
    tc_arena a; tc_arena_init(&a, 0);
    tc_parser p; tc_parser_init(&p, &a, path, src, len);
    tc_module *m = tc_parse_module(&p);
    tc_sem_ctx sc; tc_sem_ctx_init(&sc, &a);
    tc_scope *g = tc_resolve_module(&a, m);
    tc_check cc; tc_check_init(&cc, &sc, g, path);
    tc_check_module(&cc, m);
    tc_ir_program *prog = tc_codegen_module(&a, m, &cc, 1);
    tc_ir_program_dump(prog, stdout);
    for (int i = 0; i < prog->nfuncs; i++) {            /* register allocation summary per function */
        tc_ir_func *f = prog->funcs[i];
        uint8_t *phys = f->nregs ? malloc(f->nregs) : NULL;
        int n = tc_regalloc_func(f, phys);
        if (n < 0) printf("; %.*s: REGALLOC OVERFLOW (>256 live)\n", f->namelen, f->name);
        else printf("; %.*s: %u vregs -> %d physical registers\n", f->namelen, f->name, (unsigned)f->nregs, n);
        if (n >= 0 && phys) {                              /* emit typev words and hex-dump */
            tc_constpool cp = { 0 };
            int maxreg = n > 0 ? n - 1 : 0;
            uint32_t *words = malloc(sizeof(uint32_t) * (size_t)(f->ncode * 4 + 16));
            int nw = tc_emit_func(f, phys, words, f->ncode * 4 + 16, &cp, maxreg, prog, 0, 0, 0, NULL, NULL, NULL);   /* a dump: no GC maps, no dead-vreg report needed */
            while (nw < -1) {
                uint32_t *grown = realloc(words, sizeof(uint32_t) * (size_t)(-nw - 2));
                if (!grown) { nw = -1; break; }
                words = grown;
                nw = tc_emit_func(f, phys, words, -nw - 2, &cp, maxreg, prog, 0, 0, 0, NULL, NULL, NULL);
            }
            printf(";   typev:");
            for (int w = 0; w < nw; w++) printf(" %08x", words[w]);
            printf("  (%d words, %d const slots)\n", nw, cp.nk);
            tc_constpool_free(&cp);
            free(words);
        }
        free(phys);
    }
    tc_ir_program_release(prog);   /* free the per-job lowering arenas */
    int rc = (p.errors || cc.errors) ? 1 : 0;
    tc_check_dispose(&cc);
    tc_sem_ctx_destroy(&sc);
    tc_arena_destroy(&a);
    free(src);
    return rc;
}

/* Codegen thread count: TYPEC_CODEGEN_THREADS if set, else 0 (= auto, decided by tc_codegen_module). */
static int codegen_threads(void) {
    const char *e = getenv("TYPEC_CODEGEN_THREADS");
    return e ? atoi(e) : 0;
}

/* ---- multi-file module loading (first slice: merged whole-program namespace) ------
 * `from X import …` resolves X to a file: `std.…` against the stdlib root (env
 * TYPEC_STDLIB, else the reference checkout's stdlib), anything else against the
 * importer's directory (dots → '/'). All transitively-reachable modules are parsed
 * once (diamonds dedup, cycles are safe) and merged into ONE module — a whole-program
 * namespace (per-import name filtering is a later slice; a cross-module name clash
 * surfaces as a duplicate-symbol diagnostic). */

/* Per-module AST arenas and source buffers outlive the parse, because the AST points into both.
 * They were never released, so the whole AST stayed resident for the process lifetime — free when
 * the process exited straight after emitting, a standing tax now that the same process goes on to
 * RUN the compiled program.
 *
 * Within ONE load, parse_job writes only its OWN entry and registration happens serially once
 * the parallel phase has joined. But the loader is process-global state -- these registries,
 * and g_manifest above -- and typec-dev's conformance runner calls load_program from every pool
 * thread at once (tc_conform.c run_one). Two loads then realloc the same registry under each
 * other (TSan: a heap-use-after-free; glibc: `realloc(): invalid next size` aborting the
 * checker suite, 2026-08-28) and free/reload one manifest. So load_program holds g_loader_lock
 * for its whole body: the registries and the manifest are only touched inside it, and
 * release_module_memory() takes the same lock. typec loads one program per process, so the
 * lock is uncontended there; in the runner it serialises the (small) load phase only -- the
 * per-file check that follows stays parallel. */
static tc_static_mutex g_loader_lock = TC_STATIC_MUTEX_INIT;
static tc_arena **g_mod_arenas; static int g_n_mod_arenas, g_cap_mod_arenas;
static char     **g_mod_srcs;   static int g_n_mod_srcs,   g_cap_mod_srcs;

static void register_mod_arena(tc_arena *ma) {
    if (!ma) return;
    if (g_n_mod_arenas == g_cap_mod_arenas) {
        g_cap_mod_arenas = g_cap_mod_arenas ? g_cap_mod_arenas * 2 : 32;
        g_mod_arenas = (tc_arena **)realloc(g_mod_arenas, sizeof(*g_mod_arenas) * (size_t)g_cap_mod_arenas);
    }
    g_mod_arenas[g_n_mod_arenas++] = ma;
}
static void register_mod_src(char *src) {
    if (!src) return;
    if (g_n_mod_srcs == g_cap_mod_srcs) {
        g_cap_mod_srcs = g_cap_mod_srcs ? g_cap_mod_srcs * 2 : 32;
        g_mod_srcs = (char **)realloc(g_mod_srcs, sizeof(*g_mod_srcs) * (size_t)g_cap_mod_srcs);
    }
    g_mod_srcs[g_n_mod_srcs++] = src;
}
static void release_module_memory(void) {
    tc_static_mutex_lock(&g_loader_lock);
    if (getenv("TYPEC_MEM")) fprintf(stderr, "[mem] releasing %d module arena(s), %d source buffer(s)\n", g_n_mod_arenas, g_n_mod_srcs);
    for (int i = 0; i < g_n_mod_arenas; i++) { tc_arena_destroy(g_mod_arenas[i]); free(g_mod_arenas[i]); }
    free(g_mod_arenas); g_mod_arenas = NULL; g_n_mod_arenas = g_cap_mod_arenas = 0;
    for (int i = 0; i < g_n_mod_srcs; i++) free(g_mod_srcs[i]);
    free(g_mod_srcs); g_mod_srcs = NULL; g_n_mod_srcs = g_cap_mod_srcs = 0;
    tc_static_mutex_unlock(&g_loader_lock);
}

#define TC_MAX_MODULES 128
typedef struct {
    char path[1024]; tc_module *mod;
    char real[2048];                      /* the path every route to this module collapses to */
    tc_arena *arena; char *src;           /* what this module allocated — released after emission */
    const char *ppath;                    /* the interned path every decl of this module carries as src_path */
    char (*ipaths)[1024]; int nipaths;    /* resolved import paths, aligned with the module's import decls ("" = unresolved) */
    int perrors;                          /* this module's parse errors (summed serially) */
    tc_msgbuf msgs;                       /* the job's diagnostics, printed serially after the join */
} tc_mod_entry;

typedef enum { IMP_FOUND, IMP_UNKNOWN, IMP_AMBIGUOUS_PATH, IMP_TEST_DEP, IMP_UNDECLARED } tc_import_status;
static tc_import_status lookup_module(const char *importer, const char *ip, int iplen, char *out, size_t cap, char *other, size_t ocap);

static int mod_index_of(tc_mod_entry *mods, int nmods, const char *path) {
    char real[2048];
    if (!tc_manifest_real_path(path, real, sizeof real)) snprintf(real, sizeof real, "%s", path);
    for (int i = 0; i < nmods; i++) if (strcmp(mods[i].real, real) == 0) return i;
    return -1;
}

static void mod_set_path(tc_mod_entry *e, const char *path) {
    snprintf(e->path, sizeof e->path, "%s", path);
    if (!tc_manifest_real_path(path, e->real, sizeof e->real)) snprintf(e->real, sizeof e->real, "%s", path);
}

/* Bind every import decl to the file it imports from (tc_decl.import_src = that module's interned
 * path), so per-file name resolution can prefer the binding a file actually imported. */
static void bind_import_sources(tc_mod_entry *mods, int nmods) {
    for (int i = 0; i < nmods; i++) {
        tc_module *m = mods[i].mod;
        if (!m) continue;
        for (int d = 0; d < m->ndecls; d++) {
            tc_decl *imp = m->decls[d];
            if (!imp || imp->kind != TC_D_IMPORT || !imp->import_path) continue;
            char f2[1024], other[1024];
            if (lookup_module(mods[i].path, imp->import_path, imp->import_pathlen, f2, sizeof f2, other, sizeof other) != IMP_FOUND) continue;
            int j = mod_index_of(mods, nmods, f2);
            if (j >= 0) imp->import_src = mods[j].ppath;
        }
    }
}

/* TYPEC_STDLIB can point to either the package or an unpacked source tree. */
static void stdlib_source(const char *dir, char *out, size_t cap) {
    tc_manifest m;
    tc_manifest_load_dir(dir, &m);
    snprintf(out, cap, "%s", m.found ? m.source_root : dir);
    tc_manifest_free(&m);
}

/* Where `from std.… import` reads from. $TYPEC_STDLIB wins; otherwise it is found relative to
 * the running binary, so a built or installed tree needs no environment at all. Resolved once, on
 * the loading thread before any parallel parse round (load_program_mt): the static is read from
 * every parse job. (The endgame is embedding it the way builtins/ already is — then this goes away.) */
static const char *typec_stdlib_root(void) {
    static char root[2048];
    if (root[0]) return root;

    const char *env = getenv("TYPEC_STDLIB");
    if (env && env[0]) { stdlib_source(env, root, sizeof root); return root; }

    typev_env_init();
    const char *dir = get_env().exe_dir;
    if (dir) {
        /* installed: <prefix>/bin/typec + <prefix>/stdlib · build tree: build/bin/typec + ./stdlib */
        static const char *rel[] = { "%s/../stdlib", "%s/../../stdlib", "%s/stdlib", NULL };
        for (int i = 0; rel[i]; i++) {
            char probe[2048];
            snprintf(probe, sizeof probe, rel[i], dir);
            stdlib_source(probe, root, sizeof root);
            char idx[2100];
            snprintf(idx, sizeof idx, "%s/io.tc", root);
            FILE *f = fopen(idx, "rb");
            if (f) { fclose(f); return root; }
        }
    }
    stdlib_source("stdlib", root, sizeof root);     /* last resort: relative to the cwd */
    return root;
}

static int path_is_file(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && (st.st_mode & S_IFMT) == S_IFREG;
}

static int path_is_dir(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && (st.st_mode & S_IFMT) == S_IFDIR;
}

/* `rel` under `dir`: the file rel.tc, else the folder rel/index.tc ("" is dir/index.tc). */
static int module_in_dir(const char *dir, const char *rel, char *out, size_t cap) {
    size_t dl = strlen(dir);
    const char *sep = dl == 0 || dir[dl - 1] == '/' ? "" : "/";
    if (rel[0]) {
        snprintf(out, cap, "%s%s%s.tc", dir, sep, rel);
        if (path_is_file(out)) return 1;
        snprintf(out, cap, "%s%s%s/index.tc", dir, sep, rel);
    } else {
        snprintf(out, cap, "%s%sindex.tc", dir, sep);
    }
    return path_is_file(out);
}

typedef struct { char path[1024]; char real[2048]; } tc_module_match;

static void add_match(tc_module_match *ms, int *n, int cap, const char *dir, const char *rel) {
    char f[1024], real[2048];
    if (*n >= cap || !module_in_dir(dir, rel, f, sizeof f)) return;
    if (!tc_manifest_real_path(f, real, sizeof real)) snprintf(real, sizeof real, "%s", f);
    for (int i = 0; i < *n; i++) if (strcmp(ms[i].real, real) == 0) return;
    snprintf(ms[*n].path, sizeof ms[*n].path, "%s", f);
    snprintf(ms[*n].real, sizeof ms[*n].real, "%s", real);
    (*n)++;
}

static const tc_manifest *owning_package(const char *real_importer) {
    if (g_stdlib_real[0] && tc_manifest_path_under(g_stdlib_real, real_importer)) return NULL;
    for (int i = 0; i < g_ndeps; i++)
        if (tc_manifest_path_under(g_deps[i].m.root, real_importer)) return &g_deps[i].m;
    if (g_manifest.found && tc_manifest_path_under(g_manifest.root, real_importer)) return &g_manifest;
    return NULL;
}

static const tc_manifest *find_dependency(const char *key) {
    for (int i = 0; i < g_ndeps; i++) if (strcmp(g_deps[i].key, key) == 0) return &g_deps[i].m;
    return NULL;
}

/* "a.b" into "a/b" */
static void dots_to_slashes(const char *ip, int iplen, char *rel, size_t cap) {
    int n = 0;
    for (int i = 0; i < iplen && n < (int)cap - 1; i++) rel[n++] = ip[i] == '.' ? '/' : ip[i];
    rel[n] = 0;
}

/* The package part of a module path, "scope/name", when the path has two names or more. */
static int package_key(const char *ip, int iplen, char *key, size_t cap, int *rest) {
    int s1 = -1, s2 = -1;
    for (int i = 0; i < iplen; i++)
        if (ip[i] == '.') { if (s1 < 0) s1 = i; else { s2 = i; break; } }
    if (s1 < 0) return 0;
    int plen = s2 < 0 ? iplen : s2;
    if (plen >= (int)cap) return 0;
    memcpy(key, ip, (size_t)plen);
    key[plen] = 0;
    key[s1] = '/';
    *rest = s2 < 0 ? iplen : s2 + 1;
    return 1;
}

/* Every place of spec 2.1.2 that holds the path. Several routes to one file are one match; two
 * files are an ambiguity, whichever place is searched first. */
static tc_import_status lookup_module(const char *importer, const char *ip, int iplen, char *out, size_t cap, char *other, size_t ocap) {
    char rel[512];
    tc_module_match ms[5]; int n = 0, undeclared = 0;
    if (iplen == 3 && memcmp(ip, "std", 3) == 0) {
        add_match(ms, &n, 5, typec_stdlib_root(), "");
    } else if (iplen > 4 && memcmp(ip, "std.", 4) == 0) {
        dots_to_slashes(ip + 4, iplen - 4, rel, sizeof rel);
        add_match(ms, &n, 5, typec_stdlib_root(), rel);
    } else {
        char real[2048];
        if (!tc_manifest_real_path(importer, real, sizeof real)) snprintf(real, sizeof real, "%s", importer);
        const tc_manifest *own = owning_package(real);
        char key[256]; int rest = 0;
        int haskey = package_key(ip, iplen, key, sizeof key, &rest);
        int is_test = own && tc_manifest_is_test_file(own, importer);
        if (own && haskey && !is_test && tc_manifest_is_testonly_dep(own, key, (int)strlen(key)))
            return IMP_TEST_DEP;
        dots_to_slashes(ip, iplen, rel, sizeof rel);
        char dir[1024];
        int dl = (int)strlen(importer);
        while (dl > 0 && importer[dl - 1] != '/' && importer[dl - 1] != '\\') dl--;
        snprintf(dir, sizeof dir, "%.*s", dl, importer);
        add_match(ms, &n, 5, dir, rel);
        if (own) {
            if (is_test) add_match(ms, &n, 5, own->test_dir, rel);
            add_match(ms, &n, 5, own->source_root, rel);
            size_t nl = strlen(own->name);
            if (nl && (int)nl <= iplen && (ip[nl] == '.' || (int)nl == iplen)) {
                int same = 1;
                for (size_t i = 0; i < nl && same; i++) same = ip[i] == (own->name[i] == '/' ? '.' : own->name[i]);
                if (same) {
                    int skip = (int)nl == iplen ? iplen : (int)nl + 1;
                    dots_to_slashes(ip + skip, iplen - skip, rel, sizeof rel);
                    add_match(ms, &n, 5, own->source_root, rel);
                }
            }
            if (haskey && tc_manifest_declares(own, key)) {
                const tc_manifest *dep = find_dependency(key);
                if (dep) {
                    dots_to_slashes(ip + rest, iplen - rest, rel, sizeof rel);
                    add_match(ms, &n, 5, dep->source_root, rel);
                }
            } else if (haskey) {
                char dir2[2400];
                snprintf(dir2, sizeof dir2, "%s/%s", g_manifest.deps_root, key);
                undeclared = path_is_dir(dir2);
            }
        }
    }
    if (n == 0) return undeclared ? IMP_UNDECLARED : IMP_UNKNOWN;
    snprintf(out, cap, "%s", ms[0].path);
    if (n == 1) return IMP_FOUND;
    snprintf(other, ocap, "%s", ms[1].path);
    return IMP_AMBIGUOUS_PATH;
}

/* A folder that holds both name.tc and name/index.tc, reported on both files. */
static int report_ambiguous_module(const char *file, const char *folder_index, const load_sink *sink) {
    load_report(sink, file, 1, TC_RULE_IMPORT_AMBIGUOUS_MODULE, "this file and '%s' are the same module", folder_index);
    load_report(sink, folder_index, 1, TC_RULE_IMPORT_AMBIGUOUS_MODULE, "this file and '%s' are the same module", file);
    return 2;
}

/* Reports an import the lookup failed on, and a file without a project whose folder module
 * shares its name (a project finds those by its folder scan). Returns the error count. */
static int report_import(const char *importer, const tc_decl *d, tc_import_status st, const char *found, const char *other, const load_sink *sink) {
    int n = d->import_pathlen; const char *ip = d->import_path;
    switch (st) {
    case IMP_FOUND: {
        char real[2048];
        size_t fl = strlen(found);
        if (fl <= 3 || !tc_manifest_real_path(importer, real, sizeof real) || owning_package(real) ||
            (g_stdlib_real[0] && tc_manifest_path_under(g_stdlib_real, real)))
            return 0;
        char idx[1100];
        snprintf(idx, sizeof idx, "%.*s/index.tc", (int)(fl - 3), found);
        return path_is_file(idx) ? report_ambiguous_module(found, idx, sink) : 0;
    }
    case IMP_UNKNOWN:
        load_report(sink, importer, d->line, TC_RULE_IMPORT_UNKNOWN_MODULE, "cannot resolve module '%.*s'", n, ip);
        return 1;
    case IMP_AMBIGUOUS_PATH:
        load_report(sink, importer, d->line, TC_RULE_IMPORT_AMBIGUOUS_PATH, "module '%.*s' names both '%s' and '%s'", n, ip, found, other);
        return 1;
    case IMP_UNDECLARED: {
        char key[256]; int rest = 0;
        if (!package_key(ip, n, key, sizeof key, &rest)) key[0] = 0;
        load_report(sink, importer, d->line, TC_RULE_IMPORT_UNDECLARED_DEPENDENCY, "package '%s' is not declared in module.json", key);
        return 1;
    }
    case IMP_TEST_DEP: {
        char key[256]; int rest = 0;
        if (!package_key(ip, n, key, sizeof key, &rest)) key[0] = 0;
        load_report(sink, importer, d->line, TC_RULE_IMPORT_TEST_DEPENDENCY,
                    "'%s' is a test dependency and cannot be imported from a source file - "
                    "move this import into the test folder, or promote it from 'testDependencies' to "
                    "'dependencies' in module.json", key);
        return 1;
    }
    }
    return 0;
}

static void scan_folder(const char *dir, const tc_manifest *m, int depth, int *errors);

static void scan_entry(const char *dir, const char *name, const tc_manifest *m, int depth, int *errors) {
    if (name[0] == '.' || !tc_manifest_is_identifier(name, strlen(name))) return;
    char sub[2048];
    snprintf(sub, sizeof sub, "%s/%s", dir, name);
    if (!path_is_dir(sub) || strcmp(sub, m->deps_root) == 0) return;
    char file[2100], idx[2100];
    snprintf(file, sizeof file, "%s.tc", sub);
    snprintf(idx, sizeof idx, "%s/index.tc", sub);
    if (path_is_file(file) && path_is_file(idx)) *errors += report_ambiguous_module(file, idx, NULL);
    scan_folder(sub, m, depth + 1, errors);
}

#if defined(_WIN32)
static void scan_folder(const char *dir, const tc_manifest *m, int depth, int *errors) {
    if (depth > 32) return;
    char pattern[2100];
    snprintf(pattern, sizeof pattern, "%s\\*", dir);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do { scan_entry(dir, fd.cFileName, m, depth, errors); } while (FindNextFileA(h, &fd));
    FindClose(h);
}
#else
static void scan_folder(const char *dir, const tc_manifest *m, int depth, int *errors) {
    if (depth > 32) return;
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) scan_entry(dir, e->d_name, m, depth, errors);
    closedir(d);
}
#endif

static void check_package_name(const tc_manifest *m, int *errors) {
    if (!tc_manifest_name_valid(m)) {
        fprintf(stderr, "%s/module.json:1: each part of the package name '%s' must be an identifier\n", m->root, m->name);
        (*errors)++;
    }
    if (strncmp(m->name, "std/", 4) == 0 || strcmp(m->name, "std") == 0) {
        char json[2100];
        snprintf(json, sizeof json, "%s/module.json", m->root);
        load_report(NULL, json, 1, TC_RULE_MODULE_RESERVED_STD, "the package scope 'std' is reserved");
        (*errors)++;
    }
}

/* What a project's manifest and folders must satisfy whether or not an import touches them. */
static void check_project(const tc_manifest *m, int *errors) {
    /* Only the active standard library may run its own tests as package std. */
    if (strcmp(m->name, "std") || !g_stdlib_real[0] || strcmp(m->source_root, g_stdlib_real))
        check_package_name(m, errors);
    char p[2100];
    snprintf(p, sizeof p, "%s/std.tc", m->source_root);
    if (path_is_file(p)) { load_report(NULL, p, 1, TC_RULE_MODULE_RESERVED_STD, "the module name 'std' is reserved"); (*errors)++; }
    snprintf(p, sizeof p, "%s/std", m->source_root);
    if (path_is_dir(p))  { load_report(NULL, p, 1, TC_RULE_MODULE_RESERVED_STD, "the folder name 'std' is reserved"); (*errors)++; }
    scan_folder(m->source_root, m, 0, errors);
    if (m->test_dir[0] && !tc_manifest_path_under(m->source_root, m->test_dir)) scan_folder(m->test_dir, m, 0, errors);
}

static void add_dependency(const char *key) {
    if (find_dependency(key)) return;
    char dir[2400], real[2048];
    snprintf(dir, sizeof dir, "%s/%s", g_manifest.deps_root, key);
    if (!tc_manifest_real_path(dir, real, sizeof real) || !path_is_dir(real)) return;
    if (g_ndeps == g_cap_deps) {
        g_cap_deps = g_cap_deps ? g_cap_deps * 2 : 8;
        g_deps = (tc_dependency *)realloc(g_deps, sizeof(*g_deps) * (size_t)g_cap_deps);
    }
    tc_dependency *d = &g_deps[g_ndeps];
    snprintf(d->key, sizeof d->key, "%s", key);
    if (tc_manifest_load_dir(real, &d->m)) g_ndeps++;
}

static void free_dependencies(void) {
    for (int i = 0; i < g_ndeps; i++) tc_manifest_free(&g_deps[i].m);
    free(g_deps);
    g_deps = NULL; g_ndeps = g_cap_deps = 0;
}

/* The project's packages, then what each of them declares. Only a package's own `dependencies`
 * reach further: its test dependencies serve its own tests. */
static void load_dependencies(void) {
    for (int i = 0; i < g_manifest.ndeps; i++) add_dependency(g_manifest.deps[i]);
    for (int i = 0; i < g_manifest.ntestdeps; i++) add_dependency(g_manifest.testdeps[i]);
    for (int i = 0; i < g_ndeps; i++) {
        int nd = g_deps[i].m.ndeps;
        for (int k = 0; k < nd; k++) {
            char key[256];
            snprintf(key, sizeof key, "%s", g_deps[i].m.deps[k]);
            add_dependency(key);
        }
    }
}

static void load_project(tc_arena *a, const char *path, int *errors) {
    g_project_arena = a;
    memset(&g_project, 0, sizeof g_project);
    tc_manifest_free(&g_manifest);
    memset(&g_manifest, 0, sizeof g_manifest);
    free_dependencies();
    if (!tc_manifest_real_path(typec_stdlib_root(), g_stdlib_real, sizeof g_stdlib_real)) g_stdlib_real[0] = 0;
    char real[2048];
    if (tc_manifest_real_path(path, real, sizeof real) && g_stdlib_real[0] && tc_manifest_path_under(g_stdlib_real, real)) return;
    tc_manifest_load(path, &g_manifest);
    if (!g_manifest.found) return;
    check_project(&g_manifest, errors);
    load_dependencies();
    for (int i = 0; i < g_ndeps; i++) check_package_name(&g_deps[i].m, errors);
}

static void stamp_src(tc_decl *d, const char *ppath) {
    if (!d) return;
    d->src_path = ppath;
    for (int i = 0; i < d->nsubdecls; i++) stamp_src(d->subdecls[i], ppath);
}

static void load_module_rec(tc_arena *a, const char *path, tc_mod_entry *mods, int *nmods, int *errors) {
    if (mod_index_of(mods, *nmods, path) >= 0) return;    /* loaded / in-progress (cycles safe) */
    if (*nmods >= TC_MAX_MODULES) { fprintf(stderr, "typec: module limit (%d) exceeded\n", TC_MAX_MODULES); (*errors)++; return; }
    int self = (*nmods)++;
    mod_set_path(&mods[self], path);
    mods[self].mod = NULL;
    size_t len = 0;
    char *src = read_file(path, &len);                    /* the AST points into this */
    register_mod_src(src);                                /* serial path — released after emission */
    if (!src) { fprintf(stderr, "typec: cannot read module '%s'\n", path); (*errors)++; return; }
    const char *ppath = tc_arena_strndup(a, path, strlen(path));   /* outlives the mods array */
    mods[self].ppath = ppath;
    tc_parser p; tc_parser_init(&p, a, ppath, src, len);
    p.quiet = 1;
    tc_module *m = tc_parse_module(&p);
    *errors += p.errors;
    for (int i = 0; i < m->ndiags; i++) load_print(NULL, &m->diags[i]);
    load_sink sink = { a, m, NULL };
    for (int i = 0; i < m->ndecls; i++) stamp_src(m->decls[i], ppath);
    for (int i = 0; i < m->ndecls; i++) {
        tc_decl *d = m->decls[i];
        if (!d || d->kind != TC_D_IMPORT || !d->import_path) continue;
        char f2[1024], other[1024];
        tc_import_status st = lookup_module(path, d->import_path, d->import_pathlen, f2, sizeof f2, other, sizeof other);
        *errors += report_import(path, d, st, f2, other, &sink);
        if (st == IMP_FOUND) load_module_rec(a, f2, mods, nmods, errors);
        else d->import_failed = 1;
    }
    mods[self].mod = m;
}

/* ---- parallel module loading -------------------------------------------
 * BFS rounds: each round parses the current frontier of undiscovered files in
 * parallel (one job per file, its own arena — ASTs live for the compilation),
 * then serially resolves each new module's imports into the next frontier.
 * The merged decl order comes from merge_program, the same for both loaders, so
 * diagnostics and emitted bytecode are byte-identical. */
typedef struct { tc_mod_entry *mods; int base; } parse_par;

static void parse_job(void *vp, int k) {
    parse_par *pp = (parse_par *)vp;
    tc_mod_entry *ent = &pp->mods[pp->base + k];
    ent->mod = NULL; ent->perrors = 0; ent->ipaths = NULL; ent->nipaths = 0;
    ent->msgs.s = NULL; ent->msgs.len = ent->msgs.cap = 0;
    size_t len = 0;
    char *src = read_file(ent->path, &len);               /* the AST points into this */
    ent->src = src;                                       /* own entry only — released after emission */
    if (!src) { msg_out(&ent->msgs, "typec: cannot read module '%s'\n", ent->path); ent->perrors = 1; return; }
    tc_arena *ma = (tc_arena *)malloc(sizeof(tc_arena)); tc_arena_init(ma, 0);   /* per-module AST arena */
    ent->arena = ma;                                     /* own entry only — no race, no lock */
    const char *ppath = tc_arena_strndup(ma, ent->path, strlen(ent->path));
    ent->ppath = ppath;
    tc_parser p; tc_parser_init(&p, ma, ppath, src, len);
    p.quiet = 1;
    tc_module *m = tc_parse_module(&p);
    ent->perrors = p.errors;
    for (int i = 0; i < m->ndiags; i++) load_print(&ent->msgs, &m->diags[i]);
    load_sink sink = { ma, m, &ent->msgs };
    int nimp = 0;
    for (int i = 0; i < m->ndecls; i++) {
        stamp_src(m->decls[i], ppath);
        if (m->decls[i] && m->decls[i]->kind == TC_D_IMPORT && m->decls[i]->import_path) nimp++;
    }
    if (nimp > 0) {
        ent->ipaths = (char (*)[1024])tc_arena_alloc(ma, sizeof(char[1024]) * (size_t)nimp);
        int j = 0;
        for (int i = 0; i < m->ndecls; i++) {
            tc_decl *d = m->decls[i];
            if (!d || d->kind != TC_D_IMPORT || !d->import_path) continue;
            char other[1024];
            tc_import_status st = lookup_module(ent->path, d->import_path, d->import_pathlen, ent->ipaths[j], 1024, other, sizeof other);
            ent->perrors += report_import(ent->path, d, st, ent->ipaths[j], other, &sink);
            if (st != IMP_FOUND) { ent->ipaths[j][0] = '\0'; d->import_failed = 1; }
            j++;
        }
        ent->nipaths = nimp;
    }
    ent->mod = m;
}

/* The merged program puts every module after the modules it imports (DFS post-order over the
 * resolved imports, the root last): a module's globals then initialize after its dependencies'
 * (spec 2.4.2). Both loaders merge through here, so serial and parallel builds agree. A cycle is
 * cut where it closes; the order inside one is the visit order. */
static void mod_postorder(tc_mod_entry *mods, int nmods, int cur, int *order, int *norder, unsigned char *seen) {
    if (cur < 0 || seen[cur]) return;
    seen[cur] = 1;
    tc_module *m = mods[cur].mod;
    if (m) for (int d = 0; d < m->ndecls; d++) {
        tc_decl *imp = m->decls[d];
        if (!imp || imp->kind != TC_D_IMPORT || !imp->import_src) continue;
        for (int j = 0; j < nmods; j++)
            if (mods[j].ppath == imp->import_src) { mod_postorder(mods, nmods, j, order, norder, seen); break; }
    }
    order[(*norder)++] = cur;
}

static tc_module *merge_program(tc_arena *a, tc_mod_entry *mods, int nmods) {
    if (nmods == 1) return mods[0].mod;
    int *order = (int *)malloc(sizeof(int) * (size_t)nmods), norder = 0;
    unsigned char *seen = (unsigned char *)calloc((size_t)nmods, 1);
    mod_postorder(mods, nmods, 0, order, &norder, seen);
    for (int i = 0; i < nmods; i++) if (!seen[i]) order[norder++] = i;   /* a module reachable only through an unresolved import */
    int total = 0, topaques = 0;
    for (int i = 0; i < norder; i++) if (mods[order[i]].mod) { total += mods[order[i]].mod->ndecls; topaques += mods[order[i]].mod->nopaques; }
    tc_module *merged = (tc_module *)tc_arena_alloc(a, sizeof(tc_module));
    memset(merged, 0, sizeof *merged);
    merged->decls = (tc_decl **)tc_arena_alloc(a, sizeof(tc_decl *) * (size_t)(total > 0 ? total : 1));
    merged->ndecls = 0;
    merged->diags = NULL; merged->ndiags = 0;
    for (int i = 0; i < norder; i++)
        if (mods[order[i]].mod) for (int j = 0; j < mods[order[i]].mod->ndecls; j++) merged->decls[merged->ndecls++] = mods[order[i]].mod->decls[j];
    if (topaques) {
        merged->opaques = (tc_type **)tc_arena_alloc(a, sizeof(tc_type *) * (size_t)topaques);
        for (int i = 0; i < norder; i++)
            if (mods[order[i]].mod) for (int j = 0; j < mods[order[i]].mod->nopaques; j++) merged->opaques[merged->nopaques++] = mods[order[i]].mod->opaques[j];
    }
    for (int i = 0; i < nmods; i++)
        if (mods[i].mod) for (int j = 0; j < mods[i].mod->ndiags; j++) tc_module_add_diag(a, merged, &mods[i].mod->diags[j]);
    free(order); free(seen);
    return merged;
}

/* The module the standard library root holds at `rel`, when the program loaded it. */
static tc_mod_entry *std_module(tc_mod_entry *mods, int nmods, const char *rel) {
    char path[2100], real[2048];
    snprintf(path, sizeof path, "%s/%s", typec_stdlib_root(), rel);
    if (!tc_manifest_real_path(path, real, sizeof real)) return NULL;
    for (int i = 0; i < nmods; i++)
        if (mods[i].mod && strcmp(mods[i].real, real) == 0) return &mods[i];
    return NULL;
}

static tc_decl *std_mark_decl(tc_mod_entry *e, tc_decl_kind kind, const char *name, tc_std_mark mark) {
    int len = (int)strlen(name);
    for (int i = 0; e && i < e->mod->ndecls; i++) {
        tc_decl *d = e->mod->decls[i];
        if (!d || d->kind != kind || d->parent_ns || d->namelen != len || memcmp(d->name, name, (size_t)len) != 0) continue;
        d->std_mark = mark;
        return d;
    }
    return NULL;
}

/* The program, carrying the project's own findings next to its modules'. */
static tc_module *finish_program(tc_arena *a, tc_mod_entry *mods, int nmods) {
    tc_module *result = merge_program(a, mods, nmods);
    if (result) {
        tc_mod_entry *shared = std_module(mods, nmods, "concurrent/shared.tc");
        tc_mod_entry *prim = std_module(mods, nmods, "concurrent/primitives.tc");
        if (shared) result->std_shared_src = shared->ppath;
        std_mark_decl(shared, TC_D_TYPE, "Shared", TC_STD_SHARED);
        std_mark_decl(shared, TC_D_FN, "__sharedSpawn", TC_STD_SHARED_SPAWN);
        result->std_chan_status = std_mark_decl(prim, TC_D_TYPE, "ChannelStatus", TC_STD_CHAN_STATUS);
        result->std_proc_status = std_mark_decl(prim, TC_D_TYPE, "ProcessStatus", TC_STD_PROC_STATUS);
    }
    for (int i = 0; result && i < g_project.ndiags; i++) tc_module_add_diag(a, result, &g_project.diags[i]);
    return result;
}

static tc_module *load_program_mt(tc_arena *a, const char *path, int *errors, int *out_nfiles, int nthreads) {
    load_project(a, path, errors);                        /* serial: parse_job reads the stdlib root and the manifest from every thread */
    tc_mod_entry *mods = (tc_mod_entry *)calloc(TC_MAX_MODULES, sizeof(tc_mod_entry));
    int nmods = 0;
    mod_set_path(&mods[nmods++], path);
    int base = 0;
    while (base < nmods) {                                /* one BFS round: parse [base, nmods) in parallel */
        int cnt = nmods - base;
        parse_par pp = { mods, base };
        tc_pool_parallel_for(nthreads, cnt, parse_job, &pp);
        for (int i = 0; i < nmods; i++) {              /* joined — safe to collect serially */
            register_mod_arena(mods[i].arena); mods[i].arena = NULL;
            register_mod_src(mods[i].src);     mods[i].src   = NULL;
        }
        int prev_end = nmods;
        for (int i = base; i < prev_end; i++) {           /* serial: print the jobs' messages in frontier order, collect errors, expand the frontier */
            if (mods[i].msgs.s) { fputs(mods[i].msgs.s, stderr); free(mods[i].msgs.s); mods[i].msgs.s = NULL; }
            *errors += mods[i].perrors;
            for (int j = 0; j < mods[i].nipaths; j++) {
                if (!mods[i].ipaths[j][0]) continue;
                if (mod_index_of(mods, nmods, mods[i].ipaths[j]) >= 0) continue;
                if (nmods >= TC_MAX_MODULES) { fprintf(stderr, "typec: module limit (%d) exceeded\n", TC_MAX_MODULES); (*errors)++; continue; }
                mod_set_path(&mods[nmods++], mods[i].ipaths[j]);
            }
        }
        base = prev_end;
    }
    bind_import_sources(mods, nmods);
    if (out_nfiles) *out_nfiles = nmods;
    tc_module *result = finish_program(a, mods, nmods);
    free(mods);
    return result;
}

/* Load the root file + every import; a single import-free file passes through untouched. */
static tc_module *load_program_n(tc_arena *a, const char *path, int *errors, int *out_nfiles, int nthreads) {
    if (nthreads > 1) return load_program_mt(a, path, errors, out_nfiles, nthreads);
    load_project(a, path, errors);
    tc_mod_entry *mods = (tc_mod_entry *)calloc(TC_MAX_MODULES, sizeof(tc_mod_entry));
    int nmods = 0;
    load_module_rec(a, path, mods, &nmods, errors);
    bind_import_sources(mods, nmods);
    if (out_nfiles) *out_nfiles = nmods;
    tc_module *result = finish_program(a, mods, nmods);
    free(mods);
    return result;
}

static tc_module *load_program_unlocked(tc_arena *a, const char *path, int *errors, int *out_nfiles) {
    return load_program_n(a, path, errors, out_nfiles, check_nthreads());
}

/* The one entry point: the whole load -- manifest, parallel parse, registration -- runs under
 * g_loader_lock (see the registries above for why). */
tc_module *load_program(tc_arena *a, const char *path, int *errors, int *out_nfiles) {
    tc_static_mutex_lock(&g_loader_lock);
    tc_module *m = load_program_unlocked(a, path, errors, out_nfiles);
    tc_static_mutex_unlock(&g_loader_lock);
    return m;
}

/* The conformance runner's load: the same work, reported in the module's records only. */
tc_module *load_program_quiet(tc_arena *a, const char *path, int *errors, int *out_nfiles) {
    tc_static_mutex_lock(&g_loader_lock);
    g_load_quiet = 1;
    tc_module *m = load_program_unlocked(a, path, errors, out_nfiles);
    g_load_quiet = 0;
    tc_static_mutex_unlock(&g_loader_lock);
    return m;
}

/* Parse → check → lower(nthreads) → the VM-ready tv_loaded_program, built directly (no byte
 * round trip). On success *out_prog is the structure the caller frees with tv_program_free.
 * Returns 0 on success; *out_nfuncs (if non-NULL) gets the function count. `quiet` suppresses
 * chatter.
 *
 * Everything the compiler allocated is gone by the time this returns — the arena is destroyed
 * and tc_pool joins its workers inside each parallel_for — so the VM starts in a process that
 * holds nothing but the loaded program. */
typedef enum tc_compile_phase {
    TC_COMPILE_SUCCESS, TC_COMPILE_CHECK, TC_COMPILE_CODEGEN, TC_COMPILE_IMAGE
} tc_compile_phase;
typedef struct tc_compile_report {
    tc_compile_phase phase;
    int nfiles, errors;
} tc_compile_report;

typedef enum { TC_COMPILE_NORMAL, TC_COMPILE_SUITE, TC_COMPILE_NO_ANALYSIS, TC_COMPILE_NO_SPAWN_PROOFS } tc_compile_mode;

enum { SPAWN_MODULE = 1, SPAWN_DEPS = 2, SPAWN_ALL = SPAWN_MODULE | SPAWN_DEPS };
static int spawn_override = -1;

int cli_spawn_notes(const char *scope) {
    if (!strcmp(scope, "none")) spawn_override = 0;
    else if (!strcmp(scope, "module")) spawn_override = SPAWN_MODULE;
    else if (!strcmp(scope, "dependencies")) spawn_override = SPAWN_DEPS;
    else if (!strcmp(scope, "all")) spawn_override = SPAWN_ALL;
    else return 0;
    return 1;
}

typedef struct {
    int scope, nroots;
    const char **roots;
} spawn_settings;

static spawn_settings spawn_settings_for(tc_arena *a, const char *path) {
    spawn_settings s = {0};
    s.scope = spawn_override >= 0 ? spawn_override :
        ((!g_manifest.found || g_manifest.spawn_sharing ? SPAWN_MODULE : 0) |
         (g_manifest.found && g_manifest.dependency_spawn_sharing ? SPAWN_DEPS : 0));
    if (s.scope == 0 || s.scope == SPAWN_ALL) return s;
    s.roots = tc_arena_alloc(a, (size_t)(g_ndeps + 1) * sizeof *s.roots);
    char real[2048];
    if (g_stdlib_real[0] && !(tc_manifest_real_path(path, real, sizeof real) && tc_manifest_path_under(g_stdlib_real, real)))
        s.roots[s.nroots++] = tc_arena_strndup(a, g_stdlib_real, strlen(g_stdlib_real));
    for (int i = 0; i < g_ndeps; i++) {
        const char *root = g_deps[i].m.root;
        s.roots[s.nroots++] = tc_arena_strndup(a, root, strlen(root));
    }
    return s;
}

static int spawn_note_enabled(const spawn_settings *s, const char *file) {
    char real[2048];
    if (s->nroots && tc_manifest_real_path(file, real, sizeof real)) {
        for (int i = 0; i < s->nroots; i++)
            if (tc_manifest_path_under(s->roots[i], real)) return s->scope & SPAWN_DEPS;
    }
    return s->scope & SPAWN_MODULE;
}

static int compare_spawn_notes(const void *left, const void *right) {
    const tc_spawn_site *a = *(const tc_spawn_site *const *)left;
    const tc_spawn_site *b = *(const tc_spawn_site *const *)right;
    int order = strcmp(a->file, b->file);
    if (order) return order;
    if (a->line != b->line) return a->line < b->line ? -1 : 1;
    if (a->col != b->col) return a->col < b->col ? -1 : 1;
    return strcmp(a->note, b->note);
}

static void print_spawn_notes(const tc_ir_program *prog, const spawn_settings *settings) {
    size_t count = 0;
    for (tc_spawn_site *s = *prog->spawn_notes; s; s = s->next) count++;
    if (!count) return;
    const tc_spawn_site **sites = tc_arena_alloc(prog->arena, count * sizeof *sites);
    size_t at = 0;
    for (tc_spawn_site *s = *prog->spawn_notes; s; s = s->next) sites[at++] = s;
    if (count > 1) qsort(sites, count, sizeof *sites, compare_spawn_notes);
    int enabled = 0;
    for (size_t i = 0; i < count; i++) {
        const tc_spawn_site *site = sites[i];
        if (!i || strcmp(sites[i - 1]->file, site->file))
            enabled = spawn_note_enabled(settings, site->file);
        else if (sites[i - 1]->line == site->line && sites[i - 1]->col == site->col) continue;
        if (enabled)
            fprintf(stderr, "%s:%u:%u: %s: note: %s\n", site->file, site->line, site->col,
                    tc_rule_code(TC_RULE_CONCURRENCY_SPAWN_SHARING), site->note);
    }
}

static int compile_core(const char *path, tv_loaded_program **out_prog,
                        int quiet, int *out_nfuncs, int nthreads, tc_compile_mode mode, tc_compile_report *report) {
    if (report) *report = (tc_compile_report){ TC_COMPILE_CHECK, 0, 0 };
    tc_arena a; tc_arena_init(&a, 0);
    int perrors = 0, nfiles = 0;
    spawn_settings notes = {0};
    tc_static_mutex_lock(&g_loader_lock);
    tc_module *m = load_program_unlocked(&a, path, &perrors, &nfiles);
    if (!quiet && m && !perrors) notes = spawn_settings_for(&a, path);
    tc_static_mutex_unlock(&g_loader_lock);
    if (!m) { tc_arena_destroy(&a); return 1; }
    int has_main = 0;
    for (int i = 0; !perrors && i < m->ndecls; i++) {
        tc_decl *d = m->decls[i];
        if (d && d->kind == TC_D_FN && d->namelen == 4 && !memcmp(d->name, "main", 4)
            && d->src_path && !strcmp(d->src_path, path)) {
            has_main = 1;
            break;
        }
    }
    if (mode == TC_COMPILE_SUITE && !perrors && !has_main) {
        fprintf(stderr, "%s: test suite must define fn main()\n", path);
        tc_arena_destroy(&a);
        release_module_memory();
        return 1;
    }
    if (report) report->nfiles = nfiles;
    if (!quiet && nfiles > 1) fprintf(stderr, "typec: %d modules\n", nfiles);
    tc_sem_ctx sc; tc_sem_ctx_init(&sc, &a);
    tc_scope *g = tc_resolve_module(&a, m);
    /* A failing build must SAY WHY: print each diagnostic (file:line:col + code + message)
     * exactly like `typec check` does, instead of only a bare count. Harness callers pass
     * quiet=1 and stay silent as before. */
    tc_check cc; tc_check_init(&cc, &sc, g, path);
    cc.no_analysis = mode == TC_COMPILE_NO_ANALYSIS;
    tc_check_module(&cc, m);
    int nchecked = cc.ndiags;
    if (!quiet) tc_check_print_diags(&cc, 0, stderr);
    int rc = 1;
    struct { int errors; } p = { perrors };                     /* keep the existing error-report shape */
    if (!p.errors && cc.errors == 0 && !has_main) {
        if (!quiet)
            fprintf(stderr, "%s:1:1: %s: the entry file declares no 'main' function\n",
                    path, tc_rule_code(TC_RULE_MAIN_MISSING));
        if (report) { report->phase = TC_COMPILE_CHECK; report->errors = 1; }
    } else if (!p.errors && cc.errors == 0) {
        tc_ir_program *prog = tc_codegen_module(&a, m, &cc, nthreads);
        int cgerrs = 0;                /* per-function counts (race-free under parallel lowering), summed here */
        for (int i = 0; i < prog->nfuncs; i++) cgerrs += prog->funcs[i]->errors;
        if (!quiet) tc_check_print_diags(&cc, nchecked, stderr);   /* the checker calls lowering made */
        if (cgerrs > 0 || cc.errors > 0) {
            if (report) { report->phase = TC_COMPILE_CODEGEN; report->errors = cgerrs + cc.errors; }
            if (!quiet) fprintf(stderr, "typec: %d codegen error(s); not emitting\n", cgerrs + cc.errors);
        } else {
            /* Build the VM-ready structure directly — no byte round trip. */
            prog->no_spawn_proofs = mode == TC_COMPILE_NO_SPAWN_PROOFS;
            tc_spawn_site *head = NULL;
            prog->spawn_notes = notes.scope ? &head : NULL;
            rc = tc_tvbc_build_program(prog, out_prog);
            if (!rc && prog->spawn_notes) print_spawn_notes(prog, &notes);
            if (report) report->phase = rc == 0 ? TC_COMPILE_SUCCESS : TC_COMPILE_IMAGE;
            if (out_nfuncs) *out_nfuncs = prog->nfuncs;
            if (rc != 0 && !quiet) fprintf(stderr, "typec: failed to build the program image\n");
        }
        tc_ir_program_release(prog);   /* free the per-job lowering arenas */
    } else if (!quiet) fprintf(stderr, "typec: %d parse + %d check error(s); not emitting\n", p.errors, cc.errors);
    tc_check_dispose(&cc);
    tc_sem_ctx_destroy(&sc);
    tc_arena_destroy(&a);
    release_module_memory();     /* the image is built; nothing reads the AST again */
    return rc;
}

static int compile_to_tvbc_n(const char *path, const char *out, int quiet, int *out_nfuncs, int nthreads, tc_compile_mode mode) {
    tv_loaded_program *prog = NULL;
    int rc = compile_core(path, &prog, quiet, out_nfuncs, nthreads, mode, NULL);
    if (rc != 0) return rc;
    /* Producing a .tvbc is a separate serialization of the structure (Goal 3). */
    unsigned char *bytes = NULL; size_t n = 0;
    rc = tv_serialize_program(prog, &bytes, &n);
    if (rc == 0) {
        FILE *fp = fopen(out, "wb");
        if (!fp) { if (!quiet) fprintf(stderr, "typec: cannot open '%s' for writing\n", out); rc = 1; }
        else { size_t w = fwrite(bytes, 1, n, fp); fclose(fp); if (w != n) rc = 2; }
    } else if (!quiet) fprintf(stderr, "typec: failed to serialize the bytecode image\n");
    free(bytes);
    tv_program_free(prog);
    return rc;
}

static int compile_to_tvbc(const char *path, const char *out, int quiet, int *out_nfuncs) {
    return compile_to_tvbc_n(path, out, quiet, out_nfuncs, codegen_threads(), TC_COMPILE_NORMAL);
}

typedef struct tc_compile_expect {
    char code[24];
    unsigned line;
} tc_compile_expect;

/* 0 means absent, -1 malformed, 1 a complete first-line expectation. */
static int parse_compile_expect(const char *src, tc_compile_expect *expect) {
    const char *tag = "//@compile-error";
    const char *p = strstr(src, tag);
    if (!p) return 0;
    if (p != src || strstr(src, "//@exit") || strstr(src, "//@check-error") ||
        strstr(p + strlen(tag), tag)) return -1;
    p += strlen(tag);
    if (*p != ' ' && *p != '\t') return -1;
    while (*p == ' ' || *p == '\t') p++;
    const char *code = p;
    if (strncmp(p, "TCE", 3) != 0) return -1;
    p += 3;
    const char *digits = p;
    while (*p >= '0' && *p <= '9') p++;
    size_t len = (size_t)(p - code);
    if (p == digits || len >= sizeof expect->code || (*p != ' ' && *p != '\t')) return -1;
    memcpy(expect->code, code, len); expect->code[len] = 0;
    if (strcmp(expect->code, "TCE900") == 0) return -1;
    while (*p == ' ' || *p == '\t') p++;
    unsigned line = 0;
    digits = p;
    while (*p >= '0' && *p <= '9') {
        unsigned digit = (unsigned)(*p++ - '0');
        if (line > (UINT_MAX - digit) / 10) return -1;
        line = line * 10 + digit;
    }
    if (p == digits || line == 0) return -1;
    while (*p == ' ' || *p == '\t') p++;
    if (*p == '\r') p++;
    if (*p != '\n' && *p != 0) return -1;
    expect->line = line;
    return 1;
}

/* Child-only probe: phase comes from the pipeline, never from diagnostic wording. */
int cmd_compile_error_probe(const char *path, int nthreads) {
    tc_compile_report report;
    tv_loaded_program *prog = NULL;
    (void)compile_core(path, &prog, 1, NULL, nthreads, TC_COMPILE_NORMAL, &report);
    if (prog) tv_program_free(prog);
    printf("compile-probe %d %d %d\n", report.phase, report.nfiles, report.errors);
    return 0;
}

static int expect_diagnostic_line(const char *line, const tc_compile_expect *expect) {
    size_t code_len = strlen(expect->code);
    if (strncmp(line, expect->code, code_len) != 0 || line[code_len] != ':') return 0;
    const char *location = NULL, *p = line;
    while ((p = strstr(p, " (line ")) != NULL) { location = p; p++; }
    if (!location) return 0;
    p = location + 7;
    unsigned value = 0;
    const char *digits = p;
    while (*p >= '0' && *p <= '9') {
        unsigned digit = (unsigned)(*p++ - '0');
        if (value > (UINT_MAX - digit) / 10) return 0;
        value = value * 10 + digit;
    }
    if (p == digits || value != expect->line || *p++ != ')') return 0;
    if (*p == '\r') p++;
    if (*p == '\n') p++;
    return *p == 0;
}

/* Each compiler owns its stderr; files avoid pipe-buffer deadlocks on every platform. */
static int expect_compile_error_n(const char *path, const tc_compile_expect *expect, int nthreads) {
    FILE *out = tmpfile(), *err = tmpfile();
    tv_subprocess *child = NULL;
    int ok = 0;
    const char *reason = "cannot create capture files";
    if (!out || !err) goto done;
    typev_env_init();
    const char *exe_dir = get_env().exe_dir;
    char executable[2048], threads[32];
    int executable_len;
#if defined(_WIN32)
    executable_len = snprintf(executable, sizeof executable, "%s/typec-dev.exe", exe_dir ? exe_dir : ".");
#else
    executable_len = snprintf(executable, sizeof executable, "%s/typec-dev", exe_dir ? exe_dir : ".");
#endif
    reason = "compiler probe executable path is too long";
    if (executable_len < 0 || (size_t)executable_len >= sizeof executable) goto done;
    snprintf(threads, sizeof threads, "%d", nthreads);
    const char *argv[] = { executable, "_compile-error-probe", path, threads, NULL };
    tv_subprocess_options opts;
    memset(&opts, 0, sizeof opts);
    opts.argv = argv; opts.inherit_env = 1;
    opts.in.kind = TV_SP_STDIO_IGNORE;
    opts.out.kind = opts.err.kind = TV_SP_STDIO_FD;
#if defined(_WIN32)
    opts.out.fd = _fileno(out); opts.err.fd = _fileno(err);
#else
    opts.out.fd = fileno(out); opts.err.fd = fileno(err);
#endif
    child = tv_subprocess_spawn(&opts, NULL);
    reason = "cannot spawn compiler probe";
    if (!child) goto done;
    tv_subprocess_status status;
    memset(&status, 0, sizeof status);
    if (tv_subprocess_wait_timeout(child, &status, 60000) != TV_SP_OK || status.running) {
        reason = "compiler probe timed out or could not be waited for";
        tv_subprocess_kill(child);
        tv_subprocess_wait(child, &status);
        goto done;
    }
    reason = "compiler probe crashed or failed";
    if (!status.exited || status.signaled || status.exit_code != 0) goto done;
    rewind(out); rewind(err);
    int phase = -1, nfiles = 0, errors = 0;
    reason = "missing or invalid compilation phase report";
    if (fscanf(out, "compile-probe %d %d %d", &phase, &nfiles, &errors) != 3) goto done;
    int terminator = fgetc(out);
    if (terminator == '\r') terminator = fgetc(out);
    if (terminator != '\n' || fgetc(out) != EOF || ferror(out)) goto done;
    reason = "expected checker-clean codegen rejection in one source file";
    if (phase != TC_COMPILE_CODEGEN || nfiles != 1 || errors <= 0) goto done;
    char line[4096];
    int seen = 0;
    reason = "unexpected diagnostic code, source line, or unlocated output";
    while (fgets(line, sizeof line, err)) {
        if (!expect_diagnostic_line(line, expect)) goto done;
        seen++;
    }
    reason = "diagnostic records do not account for every codegen error";
    if (ferror(err) || seen != errors) goto done;
    ok = 1;
 done:
    if (!ok) {
        fprintf(stderr, "compile-error: %s: %s (expected %s at line %u)\n",
                path, reason, expect->code, expect->line);
        if (err) { rewind(err); int c; while ((c = fgetc(err)) != EOF) fputc(c, stderr); }
    }
    if (child) tv_subprocess_destroy(child);
    if (out) fclose(out);
    if (err) fclose(err);
    return ok;
}

int cmd_expect_compile_error(const char *path) {
    size_t len = 0;
    char *src = read_file(path, &len);
    tc_compile_expect expect;
    int valid = src ? parse_compile_expect(src, &expect) : -1;
    free(src);
    if (valid != 1) {
        fprintf(stderr, "compile-error: %s: expected first-line //@compile-error TCEcode positive-line\n", path);
        return 1;
    }
    return expect_compile_error_n(path, &expect, codegen_threads()) ? 0 : 1;
}

/* ---- run: boot the VM in this process on an in-memory image ---- */


static long slurp(const char *path, unsigned char **out);   /* defined with the harness verbs */

/* Boot the VM on an already-loaded program (the arena cage and env must already be set up).
 * Owns `prog`: releases it before returning. `uargc`/`uargv` are the program's own argv. */
static int run_loaded(tv_loaded_program *prog, int uargc, char **uargv) {
    /* Same rule as the VM's tv_default_workers: CPUs minus one, because the
     * main thread is a worker too, so threads equal cores. */
    int ncpu = (int)tc_cpu_count();
    ncpu = ncpu < 1 ? 4 : (ncpu > 1 ? ncpu - 1 : 1);
    const char *nw = getenv("TV_WORKERS");
    if (nw) {
        char *end = NULL;
        long v = strtol(nw, &end, 10);
        if (end != nw && *end == '\0' && v >= 0 && v <= 1024) {
            ncpu = (int)v;
        } else {
            fprintf(stderr,
                    "typec: TV_WORKERS='%s' is not a count between 0 and 1024; using %d\n",
                    nw, ncpu);
        }
    }

    tv_runtime *rt = tv_runtime_create(prog, (uint32_t)ncpu, 4, TV_PID_CAPACITY);
    tv_runtime_set_args(rt, uargc, uargv);

    tv_runtime_wait(rt);                      /* root process and every descendant */

    int result;
    if (rt->root_exit_status != 0) {
        result = rt->root_error_code;
        fprintf(stderr, "typec: the program faulted (exit code %d)\n", result);
    } else {
        result = (int)(uint8_t)rt->root_result.u64;
    }

    tv_runtime_destroy(rt, 1 /* quick shutdown: skip dlclose */);
    tv_program_free(prog);
    return result;
}

#if defined(_MSC_VER)
/* The UCRT answers a bad argument by calling the invalid-parameter handler, and
   the default handler kills the process at 0xC0000409. Guest code reaches those
   calls through the VM's file FFI, and the guards written for POSIX's EBADF only
   run if the handler returns. Installed on the two paths that start the VM; the
   compiler-only paths never see guest descriptors. */
static void typec_ignore_invalid_param(const wchar_t* expr, const wchar_t* fn,
                                       const wchar_t* file, unsigned line,
                                       uintptr_t reserved) {
    (void)expr; (void)fn; (void)file; (void)line; (void)reserved;
}
#define TYPEC_SOFTEN_CRT() _set_invalid_parameter_handler(typec_ignore_invalid_param)
#else
#define TYPEC_SOFTEN_CRT() ((void)0)
#endif

/* Compile-and-run: `prog` is the structure the compiler built directly (no tv_load_buffer, no
 * byte round trip). We own it and hand it straight to the VM.
 * `uargc`/`uargv` are the arguments after the project path — the program's own argv. */
static int run_image(tv_loaded_program *prog, int uargc, char **uargv) {
    #ifdef SIGPIPE
    signal(SIGPIPE, SIG_IGN);                 /* writing to a closed socket gives EPIPE, not death */
    #endif
    TYPEC_SOFTEN_CRT();
#if defined(_MSC_VER)
    setvbuf(stdout, NULL, _IONBF, 0);         /* MSVC rejects size 0 with _IOLBF and has no
                                                 line buffering; unbuffered is the equivalent */
#else
    setvbuf(stdout, NULL, _IOLBF, 0);         /* line-buffered even when piped */
#endif

    if (tv_arena_cage_init(64 * 1024) != 0) {
        fprintf(stderr, "typec: cannot start the VM without the collector's address reservations\n");
        return TYPEC_EXIT_VM_FAULT;
    }
    typev_env_init();                         /* dynlib path resolution */

    int result = run_loaded(prog, uargc, uargv);
    tv_arena_cage_destroy();
    return result;
}

/* A project is a FOLDER with a module.json naming its entry — but a bare .tc file is a
 * project of one, which is most of what the test corpus looks like. Resolves either into
 * the file the compiler should start from. */
static int resolve_entry(const char *path, char *out, size_t cap) {
    struct stat st;
    if (stat(path, &st) != 0) {
        fprintf(stderr, "typec: no such file or directory: '%s'\n", path);
        return 0;
    }
    if (!S_ISDIR(st.st_mode)) {
        snprintf(out, cap, "%s", path);
        return 1;
    }

    tc_manifest m;
    if (!tc_manifest_load_dir(path, &m)) {
        fprintf(stderr, "typec: '%s' is a directory with no readable module.json\n", path);
        return 0;
    }
    int ok = tc_manifest_entry_path(&m, out, cap);
    if (!ok)
        fprintf(stderr, "typec: %s/module.json names no entry — expected \"compiler\": { \"entry\": \"main.tc\" }\n", path);
    else if (access(out, R_OK) != 0) {
        fprintf(stderr, "typec: %s/module.json points at '%s', which is not readable\n", path, out);
        ok = 0;
    }
    tc_manifest_free(&m);
    return ok;
}

/* `typec <path> [args…]` — compile, then run it here. */
int cmd_run(const char *path, int uargc, char **uargv, int suite) {
    char entry[2048];
    if (!resolve_entry(path, entry, sizeof entry)) return TYPEC_EXIT_COMPILE;

    tv_loaded_program *prog = NULL;
    if (compile_core(entry, &prog, 0, NULL, codegen_threads(), suite ? TC_COMPILE_SUITE : TC_COMPILE_NORMAL, NULL) != 0)
        return TYPEC_EXIT_COMPILE;

    return run_image(prog, uargc, uargv);   /* the compiler-built structure, straight to the VM */
}

/* `typec-dev reserialize <in.tvbc> <out.tvbc>` — load a bytecode file and serialize the loaded
 * structure straight back out. A round-trip through the loader; used by the idempotence gate to
 * prove the serializer is the exact inverse of the loader. */
int cmd_reserialize(const char *in, const char *out) {
    unsigned char *img = NULL;
    long n = slurp(in, &img);
    if (n < 0) { fprintf(stderr, "typec: cannot read '%s'\n", in); return TYPEC_EXIT_USAGE; }
    if (tv_arena_cage_init(64 * 1024) != 0) {
        fprintf(stderr, "typec: cannot start the VM without the collector's address reservations\n");
        return TYPEC_EXIT_VM_FAULT;
    }
    typev_env_init();
    tv_loaded_program *prog = tv_load_buffer(img, (size_t)n);
    free(img);
    if (!prog) { fprintf(stderr, "typec: '%s' did not load\n", in); tv_arena_cage_destroy(); return TYPEC_EXIT_VM_FAULT; }
    tvloader_join_ffi(prog);   /* settle background FFI resolution before reading the table */
    unsigned char *bytes = NULL; size_t bn = 0;
    int rc = tv_serialize_program(prog, &bytes, &bn);
    if (rc == 0) {
        FILE *fp = fopen(out, "wb");
        if (!fp) { fprintf(stderr, "typec: cannot open '%s' for writing\n", out); rc = 1; }
        else { size_t w = fwrite(bytes, 1, bn, fp); fclose(fp); if (w != bn) rc = 2; }
    } else fprintf(stderr, "typec: failed to serialize '%s'\n", in);
    free(bytes);
    tv_program_free(prog);
    tv_arena_cage_destroy();
    return rc;
}

/* `typec --run <file.tvbc> [args…]` — no compiler involved. */
int cmd_run_tvbc(const char *path, int uargc, char **uargv) {
    unsigned char *img = NULL;
    long n = slurp(path, &img);
    if (n < 0) {
        fprintf(stderr, "typec: cannot read '%s'\n", path);
        return TYPEC_EXIT_USAGE;
    }
    #ifdef SIGPIPE
    signal(SIGPIPE, SIG_IGN);
    #endif
    TYPEC_SOFTEN_CRT();
#if defined(_MSC_VER)
    setvbuf(stdout, NULL, _IONBF, 0);
#else
    setvbuf(stdout, NULL, _IOLBF, 0);
#endif
    if (tv_arena_cage_init(64 * 1024) != 0) {
        fprintf(stderr, "typec: cannot start the VM without the collector's address reservations\n");
        return TYPEC_EXIT_VM_FAULT;
    }
    typev_env_init();                         /* dynlib path resolution (loader FFI resolve needs it) */
    tv_loaded_program *prog = tv_load_buffer(img, (size_t)n);   /* --run: reconstruct from the file bytes */
    free(img);
    if (!prog) {
        fprintf(stderr, "typec: the bytecode did not load\n");
        tv_arena_cage_destroy();
        return TYPEC_EXIT_VM_FAULT;
    }
    int result = run_loaded(prog, uargc, uargv);
    tv_arena_cage_destroy();
    return result;
}

/* `typec -c <path> [-o out.tvbc]` — compile only, never run. */
int cmd_compile_only(const char *path, const char *out) {
    char entry[2048];
    if (!resolve_entry(path, entry, sizeof entry)) return TYPEC_EXIT_COMPILE;

    char derived[2048];
    if (!out) {
        /* <name>.tc → <name>.tvbc; a folder → <folder>/<name>.tvbc */
        const char *base = entry;
        for (const char *p = entry; *p; p++) if (*p == '/') base = p + 1;
        size_t bl = strlen(base);
        if (bl > 3 && strcmp(base + bl - 3, ".tc") == 0) bl -= 3;
        snprintf(derived, sizeof derived, "%.*s.tvbc", (int)bl, base);
        out = derived;
    }

    int nfuncs = 0;
    if (compile_to_tvbc(entry, out, 0, &nfuncs) != 0) return TYPEC_EXIT_COMPILE;
    fprintf(stderr, "typec: wrote %s (%d functions)\n", out, nfuncs);
    return 0;
}

static int compile_dev(const char *path, const char *out, tc_compile_mode mode) {
    char entry[2048];
    if (!resolve_entry(path, entry, sizeof entry)) return TYPEC_EXIT_COMPILE;
    int rc = compile_to_tvbc_n(entry, out, 0, NULL, codegen_threads(), mode);
    return rc ? TYPEC_EXIT_COMPILE : 0;
}

int cmd_compile_an(const char *path, const char *out) {
    return compile_dev(path, out, TC_COMPILE_NO_ANALYSIS);
}

int cmd_compile_no_spawn_proofs(const char *path, const char *out) {
    return compile_dev(path, out, TC_COMPILE_NO_SPAWN_PROOFS);
}

static double now_ms(void) {
    uint64_t now_ns_ = tv_now_ns();
    return (double)now_ns_ / 1.0e6;
}

/* Isolate the codegen phase: parse+check once, then time tc_codegen_module over `iters`
 * runs at 1 thread vs auto threads. Prints per-run ms + speedup. */
int cmd_bench_cg(const char *path, int iters) {
    if (iters < 1) iters = 20;
    size_t len = 0; char *src = read_file(path, &len);
    if (!src) return 1;
    tc_arena a; tc_arena_init(&a, 0);
    tc_parser p; tc_parser_init(&p, &a, path, src, len);
    tc_module *m = tc_parse_module(&p);
    tc_sem_ctx sc; tc_sem_ctx_init(&sc, &a);
    tc_scope *g = tc_resolve_module(&a, m);
    tc_check cc; tc_check_init(&cc, &sc, g, path);
    tc_check_module(&cc, m);
    if (p.errors || cc.errors) { fprintf(stderr, "bench: %d parse + %d check errors\n", p.errors, cc.errors); return 1; }

    int auto_n = tc_pool_default_threads();
    int nfuncs = 0;
    /* warm up (one run each) */
    { tc_ir_program *w = tc_codegen_module(&a, m, &cc, 1); nfuncs = w->nfuncs; tc_ir_program_release(w); }
    { tc_ir_program *w = tc_codegen_module(&a, m, &cc, auto_n); tc_ir_program_release(w); }

    double t0 = now_ms();
    for (int i = 0; i < iters; i++) { tc_ir_program *pr = tc_codegen_module(&a, m, &cc, 1); tc_ir_program_release(pr); }
    double serial = (now_ms() - t0) / iters;

    t0 = now_ms();
    for (int i = 0; i < iters; i++) { tc_ir_program *pr = tc_codegen_module(&a, m, &cc, auto_n); tc_ir_program_release(pr); }
    double parallel = (now_ms() - t0) / iters;

    printf("bench-cg: %d functions, %d iters, %d threads\n", nfuncs, iters, auto_n);
    printf("  serial (1 thread):   %8.3f ms/run\n", serial);
    printf("  parallel (%2d thr):   %8.3f ms/run\n", auto_n, parallel);
    printf("  speedup:             %8.2fx\n", parallel > 0 ? serial / parallel : 0.0);
    tc_check_dispose(&cc); tc_sem_ctx_destroy(&sc); tc_arena_destroy(&a); free(src);
    return 0;
}


/* read a whole file into a malloc'd buffer; returns bytes read (or -1). */
static long slurp(const char *path, unsigned char **out) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    unsigned char *buf = malloc(n > 0 ? (size_t)n : 1);
    long got = (long)fread(buf, 1, (size_t)n, f);
    fclose(f);
    *out = buf;
    return got;
}

/* mt-check: the determinism tripwire. Compile each .tc at 1 thread and at N threads;
 * assert the emitted .tvbc is byte-identical. Any diff = a parallel-codegen bug. */
/* Scratch path for a harness's intermediate bytecode. Windows has no /tmp. */
static void tc_tmp_path(char *out, size_t cap, const char *stem) {
#if defined(_WIN32)
    char td[MAX_PATH];
    DWORD n = GetTempPathA((DWORD)sizeof td, td);
    if (n == 0 || n >= sizeof td) { td[0] = '.'; td[1] = '\\'; td[2] = 0; }
    snprintf(out, cap, "%s%s_%lu.tvbc", td, stem,
             (unsigned long)GetCurrentProcessId());
#else
    snprintf(out, cap, "/tmp/%s_%d.tvbc", stem, (int)getpid());
#endif
}

int cmd_mt_check(const char *dir) {
    int n_threads = tc_pool_default_threads(); if (n_threads < 2) n_threads = 8;
    tc_dir d;
    if (tc_dir_open(&d, dir) != 0) { fprintf(stderr, "typec: cannot open '%s'\n", dir); return 1; }

    int cap = 512, n = 0;                                  /* grows — see cmd_e2e */
    char (*names)[256] = malloc(sizeof(*names) * (size_t)cap);
    const char *de_name;
    while ((de_name = tc_dir_next(&d))) {
        size_t l = strlen(de_name);
        if (l < 4 || strcmp(de_name + l - 3, ".tc") != 0) continue;
        if (n == cap) {
            cap *= 2;
            char (*grown)[256] = realloc(names, sizeof(*names) * (size_t)cap);
            if (!grown) { fprintf(stderr, "mt-check: out of memory listing '%s'\n", dir); free(names); tc_dir_close(&d); return 2; }
            names = grown;
        }
        snprintf(names[n], sizeof names[n], "%s", de_name); n++;
    }
    tc_dir_close(&d);
    for (int i = 0; i < n; i++) for (int j = i + 1; j < n; j++)
        if (strcmp(names[i], names[j]) > 0) { char t[256]; memcpy(t, names[i], 256); memcpy(names[i], names[j], 256); memcpy(names[j], t, 256); }

    char out1[1024], outN[1024];
    tc_tmp_path(out1, sizeof out1, "typec_mt_1");
    tc_tmp_path(outN, sizeof outN, "typec_mt_n");

    int total = 0, ident = 0, negative_total = 0, negative_passed = 0;
    for (int i = 0; i < n; i++) {
        char path[1024]; snprintf(path, sizeof path, "%s/%s", dir, names[i]);
        size_t len = 0; char *src = read_file(path, &len);
        tc_compile_expect expected_error;
        int negative = src ? parse_compile_expect(src, &expected_error) : 0;
        free(src);
        if (negative) {
            negative_total++;
            int serial_ok = 0, parallel_ok = 0;
            if (negative > 0) {
                serial_ok = expect_compile_error_n(path, &expected_error, 1);
                parallel_ok = expect_compile_error_n(path, &expected_error, n_threads);
            }
            if (serial_ok && parallel_ok) negative_passed++;
            else printf("  FAIL %-24s [%s]\n", names[i], negative < 0 ? "MALFORMED-COMPILE-EXPECTATION" : "COMPILE-EXPECTATION");
            continue;
        }
        int r1 = compile_to_tvbc_n(path, out1, 1, NULL, 1, TC_COMPILE_NORMAL);
        int rN = compile_to_tvbc_n(path, outN, 1, NULL, n_threads, TC_COMPILE_NORMAL);
        if (r1 != 0 || rN != 0) continue;                 /* skip non-compiling files (e.g. blocked features) */
        total++;
        unsigned char *a = NULL, *b = NULL;
        long la = slurp(out1, &a), lb = slurp(outN, &b);
        if (la == lb && la >= 0 && memcmp(a, b, (size_t)la) == 0) { ident++; }
        else printf("  DIFF %-24s 1-thread=%ld bytes, %d-thread=%ld bytes\n", names[i], la, n_threads, lb);
        free(a); free(b);
    }
    free(names);
    remove(out1);
    remove(outN);
    printf("mt-check: %d/%d byte-identical (1 vs %d threads)\n", ident, total, n_threads);
    if (negative_total) printf("mt-check: %d/%d expected codegen rejections (1 vs %d threads)\n", negative_passed, negative_total, n_threads);
    /* No bytecode or diagnostic assertions means no coverage. */
    if (total == 0 && negative_total == 0) {
        fprintf(stderr, "mt-check: compiled nothing in '%s' — inspected no bytecode\n", dir);
        return 2;
    }
    return ident == total && negative_passed == negative_total ? 0 : 1;
}

/* ---- end-to-end run harness: compile each .tc in tests/e2e, run on typev, check the //@exit annotation ---- */

/* read the expected exit code from a `//@exit N` line; returns 1 if found */
static int parse_expect(const char *src, long *expect) {
    const char *p = strstr(src, "//@exit");
    if (!p) return 0;
    p += 7;
    while (*p == ' ' || *p == '\t') p++;
    char *end = NULL;
    long v = strtol(p, &end, 10);
    if (end == p) return 0;
    *expect = v;
    return 1;
}

/* run_on_typev returns 1 for a normal exit, 0 for a failed run and -1 for a timeout. */
#define TYPEC_E2E_TIMEOUT_SEC 60

enum { GC_PROBE_PENDING = 1, GC_PROBE_OK, GC_PROBE_UNSUPPORTED, GC_PROBE_INVALID };
enum { E2E_RETURN = 1, E2E_FAULT, E2E_GUARD };

typedef struct {
    long printed;
    int kind, code, signal, gc_stress;
    char line[1024];
    size_t used;
} e2e_result;

static void e2e_result_line(char *line, e2e_result *result) {
    if (result->gc_stress) {
        if (strncmp(line, "gc-stress=", 10)) return;
        size_t n = strlen(line);
        while (n && (line[n-1] == '\r' || line[n-1] == '\n')) line[--n] = 0;
        if (result->gc_stress != GC_PROBE_PENDING) result->gc_stress = GC_PROBE_INVALID;
        else if (!strcmp(line, "gc-stress=1")) result->gc_stress = GC_PROBE_OK;
        else if (!strcmp(line, "gc-stress=unsupported")) result->gc_stress = GC_PROBE_UNSUPPORTED;
        else result->gc_stress = GC_PROBE_INVALID;
        return;
    }
    const char *report = strstr(line, "typev: ");
    if (!report && strncmp(line, "SHARE-GUARD:", 12) == 0) {
        result->printed = 73;
        result->kind = E2E_GUARD;
        return;
    }
    if (!report) return;
    const char *marker;
    while ((marker = strstr(report, "typev: ")) != NULL)
        report = marker + sizeof("typev: ") - 1;
    const char fault[] = "process crashed (exit code ";
    int crashed = strncmp(report, fault, sizeof fault - 1) == 0;
    if (crashed) report += sizeof fault - 1;
    else if (strncmp(report, "exit code ", 10) == 0) report += 10;
    else return;
    char *end;
    errno = 0;
    long code = strtol(report, &end, 10);
    if (end == report || errno == ERANGE) return;
    if (crashed && *end++ != ')') return;
    if (end[strspn(end, " \t\r\n")]) return;
    result->printed = code;
    result->kind = crashed ? E2E_FAULT : E2E_RETURN;
}

static void e2e_capture(e2e_result *result, const char *buf, size_t n) {
    const size_t half = sizeof result->line / 2;
    for (size_t i = 0; i < n; i++) {
        if (buf[i] == '\n') {
            result->line[result->used] = 0;
            e2e_result_line(result->line, result);
            result->used = 0;
            continue;
        }
        if (result->used == sizeof result->line - 1) {
            memmove(result->line, result->line + half, result->used - half);
            result->used -= half;
        }
        result->line[result->used++] = buf[i] ? buf[i] : '\1';
    }
}

#if defined(_WIN32)
/* The child writes to a file, not a pipe: a Windows anonymous pipe cannot go
 * non-blocking, so a full buffer would deadlock reader against writer.
 * Kills one process where POSIX kills the group; no e2e program starts an OS
 * process today, so a case that did would leak one rather than fail. */
static int run_on_typev(const char *typev_bin, const char *tvbc, e2e_result *result,
                        int stress, int interp) {
    char out_path[MAX_PATH];
    char tmp_dir[MAX_PATH];
    DWORD n = GetTempPathA((DWORD)sizeof tmp_dir, tmp_dir);
    if (n == 0 || n >= sizeof tmp_dir) { tmp_dir[0] = '.'; tmp_dir[1] = '\\'; tmp_dir[2] = 0; }
    snprintf(out_path, sizeof out_path, "%stypec_e2e_%lu.out",
             tmp_dir, (unsigned long)GetCurrentProcessId());

    int out_fd = _open(out_path, _O_RDWR | _O_CREAT | _O_TRUNC | _O_BINARY, _S_IREAD | _S_IWRITE);
    if (out_fd < 0) return 0;

    /* The child inherits the environment, so the two switches are set around
     * the spawn rather than built into a block of their own. */
    if (_putenv_s("TV_GC_STRESS", stress ? "1" : "") != 0) {
        _close(out_fd); remove(out_path); return 0;
    }
    _putenv_s("TV_NO_ASM",    interp ? "1" : "");

    const char *argv[] = { typev_bin, tvbc, NULL };
    tv_subprocess_options opts;
    memset(&opts, 0, sizeof opts);
    opts.argv = argv;
    opts.inherit_env = 1;
    opts.out.kind = result->gc_stress ? TV_SP_STDIO_FD : TV_SP_STDIO_IGNORE;
    opts.err.kind = result->gc_stress ? TV_SP_STDIO_IGNORE : TV_SP_STDIO_FD;
    opts.out.fd = opts.err.fd = out_fd;
    opts.in.kind = TV_SP_STDIO_IGNORE;

    tv_subprocess *p = tv_subprocess_spawn(&opts, NULL);
    if (!p) { _close(out_fd); remove(out_path); return 0; }

    tv_subprocess_status st;
    memset(&st, 0, sizeof st);
    int waited = tv_subprocess_wait_timeout(p, &st, TYPEC_E2E_TIMEOUT_SEC * 1000) == TV_SP_OK;
    int timed_out = waited && st.running;
    if (!waited || timed_out) {
        tv_subprocess_kill(p);
        memset(&st, 0, sizeof st);
        tv_subprocess_wait(p, &st);
    }
    tv_subprocess_destroy(p);

    FILE *f = NULL;
    _lseek(out_fd, 0, SEEK_SET);
    f = _fdopen(out_fd, "rb");
    if (f) {
        char buf[4096];
        size_t count;
        while ((count = fread(buf, 1, sizeof buf, f)) != 0) e2e_capture(result, buf, count);
        e2e_capture(result, "\n", 1);
        fclose(f);           /* closes out_fd too */
    } else {
        _close(out_fd);
    }
    remove(out_path);
    if (timed_out) return -1;
    if (!waited || !st.exited) return 0;
    result->code = st.exit_code;
    return 1;
}
#else

static int run_on_typev(const char *typev_bin, const char *tvbc, e2e_result *result, int stress, int interp) {
    int fds[2];
    if (pipe(fds) != 0) return 0;
    pid_t pid = fork();
    if (pid < 0) { close(fds[0]); close(fds[1]); return 0; }
    if (pid == 0) {
        setpgid(0, 0);
        close(fds[0]);
        int capture = result->gc_stress ? STDOUT_FILENO : STDERR_FILENO;
        int discard = result->gc_stress ? STDERR_FILENO : STDOUT_FILENO;
        if (dup2(fds[1], capture) < 0) _exit(127);
        if (fds[1] != capture) close(fds[1]);
        int sink = open("/dev/null", O_WRONLY);
        if (sink < 0 || dup2(sink, discard) < 0) _exit(127);
        if (sink != discard) close(sink);
        if (stress && setenv("TV_GC_STRESS", "1", 1) != 0) _exit(127);
        if (interp && setenv("TV_NO_ASM", "1", 1) != 0) _exit(127);
        execlp(typev_bin, typev_bin, tvbc, (char *)NULL);
        _exit(127);
    }
    setpgid(pid, pid);   /* both sides set it, so neither ordering leaves a window */
    close(fds[1]);

    char buf[4096];
    int timed_out = 0;
    time_t deadline = time(NULL) + TYPEC_E2E_TIMEOUT_SEC;
    for (;;) {
        struct timeval tv = { 1, 0 };
        fd_set rd; FD_ZERO(&rd); FD_SET(fds[0], &rd);
        int sel = select(fds[0] + 1, &rd, NULL, NULL, &tv);
        if (sel > 0) {
            ssize_t n = read(fds[0], buf, sizeof buf);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            e2e_capture(result, buf, (size_t)n);
        }
        if (time(NULL) >= deadline) { timed_out = 1; break; }
    }
    e2e_capture(result, "\n", 1);
    close(fds[0]);
    int st = 0;
    pid_t waited;
    for (;;) {
        if (timed_out) kill(-pid, SIGKILL);
        waited = waitpid(pid, &st, timed_out ? 0 : WNOHANG);
        if (waited < 0 && errno == EINTR) continue;
        if (waited != 0) break;
        if (time(NULL) >= deadline) timed_out = 1;
        else {
            struct timeval delay = { 0, 1000 };
            select(0, NULL, NULL, NULL, &delay);
        }
    }
    if (timed_out) return -1;
    if (waited != pid) return 0;
    if (WIFSIGNALED(st)) result->signal = WTERMSIG(st);
    if (!WIFEXITED(st)) return 0;
    result->code = WEXITSTATUS(st);
    return 1;
}
#endif /* _WIN32 */

static int e2e_check(const char *typev_bin, const char *tvbc, const char *name,
                     long expect, int stress, int interp, const char *prefix, int *kind) {
    e2e_result r = {0};
    int run = run_on_typev(typev_bin, tvbc, &r, stress, interp);
    if (run < 0) {
        printf("  FAIL %-20s did not finish in %d s  [%sTIMEOUT]\n", name, TYPEC_E2E_TIMEOUT_SEC, prefix);
    } else if (r.signal) {
        printf("  FAIL %-20s terminated by signal %d  [%sSIGNAL]\n", name, r.signal, prefix);
    } else if (!run) {
        printf("  FAIL %-20s no normal exit status  [%sRUN-FAIL]\n", name, prefix);
    } else if (r.code != expect) {
        printf("  FAIL %-20s expected %ld, process exited %d  [%sEXIT-MISMATCH]\n", name, expect, r.code, prefix);
    } else if (!r.kind) {
        printf("  FAIL %-20s exited %d without a printed result  [%sNO-RESULT]\n", name, r.code, prefix);
    } else if (r.printed != expect) {
        printf("  FAIL %-20s exited %d, printed %ld  [%sOUTPUT-MISMATCH]\n", name, r.code, r.printed, prefix);
    } else if (*kind && *kind != r.kind) {
        printf("  FAIL %-20s unexpected termination kind at exit %d  [%sRESULT-MISMATCH]\n", name, r.code, prefix);
    } else {
        *kind = r.kind;
        return 1;
    }
    return 0;
}

int cmd_e2e(const char *dir) {
    /* The harness runs each program in its OWN process, so a faulting program cannot take the
     * harness with it. That means the typev binary, not the VM we link — and by default the one
     * built beside us, never whatever happens to be on the path. $TYPEV overrides. */
    char sibling[2048];
    const char *typev_bin = getenv("TYPEV");
    if (!typev_bin) {
        typev_env_init();
        const char *dir = get_env().exe_dir;
#if defined(_WIN32)
        snprintf(sibling, sizeof sibling, "%s/typev.exe", dir ? dir : ".");
#else
        snprintf(sibling, sizeof sibling, "%s/typev", dir ? dir : ".");
#endif
        typev_bin = sibling;
    }
    char tvbc[1024];
    tc_tmp_path(tvbc, sizeof tvbc, "typec_e2e");

    tc_dir d;
    if (tc_dir_open(&d, dir) != 0) { fprintf(stderr, "typec: cannot open '%s'\n", dir); return 1; }

    int total = 0, passed = 0, nogc_skipped = 0, gc_stress = 0;
    int negative_total = 0, negative_passed = 0;
    /* Grows. A fixed cap here silently REDUCED COVERAGE: the array held 256, the directory had
     * 261, and readdir order is arbitrary, so five tests vanished from every run with no message
     * — a green suite that was quietly not testing what it claimed. */
    int cap = 256, n = 0;
    char (*names)[256] = malloc(sizeof(*names) * (size_t)cap);
    const char *de_name;
    while ((de_name = tc_dir_next(&d))) {                            /* collect + sort for stable output */
        size_t l = strlen(de_name);
        if (l < 4 || strcmp(de_name + l - 3, ".tc") != 0) continue;
        if (n == cap) {
            cap *= 2;
            char (*grown)[256] = realloc(names, sizeof(*names) * (size_t)cap);
            if (!grown) { fprintf(stderr, "e2e: out of memory listing '%s'\n", dir); free(names); tc_dir_close(&d); return 2; }
            names = grown;
        }
        snprintf(names[n], sizeof names[n], "%s", de_name); n++;
    }
    tc_dir_close(&d);
    for (int i = 0; i < n; i++) for (int j = i + 1; j < n; j++)
        if (strcmp(names[i], names[j]) > 0) { char t[256]; memcpy(t, names[i], 256); memcpy(names[i], names[j], 256); memcpy(names[j], t, 256); }

    for (int i = 0; i < n; i++) {
        char path[1024]; snprintf(path, sizeof path, "%s/%s", dir, names[i]);
        size_t len = 0; char *src = read_file(path, &len);
        tc_compile_expect expected_error;
        int negative = src ? parse_compile_expect(src, &expected_error) : 0;
        if (negative) {
            negative_total++;
            int ok = negative > 0 && expect_compile_error_n(path, &expected_error, codegen_threads());
            if (ok) negative_passed++;
            printf("  %s %-20s [%s]\n", ok ? "ok  " : "FAIL", names[i],
                   negative < 0 ? "MALFORMED-COMPILE-EXPECTATION" : "COMPILE-EXPECTATION");
            free(src);
            continue;
        }
        long expect = 0;
        if (!src || !parse_expect(src, &expect)) { free(src); continue; }   /* unannotated → skip */
        int interp = strstr(src, "//@interp") != NULL;             /* force the C interpreter (see run_on_typev) */
#if defined(__SANITIZE_ADDRESS__) || TV_HAS_FEATURE(address_sanitizer)
        if (strstr(src, "//@nulltrap")) interp = 1;
#endif
        /* `//@nogc` skips ONLY the GC-stress re-run. Reserved for behaviour the VM itself cannot
         * survive under TV_GC_STRESS=1, and the bar is a NAMED mechanism in typev — e.g. "opcode
         * X allocates but never sets core->gc_saved_pc, so the collector maps the frame at the
         * wrong pc". "The Langium reference fails the same way" is NOT sufficient evidence and
         * must not be used on its own: it was the reasoning behind, and that turned
         * out to be OUR missing safepoints, which the reference simply also lacked. Never reach
         * for this to paper over one of our own GC-map bugs — GC stress is how those get caught.
         * Skips are counted and printed, so they can never pass silently. */
        int nogc = strstr(src, "//@nogc") != NULL;
        int kind = strstr(src, "//@fault") ? E2E_FAULT : strstr(src, "//@returns") ? E2E_RETURN : 0;
        int both = strstr(src, "//@both") != NULL && !interp;     /* the result must agree on the C interpreter too */
        free(src);
        /* Probe the selected VM once. Compile-only fixtures need no VM. */
        if (!nogc && !gc_stress) {
            e2e_result probe = { .gc_stress = GC_PROBE_PENDING };
            if (run_on_typev(typev_bin, "--diagnostics", &probe, 1, 0) != 1 ||
                probe.code || (probe.gc_stress != GC_PROBE_OK && probe.gc_stress != GC_PROBE_UNSUPPORTED)) {
                fprintf(stderr, "e2e: cannot verify GC stress with '%s --diagnostics' [GC-PROBE]\n", typev_bin);
                free(names);
                remove(tvbc);
                return 2;
            }
            gc_stress = probe.gc_stress;
        }
        total++;
        if (compile_to_tvbc(path, tvbc, 1, NULL) != 0) {
            printf("  FAIL %-20s [COMPILE-FAIL]\n", names[i]);
        } else if (e2e_check(typev_bin, tvbc, names[i], expect, 0, interp, "", &kind) &&
                   (nogc || gc_stress == GC_PROBE_UNSUPPORTED || e2e_check(typev_bin, tvbc, names[i], expect, 1, interp, "GC-", &kind)) &&
                   (!both || e2e_check(typev_bin, tvbc, names[i], expect, 0, 1, "INTERP-", &kind))) {
            passed++;
            if (nogc) nogc_skipped++;
            printf("  ok   %-20s = %ld%s\n", names[i], expect,
                   kind == E2E_FAULT ? " [VM-FAULT]" : kind == E2E_GUARD ? " [SHARE-GUARD]" : "");
        }
        fflush(stdout);
    }
    if (gc_stress == GC_PROBE_UNSUPPORTED)
        printf("e2e: skipping GC-stress reruns for all %d file(s), '%s' lacks support (build with -DTV_TESTING=ON)\n",
               total, typev_bin);
    else if (nogc_skipped)
        printf("e2e: %d file(s) skipped the GC-stress re-run (//@nogc)\n", nogc_skipped);
    free(names);
    remove(tvbc);
    printf("e2e: %d/%d passed\n", passed, total);
    if (negative_total) printf("e2e: %d/%d expected codegen rejections (not executed)\n", negative_passed, negative_total);
    return passed == total && negative_passed == negative_total ? 0 : 1;
}


typedef struct { tc_arena a; tc_sem_ctx sc; tc_check cc; tc_module *m; tc_ops *ops; int checked; } ops_run;

static int ops_begin(ops_run *r, const char *path, int quiet) {
    int perrors = 0, nfiles = 0;
    memset(r, 0, sizeof *r);
    tc_arena_init(&r->a, 0);
    r->m = quiet ? load_program_quiet(&r->a, path, &perrors, &nfiles) : load_program(&r->a, path, &perrors, &nfiles);
    if (!r->m) { tc_arena_destroy(&r->a); return 0; }
    tc_sem_ctx_init(&r->sc, &r->a);
    tc_check_init(&r->cc, &r->sc, tc_resolve_module(&r->a, r->m), path);
    r->cc.no_analysis = 1;
    tc_check_module(&r->cc, r->m);
    if (!quiet) tc_check_print_diags(&r->cc, 0, stderr);
    r->checked = !perrors && tc_ops_can_lower(&r->cc, r->m);
    return 1;
}

static int ops_lower_run(ops_run *r, FILE *report) {
    int before = r->cc.ndiags;
    r->ops = tc_ops_lower(&r->cc, r->m, report);
    if (!r->ops) return 0;
    if (r->cc.ndiags != before) fprintf(stderr, "ops: the lowering step added %d diagnostic(s)\n", r->cc.ndiags - before);
    return r->cc.ndiags == before && !tc_ops_verify(r->ops, report);
}

static void ops_end(ops_run *r) {
    tc_ops_free(r->ops);
    tc_check_dispose(&r->cc);
    release_module_memory();
    tc_sem_ctx_destroy(&r->sc);
    tc_arena_destroy(&r->a);
}

int cmd_ops(const char *arg, int all, int mode) {
    char path[2048];
    ops_run r;
    if (!resolve_entry(arg, path, sizeof path) || !ops_begin(&r, path, 0)) return 1;
    int rc = 1;
    if (r.checked && ops_lower_run(&r, stderr)) {
        long generic = 0;
        for (int k = 0; k <= TC_BODY_DEFAULT; k++) generic += r.ops->generic_uses[k];
        if (mode == 1)
            printf("ops: %d bodies, %ld operations, %d unhandled, %ld generic-body uses, %d types\n", r.ops->nbodies, r.ops->nops, r.ops->unhandled, generic,
                   r.ops->ntypes);
        else tc_ops_print(r.ops, all ? NULL : typec_stdlib_root(), stdout);
        if (mode == 2) tc_ops_print_types(r.ops, all ? NULL : typec_stdlib_root(), stdout);
        rc = r.ops->unhandled ? 1 : 0;
    }
    ops_end(&r);
    return rc;
}

static int name_cmp(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static char **dir_names(const char *dir, int *n) {
    tc_dir d;
    char **names = NULL;
    int cap = 0;
    const char *e;
    *n = -1;
    if (tc_dir_open(&d, dir) != 0) return NULL;
    *n = 0;
    while ((e = tc_dir_next(&d))) {
        if (e[0] == '.') continue;
        if (*n == cap) { cap = cap ? cap * 2 : 64; names = realloc(names, sizeof *names * (size_t)cap); if (!names) abort(); }
        names[(*n)++] = strdup(e);
    }
    tc_dir_close(&d);
    if (*n) qsort(names, (size_t)*n, sizeof *names, name_cmp);
    return names;
}

/* Each suite is an ordinary program. A throw or a compiler error in one
 * must not prevent the next suite from running in a fresh VM. */
typedef struct {
    tv_subprocess_options options;
    const char **entry;
    int passed, failed, discovery_error;
} package_tests;

static void run_suite(package_tests *tests, const char *path) {
    fprintf(stderr, "Running %s\n", path);
    *tests->entry = path;
    tv_subprocess_error err;
    tv_subprocess *child = tv_subprocess_spawn(&tests->options, &err);
    tv_subprocess_status status = {0};
    if (child) {
        err = tv_subprocess_wait(child, &status);
        tv_subprocess_destroy(child);
    }
    if (err != TV_SP_OK)
        fprintf(stderr, "%s: %s\n", path, tv_subprocess_strerror(err));
    else if (status.signaled)
        fprintf(stderr, "%s: signal %d\n", path, status.term_signal);
    else if (!status.exited || status.exit_code)
        fprintf(stderr, "%s: failed (exit %d)\n", path, status.exit_code);
    else {
        tests->passed++;
        return;
    }
    tests->failed++;
}

static void visit_suites(package_tests *tests, const char *dir) {
    int count;
    char **names = dir_names(dir, &count);
    if (count < 0) {
        fprintf(stderr, "typec test: cannot read %s\n", dir);
        tests->discovery_error = 1;
    }
    for (int i = 0; i < count; i++) {
        char path[2048];
        int len = snprintf(path, sizeof path, "%s/%s", dir, names[i]);
        free(names[i]);
        if (len < 0 || (size_t)len >= sizeof path) {
            fprintf(stderr, "typec test: path too long under %s\n", dir);
            tests->discovery_error = 1;
            continue;
        }
        /* Don't follow directory cycles or pick up suites outside the tree. */
#ifdef _WIN32
        if (GetFileAttributesA(path) & FILE_ATTRIBUTE_REPARSE_POINT) continue;
#else
        struct stat st;
        if (lstat(path, &st) || S_ISLNK(st.st_mode)) continue;
#endif
        if (path_is_dir(path)) visit_suites(tests, path);
        else if (len >= 8 && !strcmp(path + len - 8, "_test.tc") && path_is_file(path))
            run_suite(tests, path);
    }
    free(names);
}

int cmd_package_test(const char *dir, int nflags, char **original) {
    tc_manifest m;
    char root[1024];
    if (!tc_manifest_real_path(dir, root, sizeof root) || !tc_manifest_load_dir(root, &m)) {
        fprintf(stderr, "typec test: no readable module.json in %s\n", dir);
        return TYPEC_EXIT_USAGE;
    }
    tc_manifest_free(&m);  /* Releases dependency lists only. */
    if (!m.test_dir[0] || !path_is_dir(m.test_dir)) {
        fprintf(stderr, "typec test: configure an existing test directory in %s/module.json\n", root);
        return TYPEC_EXIT_USAGE;
    }

    /* Resolve relative overrides before switching the child's working directory. */
    char exe[2048], lib[2048];
    const char *override = getenv("TYPEC_STDLIB");
    /* An independent checkout of std must exercise its own sources. */
    if ((!override || !*override) && !strcmp(m.name, "std") && !strcmp(m.target, "library"))
        override = m.source_root;
    if (override && *override && tc_manifest_real_path(override, lib, sizeof lib)) {
#ifdef _WIN32
        _putenv_s("TYPEC_STDLIB", lib);
#else
        setenv("TYPEC_STDLIB", lib, 1);
#endif
    }
    const char **args = calloc((size_t)nflags + 4, sizeof *args);
    if (!args) abort();
    for (int i = 0; i <= nflags; i++) args[i] = original[i];
    package_tests tests = {0};
    if (strpbrk(args[0], "/\\") && tc_manifest_real_path(args[0], exe, sizeof exe))
        args[0] = exe;
    else tests.options.search_path = 1;
    args[nflags + 1] = "--test-suite";
    tests.entry = args + nflags + 2;
    tests.options.argv = args;
    tests.options.cwd = root;
    tests.options.inherit_env = 1;
    tests.options.in.kind = TV_SP_STDIO_IGNORE;
    tests.options.out.kind = tests.options.err.kind = TV_SP_STDIO_INHERIT;
    visit_suites(&tests, m.test_dir);
    free(args);
    if (!tests.passed && !tests.failed) {
        fprintf(stderr, "typec test: no *_test.tc suites in %s\n", m.test_dir);
        return 1;
    }
    fprintf(stderr, "Test suites: %d passed, %d failed\n", tests.passed, tests.failed);
    return tests.failed || tests.discovery_error;
}

static char *ops_text(const char *path, int *unhandled) {
    ops_run r;
    char *text = NULL;
    *unhandled = -1;
    if (!ops_begin(&r, path, 1)) return NULL;
    FILE *f = r.checked ? tmpfile() : NULL;
    if (f && ops_lower_run(&r, stderr)) {
        size_t sl = 0;
        char *src = read_file(path, &sl);
        *unhandled = r.ops->unhandled;
        tc_ops_print(r.ops, typec_stdlib_root(), f);
        if (src && !strncmp(src, "// ops: types", 13)) tc_ops_print_types(r.ops, typec_stdlib_root(), f);
        free(src);
        long n = ftell(f);
        rewind(f);
        text = malloc((size_t)n + 1);
        if (!text) abort();
        text[fread(text, 1, (size_t)n, f)] = 0;
    }
    if (f) fclose(f);
    ops_end(&r);
    return text;
}

int cmd_ops_test(const char *dir, int update) {
    int n = 0, total = 0, passed = 0;
    char **names = dir_names(dir, &n);
    for (int i = 0; i < n; i++) {
        size_t l = strlen(names[i]);
        if (l < 4 || strcmp(names[i] + l - 3, ".tc") != 0) { free(names[i]); continue; }
        char path[2048], want_path[2048];
        int unhandled = 0;
        snprintf(path, sizeof path, "%s/%s", dir, names[i]);
        snprintf(want_path, sizeof want_path, "%s/%.*s.ops", dir, (int)l - 3, names[i]);
        char *got = ops_text(path, &unhandled);
        size_t wl = 0;
        if (update && got && !unhandled) {
            FILE *w = fopen(want_path, "wb");
            if (w) { fputs(got, w); fclose(w); }
        }
        char *want = access(want_path, R_OK) == 0 ? read_file(want_path, &wl) : NULL;
        const char *why = !got ? "does not type check" : unhandled ? "unhandled forms" : !want ? "no expected file" : strcmp(got, want) ? "differs" : NULL;
        total++;
        if (!why) passed++;
        printf("  %s %s%s%s\n", why ? "FAIL" : "ok  ", names[i], why ? "  " : "", why ? why : "");
        if (why && got && want) {
            const char *g = got, *w = want;
            int line = 1;
            while (*g && *g == *w) { if (*g == '\n') line++; g++; w++; }
            printf("       first difference at line %d of %s\n", line, want_path);
        }
        free(got); free(want); free(names[i]);
    }
    free(names);
    printf("ops-test: %d/%d passed\n", passed, total);
    return total > 0 && passed == total ? 0 : 1;
}

typedef struct { int lower, programs, checked, refused, bodies, unhandled, bad; long ops, generic[TC_BODY_DEFAULT + 1]; double ms; } ops_corpus;

static void corpus_program(ops_corpus *c, const char *arg) {
    char path[2048];
    ops_run r;
    c->programs++;
    if (!resolve_entry(arg, path, sizeof path) || !ops_begin(&r, path, 1)) return;
    if (r.checked) {
        c->checked++;
        if (c->lower) {
            double t0 = now_ms();
            int clean = ops_lower_run(&r, NULL);
            c->ms += now_ms() - t0;
            c->bodies += r.ops->nbodies; c->ops += r.ops->nops; c->unhandled += r.ops->unhandled;
            for (int k = 0; k <= TC_BODY_DEFAULT; k++) c->generic[k] += r.ops->generic_uses[k];
            if (r.cc.errors) c->refused++;
            if (!clean) c->bad++;
            if (r.ops->unhandled || !clean) {
                tc_ops_free(r.ops);
                printf("%s:\n", path);
                r.ops = tc_ops_lower(&r.cc, r.m, stdout);
                tc_ops_verify(r.ops, stdout);
            }
        }
    }
    ops_end(&r);
}

static void corpus_walk(ops_corpus *c, const char *path) {
    char sub[2048];
    if (path_is_file(path)) {
        size_t l = strlen(path);
        if (l > 3 && !strcmp(path + l - 3, ".tc")) corpus_program(c, path);
        return;
    }
    snprintf(sub, sizeof sub, "%s/module.json", path);
    if (path_is_file(sub)) { corpus_program(c, path); return; }
    int n = 0;
    char **names = dir_names(path, &n);
    for (int i = 0; i < n; i++) {
        snprintf(sub, sizeof sub, "%s/%s", path, names[i]);
        corpus_walk(c, sub);
        free(names[i]);
    }
    free(names);
}

int cmd_ops_corpus(int argc, char **argv) {
    ops_corpus c = { .lower = 1 };
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "-n")) c.lower = 0;
        else corpus_walk(&c, argv[i]);
    }
    if (!c.lower) printf("ops-corpus: %d programs, %d checked\n", c.programs, c.checked);
    else {
        static const char *const kinds[] = { "function", "method", "prototype method", "lambda", "nested function", "global", "attribute initializer",
                                             "static attribute", "static block", "default argument" };
        long generic = 0;
        for (int k = 0; k <= TC_BODY_DEFAULT; k++) generic += c.generic[k];
        printf("ops-corpus: %d programs, %d lowered (%d of them refused by the permission analysis), %d bodies, %ld operations, "
               "%d unhandled, %ld generic-body uses, %d faulty, lowering %.1f ms\n",
               c.programs, c.checked, c.refused, c.bodies, c.ops, c.unhandled, generic, c.bad, c.ms);
        for (int k = 0; k <= TC_BODY_DEFAULT; k++) if (c.generic[k]) printf("  generic body used for concrete types, %s: %ld\n", kinds[k], c.generic[k]);
    }
    return c.checked > 0 && !c.unhandled && !c.bad ? 0 : 1;
}

int cmd_an(const char *arg, int mode) {
    char path[2048];
    ops_run r;
    if (!resolve_entry(arg, path, sizeof path) || !ops_begin(&r, path, 1)) return 1;
    int rc = 1;
    if (r.checked && ops_lower_run(&r, stderr)) {
        tc_an *an = tc_an_run(r.ops);
        if (mode == 1) tc_an_print_facts(an, typec_stdlib_root(), stdout); else tc_an_print(an, stdout);
        tc_an_free(an);
        rc = 0;
    } else fprintf(stderr, "an: %s is not lowered: it has an error outside the rules of this analysis\n", path);
    ops_end(&r);
    return rc;
}

static void an_reporter(tc_check *cc, tc_module *m) {
    tc_ops *ops = tc_ops_lower(cc, m, NULL);
    if (!ops) return;
    tc_an *an = tc_an_run(ops);
    int n = tc_an_count(an);
    for (int i = 0; i < cc->ndiags; i++) free(cc->diags[i].detail);
    cc->ndiags = cc->errors = cc->warnings = 0;
    cc->last_diag = NULL;
    if (n > cc->diag_cap) {
        cc->diags = realloc(cc->diags, sizeof(tc_diag) * (size_t)n);
        if (!cc->diags) abort();
        cc->diag_cap = n;
    }
    for (int i = 0; i < n; i++) {
        const tc_an_diag *d = tc_an_at(an, i);
        tc_diag *out = &cc->diags[cc->ndiags++];
        memset(out, 0, sizeof *out);
        out->line = d->line; out->col = d->col; out->rule = d->rule; out->code = tc_rule_code(d->rule); out->path = d->path;
        out->warn = tc_rule_is_warning(d->rule);
        snprintf(out->msg, sizeof out->msg, "%s", d->msg);
        if (out->warn) cc->warnings++; else cc->errors++;
    }
    tc_an_free(an);
    tc_ops_free(ops);
}

int cmd_an_test(const char *dir, int verbose) {
    tc_conform_set_loader(load_program_quiet);
    tc_conform_set_reporter(an_reporter);
    return tc_conform_run(dir, verbose);
}

typedef struct { int programs, lowered, refused; long diags; double lower_ms, an_ms; tc_an_stats stats; } an_corpus;

static void an_corpus_program(an_corpus *c, const char *arg) {
    char path[2048];
    ops_run r;
    c->programs++;
    if (!resolve_entry(arg, path, sizeof path) || !ops_begin(&r, path, 1)) return;
    double t0 = now_ms();
    int clean = r.checked && ops_lower_run(&r, NULL);
    double t1 = now_ms();
    if (clean) {
        tc_an *an = tc_an_run(r.ops);
        double t2 = now_ms();
        const tc_an_stats *st = tc_an_stats_of(an);
        int n = tc_an_count(an);
        c->lowered++; c->lower_ms += t1 - t0; c->an_ms += t2 - t1; c->diags += n; c->refused += n > 0;
        c->stats.bodies += st->bodies; c->stats.walks += st->walks; c->stats.applied += st->applied; c->stats.rounds += st->rounds; c->stats.objects += st->objects;
        c->stats.folded += st->folded; c->stats.deep += st->deep; c->stats.nested += st->nested; c->stats.unsettled += st->unsettled; c->stats.unready += st->unready;
        c->stats.fact_nodes += st->fact_nodes; c->stats.fact_edges += st->fact_edges;
        tc_an_free(an);
    }
    ops_end(&r);
}

static void an_corpus_walk(an_corpus *c, const char *path) {
    char sub[2048];
    if (path_is_file(path)) {
        size_t l = strlen(path);
        if (l > 3 && !strcmp(path + l - 3, ".tc")) an_corpus_program(c, path);
        return;
    }
    snprintf(sub, sizeof sub, "%s/module.json", path);
    if (path_is_file(sub)) { an_corpus_program(c, path); return; }
    int n = 0;
    char **names = dir_names(path, &n);
    for (int i = 0; i < n; i++) {
        snprintf(sub, sizeof sub, "%s/%s", path, names[i]);
        an_corpus_walk(c, sub);
        free(names[i]);
    }
    free(names);
}

int cmd_an_corpus(int argc, char **argv) {
    an_corpus c = { 0 };
    for (int i = 0; i < argc; i++) an_corpus_walk(&c, argv[i]);
    printf("an-corpus: %d programs, %d lowered and judged, %d with a diagnostic, %ld diagnostics\n", c.programs, c.lowered, c.refused, c.diags);
    printf("  time: lowering %.1f ms, analysis %.1f ms\n", c.lower_ms, c.an_ms);
    printf("  bodies %ld, walks %ld, loop rounds %ld, facts applied %ld, objects %ld, fact nodes %ld, fact edges %ld\n", c.stats.bodies, c.stats.walks,
           c.stats.rounds, c.stats.applied, c.stats.objects, c.stats.fact_nodes, c.stats.fact_edges);
    printf("  limits: bodies folded %ld, reads past the depth %ld, runs past the nesting %ld, groups not settled %ld, uses without facts %ld\n", c.stats.folded,
           c.stats.deep, c.stats.nested, c.stats.unsettled, c.stats.unready);
    return c.lowered > 0 ? 0 : 1;
}
