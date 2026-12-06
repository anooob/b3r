/* math.h for recompiled game code (b3game): see string.h in this folder. */
#ifndef B3_FREESTANDING_MATH_H
#define B3_FREESTANDING_MATH_H
#define sqrt __builtin_sqrt
#define sqrtf __builtin_sqrtf
#define fabs __builtin_fabs
#define fabsf __builtin_fabsf
#define fma __builtin_fma
#define fmaf __builtin_fmaf
#define ceil __builtin_ceil
#define ceilf __builtin_ceilf
#define floor __builtin_floor
#define floorf __builtin_floorf
#define trunc __builtin_trunc
#define truncf __builtin_truncf
#define round __builtin_round
#define roundf __builtin_roundf
#define rint __builtin_rint
#define rintf __builtin_rintf
#define copysign __builtin_copysign
#define copysignf __builtin_copysignf
#define ldexp __builtin_ldexp
#define signbit(x) __builtin_signbit(x)
#define isinf(x) __builtin_isinf(x)
#define isnan(x) __builtin_isnan(x)
#endif
