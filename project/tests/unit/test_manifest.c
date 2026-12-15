/* Unit: tc_manifest — module.json discovery + the JSON subset reader + the two classification
 * predicates TCE01010 rests on.
 *
 * This suite needs REAL FILES: tc_manifest_load walks up the filesystem looking for a module.json
 * and fopen()s it, so there is nothing to test without one on disk. They go to a private temp
 * directory and are removed afterwards — the previous version wrote `unit-scratch/` into whatever
 * directory you happened to run from, and never cleaned it up. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#if defined(_WIN32)
/* No unistd.h. The calls this suite needs are spelled with an underscore
   in the UCRT, and _mkdir takes no mode — permissions on the fixtures are not
   what is being tested, so dropping the argument loses nothing. */
#include <direct.h>
#include <process.h>
#define mkdir(p, m) _mkdir(p)
#define rmdir(p)    _rmdir(p)
#define getpid()    _getpid()
#define chdir(p)    _chdir(p)
#define getcwd(b, n) _getcwd(b, (int)(n))
#else
#include <unistd.h>
#endif
#include "tc_manifest.h"
#include "tc_unit.h"

/* Under the BUILD TREE, which is already gitignored, and pinned at compile time so it does not
 * depend on the working directory — writing it CWD-relative is what used to litter the repo.
 * Suffixed per process so two concurrent runs cannot fight over the fixtures. */
#ifndef TC_UNIT_SCRATCH
#define TC_UNIT_SCRATCH "unit-scratch"      /* fallback if built outside CMake */
#endif
static const char *scratch(void) {
    static char dir[512];
    if (!dir[0]) snprintf(dir, sizeof dir, "%s/manifest-%ld", TC_UNIT_SCRATCH, (long)getpid());
    return dir;
}

static const char *deep_dirs[] = { "src/d1", "src/d1/d2", "src/d1/d2/d3", "src/d1/d2/d3/d4",
    "src/d1/d2/d3/d4/d5", "src/d1/d2/d3/d4/d5/d6", "src/d1/d2/d3/d4/d5/d6/d7",
    "src/d1/d2/d3/d4/d5/d6/d7/d8", "src/d1/d2/d3/d4/d5/d6/d7/d8/d9",
    "src/d1/d2/d3/d4/d5/d6/d7/d8/d9/d10", "src/d1/d2/d3/d4/d5/d6/d7/d8/d9/d10/d11",
    "src/d1/d2/d3/d4/d5/d6/d7/d8/d9/d10/d11/d12", "src/d1/d2/d3/d4/d5/d6/d7/d8/d9/d10/d11/d12/d13",
    "src/d1/d2/d3/d4/d5/d6/d7/d8/d9/d10/d11/d12/d13/d14",
    "src/d1/d2/d3/d4/d5/d6/d7/d8/d9/d10/d11/d12/d13/d14/d15",
    "src/d1/d2/d3/d4/d5/d6/d7/d8/d9/d10/d11/d12/d13/d14/d15/d16" };
#define NDEEP ((int)(sizeof deep_dirs / sizeof deep_dirs[0]))
static const char *side_dirs[] = { "side", "side/a", "side/a/sub", "side/b", "side/b/src" };
#define NSIDE ((int)(sizeof side_dirs / sizeof side_dirs[0]))

static void scratch_clean(void) {
    char p[512];
    snprintf(p, sizeof p, "%s/module.json", scratch()); remove(p);
    snprintf(p, sizeof p, "%s/side/a/module.json", scratch()); remove(p);
    snprintf(p, sizeof p, "%s/side/b/module.json", scratch()); remove(p);
    for (int i = NSIDE - 1; i >= 0; i--) { snprintf(p, sizeof p, "%s/%s", scratch(), side_dirs[i]); rmdir(p); }
    for (int i = NDEEP - 1; i >= 0; i--) { snprintf(p, sizeof p, "%s/%s", scratch(), deep_dirs[i]); rmdir(p); }
    snprintf(p, sizeof p, "%s/src", scratch());         rmdir(p);
    snprintf(p, sizeof p, "%s/tests", scratch());       rmdir(p);
    rmdir(scratch());
    rmdir(TC_UNIT_SCRATCH);   /* fails harmlessly if a concurrent run still has a directory here */
}

