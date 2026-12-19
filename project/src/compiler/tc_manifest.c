/* module.json discovery + minimal JSON reading.
 * See tc_manifest.h for scope; the parser below handles exactly the JSON subset a
 * manifest can contain (objects, arrays, strings with escapes, numbers, literals) and
 * extracts what its callers need: module lookup wants the `test` folder, `name`, `source`
 * and the KEY SETS of `dependencies` / `testDependencies`, the driver wants `compiler.entry`. Anything unexpected → not found. */
/* glibc under strict C11 declares realpath only with _DEFAULT_SOURCE (or by chance through
 * _FORTIFY_SOURCE, which GCC on Ubuntu turns on at -O1 and above, and Clang does not). */
#if defined(__linux__) && !defined(_DEFAULT_SOURCE)
#define _DEFAULT_SOURCE
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "tc_manifest.h"

/* ---- tiny JSON scanner ------------------------------------------------- */

typedef struct { const char *p, *end; } js;

static char *dup_str(const char *src) {                  /* strdup is POSIX, not C11 */
    size_t n = strlen(src);
    char *d = (char *)malloc(n + 1);
    if (d) memcpy(d, src, n + 1);
    return d;
}

static void js_ws(js *j) { while (j->p < j->end && (*j->p == ' ' || *j->p == '\t' || *j->p == '\n' || *j->p == '\r')) j->p++; }

/* Scan a JSON string (opening quote consumed by caller peeking '"'); copies up to
 * cap-1 bytes into out (escapes kept verbatim except \" and \\ — manifest keys and
 * folder names never need more). Returns 1 and advances past the closing quote. */
static int js_string(js *j, char *out, int cap) {
    if (j->p >= j->end || *j->p != '"') return 0;
    j->p++;
    int n = 0;
    while (j->p < j->end && *j->p != '"') {
        char c = *j->p++;
        if (c == '\\' && j->p < j->end) {
            char e = *j->p++;
            c = (e == '"') ? '"' : (e == '\\') ? '\\' : (e == '/') ? '/' : e;
        }
        if (out && n < cap - 1) out[n++] = c;
        else if (!out) n++;
    }
    if (out) out[n < cap ? n : cap - 1] = 0;
    if (j->p < j->end && *j->p == '"') { j->p++; return 1; }
    return 0;
}

static int js_skip_value(js *j);   /* forward: values nest */

static int js_skip_object(js *j) {
    if (*j->p != '{') return 0;
    j->p++;
    js_ws(j);
    if (j->p < j->end && *j->p == '}') { j->p++; return 1; }
    while (j->p < j->end) {
        js_ws(j);
        if (!js_string(j, NULL, 0)) return 0;
        js_ws(j);
        if (j->p >= j->end || *j->p != ':') return 0;
        j->p++;
        if (!js_skip_value(j)) return 0;
        js_ws(j);
        if (j->p < j->end && *j->p == ',') { j->p++; continue; }
        break;
    }
    js_ws(j);
    if (j->p < j->end && *j->p == '}') { j->p++; return 1; }
    return 0;
}

static int js_skip_array(js *j) {
    if (*j->p != '[') return 0;
    j->p++;
    js_ws(j);
    if (j->p < j->end && *j->p == ']') { j->p++; return 1; }
    while (j->p < j->end) {
        if (!js_skip_value(j)) return 0;
        js_ws(j);
        if (j->p < j->end && *j->p == ',') { j->p++; continue; }
        break;
    }
    js_ws(j);
    if (j->p < j->end && *j->p == ']') { j->p++; return 1; }
    return 0;
}

static int js_skip_value(js *j) {
    js_ws(j);
    if (j->p >= j->end) return 0;
    char c = *j->p;
    if (c == '"') return js_string(j, NULL, 0);
    if (c == '{') return js_skip_object(j);
    if (c == '[') return js_skip_array(j);
    /* number / true / false / null: consume the bare token */
    while (j->p < j->end && *j->p != ',' && *j->p != '}' && *j->p != ']' &&
           *j->p != ' ' && *j->p != '\t' && *j->p != '\n' && *j->p != '\r') j->p++;
    return 1;
}

