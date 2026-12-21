
#include "tvapi.h"
#include <math.h>
#include <stdint.h>
#include <string.h>


 static void ffi_math_absf(tv_core* core, tv_reg* args)  { args[0].f32 = fabsf(args[0].f32); }
 static void ffi_math_absd(tv_core* core, tv_reg* args)  { args[0].f64 = fabs(args[0].f64); }

 static void ffi_math_absi32(tv_core* core, tv_reg* args) {
    int64_t v = args[0].i64;
    if (v < -(int64_t)INT32_MAX || v > (int64_t)INT32_MAX) {
        tvffi_host->fail(core, TV_ERR_FFI_ERROR, "absi32: argument outside the 32-bit magnitude range");
        return;
    }
    args[0].i64 = v < 0 ? -v : v;
}

 static void ffi_math_absi64(tv_core* core, tv_reg* args) {
    int64_t v = args[0].i64;
    if (v == INT64_MIN) {
        tvffi_host->fail(core, TV_ERR_FFI_ERROR, "absi64: the minimum int has no positive magnitude");
        return;
    }
    args[0].i64 = v < 0 ? -v : v;
}

 static void ffi_math_powf(tv_core* core, tv_reg* args) {
    float base = args[0].f32, exp = args[1].f32;
    args[0].f32 = powf(base, exp);
}
 static void ffi_math_powd(tv_core* core, tv_reg* args) {
    double base = args[0].f64, exp = args[1].f64;
    args[0].f64 = pow(base, exp);
}

 static void ffi_math_sqrtf(tv_core* core, tv_reg* args)   { args[0].f32 = sqrtf(args[0].f32); }
 static void ffi_math_sqrtd(tv_core* core, tv_reg* args)   { args[0].f64 = sqrt(args[0].f64); }
 static void ffi_math_expf(tv_core* core, tv_reg* args)    { args[0].f32 = expf(args[0].f32); }
 static void ffi_math_expd(tv_core* core, tv_reg* args)    { args[0].f64 = exp(args[0].f64); }
 static void ffi_math_logf(tv_core* core, tv_reg* args)    { args[0].f32 = logf(args[0].f32); }
 static void ffi_math_logd(tv_core* core, tv_reg* args)    { args[0].f64 = log(args[0].f64); }
 static void ffi_math_log10f(tv_core* core, tv_reg* args)  { args[0].f32 = log10f(args[0].f32); }
 static void ffi_math_log10d(tv_core* core, tv_reg* args)  { args[0].f64 = log10(args[0].f64); }
 static void ffi_math_log2f(tv_core* core, tv_reg* args)   { args[0].f32 = log2f(args[0].f32); }
 static void ffi_math_log2d(tv_core* core, tv_reg* args)   { args[0].f64 = log2(args[0].f64); }
 static void ffi_math_ceilf(tv_core* core, tv_reg* args)   { args[0].f32 = ceilf(args[0].f32); }
 static void ffi_math_ceild(tv_core* core, tv_reg* args)   { args[0].f64 = ceil(args[0].f64); }
 static void ffi_math_floorf(tv_core* core, tv_reg* args)  { args[0].f32 = floorf(args[0].f32); }
 static void ffi_math_floord(tv_core* core, tv_reg* args)  { args[0].f64 = floor(args[0].f64); }
 static void ffi_math_roundf(tv_core* core, tv_reg* args)  { args[0].f32 = roundf(args[0].f32); }
 static void ffi_math_roundd(tv_core* core, tv_reg* args)  { args[0].f64 = round(args[0].f64); }
 static void ffi_math_sinf(tv_core* core, tv_reg* args)    { args[0].f32 = sinf(args[0].f32); }
 static void ffi_math_sind(tv_core* core, tv_reg* args)    { args[0].f64 = sin(args[0].f64); }
 static void ffi_math_cosf(tv_core* core, tv_reg* args)    { args[0].f32 = cosf(args[0].f32); }
 static void ffi_math_cosd(tv_core* core, tv_reg* args)    { args[0].f64 = cos(args[0].f64); }
 static void ffi_math_tanf(tv_core* core, tv_reg* args)    { args[0].f32 = tanf(args[0].f32); }
 static void ffi_math_tand(tv_core* core, tv_reg* args)    { args[0].f64 = tan(args[0].f64); }
 static void ffi_math_asinf(tv_core* core, tv_reg* args)   { args[0].f32 = asinf(args[0].f32); }
 static void ffi_math_asind(tv_core* core, tv_reg* args)   { args[0].f64 = asin(args[0].f64); }
 static void ffi_math_acosf(tv_core* core, tv_reg* args)   { args[0].f32 = acosf(args[0].f32); }
 static void ffi_math_acosd(tv_core* core, tv_reg* args)   { args[0].f64 = acos(args[0].f64); }
 static void ffi_math_atanf(tv_core* core, tv_reg* args)   { args[0].f32 = atanf(args[0].f32); }
 static void ffi_math_atand(tv_core* core, tv_reg* args)   { args[0].f64 = atan(args[0].f64); }
 static void ffi_math_sinhf(tv_core* core, tv_reg* args)   { args[0].f32 = sinhf(args[0].f32); }
 static void ffi_math_sinhd(tv_core* core, tv_reg* args)   { args[0].f64 = sinh(args[0].f64); }
 static void ffi_math_coshf(tv_core* core, tv_reg* args)   { args[0].f32 = coshf(args[0].f32); }
 static void ffi_math_coshd(tv_core* core, tv_reg* args)   { args[0].f64 = cosh(args[0].f64); }
 static void ffi_math_tanhf(tv_core* core, tv_reg* args)   { args[0].f32 = tanhf(args[0].f32); }
 static void ffi_math_tanhd(tv_core* core, tv_reg* args)   { args[0].f64 = tanh(args[0].f64); }
 static void ffi_math_asinhf(tv_core* core, tv_reg* args)  { args[0].f32 = asinhf(args[0].f32); }
 static void ffi_math_asinhd(tv_core* core, tv_reg* args)  { args[0].f64 = asinh(args[0].f64); }
 static void ffi_math_acoshf(tv_core* core, tv_reg* args)  { args[0].f32 = acoshf(args[0].f32); }
 static void ffi_math_acoshd(tv_core* core, tv_reg* args)  { args[0].f64 = acosh(args[0].f64); }
 static void ffi_math_atanhf(tv_core* core, tv_reg* args)  { args[0].f32 = atanhf(args[0].f32); }
 static void ffi_math_atanhd(tv_core* core, tv_reg* args)  { args[0].f64 = atanh(args[0].f64); }

 static void ffi_math_hypotf(tv_core* core, tv_reg* args) {
    float a = args[0].f32, b = args[1].f32;
    args[0].f32 = hypotf(a, b);
}
 static void ffi_math_hypotd(tv_core* core, tv_reg* args) {
    double a = args[0].f64, b = args[1].f64;
    args[0].f64 = hypot(a, b);
}
 static void ffi_math_copysignf(tv_core* core, tv_reg* args) {
    float a = args[0].f32, b = args[1].f32;
    args[0].f32 = copysignf(a, b);
}
 static void ffi_math_copysignd(tv_core* core, tv_reg* args) {
    double a = args[0].f64, b = args[1].f64;
    args[0].f64 = copysign(a, b);
}

 static void ffi_math_isnanf(tv_core* core, tv_reg* args) {
    args[0].i64 = isnan(args[0].f32) ? 1 : 0;
}
 static void ffi_math_isnand(tv_core* core, tv_reg* args) {
    args[0].i64 = isnan(args[0].f64) ? 1 : 0;
}
 static void ffi_math_isinff(tv_core* core, tv_reg* args) {
    args[0].i64 = isinf(args[0].f32) ? 1 : 0;
}
 static void ffi_math_isinfd(tv_core* core, tv_reg* args) {
    args[0].i64 = isinf(args[0].f64) ? 1 : 0;
}
 static void ffi_math_isfinitef(tv_core* core, tv_reg* args) {
    args[0].i64 = isfinite(args[0].f32) ? 1 : 0;
}
 static void ffi_math_isfinited(tv_core* core, tv_reg* args) {
    args[0].i64 = isfinite(args[0].f64) ? 1 : 0;
}

 static void ffi_math_atan2f(tv_core* core, tv_reg* args) {
    float y = args[0].f32, x = args[1].f32;
    args[0].f32 = atan2f(y, x);
}
 static void ffi_math_atan2d(tv_core* core, tv_reg* args) {
    double y = args[0].f64, x = args[1].f64;
    args[0].f64 = atan2(y, x);
}
 static void ffi_math_fmodf(tv_core* core, tv_reg* args) {
    float a = args[0].f32, b = args[1].f32;
    args[0].f32 = fmodf(a, b);
}
 static void ffi_math_fmodd(tv_core* core, tv_reg* args) {
    double a = args[0].f64, b = args[1].f64;
    args[0].f64 = fmod(a, b);
}
 static void ffi_math_minf(tv_core* core, tv_reg* args) {
    float a = args[0].f32, b = args[1].f32;
    args[0].f32 = fminf(a, b);
}
 static void ffi_math_mind(tv_core* core, tv_reg* args) {
    double a = args[0].f64, b = args[1].f64;
    args[0].f64 = fmin(a, b);
}
 static void ffi_math_maxf(tv_core* core, tv_reg* args) {
    float a = args[0].f32, b = args[1].f32;
    args[0].f32 = fmaxf(a, b);
}
 static void ffi_math_maxd(tv_core* core, tv_reg* args) {
    double a = args[0].f64, b = args[1].f64;
    args[0].f64 = fmax(a, b);
}

 static void ffi_math_inff(tv_core* core, tv_reg* args) {
    args[0].f32 = (float)INFINITY;
}
 static void ffi_math_infd(tv_core* core, tv_reg* args) {
    args[0].f64 = (double)INFINITY;
}
 static void ffi_math_nanf(tv_core* core, tv_reg* args) {
    args[0].f32 = (float)NAN;
}
 static void ffi_math_nand(tv_core* core, tv_reg* args) {
    args[0].f64 = (double)NAN;
}


