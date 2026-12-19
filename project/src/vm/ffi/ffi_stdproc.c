
#include "tvapi.h"
#include "../tv_ffi_raw.h"
#include "../tcffi/tvffi_desc.h"
#include "vendor/subprocess/subprocess.h"

#include <stdlib.h>
#include <string.h>
#include <errno.h>
#if !defined(_WIN32)
#include <limits.h>
#include <paths.h>
#include <sys/stat.h>
#endif

static void child_finalizer(void *ptr) {
    if (ptr) tv_subprocess_destroy((tv_subprocess *)ptr);
}

static const char *read_str(tv_core *core, tv_reg *args, int idx) {
    tv_string *s = (tv_string *)(uintptr_t)args[idx].ptr;
    return (s && s->data) ? tvffi_cstr(core, s) : "";
}

static const char **build_argv(tv_core *core, tv_array *arr, int *refused) {
    size_t n = (size_t)arr->len;
    if (n >= SIZE_MAX / sizeof(char *)) return NULL;
    const char **v = (const char **)malloc((n + 1) * sizeof(char *));
    if (!v) return NULL;
    for (size_t i = 0; i < n; i++) {
        tv_string *s = (tv_string *)(uintptr_t)((uintptr_t *)arr->data)[i];
        v[i] = (s && s->header.type == TV_OBJ_STRING && s->data)
             ? tvffi_cstr(core, s) : "";
        if (!v[i]) *refused = 1;
    }
    v[n] = NULL;
    return v;
}

static tv_subprocess *get_child(tv_reg *args, int idx) {
    tv_uobj *hdl = (tv_uobj *)(uintptr_t)args[idx].ptr;
    return hdl ? (tv_subprocess *)hdl->ptr : NULL;
}

#if !defined(_WIN32)
/* Use the parent's PATH even when the child gets a replacement environment.
 * Keep argv[0] as supplied and let posix_spawn apply the child's cwd. */
static tv_subprocess *spawn_on_path(tv_subprocess_options *opts, const char **argv,
                                    const char *path, tv_subprocess_error *err) {
    const char *name = argv[0];
    size_t n = strlen(name);
    char file[PATH_MAX];
    if (!n) {
        *err = TV_SP_ERR_NOTFOUND;
        return NULL;
    }
#if defined(__GLIBC__)
    /* glibc searches CS_PATH in this order when PATH is absent. */
    if (!path) path = "/bin:/usr/bin";
#else
    if (!path) path = _PATH_DEFPATH;
#endif

    opts->argv0 = name;
    tv_subprocess_error failure = TV_SP_ERR_NOTFOUND;
    const char *next;
    for (const char *dir = path; dir; dir = next) {
        size_t len = strcspn(dir, ":");
        next = dir[len] ? dir + len + 1 : NULL;
        size_t prefix = len ? len + 1 : 0;
        if (prefix >= sizeof file || n >= sizeof file - prefix) continue;
        if (len) {
            memcpy(file, dir, len);
            file[len] = '/';
        }
        memcpy(file + prefix, name, n + 1);

        /* Skip missing files before creating pipes. With a custom cwd, only
         * the child can interpret relative paths. Spawn decides executability. */
        struct stat st;
        if ((!opts->cwd || file[0] == '/') && stat(file, &st) < 0 &&
            (errno == ENOENT || errno == ENOTDIR)) continue;

        argv[0] = file;
        tv_subprocess *child = tv_subprocess_spawn(opts, err);
        argv[0] = name;
        if (child) return child;
        if (*err == TV_SP_ERR_PERM) failure = TV_SP_ERR_PERM;
        else if (*err != TV_SP_ERR_NOTFOUND) return NULL;
    }
    *err = failure;
    return NULL;
}
#endif

static tv_subprocess *spawn_child(tv_subprocess_options *opts, const char **argv,
                                  tv_subprocess_error *err) {
    opts->argv = argv;
#if defined(_WIN32)
    opts->inherit_env = !opts->envp;
    opts->search_path = 1;
    return tv_subprocess_spawn(opts, err);
#else
    int search = !strchr(argv[0], '/');
    if (opts->envp) {
        if (!search) return tv_subprocess_spawn(opts, err);
        char *path = tvffi_host->env_get("PATH");
        tv_subprocess *child = spawn_on_path(opts, argv, path, err);
        tvffi_host->env_free(path);
        return child;
    }

    /* Inheritance and lookup must observe the same environment version. */
    char **inherited = tvffi_host->env_snapshot(NULL);
    opts->envp = (const char *const *)inherited;
    const char *path = NULL;
    if (search) {
        for (size_t i = 0; inherited[i]; i++) {
            if (strncmp(inherited[i], "PATH=", 5) == 0) {
                path = inherited[i] + 5;
                break;
            }
        }
    }
    tv_subprocess *child = search ? spawn_on_path(opts, argv, path, err)
                                  : tv_subprocess_spawn(opts, err);
    opts->envp = NULL;
    tvffi_host->env_free(inherited);
    return child;
#endif
}