/* Collect the KEYS of the object at j->p into names[] (heap strdup'd). */
static int js_object_keys(js *j, char **names, int *n, int cap) {
    js_ws(j);
    if (j->p >= j->end || *j->p != '{') return js_skip_value(j);
    j->p++;
    js_ws(j);
    if (j->p < j->end && *j->p == '}') { j->p++; return 1; }
    while (j->p < j->end) {
        js_ws(j);
        char key[256];
        if (!js_string(j, key, sizeof key)) return 0;
        if (*n < cap) names[(*n)++] = dup_str(key);
        js_ws(j);
        if (j->p >= j->end || *j->p != ':') return 0;
        j->p++;
        if (!js_skip_value(j)) return 0;       /* the constraint value is irrelevant here */
        js_ws(j);
        if (j->p < j->end && *j->p == ',') { j->p++; continue; }
        break;
    }
    js_ws(j);
    if (j->p < j->end && *j->p == '}') { j->p++; return 1; }
    return 0;
}

/* ---- paths -------------------------------------------------------------- */

static int is_sep(char c) {
#if defined(_WIN32)
    return c == '/' || c == '\\';
#else
    return c == '/';
#endif
}

/* Absolute, with `.`, `..` and links resolved. A missing tail is appended to its existing folder's real path. */
static int real_path(const char *in, char *out, size_t cap) {
#if defined(_WIN32)
    return _fullpath(out, in, cap) != NULL;
#else
    char *r = realpath(in, NULL);
    if (r) {
        size_t rl = strlen(r);
        int ok = rl < cap;
        if (ok) memcpy(out, r, rl + 1);
        free(r);
        return ok;
    }
    size_t n = strlen(in);
    while (n > 0 && is_sep(in[n - 1])) n--;
    size_t b = n;
    while (b > 0 && !is_sep(in[b - 1])) b--;
    if (b == n) return 0;
    char head[2048];
    if (b == 0) snprintf(head, sizeof head, ".");
    else if (b < sizeof head) { memcpy(head, in, b); head[b] = 0; }
    else return 0;
    if (!real_path(head, out, cap)) return 0;
    size_t ol = strlen(out);
    int w = snprintf(out + ol, cap - ol, "%s%.*s", is_sep(out[ol - 1]) ? "" : "/", (int)(n - b), in + b);
    return w >= 0 && (size_t)w < cap - ol;
#endif
}

/* Length of the root a real path starts with: "/", "C:\\" or "\\\\server\\share\\". */
static size_t root_len(const char *p) {
#if defined(_WIN32)
    if (p[0] && p[1] == ':') return is_sep(p[2]) ? 3 : 2;
    if (is_sep(p[0]) && is_sep(p[1])) {
        size_t i = 2;
        while (p[i] && !is_sep(p[i])) i++;
        if (p[i]) i++;
        while (p[i] && !is_sep(p[i])) i++;
        return p[i] ? i + 1 : i;
    }
#endif
    return is_sep(p[0]) ? 1 : 0;
}

/* ---- manifest ----------------------------------------------------------- */

