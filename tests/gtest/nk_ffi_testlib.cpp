// tests/gtest/nk_ffi_testlib.cpp
// Tiny C-ABI shared library fixture for testing .nk use("ffi") in both VM and AOT modes.
#include <cstddef>
#include <cstdint>
#include <cstdlib>

#if defined(_WIN32)
#  define NK_FFI_EXPORT extern "C" __declspec(dllexport)
#else
#  define NK_FFI_EXPORT extern "C" __attribute__((visibility("default")))
#endif

struct CComplex64 {
    double re;
    double im;
};

// 24 bytes -> exercises indirect pointer + hidden sret on Win64 AND >16B MEMORY class on SysV!
struct CPoint2D {
    double x;
    double y;
    std::int32_t tag;
    std::int32_t pad;
};

NK_FFI_EXPORT std::int32_t c_add_i32(std::int32_t a, std::int32_t b) {
    return a + b;
}

NK_FFI_EXPORT CComplex64 c_scale_c64(CComplex64 z, double s) {
    return CComplex64{z.re * s, z.im * s};
}

NK_FFI_EXPORT std::uint32_t c_str_checksum(const std::uint8_t *s) {
    if (!s) return 0u;
    std::uint32_t acc = 0u;
    for (std::size_t i = 0u; s[i] != 0u; ++i) acc += static_cast<std::uint32_t>(s[i]);
    return acc;
}

NK_FFI_EXPORT double c_sum_f64(const double *data, std::int64_t n) {
    if (!data || n <= 0) return 0.0;
    double s = 0.0;
    for (std::int64_t i = 0; i < n; ++i) s += data[i];
    return s;
}

NK_FFI_EXPORT void c_scale_inplace_f64(double *data, std::int64_t n, double k) {
    if (!data || n <= 0) return;
    for (std::int64_t i = 0; i < n; ++i) data[i] *= k;
}

NK_FFI_EXPORT CPoint2D c_transform_pt(CPoint2D p, double k) {
    return CPoint2D{p.x * k + 1.0, p.y * k - 2.0, p.tag + 10, 0};
}

NK_FFI_EXPORT double c_apply_callback(double x, double (*cb)(double, std::int32_t), std::int32_t k) {
    return cb ? cb(x, k) : -1.0;
}

NK_FFI_EXPORT void *c_alloc_buffer(std::int64_t n) {
    if (n <= 0) return nullptr;
    return std::malloc(static_cast<std::size_t>(n));
}

NK_FFI_EXPORT void c_free_buffer(void *p) {
    std::free(p);
}

struct CFir4 {
    float gain;
    float taps[4];
};

NK_FFI_EXPORT CFir4 c_scale_fir4(CFir4 f, float factor) {
    CFir4 out;
    out.gain = f.gain * factor;
    for (int i = 0; i < 4; ++i) out.taps[i] = f.taps[i] * factor;
    return out;
}

NK_FFI_EXPORT std::int32_t c_is_null(const void *p) {
    return (p == nullptr) ? 1 : 0;
}
