/*
 * runtime/d3d9_bridge/d3dx9_c_bridge.cpp
 *
 * Thin extern "C" bridge exposing dw8::d3dx9 math functions (from d3dx9_math.cpp)
 * and _orig scalar fallback routines to d3d9_shim.c / ULP parity tests.
 */
#include "d3dx9_math.h"

extern "C" {

dw8::d3dx9::Mat4 *dw8_d3dx9_matrix_multiply_orig_impl(dw8::d3dx9::Mat4 *out, const dw8::d3dx9::Mat4 *m1, const dw8::d3dx9::Mat4 *m2);
dw8::d3dx9::Mat4 *dw8_d3dx9_matrix_inverse_orig_impl(dw8::d3dx9::Mat4 *out, float *out_det, const dw8::d3dx9::Mat4 *m);
dw8::d3dx9::Mat4 *dw8_d3dx9_matrix_rotation_axis_orig_impl(dw8::d3dx9::Mat4 *out, const dw8::d3dx9::Vec3 *axis, float angle);
dw8::d3dx9::Mat4 *dw8_d3dx9_matrix_look_at_rh_orig_impl(dw8::d3dx9::Mat4 *out, const dw8::d3dx9::Vec3 *eye, const dw8::d3dx9::Vec3 *at, const dw8::d3dx9::Vec3 *up);
dw8::d3dx9::Quat *dw8_d3dx9_quaternion_rotation_matrix_orig_impl(dw8::d3dx9::Quat *out, const dw8::d3dx9::Mat4 *m);
dw8::d3dx9::Plane *dw8_d3dx9_plane_from_points_orig_impl(dw8::d3dx9::Plane *out, const dw8::d3dx9::Vec3 *v1, const dw8::d3dx9::Vec3 *v2, const dw8::d3dx9::Vec3 *v3);
void dw8_d3dx9_matrix_transpose_orig_impl(dw8::d3dx9::Mat4 *out, const dw8::d3dx9::Mat4 *m);

int dw8_d3dx9_is_neon_enabled(void) {
#if defined(__aarch64__) || defined(_M_ARM64)
    return 1;
#else
    return 0;
#endif
}

void *dw8_d3dx9_matrix_multiply(void *out, const void *m1, const void *m2) {
    return dw8::d3dx9::matrix_multiply(
        static_cast<dw8::d3dx9::Mat4 *>(out),
        static_cast<const dw8::d3dx9::Mat4 *>(m1),
        static_cast<const dw8::d3dx9::Mat4 *>(m2));
}

void *dw8_d3dx9_matrix_multiply_orig(void *out, const void *m1, const void *m2) {
    return dw8_d3dx9_matrix_multiply_orig_impl(
        static_cast<dw8::d3dx9::Mat4 *>(out),
        static_cast<const dw8::d3dx9::Mat4 *>(m1),
        static_cast<const dw8::d3dx9::Mat4 *>(m2));
}

void *dw8_d3dx9_matrix_inverse(void *out, float *out_det, const void *m) {
    return dw8::d3dx9::matrix_inverse(
        static_cast<dw8::d3dx9::Mat4 *>(out),
        out_det,
        static_cast<const dw8::d3dx9::Mat4 *>(m));
}

void *dw8_d3dx9_matrix_inverse_orig(void *out, float *out_det, const void *m) {
    return dw8_d3dx9_matrix_inverse_orig_impl(
        static_cast<dw8::d3dx9::Mat4 *>(out),
        out_det,
        static_cast<const dw8::d3dx9::Mat4 *>(m));
}

void *dw8_d3dx9_matrix_rotation_axis(void *out, const void *axis, float angle) {
    return dw8::d3dx9::matrix_rotation_axis(
        static_cast<dw8::d3dx9::Mat4 *>(out),
        static_cast<const dw8::d3dx9::Vec3 *>(axis),
        angle);
}

void *dw8_d3dx9_matrix_rotation_axis_orig(void *out, const void *axis, float angle) {
    return dw8_d3dx9_matrix_rotation_axis_orig_impl(
        static_cast<dw8::d3dx9::Mat4 *>(out),
        static_cast<const dw8::d3dx9::Vec3 *>(axis),
        angle);
}

void *dw8_d3dx9_matrix_look_at_rh(void *out, const void *eye, const void *at, const void *up) {
    return dw8::d3dx9::matrix_look_at_rh(
        static_cast<dw8::d3dx9::Mat4 *>(out),
        static_cast<const dw8::d3dx9::Vec3 *>(eye),
        static_cast<const dw8::d3dx9::Vec3 *>(at),
        static_cast<const dw8::d3dx9::Vec3 *>(up));
}

void *dw8_d3dx9_matrix_look_at_rh_orig(void *out, const void *eye, const void *at, const void *up) {
    return dw8_d3dx9_matrix_look_at_rh_orig_impl(
        static_cast<dw8::d3dx9::Mat4 *>(out),
        static_cast<const dw8::d3dx9::Vec3 *>(eye),
        static_cast<const dw8::d3dx9::Vec3 *>(at),
        static_cast<const dw8::d3dx9::Vec3 *>(up));
}

void *dw8_d3dx9_quaternion_rotation_matrix(void *out, const void *m) {
    return dw8::d3dx9::quaternion_rotation_matrix(
        static_cast<dw8::d3dx9::Quat *>(out),
        static_cast<const dw8::d3dx9::Mat4 *>(m));
}

void *dw8_d3dx9_quaternion_rotation_matrix_orig(void *out, const void *m) {
    return dw8_d3dx9_quaternion_rotation_matrix_orig_impl(
        static_cast<dw8::d3dx9::Quat *>(out),
        static_cast<const dw8::d3dx9::Mat4 *>(m));
}

void *dw8_d3dx9_plane_from_points(void *out, const void *v1, const void *v2, const void *v3) {
    return dw8::d3dx9::plane_from_points(
        static_cast<dw8::d3dx9::Plane *>(out),
        static_cast<const dw8::d3dx9::Vec3 *>(v1),
        static_cast<const dw8::d3dx9::Vec3 *>(v2),
        static_cast<const dw8::d3dx9::Vec3 *>(v3));
}

void *dw8_d3dx9_plane_from_points_orig(void *out, const void *v1, const void *v2, const void *v3) {
    return dw8_d3dx9_plane_from_points_orig_impl(
        static_cast<dw8::d3dx9::Plane *>(out),
        static_cast<const dw8::d3dx9::Vec3 *>(v1),
        static_cast<const dw8::d3dx9::Vec3 *>(v2),
        static_cast<const dw8::d3dx9::Vec3 *>(v3));
}

void dw8_d3dx9_matrix_transpose(void *out, const void *m) {
    dw8::d3dx9::matrix_transpose(
        static_cast<dw8::d3dx9::Mat4 *>(out),
        static_cast<const dw8::d3dx9::Mat4 *>(m));
}

void dw8_d3dx9_matrix_transpose_orig(void *out, const void *m) {
    dw8_d3dx9_matrix_transpose_orig_impl(
        static_cast<dw8::d3dx9::Mat4 *>(out),
        static_cast<const dw8::d3dx9::Mat4 *>(m));
}

void dw8_d3dx9_matrix_transpose_array(void *out, const void *src, uint32_t count) {
    dw8::d3dx9::matrix_transpose_array(
        static_cast<dw8::d3dx9::Mat4 *>(out),
        static_cast<const dw8::d3dx9::Mat4 *>(src),
        count);
}

} /* extern "C" */
