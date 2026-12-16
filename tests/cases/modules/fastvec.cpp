// Native Piskra module used by tests/cases/97_modules_native.pis.
// The entry point is piskra_register_<module name> with the ordinary
// PFunction signature; it receives the module's exports environment and
// defines names into it.
#include "piskra_dynamic.h"
#include <cmath>

static double num(PValue *v) {
    if (p_is_int(v)) return (double)p_as_int(v);
    if (p_is_float(v)) return v->as.real;
    return 0.0;
}

static PValue *bi_vec_dot(PEnv *e, long n, PValue **a) {
    (void)e; (void)n;
    return p_float(num(a[0]) * num(a[2]) + num(a[1]) * num(a[3]));
}

static PValue *bi_vec_len(PEnv *e, long n, PValue **a) {
    (void)e; (void)n;
    double x = num(a[0]), y = num(a[1]);
    return p_float(std::sqrt(x * x + y * y));
}

extern "C" PValue *piskra_register_fastvec(PEnv *env, long argc, PValue **argv) {
    (void)argc; (void)argv;
    p_env_define(env, "vec_dot", p_function(bi_vec_dot, env, "", 4, 0, 0));
    p_env_define(env, "vec_len", p_function(bi_vec_len, env, "", 2, 0, 0));
    return p_nil();
}