static void ffi_proc_spawn(tv_core *core, tv_reg *args) {
    const char *program = read_str(core, args, 0);
    tv_array   *argv_arr = (tv_array *)(uintptr_t)args[1].ptr;
    tv_array   *envp_arr = (tv_array *)(uintptr_t)args[2].ptr;
    const char *cwd      = read_str(core, args, 3);
    int         flags    = (int)args[4].i64;

    if ((argv_arr && !tv_array_is_ptr_array(argv_arr)) ||
        (envp_arr && !tv_array_is_ptr_array(envp_arr))) {
        args[0].ptr = 0;
        args[1].i64 = (int64_t)TV_SP_ERR_INVALID;
        return;
    }

    int refused = !program || !cwd;

    int has_args = argv_arr && argv_arr->len;
    int has_env = envp_arr && envp_arr->len;
    const char **argv = has_args ? build_argv(core, argv_arr, &refused) : NULL;
    const char **envp = has_env ? build_argv(core, envp_arr, &refused) : NULL;

    if (refused || (has_args && !argv) || (has_env && !envp)) {
        free(argv);
        free(envp);
        args[0].ptr = 0;
        args[1].i64 = refused ? TV_SP_ERR_INVALID : TV_SP_ERR_NOMEM;
        return;
    }

    tv_subprocess_options opts;
    memset(&opts, 0, sizeof(opts));

    const char *fallback[2] = { program, NULL };
    opts.envp = envp;
    opts.cwd         = (cwd && cwd[0]) ? cwd : NULL;

    opts.in.kind  = (flags & 0x01) ? TV_SP_STDIO_PIPE    : TV_SP_STDIO_INHERIT;
    opts.out.kind = (flags & 0x02) ? TV_SP_STDIO_PIPE    : TV_SP_STDIO_INHERIT;
    opts.err.kind = (flags & 0x04) ? TV_SP_STDIO_PIPE    : TV_SP_STDIO_INHERIT;
    opts.combine_stderr = (flags & 0x08) ? 1 : 0;

    tv_subprocess_error err = TV_SP_OK;
    tv_subprocess *child = spawn_child(&opts, argv ? argv : fallback, &err);

    free(argv);
    free(envp);

    if (!child) {
        args[0].ptr = 0;
        args[1].i64 = (int64_t)err;
        return;
    }

    tv_uobj *hdl = tvffi_uobj_new(core, (uintptr_t)child, child_finalizer);
    TV_FFI_SET_PTR(core, args, 0, hdl);
    args[1].i64 = 0;
}

static void ffi_proc_pid(tv_core *core, tv_reg *args) {
    tv_subprocess *p = get_child(args, 0);
    args[0].i64 = p ? (int64_t)tv_subprocess_pid(p) : 0;
}

static void ffi_proc_write_stdin(tv_core *core, tv_reg *args) {
    tv_subprocess *p   = get_child(args, 0);
    tv_array      *arr = (tv_array *)(uintptr_t)args[1].ptr;
    uint32_t       len = (uint32_t)args[2].u64;

    if (!p || !arr || !arr->data) { args[0].i64 = -EINVAL; return; }
    size_t n = (size_t)(len < arr->len ? len : arr->len);
    ssize_t r = tv_subprocess_write_stdin(p, arr->data, n);
    args[0].i64 = (int64_t)r;
}

static void ffi_proc_read_stdout(tv_core *core, tv_reg *args) {
    tv_subprocess *p   = get_child(args, 0);
    tv_array      *arr = (tv_array *)(uintptr_t)args[1].ptr;
    uint32_t       len = (uint32_t)args[2].u64;

    if (!p || !arr || !arr->data) { args[0].i64 = -EINVAL; return; }
    size_t n = (size_t)(len < arr->len ? len : arr->len);
    ssize_t r = tv_subprocess_read_stdout(p, arr->data, n);
    args[0].i64 = (int64_t)r;
}

static void ffi_proc_read_stderr(tv_core *core, tv_reg *args) {
    tv_subprocess *p   = get_child(args, 0);
    tv_array      *arr = (tv_array *)(uintptr_t)args[1].ptr;
    uint32_t       len = (uint32_t)args[2].u64;

    if (!p || !arr || !arr->data) { args[0].i64 = -EINVAL; return; }
    size_t n = (size_t)(len < arr->len ? len : arr->len);
    ssize_t r = tv_subprocess_read_stderr(p, arr->data, n);
    args[0].i64 = (int64_t)r;
}

