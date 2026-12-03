#pragma once

// xsimd includes <complex>, which relies on the C99 NAN/INFINITY macros. The
// Nix Apple SDK headers omit those macros from <cmath>/<math.h>, so provide the
// compiler builtins when the SDK does not.
#include <cmath>
#ifndef NAN
#define NAN (__builtin_nan(""))
#endif
#ifndef INFINITY
#define INFINITY (__builtin_inf())
#endif
#include <xsimd/xsimd.hpp>