static int parse_manifest(const char *src, size_t len, tc_manifest *m) {
    js j = { src, src + len };
    m->spawn_sharing = 1;
    js_ws(&j);
    if (j.p >= j.end || *j.p != '{') return 0;
    j.p++;
    js_ws(&j);
    if (j.p < j.end && *j.p == '}') return 1;
    char test_rel[512] = "";
    while (j.p < j.end) {
        js_ws(&j);
        char key[64];
        if (!js_string(&j, key, sizeof key)) return 0;
        js_ws(&j);
        if (j.p >= j.end || *j.p != ':') return 0;
        j.p++;
        js_ws(&j);
        if (strcmp(key, "test") == 0 && j.p < j.end && *j.p == '"') {
            if (!js_string(&j, test_rel, sizeof test_rel)) return 0;
        } else if (strcmp(key, "deps") == 0 && j.p < j.end && *j.p == '"') {
            if (!js_string(&j, m->deps_rel, sizeof m->deps_rel)) return 0;
        } else if (strcmp(key, "source") == 0 && j.p < j.end && *j.p == '"') {
            if (!js_string(&j, m->source, sizeof m->source)) return 0;
        } else if (strcmp(key, "name") == 0 && j.p < j.end && *j.p == '"') {
            if (!js_string(&j, m->name, sizeof m->name)) return 0;
        } else if ((!strcmp(key, "compiler") || !strcmp(key, "diagnostics")) && j.p < j.end && *j.p == '{') {
            int diagnostics = !strcmp(key, "diagnostics");
            j.p++;
            js_ws(&j);
            while (j.p < j.end && *j.p != '}') {
                char ck[64];
                if (!js_string(&j, ck, sizeof ck)) return 0;
                js_ws(&j);
                if (j.p >= j.end || *j.p != ':') return 0;
                j.p++;
                js_ws(&j);
                if (diagnostics) {
                    const char *start = j.p;
                    if (!js_skip_value(&j)) return 0;
                    int *setting = !strcmp(ck, "spawnSharing") ? &m->spawn_sharing :
                                   !strcmp(ck, "dependencySpawnSharing") ? &m->dependency_spawn_sharing : NULL;
                    if (setting && j.p - start == 4 && !memcmp(start, "true", 4)) *setting = 1;
                    if (setting && j.p - start == 5 && !memcmp(start, "false", 5)) *setting = 0;
                } else if (strcmp(ck, "entry") == 0 && j.p < j.end && *j.p == '"') {
                    if (!js_string(&j, m->entry, sizeof m->entry)) return 0;
                } else if (strcmp(ck, "target") == 0 && j.p < j.end && *j.p == '"') {
                    if (!js_string(&j, m->target, sizeof m->target)) return 0;
                } else if (!js_skip_value(&j)) return 0;
                js_ws(&j);
                if (j.p < j.end && *j.p == ',') { j.p++; js_ws(&j); continue; }
                break;
            }
            if (j.p >= j.end || *j.p != '}') return 0;
            j.p++;
        } else if (strcmp(key, "dependencies") == 0) {
            if (!js_object_keys(&j, m->deps, &m->ndeps, TC_MANIFEST_MAX_DEPS)) return 0;
        } else if (strcmp(key, "testDependencies") == 0) {
            if (!js_object_keys(&j, m->testdeps, &m->ntestdeps, TC_MANIFEST_MAX_DEPS)) return 0;
        } else if (!js_skip_value(&j)) return 0;
        js_ws(&j);
        if (j.p < j.end && *j.p == ',') { j.p++; continue; }
        break;
    }
    if (test_rel[0]) {
        char td[2048];
        snprintf(td, sizeof td, "%s/%s", m->root, test_rel);
        if (!real_path(td, m->test_dir, sizeof m->test_dir))
            snprintf(m->test_dir, sizeof m->test_dir, "%s", td);
    }
    return 1;
}

/* `rel` as a real path: absolute as written, else against the folder of module.json. */
static void manifest_folder(const tc_manifest *m, const char *rel, char *out, size_t cap) {
    char p[2048];
    if (root_len(rel)) snprintf(p, sizeof p, "%s", rel);
    else snprintf(p, sizeof p, "%s/%s", m->root, rel);
    if (!real_path(p, out, cap)) snprintf(out, cap, "%s", p);
}