#define STDMATH_NUM_FUNCTIONS 68

static tv_ffi_func stdmath_functions[STDMATH_NUM_FUNCTIONS] = {
    ffi_math_absf,       ffi_math_absd,       ffi_math_absi32,     ffi_math_absi64,
    ffi_math_powf,       ffi_math_powd,       ffi_math_sqrtf,      ffi_math_sqrtd,
    ffi_math_expf,       ffi_math_expd,       ffi_math_logf,       ffi_math_logd,
    ffi_math_log10f,     ffi_math_log10d,     ffi_math_log2f,      ffi_math_log2d,
    ffi_math_ceilf,      ffi_math_ceild,      ffi_math_floorf,     ffi_math_floord,
    ffi_math_roundf,     ffi_math_roundd,     ffi_math_sinf,       ffi_math_sind,
    ffi_math_cosf,       ffi_math_cosd,       ffi_math_tanf,       ffi_math_tand,
    ffi_math_asinf,      ffi_math_asind,      ffi_math_acosf,      ffi_math_acosd,
    ffi_math_atanf,      ffi_math_atand,      ffi_math_sinhf,      ffi_math_sinhd,
    ffi_math_coshf,      ffi_math_coshd,      ffi_math_tanhf,      ffi_math_tanhd,
    ffi_math_asinhf,     ffi_math_asinhd,     ffi_math_acoshf,     ffi_math_acoshd,
    ffi_math_atanhf,     ffi_math_atanhd,     ffi_math_hypotf,     ffi_math_hypotd,
    ffi_math_copysignf,  ffi_math_copysignd,  ffi_math_isnanf,     ffi_math_isnand,
    ffi_math_isinff,     ffi_math_isinfd,     ffi_math_isfinitef,  ffi_math_isfinited,
    ffi_math_atan2f,     ffi_math_atan2d,     ffi_math_fmodf,      ffi_math_fmodd,
    ffi_math_minf,       ffi_math_mind,       ffi_math_maxf,       ffi_math_maxd,
    ffi_math_inff,       ffi_math_infd,       ffi_math_nanf,       ffi_math_nand,
};

