// Linux/glibc CLI only. The host library uses the toolchain's ordinary libm.
// A pure glue task need not map libm. The first math user loads the system
// DSO, retaining it for the process lifetime. C++ local statics provide
// thread-safe resolution and calls go straight through the cached pointer.
#include <dlfcn.h>

#include <cfenv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
namespace {
void* symbol(const char* name) {
  static void* lib = dlopen("libm.so.6", RTLD_LAZY | RTLD_LOCAL);
  auto p = lib ? dlsym(lib, name) : nullptr;
  if (!p) {
    // Treat a missing system ABI like the ELF loader does. Some callers
    // are noexcept, so never unwind through them or return bogus values.
    std::fprintf(stderr, "sj: libm.so.6 missing symbol %s\n", name);
    std::_Exit(127);
  }
  return p;
}
}  // namespace
#define LATE(name, ret, params, args)                              \
  extern "C" ret __wrap_##name params {                            \
    static auto fn =                                               \
        reinterpret_cast<decltype(&__wrap_##name)>(symbol(#name)); \
    return fn args;                                                \
  }
#define ONE(name) LATE(name, double, (double a), (a))
#define TWO(name) LATE(name, double, (double a, double b), (a, b))

ONE(acos)
ONE(acosh)
ONE(asin)
ONE(asinh)
ONE(atan)
ONE(atanh)
ONE(cbrt)
ONE(ceil)
ONE(cos)
ONE(cosh)

ONE(erf)
ONE(erfc)
ONE(exp)
ONE(exp2)
ONE(expm1)
ONE(floor)
ONE(lgamma)
ONE(log)
ONE(log10)
ONE(log1p)
ONE(log2)

ONE(round)
ONE(sin)
ONE(sinh)
ONE(sqrt)
ONE(tan)
ONE(tanh)
ONE(tgamma)
ONE(trunc)

TWO(atan2)
TWO(fmod)
TWO(hypot)
TWO(nextafter)
TWO(pow)
TWO(remainder)
LATE(fma, double, (double x, double y, double z), (x, y, z))
LATE(fmaf, float, (float x, float y, float z), (x, y, z))
LATE(nextafterf, float, (float a, float b), (a, b))
LATE(frexp, double, (double a, int* p), (a, p))
LATE(ldexp, double, (double a, int n), (a, n))
LATE(modf, double, (double a, double* p), (a, p))
LATE(fesetround, int, (int x), (x))
LATE(fegetround, int, (), ())
