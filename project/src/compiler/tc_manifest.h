/* tc_manifest — what the compiler reads from module.json.
 *
 * Locate module.json above the compile root, read the folders and name sets module
 * lookup needs, and answer "is this file a test file?" and "is this scoped package
 * a test-only dependency?". Deliberately NOT a package manager: no fetching, no
 * version solving, no lockfiles (constraint VALUES are ignored). */
#ifndef TC_MANIFEST_H
#define TC_MANIFEST_H

#include <stddef.h>

#define TC_MANIFEST_MAX_DEPS 128

typedef struct {
    int   found;                                /* module.json located + parsed */
    char  root[1024];                           /* directory containing module.json */
    char  test_dir[2048];                       /* real path of the test folder ("" = none configured) */
    char  deps_rel[512];                        /* "deps" ("" = deps) */
    char  deps_root[2048];                      /* real path of the installed dependencies folder */
    char  name[128];                            /* "name" */
    char  source[512];                          /* "source" ("" = the root itself) */
    char  source_root[2048];                    /* real path of the source root */
    char  entry[256];                           /* "compiler": { "entry" } */
    char  target[64];                           /* "compiler": { "target" } */
    int spawn_sharing, dependency_spawn_sharing;
    char *deps[TC_MANIFEST_MAX_DEPS];     int ndeps;       /* keys of "dependencies" (heap-owned) */
    char *testdeps[TC_MANIFEST_MAX_DEPS]; int ntestdeps;   /* keys of "testDependencies" */
} tc_manifest;

/* Walk up from `start_file`'s real directory to the filesystem root looking for module.json;
 * parse it into `m` (m->root is a real path).
 * Returns m->found. Never errors — absent or malformed manifests just mean "not found". */
int  tc_manifest_load(const char *start_file, tc_manifest *m);

/* Read `dir`/module.json itself, without walking up. This is what `typec <dir>` uses:
 * a project is a FOLDER, and its manifest names the entry file. */
int  tc_manifest_load_dir(const char *dir, tc_manifest *m);

/* Build the entry file's path — <root>/<source>/<entry>. Returns 0 if the manifest
 * names no entry. */
int  tc_manifest_entry_path(const tc_manifest *m, char *out, size_t cap);

/* Absolute, with `.`, `..` and links resolved; a missing tail is kept. Returns 0 when that fails. */
int  tc_manifest_real_path(const char *in, char *out, size_t cap);

/* Is the real path `real` the real folder `dir` or inside it? */
int  tc_manifest_path_under(const char *dir, const char *real);

/* Letters, digits and underscores, not starting with a digit. */
int  tc_manifest_is_identifier(const char *s, size_t len);

/* Is every '/'-separated part of "name" an identifier? (no name: true) */
int  tc_manifest_name_valid(const tc_manifest *m);

/* Is `path` inside the manifest's test folder? (false when none configured) */
int  tc_manifest_is_test_file(const tc_manifest *m, const char *path);

/* Is `name` ("scope/pkg") listed in testDependencies AND NOT in dependencies?
 * (listed in both = a normal dependency → false, mirroring the reference) */
int  tc_manifest_is_testonly_dep(const tc_manifest *m, const char *name, int len);

/* Is `name` ("scope/pkg") listed under dependencies or testDependencies? */
int  tc_manifest_declares(const tc_manifest *m, const char *name);

void tc_manifest_free(tc_manifest *m);

#endif