static void ffi_proc_close_stdin(tv_core *core, tv_reg *args) {
    tv_subprocess *p = get_child(args, 0);
    if (!p) { args[0].i64 = -EINVAL; return; }
    args[0].i64 = (int64_t)tv_subprocess_close_stdin(p);
}

static void ffi_proc_wait(tv_core *core, tv_reg *args) {
    tv_subprocess *p = get_child(args, 0);
    if (!p) {
        args[0].i64 = 0; args[1].i64 = 0; args[2].i64 = -EINVAL;
        return;
    }
    tv_subprocess_status st;
    tv_subprocess_error  err = tv_subprocess_wait(p, &st);
    if (err != TV_SP_OK) {
        args[0].i64 = 0; args[1].i64 = 0; args[2].i64 = (int64_t)err;
        return;
    }
    int exit_code = st.signaled ? st.term_signal : st.exit_code;
    args[0].i64 = (int64_t)exit_code;
    args[1].i64 = (int64_t)st.signaled;
    args[2].i64 = 0;
}

static void ffi_proc_try_wait(tv_core *core, tv_reg *args) {
    tv_subprocess *p = get_child(args, 0);
    if (!p) {
        args[0].i64 = 0; args[1].i64 = 0; args[2].i64 = 0;
        return;
    }
    tv_subprocess_status st;
    tv_subprocess_error  err = tv_subprocess_poll(p, &st);
    if (err != TV_SP_OK) {
        args[0].i64 = 0; args[1].i64 = 0; args[2].i64 = 0;
        return;
    }
    int exited    = st.exited ? 1 : 0;
    int exit_code = st.signaled ? st.term_signal : st.exit_code;
    args[0].i64 = (int64_t)exited;
    args[1].i64 = exited ? (int64_t)exit_code : 0;
    args[2].i64 = exited ? (int64_t)st.signaled : 0;
}

static void ffi_proc_signal(tv_core *core, tv_reg *args) {
    tv_subprocess *p   = get_child(args, 0);
    int            sig = (int)args[1].i64;
    if (!p) { args[0].i64 = -EINVAL; return; }
    args[0].i64 = (int64_t)tv_subprocess_signal(p, sig);
}

static void ffi_proc_terminate(tv_core *core, tv_reg *args) {
    tv_subprocess *p = get_child(args, 0);
    if (!p) { args[0].i64 = -EINVAL; return; }
    args[0].i64 = (int64_t)tv_subprocess_terminate(p);
}

static void ffi_proc_kill(tv_core *core, tv_reg *args) {
    tv_subprocess *p = get_child(args, 0);
    if (!p) { args[0].i64 = -EINVAL; return; }
    args[0].i64 = (int64_t)tv_subprocess_kill(p);
}




#define BLK TVFFI_SIG_FLAG_BLOCKING

static const tvffi_plugin_method_desc k_methods[] = {
    {  0, 0, { "proc_spawn",       BLK, 5, 2 }, ffi_proc_spawn       },
    {  1, 0, { "proc_pid",         0,   1, 1 }, ffi_proc_pid         },
    {  2, 0, { "proc_write_stdin", BLK, 3, 1 }, ffi_proc_write_stdin },
    {  3, 0, { "proc_read_stdout", BLK, 3, 1 }, ffi_proc_read_stdout },
    {  4, 0, { "proc_read_stderr", BLK, 3, 1 }, ffi_proc_read_stderr },
    {  5, 0, { "proc_close_stdin", 0,   1, 1 }, ffi_proc_close_stdin },
    {  6, 0, { "proc_wait",        BLK, 1, 3 }, ffi_proc_wait        },
    {  7, 0, { "proc_try_wait",    0,   1, 3 }, ffi_proc_try_wait    },
    {  8, 0, { "proc_signal",      0,   2, 1 }, ffi_proc_signal      },
    {  9, 0, { "proc_terminate",   0,   1, 1 }, ffi_proc_terminate   },
    { 10, 0, { "proc_kill",        0,   1, 1 }, ffi_proc_kill        },
};

static const tvffi_plugin_library_desc k_lib = {
    .abi_version  = TVFFI_PLUGIN_ABI_VERSION,
    .library_name = "stdproc",
    .num_methods  = 11,
    .reserved     = 0,
    .methods      = k_methods,
};

TVFFI_PLUGIN_HOST_STORAGE

DYNLIB_EXPORT const tvffi_plugin_library_desc* typev_ffi_open(const tvffi_host_api* host) {
    TVFFI_PLUGIN_BIND_HOST(host);

    return &k_lib;
}