static const char* stdmath_method_names[STDMATH_NUM_FUNCTIONS] = {
    "absf", "absd", "absi32", "absi64",
    "powf", "powd", "sqrtf", "sqrtd",
    "expf", "expd", "logf", "logd",
    "log10f", "log10d", "log2f", "log2d",
    "ceilf", "ceild", "floorf", "floord",
    "roundf", "roundd", "sinf", "sind",
    "cosf", "cosd", "tanf", "tand",
    "asinf", "asind", "acosf", "acosd",
    "atanf", "atand", "sinhf", "sinhd",
    "coshf", "coshd", "tanhf", "tanhd",
    "asinhf", "asinhd", "acoshf", "acoshd",
    "atanhf", "atanhd", "hypotf", "hypotd",
    "copysignf", "copysignd", "isnanf", "isnand",
    "isinff", "isinfd", "isfinitef", "isfinited",
    "atan2f", "atan2d", "fmodf", "fmodd",
    "minf", "mind", "maxf", "maxd",
    "inff", "infd", "nanf", "nand",
};

static tvffi_plugin_method_desc stdmath_methods[STDMATH_NUM_FUNCTIONS];
static tvffi_plugin_library_desc stdmath_lib;
static uint8_t stdmath_plugin_init_done = 0;

static void stdmath_init_plugin_descriptor(void) {
    uint16_t i;
    if (stdmath_plugin_init_done) return;

    for (i = 0; i < (uint16_t)STDMATH_NUM_FUNCTIONS; i++) {
        tvffi_plugin_method_desc* m = &stdmath_methods[i];
        m->ordinal = i;
        m->reserved = 0;
        m->signature.name = stdmath_method_names[i];
        m->signature.flags = 0;
        m->signature.num_args = 0;
        m->signature.num_rets = 0;
        m->fn = stdmath_functions[i];
    }

    stdmath_lib.abi_version = TVFFI_PLUGIN_ABI_VERSION;
    stdmath_lib.library_name = "stdmath";
    stdmath_lib.num_methods = (uint16_t)STDMATH_NUM_FUNCTIONS;
    stdmath_lib.reserved = 0;
    stdmath_lib.methods = stdmath_methods;
    stdmath_plugin_init_done = 1;
}

TVFFI_PLUGIN_HOST_STORAGE

DYNLIB_EXPORT const tvffi_plugin_library_desc* typev_ffi_open(const tvffi_host_api* host) {
    TVFFI_PLUGIN_BIND_HOST(host);

    stdmath_init_plugin_descriptor();
    return &stdmath_lib;
}
