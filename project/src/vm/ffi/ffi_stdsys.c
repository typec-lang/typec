
#include "tvapi.h"
#include "tv_time.h"
#include "../tv_ffi_raw.h"
#include "../tv_io_platform.h"
#include "../tv_sysinfo.h"
#include <stdlib.h>
#include <string.h>
#include <errno.h>

#if defined(_WIN32)
#  include <windows.h>
#  include <sysinfoapi.h>
#  include <processthreadsapi.h>
#  include <profileapi.h>
#  include <shlobj.h>
#else
#  include <unistd.h>
#  include <sys/types.h>
#  include <pwd.h>
#  if defined(__APPLE__)
#    include <mach/mach_time.h>
#    include <mach/mach_host.h>
#    include <sys/sysctl.h>
#  else
#    include <sys/sysinfo.h>
#  endif
#  include <time.h>
#endif

#define TV_VERSION_STRING "0.1.0"

static void set_str(tv_core* core, tv_reg* args, const char* s) {
    tv_string* str = tvffi_string_new_lossy(core, s, strlen(s));
    TV_FFI_SET_PTR(core, args, 0, str);
}

static void set_str_n(tv_core* core, tv_reg* args, const char* s, size_t n) {
    tv_string* str = tvffi_string_new_lossy(core, s, n);
    TV_FFI_SET_PTR(core, args, 0, str);
}

static void ffi_sys_platform(tv_core* core, tv_reg* args) {
#if defined(__APPLE__)
    set_str(core, args, "darwin");
#elif defined(__linux__)
    set_str(core, args, "linux");
#elif defined(_WIN32)
    set_str(core, args, "windows");
#else
    set_str(core, args, "unknown");
#endif
}

static void ffi_sys_arch(tv_core* core, tv_reg* args) {
#if defined(__aarch64__) || defined(_M_ARM64)
    set_str(core, args, "arm64");
#elif defined(__x86_64__) || defined(_M_X64)
    set_str(core, args, "x64");
#else
    set_str(core, args, "unknown");
#endif
}

static void ffi_sys_hostname(tv_core* core, tv_reg* args) {
    char buf[256];
    buf[0] = '\0';
#if defined(_WIN32)
    DWORD sz = (DWORD)sizeof(buf);
    if (!GetComputerNameA(buf, &sz)) buf[0] = '\0';
#else
    if (gethostname(buf, sizeof(buf)) != 0) buf[0] = '\0';
    buf[sizeof(buf) - 1] = '\0';
#endif
    set_str(core, args, buf);
}

static void ffi_sys_runtime_version(tv_core* core, tv_reg* args) {
    set_str(core, args, TV_VERSION_STRING);
}

static void ffi_sys_pid(tv_core* core, tv_reg* args) {
#if defined(_WIN32)
    args[0].u64 = (uint64_t)GetCurrentProcessId();
#else
    args[0].u64 = (uint64_t)getpid();
#endif
}

static void ffi_sys_homedir(tv_core* core, tv_reg* args) {
#if defined(_WIN32)
    char buf[MAX_PATH];
    buf[0] = '\0';
    if (SUCCEEDED(SHGetFolderPathA(NULL, CSIDL_PROFILE, NULL, 0, buf))) {
        set_str(core, args, buf);
    } else {
        set_str(core, args, "");
    }
#else
    char* home = tvffi_host->env_get("HOME");
    if (home) {
        set_str(core, args, home);
        tvffi_host->env_free(home);
        return;
    }
    struct passwd* pw = getpwuid(getuid());
    set_str(core, args, pw ? pw->pw_dir : "");
#endif
}

static void ffi_sys_tmpdir(tv_core* core, tv_reg* args) {
#if defined(_WIN32)
    char buf[MAX_PATH];
    DWORD len = GetTempPathA((DWORD)sizeof(buf), buf);
    if (len > 0 && len < sizeof(buf)) {
        if (len > 1 && buf[len - 1] == '\\') buf[--len] = '\0';
        set_str(core, args, buf);
    } else {
        set_str(core, args, "C:\\Temp");
    }
#else
    static const char* const names[] = { "TMPDIR", "TMP", "TEMP" };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        char* tmp = tvffi_host->env_get(names[i]);
        if (!tmp) continue;
        size_t len = strlen(tmp);
        if (len > 1 && tmp[len - 1] == '/') len--;
        if (len) set_str_n(core, args, tmp, len);
        tvffi_host->env_free(tmp);
        if (len) return;
    }
    set_str(core, args, "/tmp");
#endif
}

