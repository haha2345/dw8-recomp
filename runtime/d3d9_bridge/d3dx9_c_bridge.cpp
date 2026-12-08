/*
 * runtime/d3d9_bridge/d3dx9_c_bridge.cpp
 *
 * Thin extern "C" bridge exposing dw8::d3dx9 math functions (from d3dx9_math.cpp)
 * to d3d9_shim.c without modifying d3dx9_math.h / d3dx9_math.cpp.
 */
#include "d3dx9_math.h"

extern "C" {

void *dw8_d3dx9_matrix_multiply(void *out, const void *m1, const void *m2) {
    return dw8::d3dx9::matrix_multiply(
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

void *dw8_d3dx9_matrix_rotation_axis(void *out, const void *axis, float angle) {
    return dw8::d3dx9::matrix_rotation_axis(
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

void *dw8_d3dx9_quaternion_rotation_matrix(void *out, const void *m) {
    return dw8::d3dx9::quaternion_rotation_matrix(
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

void dw8_d3dx9_matrix_transpose(void *out, const void *m) {
    dw8::d3dx9::matrix_transpose(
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
