/*
 * Mathematics: what drawing and most programs need (the rest of C's
 * <math.h>, the exponentials, logarithms and powers among it, is not
 * here yet).  The float versions work in double.
 */
#ifndef _MATH_H_
#define _MATH_H_

#define M_PI            3.14159265358979323846
#define M_PI_2          1.57079632679489661923
#define M_SQRT2         1.41421356237309504880

double fabs(double x);
double trunc(double x);
double floor(double x);
double ceil(double x);
double round(double x);
double fmod(double x, double y);
double sqrt(double x);
double sin(double x);
double cos(double x);
double tan(double x);
double atan(double x);
double atan2(double y, double x);
double hypot(double x, double y);
double fmin(double x, double y);
double fmax(double x, double y);

static inline float fabsf(float x) { return fabs(x); }
static inline float truncf(float x) { return trunc(x); }
static inline float floorf(float x) { return floor(x); }
static inline float ceilf(float x) { return ceil(x); }
static inline float roundf(float x) { return round(x); }
static inline float fmodf(float x, float y) { return fmod(x, y); }
static inline float sqrtf(float x) { return sqrt(x); }
static inline float sinf(float x) { return sin(x); }
static inline float cosf(float x) { return cos(x); }
static inline float tanf(float x) { return tan(x); }
static inline float atanf(float x) { return atan(x); }
static inline float atan2f(float y, float x) { return atan2(y, x); }
static inline float hypotf(float x, float y) { return hypot(x, y); }
static inline float fminf(float x, float y) { return fmin(x, y); }
static inline float fmaxf(float x, float y) { return fmax(x, y); }

#endif