/* Read <dir>/module.json, if it is there. Returns m->found. */
static int load_from_dir(const char *dir, tc_manifest *m) {
    char mf[1200];
    size_t dl = strlen(dir);
    snprintf(mf, sizeof mf, "%s%smodule.json", dir, dl && is_sep(dir[dl - 1]) ? "" : "/");
    FILE *f = fopen(mf, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *src = (char *)malloc((size_t)len + 1);
    size_t rd = src ? fread(src, 1, (size_t)len, f) : 0;
    fclose(f);
    if (!src) return 0;
    snprintf(m->root, sizeof m->root, "%s", dir);
    m->found = parse_manifest(src, rd, m);
    free(src);
    if (!m->found) { tc_manifest_free(m); return 0; }   /* malformed → behave as absent */
    manifest_folder(m, m->source[0] ? m->source : ".", m->source_root, sizeof m->source_root);
    manifest_folder(m, m->deps_rel[0] ? m->deps_rel : "deps", m->deps_root, sizeof m->deps_root);
    return 1;
}

int tc_manifest_load(const char *start_file, tc_manifest *m) {
    memset(m, 0, sizeof *m);
    char dir[1024];
    if (!real_path(start_file, dir, sizeof dir)) return 0;
    size_t rl = root_len(dir);
    for (;;) {                                 /* walk up: file dir → parents → the filesystem root */
        size_t dl = strlen(dir);
        if (dl <= rl) return 0;
        while (dl > rl && !is_sep(dir[dl - 1])) dl--;
        while (dl > rl && is_sep(dir[dl - 1])) dl--;
        dir[dl] = 0;
        char mf[1200];
        snprintf(mf, sizeof mf, "%s%smodule.json", dir, dl == rl ? "" : "/");
        FILE *probe = fopen(mf, "rb");
        if (!probe) continue;
        fclose(probe);
        return load_from_dir(dir, m);
    }
}

int tc_manifest_load_dir(const char *dir, tc_manifest *m) {
    memset(m, 0, sizeof *m);
    /* Trailing slashes would double up in every path we build from root. */
    char clean[1024];
    snprintf(clean, sizeof clean, "%s", dir);
    size_t cl = strlen(clean);
    while (cl > 1 && clean[cl - 1] == '/') clean[--cl] = 0;
    return load_from_dir(clean, m);
}

int tc_manifest_entry_path(const tc_manifest *m, char *out, size_t cap) {
    if (!m->found || !m->entry[0]) return 0;
    const char *src = m->source[0] ? m->source : ".";
    while (src[0] == '.' && src[1] == '/') src += 2;      /* "./src" → "src" */
    if (src[0] == '.' && src[1] == 0)
        snprintf(out, cap, "%s/%s", m->root, m->entry);
    else
        snprintf(out, cap, "%s/%s/%s", m->root, src, m->entry);
    return 1;
}

int tc_manifest_is_test_file(const tc_manifest *m, const char *path) {
    if (!m->found || !m->test_dir[0]) return 0;
    char rp[2048];
    if (!real_path(path, rp, sizeof rp)) snprintf(rp, sizeof rp, "%s", path);
    return tc_manifest_path_under(m->test_dir, rp);
}

int tc_manifest_real_path(const char *in, char *out, size_t cap) { return real_path(in, out, cap); }

int tc_manifest_path_under(const char *dir, const char *real) {
    size_t dl = strlen(dir);
    while (dl > 1 && is_sep(dir[dl - 1])) dl--;       /* "test": "tests/" */
    if (dl == 0) return 0;
#if defined(_WIN32)
    if (_strnicmp(real, dir, dl) != 0) return 0;
#else
    if (strncmp(real, dir, dl) != 0) return 0;
#endif
    return is_sep(real[dl]) || real[dl] == 0;
}

int tc_manifest_is_identifier(const char *s, size_t len) {
    if (len == 0 || (s[0] >= '0' && s[0] <= '9')) return 0;
    for (size_t i = 0; i < len; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')) return 0;
    }
    return 1;
}

int tc_manifest_name_valid(const tc_manifest *m) {
    const char *p = m->name;
    if (!*p) return 1;
    for (;;) {
        const char *e = strchr(p, '/');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        if (!tc_manifest_is_identifier(p, n)) return 0;
        if (!e) return 1;
        p = e + 1;
    }
}

int tc_manifest_is_testonly_dep(const tc_manifest *m, const char *name, int len) {
    if (!m->found) return 0;
    int in_test = 0;
    for (int i = 0; i < m->ntestdeps; i++)
        if ((int)strlen(m->testdeps[i]) == len && memcmp(m->testdeps[i], name, (size_t)len) == 0) { in_test = 1; break; }
    if (!in_test) return 0;
    for (int i = 0; i < m->ndeps; i++)         /* listed in BOTH = a normal dependency */
        if ((int)strlen(m->deps[i]) == len && memcmp(m->deps[i], name, (size_t)len) == 0) return 0;
    return 1;
}

int tc_manifest_declares(const tc_manifest *m, const char *name) {
    for (int i = 0; i < m->ndeps; i++) if (strcmp(m->deps[i], name) == 0) return 1;
    for (int i = 0; i < m->ntestdeps; i++) if (strcmp(m->testdeps[i], name) == 0) return 1;
    return 0;
}

void tc_manifest_free(tc_manifest *m) {
    for (int i = 0; i < m->ndeps; i++) free(m->deps[i]);
    for (int i = 0; i < m->ntestdeps; i++) free(m->testdeps[i]);
    m->ndeps = m->ntestdeps = 0;
    m->found = 0;
}