static void ffi_sys_cpu_count(tv_core* core, tv_reg* args) {
#if defined(_WIN32)
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    args[0].u64 = (uint64_t)si.dwNumberOfProcessors;
#else
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    args[0].u64 = (n > 0) ? (uint64_t)n : 1;
#endif
}

static void ffi_sys_total_memory(tv_core* core, tv_reg* args) {
#if defined(_WIN32)
    MEMORYSTATUSEX ms;
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) {
        args[0].u64 = (uint64_t)ms.ullTotalPhys;
    } else {
        args[0].u64 = 0;
    }
#elif defined(__APPLE__)
    int64_t mem = 0;
    size_t sz = sizeof(mem);
    if (sysctlbyname("hw.memsize", &mem, &sz, NULL, 0) == 0) {
        args[0].u64 = (uint64_t)mem;
    } else {
        args[0].u64 = 0;
    }
#else
    struct sysinfo si;
    if (sysinfo(&si) == 0) {
        args[0].u64 = (uint64_t)si.totalram * (uint64_t)si.mem_unit;
    } else {
        args[0].u64 = 0;
    }
#endif
}

static void ffi_sys_page_size(tv_core* core, tv_reg* args) {
#if defined(_WIN32)
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    args[0].u64 = (uint64_t)si.dwPageSize;
#else
    args[0].u64 = (uint64_t)tv_page_size();
#endif
}

static void ffi_sys_monotonic_nanos(tv_core* core, tv_reg* args) {
#if defined(_WIN32)
    /* Was `cnt * 1000000000LL / freq` inline here. At the usual 10 MHz QPC
       frequency that product passes INT64_MAX after about fifteen minutes of
       system uptime, so the reading wrapped to nonsense on any machine that had
       been running a while. tv_now_ns divides before multiplying. */
    args[0].u64 = tv_now_ns();
#elif defined(__APPLE__)
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    uint64_t t = mach_absolute_time();
    args[0].u64 = (t / tb.denom) * tb.numer + ((t % tb.denom) * tb.numer) / tb.denom;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    args[0].u64 = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}

static void ffi_sys_wallclock_nanos(tv_core* core, tv_reg* args) {
#if defined(_WIN32)
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    uint64_t t = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    args[0].u64 = (t - 116444736000000000ull) * 100ull;
#else
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    args[0].u64 = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}

static void ffi_sys_sleep_ms(tv_core* core, tv_reg* args) {
    uint64_t ms = args[0].u64;
    tvffi_io_submit_request(core, TV_IO_OP_SLEEP, -1,
        NULL, 0, ms, TV_IO_RES_NONE, TV_FD_TIMER);
}


static const tvffi_plugin_method_desc k_methods[] = {
    {  0, 0, { "sys_platform",        0, 0, 1 }, ffi_sys_platform        },
    {  1, 0, { "sys_arch",            0, 0, 1 }, ffi_sys_arch            },
    {  2, 0, { "sys_hostname",        0, 0, 1 }, ffi_sys_hostname        },
    {  3, 0, { "sys_runtime_version", 0, 0, 1 }, ffi_sys_runtime_version },
    {  4, 0, { "sys_pid",             0, 0, 1 }, ffi_sys_pid             },
    {  5, 0, { "sys_homedir",         0, 0, 1 }, ffi_sys_homedir         },
    {  6, 0, { "sys_tmpdir",          0, 0, 1 }, ffi_sys_tmpdir          },
    {  7, 0, { "sys_cpu_count",       0, 0, 1 }, ffi_sys_cpu_count       },
    {  8, 0, { "sys_total_memory",    0, 0, 1 }, ffi_sys_total_memory    },
    {  9, 0, { "sys_page_size",       0, 0, 1 }, ffi_sys_page_size       },
    { 10, 0, { "sys_monotonic_nanos", 0, 0, 1 }, ffi_sys_monotonic_nanos },
    { 11, 0, { "sys_wallclock_nanos", 0, 0, 1 }, ffi_sys_wallclock_nanos },
    { 12, 0, { "sys_sleep_ms",        0, 1, 0 }, ffi_sys_sleep_ms        },
};

static const tvffi_plugin_library_desc k_lib = {
    .abi_version  = TVFFI_PLUGIN_ABI_VERSION,
    .library_name = "stdsys",
    .num_methods  = 13,
    .reserved     = 0,
    .methods      = k_methods,
};

TVFFI_PLUGIN_HOST_STORAGE

DYNLIB_EXPORT const tvffi_plugin_library_desc* typev_ffi_open(const tvffi_host_api* host) {
    TVFFI_PLUGIN_BIND_HOST(host);

    return &k_lib;
}
