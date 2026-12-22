#include "typev.h"
#include "tcffi/tvffi_host.h"
#include "tcffi/tvffi_plugin.h"
#include "vendor/subprocess/subprocess.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#include <tlhelp32.h>
#define test_pid() GetCurrentProcessId()

static int resources(void) {
    DWORD count;
    return GetProcessHandleCount(GetCurrentProcess(), &count) ? (int)count : -1;
}

static int no_children(void) {
    HANDLE list = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (list == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W entry = { .dwSize = sizeof(entry) };
    BOOL found = Process32FirstW(list, &entry);
    while (found && entry.th32ParentProcessID != test_pid())
        found = Process32NextW(list, &entry);
    int empty = !found && GetLastError() == ERROR_NO_MORE_FILES;
    CloseHandle(list);
    return empty;
}
#else
#include <dirent.h>
#include <sys/wait.h>
#include <unistd.h>
#define test_pid() getpid()

static int resources(void) {
    DIR* dir = opendir("/dev/fd");
    if (!dir) return -1;
    int count = 0;
    struct dirent* entry;
    while ((entry = readdir(dir)))
        if (entry->d_name[0] != '.' && atoi(entry->d_name) != dirfd(dir)) count++;
    closedir(dir);
    return count;
}

static int no_children(void) {
    pid_t pid;
    do { pid = waitpid(-1, NULL, 0); } while (pid < 0 && errno == EINTR);
    return pid < 0 && errno == ECHILD;
}
#endif

extern const tvffi_plugin_library_desc* typev_ffi_open(const tvffi_host_api* host);

static void* refuse_alloc(tv_core* core, size_t size, int type) {
    (void)core; (void)size; (void)type;
    return NULL;
}

static int refuse_registration(tv_core* core, void* obj) {
    (void)core; (void)obj;
    return 0;
}

static tv_string text(const char* s) {
    tv_string str = {0};
    str.header.type = TV_OBJ_STRING;
    str.data = (uint8_t*)s;
    str.len = strlen(s);
    return str;
}

static const void* denied;

static int check_type(const void* obj, int type) {
    return tv_ffi_host_table()->object_has_type(obj, type) && obj != denied;
}

static int64_t lookup(tv_ffi_func fn, const tv_array* env, const tv_string* key) {
    tv_reg args[] = { { .ptr = (uintptr_t)env }, { .ptr = (uintptr_t)key } };
    fn(NULL, args);
    return args[0].i64;
}

static int check_environment(void) {
    static tvffi_host_api host;
    host = *tv_ffi_host_table();
    host.object_has_type = NULL;
    if (typev_ffi_open(&host)) return 1;
    host.gc_alloc = refuse_alloc;
    host.object_has_type = check_type;
    const tvffi_plugin_library_desc* plugin = typev_ffi_open(&host);
    if (!plugin || plugin->num_methods < 13) return 1;
    tv_ffi_func find = plugin->methods[12].fn;
    tv_string entry = text("KEY=value"), key = text("KEY"), missing = text("MISSING");
    uintptr_t slot = (uintptr_t)&entry;
    tv_array env = { .len = 1, .esize = sizeof(slot), .data = (uint8_t*)&slot };
    tvgc_hdr_store(&env, TV_OBJ_ARRAY_PTR | TVGC_SHARED_BIT);
    denied = &env;
    int ok = 1;
    for (int i = 1; i <= 2; i++) {
        tv_reg args[5] = {0};
        args[0].ptr = (uintptr_t)&key;
        args[i].ptr = (uintptr_t)&env;
        plugin->methods[0].fn(NULL, args);
        ok &= !args[0].ptr && args[1].i64 == TV_SP_ERR_INVALID;
    }
    printf("proc_spawn vector rejection: %s\n", ok ? "PASS" : "FAIL");
    denied = NULL;
    ok &= lookup(find, &env, &key) == 0 && lookup(find, &env, &missing) == -1;
    const void* inputs[] = { &env, &key, &entry };
    for (size_t i = 0; i < sizeof(inputs) / sizeof(inputs[0]); i++) {
        denied = inputs[i];
        ok &= lookup(find, &env, &key) == -EINVAL;
    }
    denied = NULL;
    ok &= lookup(find, NULL, &key) == -EINVAL && lookup(find, &env, NULL) == -EINVAL;
    slot = 0;
    ok &= lookup(find, &env, &key) == -EINVAL;
    slot = (uintptr_t)&entry;
    env.esize = 1;
    ok &= lookup(find, &env, &key) == -EINVAL;
    env.esize = sizeof(slot);
    env.header.type = TV_OBJ_ARRAY;
    ok &= lookup(find, &env, &key) == -EINVAL;
    printf("proc_env_index host checks: %s\n", ok ? "PASS" : "FAIL");
    return !ok;
}

static int read_output(tv_ffi_func fn, tv_core* core, tv_uobj* h, tv_array* out, tv_array* err, int expected) {
    tv_reg args[] = { { .ptr = (uintptr_t)h }, { .ptr = (uintptr_t)out }, { .ptr = (uintptr_t)err } };
    fn(core, args);
    return args[0].i64 == expected && args[1].i64 == 0;
}

static int check_output(tv_ffi_func fn, tv_core* core, tv_uobj* h) {
    uint8_t bytes[2];
    tv_array out = { .header.type = TV_OBJ_ARRAY, .len = 1, .esize = 1, .data = &bytes[0] };
    tv_array err = { .header.type = TV_OBJ_ARRAY, .len = 1, .esize = 1, .data = &bytes[1] };
    denied = &err;
    int ok = read_output(fn, core, h, &out, &err, -EINVAL);
    denied = NULL;
    ok &= read_output(fn, core, h, NULL, &err, -EINVAL);
    out.esize = 2;
    ok &= read_output(fn, core, h, &out, &err, -EINVAL);
    out.esize = 1;
    out.header.type = TV_OBJ_ARRAY_PTR;
    ok &= read_output(fn, core, h, &out, &err, -EINVAL);
    tvgc_hdr_store(&out, TV_OBJ_ARRAY | TVGC_REALGRAY_BIT);
    ok &= read_output(fn, core, h, &out, &err, 1) && bytes[0] == 'Y';
    printf("proc_read_output host checks: %s\n", ok ? "PASS" : "FAIL");
    return ok;
}

enum scenario {
    FAIL_ALLOC, FAIL_REGISTER, MISSING_CHILD, START_CHILD, READ_OUTPUT,
#ifndef _WIN32
    REAP_BEFORE_WAIT, REAP_BEFORE_POLL,
#endif
    SCENARIO_COUNT
};

#ifndef _WIN32
static int check_missing_status(const tvffi_plugin_library_desc* plugin, tv_core* core,
                                tv_uobj* h, enum scenario scenario) {
    tv_reg args[3] = { { .ptr = (uintptr_t)h } };
    plugin->methods[1].fn(core, args);
    pid_t pid = (pid_t)args[0].i64;
    if (pid <= 0) return 0;
    int status;
    pid_t rc;
    do { rc = waitpid(pid, &status, 0); } while (rc < 0 && errno == EINTR);
    if (rc != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 17) return 0;
    int ok = 1;
    for (int i = 0; i < 3; i++) {
        int poll = (scenario == REAP_BEFORE_POLL) ^ (i & 1);
        args[0].ptr = (uintptr_t)h;
        plugin->methods[poll ? 7 : 6].fn(core, args);
        ok &= !args[0].i64 && !args[1].i64 && args[2].i64 == (poll ? 0 : TV_SP_ERR_SYSTEM);
    }
    return ok;
}
#endif

static int check_spawn(const char* self, enum scenario scenario) {
    static tvffi_host_api host;
    host = *tv_ffi_host_table();
    if (scenario == FAIL_ALLOC) host.gc_alloc = refuse_alloc;
    if (scenario == FAIL_REGISTER) host.gc_register_finalizer = refuse_registration;
    host.object_has_type = check_type;
    const tvffi_plugin_library_desc* plugin = typev_ffi_open(&host);
    if (!plugin || plugin->num_methods < 12) return 1;

    char marker[64];
    snprintf(marker, sizeof(marker), "typev-proc-%lu.tmp", (unsigned long)test_pid());
    FILE* file = fopen(marker, "wbx");
    if (!file) return 1;
    fclose(file);
    tv_string program = text(scenario == MISSING_CHILD ? "./typev-missing-child.exe" : self);
    tv_string name = text("child alias"), path = text(marker);
    tv_string mode = text(scenario == READ_OUTPUT ? "--output" : "--mark");
    uintptr_t words[] = { (uintptr_t)&name, (uintptr_t)&mode, (uintptr_t)&path };
    tv_array argv = {0};
    argv.header.type = TV_OBJ_ARRAY_PTR;
    argv.esize = sizeof(uintptr_t);
    argv.data = (uint8_t*)words;
    argv.len = 3;
    tv_reg args[5] = {0};
    args[0].ptr = (uintptr_t)&program;
    args[1].ptr = (uintptr_t)&argv;
    args[4].i64 = 7;
    tv_core core = {0};
    core.gc = tv_gc_init();
    if (!core.gc) { remove(marker); return 1; }
    int before = resources();
    denied = scenario == READ_OUTPUT ? &mode : NULL;
    plugin->methods[0].fn(&core, args);
    denied = NULL;
    tv_uobj* h = (tv_uobj*)args[0].ptr;
    int64_t result = args[1].i64;
    int started = scenario >= START_CHILD;
    int expected = started ? TV_SP_OK :
                   scenario == MISSING_CHILD ? TV_SP_ERR_NOTFOUND : TV_SP_ERR_NOMEM;
    int ok = result == expected && !!h == started;
    if (h) {
        if (!h->ptr || !h->dealloc || resources() < before + 3) ok = 0;
        if (scenario == READ_OUTPUT) ok &= check_output(plugin->methods[11].fn, &core, h);
#ifndef _WIN32
        if (scenario == REAP_BEFORE_WAIT || scenario == REAP_BEFORE_POLL) {
            ok &= check_missing_status(plugin, &core, h, scenario);
        } else
#endif
        {
            plugin->methods[6].fn(&core, args);
            if (args[0].i64 != 17 || args[1].i64 || args[2].i64) ok = 0;
        }
    }

    size_t finalized = tvgc_run_finalizers_all(core.gc);
    if (finalized != (started || scenario == MISSING_CHILD)) ok = 0;
    if (h && (h->ptr || h->dealloc)) ok = 0;
    if (tvgc_run_finalizers_all(core.gc)) ok = 0;
    tv_gc_destroy(core.gc);
    int after = resources();
    int empty = no_children();
    file = fopen(marker, "rb");
    int ran = file ? fgetc(file) == 'x' : -1;
    if (file) fclose(file);
    if (remove(marker) || ran != started) ok = 0;
    if (before < 0 || before != after || !empty) ok = 0;
    printf("proc_spawn case %d: error %lld, resources %d -> %d, ran %d, "
           "no children %d, finalized %zu: %s\n", scenario, (long long)result,
           before, after, ran, empty, finalized, ok ? "PASS" : "FAIL");
    return !ok;
}

int main(int argc, char** argv) {
    if (argc == 3) {
        if (argv[1][0] && strcmp(argv[1], "--mark")) return 4;
        FILE* file = fopen(argv[2], "r+b");
        if (!file) return 2;
        fputc('x', file);
        fclose(file);
        if (!argv[1][0]) fputc('Y', stdout);
        return !strcmp(argv[0], "child alias") ? 17 : 3;
    }
    int failures = check_environment();
    for (int i = FAIL_ALLOC; i < SCENARIO_COUNT; i++)
        failures += check_spawn(argv[0], (enum scenario)i);
    return failures;
}