static void write_file(const char *rel, const char *content) {
    char p[512];
    snprintf(p, sizeof p, "%s/%s", scratch(), rel);
    FILE *f = fopen(p, "wb");
    if (f) { fputs(content, f); fclose(f); }
}

void suite_manifest(void) {
    mkdir(TC_UNIT_SCRATCH, 0777);
    mkdir(scratch(), 0777);
    char srcdir[512], testdir[512];
    snprintf(srcdir, sizeof srcdir, "%s/src", scratch());   mkdir(srcdir, 0777);
    snprintf(testdir, sizeof testdir, "%s/tests", scratch()); mkdir(testdir, 0777);

    write_file("module.json",
        "{\n"
        "  \"name\": \"demo\", \"version\": \"1.0.0\",\n"
        "  \"compiler\": { \"target\": \"runnable\", \"nested\": { \"deep\": [1, 2, {\"a\": true}] } },\n"
        "  \"test\": \"tests\",\n"
        "  \"dependencies\": { \"moon/util\": \"^1.0\", \"acme/log\": \"~2\" },\n"
        "  \"testDependencies\": { \"moon/mock\": \"^2.0\", \"moon/util\": \"^1.0\" }\n"
        "}\n");

    char probe[512];
    snprintf(probe, sizeof probe, "%s/src/main.tc", scratch());

    tc_manifest m;
    T_ASSERT(tc_manifest_load(probe, &m) == 1);              /* walk-up finds it */
    T_ASSERT_EQ_I(m.ndeps, 2);
    T_ASSERT_EQ_I(m.ntestdeps, 2);

    /* test-only = in testDependencies AND NOT in dependencies */
    T_ASSERT(tc_manifest_is_testonly_dep(&m, "moon/mock", 9) == 1);
    T_ASSERT(tc_manifest_is_testonly_dep(&m, "moon/util", 9) == 0);   /* in both = normal */
    T_ASSERT(tc_manifest_is_testonly_dep(&m, "acme/log", 8) == 0);
    T_ASSERT(tc_manifest_is_testonly_dep(&m, "no/where", 8) == 0);

    /* test-file classification is prefix-of-test-dir with a path boundary */
    char tf[1200], sf[1200], tricky[1200];
    snprintf(tf, sizeof tf, "%s/tests/spec.tc", m.root);
    snprintf(sf, sizeof sf, "%s/src/main.tc", m.root);
    snprintf(tricky, sizeof tricky, "%s/tests2/spec.tc", m.root);   /* prefix but not the folder */
    T_ASSERT(tc_manifest_is_test_file(&m, tf) == 1);
    T_ASSERT(tc_manifest_is_test_file(&m, sf) == 0);
    T_ASSERT(tc_manifest_is_test_file(&m, tricky) == 0);
    tc_manifest_free(&m);

    /* a relative path is walked from its real folder: run from the project root */
    char cwd[1024], real_root[1024];
    T_ASSERT(getcwd(cwd, sizeof cwd) != NULL);
    T_ASSERT(chdir(scratch()) == 0);
    T_ASSERT(getcwd(real_root, sizeof real_root) != NULL);
    T_ASSERT(tc_manifest_load("src/main.tc", &m) == 1);       /* src/ has none; ./module.json */
    T_ASSERT_EQ_S(m.root, real_root);
    T_ASSERT_EQ_I(m.ndeps, 2);
    T_ASSERT(tc_manifest_is_test_file(&m, "tests/spec.tc") == 1);
    T_ASSERT(tc_manifest_is_test_file(&m, "./tests/spec.tc") == 1);
    T_ASSERT(tc_manifest_is_test_file(&m, "src/main.tc") == 0);
    T_ASSERT(tc_manifest_is_test_file(&m, "tests2/spec.tc") == 0);
    tc_manifest_free(&m);
    T_ASSERT(tc_manifest_load("main.tc", &m) == 1);           /* a bare file name */
    T_ASSERT_EQ_S(m.root, real_root);
    tc_manifest_free(&m);
    T_ASSERT(chdir("src") == 0);
    T_ASSERT(tc_manifest_load("../src/main.tc", &m) == 1);
    T_ASSERT_EQ_S(m.root, real_root);
    tc_manifest_free(&m);
    T_ASSERT(tc_manifest_load("main.tc", &m) == 1);           /* inside src/: the walk goes above the current folder */
    T_ASSERT_EQ_S(m.root, real_root);
    T_ASSERT(tc_manifest_is_test_file(&m, "../tests/spec.tc") == 1);
    T_ASSERT(tc_manifest_is_test_file(&m, "main.tc") == 0);
    tc_manifest_free(&m);
    T_ASSERT(chdir(real_root) == 0);

    /* more than sixteen folders deep */
    char p[512];
    for (int i = 0; i < NDEEP; i++) { snprintf(p, sizeof p, "%s/%s", scratch(), deep_dirs[i]); mkdir(p, 0777); }
    snprintf(p, sizeof p, "%s/main.tc", deep_dirs[NDEEP - 1]);
    T_ASSERT(tc_manifest_load(p, &m) == 1);
    T_ASSERT_EQ_S(m.root, real_root);
    tc_manifest_free(&m);

    /* a sibling reached with ../..: the walk follows the file, not the current folder */
    for (int i = 0; i < NSIDE; i++) { snprintf(p, sizeof p, "%s/%s", scratch(), side_dirs[i]); mkdir(p, 0777); }
    write_file("side/a/module.json", "{ \"name\": \"a\" }");
    T_ASSERT(chdir("side/a/sub") == 0);
    if (tc_manifest_load("../../b/src/main.tc", &m) == 1)
        T_ASSERT(strcmp(m.name, "a") != 0);
    tc_manifest_free(&m);
    write_file("side/b/module.json", "{ \"name\": \"b\" }");
    T_ASSERT(tc_manifest_load("../../b/src/main.tc", &m) == 1);
    T_ASSERT_EQ_S(m.name, "b");
    tc_manifest_free(&m);
    T_ASSERT(chdir(cwd) == 0);

    /* "test": "./tests" seen from the project's parent folder */
    write_file("module.json", "{ \"test\": \"./tests\" }");
    T_ASSERT(chdir(scratch()) == 0);
    T_ASSERT(chdir("..") == 0);
    const char *base = strrchr(scratch(), '/') + 1;
    snprintf(p, sizeof p, "%s/src/main.tc", base);
    T_ASSERT(tc_manifest_load(p, &m) == 1);
    snprintf(p, sizeof p, "%s/tests/spec.tc", base);
    T_ASSERT(tc_manifest_is_test_file(&m, p) == 1);
    snprintf(p, sizeof p, "./%s/./tests/spec.tc", base);
    T_ASSERT(tc_manifest_is_test_file(&m, p) == 1);
    T_ASSERT(tc_manifest_is_test_file(&m, tf) == 1);
    snprintf(p, sizeof p, "%s/src/main.tc", base);
    T_ASSERT(tc_manifest_is_test_file(&m, p) == 0);
    tc_manifest_free(&m);
    T_ASSERT(chdir(cwd) == 0);

    /* a test folder written with a trailing separator still matches */
    write_file("module.json", "{ \"test\": \"tests/\" }");
    T_ASSERT(tc_manifest_load(probe, &m) == 1);
    T_ASSERT(tc_manifest_is_test_file(&m, tf) == 1);
    T_ASSERT(tc_manifest_is_test_file(&m, sf) == 0);
    T_ASSERT(tc_manifest_is_test_file(&m, tricky) == 0);
    tc_manifest_free(&m);

    /* malformed JSON behaves as absent (never blocks a compile) */
    write_file("module.json", "{ \"dependencies\": { \"a/b\" ");
    T_ASSERT(tc_manifest_load(probe, &m) == 0);
    T_ASSERT(tc_manifest_is_testonly_dep(&m, "a/b", 3) == 0);
    tc_manifest_free(&m);

    /* escaped keys + empty objects parse; no test folder configured */
    write_file("module.json",
        "{ \"test\": \"\", \"dependencies\": {}, \"testDependencies\": { \"we\\\"ird/x\": \"1\" } }");
    T_ASSERT(tc_manifest_load(probe, &m) == 1);
    T_ASSERT_EQ_I(m.ntestdeps, 1);
    T_ASSERT_EQ_S(m.testdeps[0], "we\"ird/x");
    T_ASSERT(tc_manifest_is_test_file(&m, tf) == 0);         /* "" = none configured */
    tc_manifest_free(&m);

    /* no module.json anywhere sensible → not found */
    write_file("module.json", "");                            /* empty file = malformed */
    T_ASSERT(tc_manifest_load(probe, &m) == 0);
    tc_manifest_free(&m);

    scratch_clean();
}
