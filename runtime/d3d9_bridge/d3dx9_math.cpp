/*
 * runtime/d3d9_bridge/d3dx9_math.cpp
 *
 * D3DX9 math routines imported by Launch.exe (plus batch transpose helpers for CTAB),
 * accelerated via Microsoft's official MIT-licensed DirectXMath library
 * (x86_64 SSE2/AVX2 & ARM64 NEON _XM_ARM_NEON_INTRINSICS_) with _orig scalar
 * fallback gated by DW8_FORCE_ORIG / DW8_DISABLE_HOOK_D3DX9_MATH.
 *
 * Guest 32-bit pointers are only guaranteed 4-byte aligned, so all loads/stores use
 * unaligned XMLoadFloat4x4 / XMStoreFloat4x4 / XMLoadFloat3 / XMStoreFloat4.
 */
#if (defined(__aarch64__) || defined(_M_ARM64)) && !defined(_XM_ARM_NEON_INTRINSICS_) && !defined(_XM_NO_INTRINSICS_)
#define _XM_ARM_NEON_INTRINSICS_ 1
#endif

#include "d3dx9_math.h"
#include "../hooks/dw8_hooks.h"
#include <DirectXMath.h>
#include <cmath>
#include <cstring>

namespace dw8::d3dx9 {

static_assert(sizeof(Vec3)  == sizeof(DirectX::XMFLOAT3),   "Vec3 layout must match XMFLOAT3");
static_assert(sizeof(Quat)  == sizeof(DirectX::XMFLOAT4),   "Quat layout must match XMFLOAT4");
static_assert(sizeof(Plane) == sizeof(DirectX::XMFLOAT4),   "Plane layout must match XMFLOAT4");
static_assert(sizeof(Mat4)  == sizeof(DirectX::XMFLOAT4X4), "Mat4 layout must match XMFLOAT4X4");

static inline bool use_orig_fallback() {
    return dw8_hook_is_disabled("d3dx9_math") != 0;
}

/* ---- Scalar _orig fallback implementations (for Differential Oracle / ULP parity) ---- */

extern "C" DW8_WEAK_ORIG Mat4* dw8_d3dx9_matrix_multiply_orig_impl(Mat4* out, const Mat4* m1, const Mat4* m2) {
    Mat4 tmp;
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            tmp.m[r][c] = m1->m[r][0] * m2->m[0][c] +
                          m1->m[r][1] * m2->m[1][c] +
                          m1->m[r][2] * m2->m[2][c] +
                          m1->m[r][3] * m2->m[3][c];
        }
    }
    *out = tmp;
    return out;
}

extern "C" DW8_WEAK_ORIG Mat4* dw8_d3dx9_matrix_inverse_orig_impl(Mat4* out, float* out_det, const Mat4* src) {
    const float *m = &src->m[0][0];
    float inv[16];
    inv[0]  =  m[5]*m[10]*m[15] - m[5]*m[11]*m[14] - m[9]*m[6]*m[15] + m[9]*m[7]*m[14] + m[13]*m[6]*m[11] - m[13]*m[7]*m[10];
    inv[4]  = -m[4]*m[10]*m[15] + m[4]*m[11]*m[14] + m[8]*m[6]*m[15] - m[8]*m[7]*m[14] - m[12]*m[6]*m[11] + m[12]*m[7]*m[10];
    inv[8]  =  m[4]*m[9]*m[15]  - m[4]*m[11]*m[13] - m[8]*m[5]*m[15] + m[8]*m[7]*m[13] + m[12]*m[5]*m[11] - m[12]*m[7]*m[9];
    inv[12] = -m[4]*m[9]*m[14]  + m[4]*m[10]*m[13] + m[8]*m[5]*m[14] - m[8]*m[6]*m[13] - m[12]*m[5]*m[10] + m[12]*m[6]*m[9];

    inv[1]  = -m[1]*m[10]*m[15] + m[1]*m[11]*m[14] + m[9]*m[2]*m[15] - m[9]*m[3]*m[14] - m[13]*m[2]*m[11] + m[13]*m[3]*m[10];
    inv[5]  =  m[0]*m[10]*m[15] - m[0]*m[11]*m[14] - m[8]*m[2]*m[15] + m[8]*m[3]*m[14] + m[12]*m[2]*m[11] - m[12]*m[3]*m[10];
    inv[9]  = -m[0]*m[9]*m[15]  + m[0]*m[11]*m[13] + m[8]*m[1]*m[15] - m[8]*m[3]*m[13] - m[12]*m[1]*m[11] + m[12]*m[3]*m[9];
    inv[13] =  m[0]*m[9]*m[14]  - m[0]*m[10]*m[13] - m[8]*m[1]*m[14] + m[8]*m[2]*m[13] + m[12]*m[1]*m[10] - m[12]*m[2]*m[9];

    inv[2]  =  m[1]*m[6]*m[15] - m[1]*m[7]*m[14] - m[5]*m[2]*m[15] + m[5]*m[3]*m[14] + m[13]*m[2]*m[7] - m[13]*m[3]*m[6];
    inv[6]  = -m[0]*m[6]*m[15] + m[0]*m[7]*m[14] + m[4]*m[2]*m[15] - m[4]*m[3]*m[14] - m[12]*m[2]*m[7] + m[12]*m[3]*m[6];
    inv[10] =  m[0]*m[5]*m[15] - m[0]*m[7]*m[13] - m[4]*m[1]*m[15] + m[4]*m[3]*m[13] + m[12]*m[1]*m[7] - m[12]*m[3]*m[5];
    inv[14] = -m[0]*m[5]*m[14] + m[0]*m[6]*m[13] + m[4]*m[1]*m[14] - m[4]*m[2]*m[13] - m[12]*m[1]*m[6] + m[12]*m[2]*m[5];

    inv[3]  = -m[1]*m[6]*m[11] + m[1]*m[7]*m[10] + m[5]*m[2]*m[11] - m[5]*m[3]*m[10] - m[9]*m[2]*m[7] + m[9]*m[3]*m[6];
    inv[7]  =  m[0]*m[6]*m[11] - m[0]*m[7]*m[10] - m[4]*m[2]*m[11] + m[4]*m[3]*m[10] + m[8]*m[2]*m[7] - m[8]*m[3]*m[6];
    inv[11] = -m[0]*m[5]*m[11] + m[0]*m[7]*m[9]  + m[4]*m[1]*m[11] - m[4]*m[3]*m[9]  - m[8]*m[1]*m[7] + m[8]*m[3]*m[5];
    inv[15] =  m[0]*m[5]*m[10] - m[0]*m[6]*m[9]  - m[4]*m[1]*m[10] + m[4]*m[2]*m[9]  + m[8]*m[1]*m[6] - m[8]*m[2]*m[5];

    float det = m[0]*inv[0] + m[1]*inv[4] + m[2]*inv[8] + m[3]*inv[12];
    if (out_det) *out_det = det;
    if (!(std::fabs(det) > 1e-30f && std::isfinite(det))) return nullptr;

    float rdet = 1.0f / det;
    float *dst = &out->m[0][0];
    for (int i = 0; i < 16; ++i) dst[i] = inv[i] * rdet;
    return out;
}

extern "C" DW8_WEAK_ORIG Mat4* dw8_d3dx9_matrix_rotation_axis_orig_impl(Mat4* out, const Vec3* axis, float angle) {
    float len = std::sqrt(axis->x * axis->x + axis->y * axis->y + axis->z * axis->z);
    float nx = (len > 0.0f) ? (axis->x / len) : 0.0f;
    float ny = (len > 0.0f) ? (axis->y / len) : 0.0f;
    float nz = (len > 0.0f) ? (axis->z / len) : 0.0f;
    float c = std::cos(angle);
    float s = std::sin(angle);
    float omc = 1.0f - c;

    out->m[0][0] = nx * nx * omc + c;      out->m[0][1] = nx * ny * omc + nz * s; out->m[0][2] = nx * nz * omc - ny * s; out->m[0][3] = 0.0f;
    out->m[1][0] = nx * ny * omc - nz * s; out->m[1][1] = ny * ny * omc + c;      out->m[1][2] = ny * nz * omc + nx * s; out->m[1][3] = 0.0f;
    out->m[2][0] = nx * nz * omc + ny * s; out->m[2][1] = ny * nz * omc - nx * s; out->m[2][2] = nz * nz * omc + c;      out->m[2][3] = 0.0f;
    out->m[3][0] = 0.0f;                   out->m[3][1] = 0.0f;                   out->m[3][2] = 0.0f;                   out->m[3][3] = 1.0f;
    return out;
}

extern "C" DW8_WEAK_ORIG Mat4* dw8_d3dx9_matrix_look_at_rh_orig_impl(Mat4* out, const Vec3* eye, const Vec3* at, const Vec3* up) {
    float zx = eye->x - at->x, zy = eye->y - at->y, zz = eye->z - at->z;
    float zlen = std::sqrt(zx*zx + zy*zy + zz*zz);
    if (zlen > 0.0f) { zx /= zlen; zy /= zlen; zz /= zlen; }

    float xx = up->y * zz - up->z * zy;
    float xy = up->z * zx - up->x * zz;
    float xz = up->x * zy - up->y * zx;
    float xlen = std::sqrt(xx*xx + xy*xy + xz*xz);
    if (xlen > 0.0f) { xx /= xlen; xy /= xlen; xz /= xlen; }

    float yx = zy * xz - zz * xy;
    float yy = zz * xx - zx * xz;
    float yz = zx * xy - zy * xx;

    out->m[0][0] = xx; out->m[0][1] = yx; out->m[0][2] = zx; out->m[0][3] = 0.0f;
    out->m[1][0] = xy; out->m[1][1] = yy; out->m[1][2] = zy; out->m[1][3] = 0.0f;
    out->m[2][0] = xz; out->m[2][1] = yz; out->m[2][2] = zz; out->m[2][3] = 0.0f;
    out->m[3][0] = -(xx*eye->x + xy*eye->y + xz*eye->z);
    out->m[3][1] = -(yx*eye->x + yy*eye->y + yz*eye->z);
    out->m[3][2] = -(zx*eye->x + zy*eye->y + zz*eye->z);
    out->m[3][3] = 1.0f;
    return out;
}

extern "C" DW8_WEAK_ORIG Quat* dw8_d3dx9_quaternion_rotation_matrix_orig_impl(Quat* out, const Mat4* m) {
    float trace = m->m[0][0] + m->m[1][1] + m->m[2][2];
    if (trace > 0.0f) {
        float s = std::sqrt(trace + 1.0f);
        out->w = 0.5f * s;
        s = 0.5f / s;
        out->x = (m->m[1][2] - m->m[2][1]) * s;
        out->y = (m->m[2][0] - m->m[0][2]) * s;
        out->z = (m->m[0][1] - m->m[1][0]) * s;
    } else {
        int i = 0;
        if (m->m[1][1] > m->m[0][0]) i = 1;
        if (m->m[2][2] > m->m[i][i]) i = 2;
        static const int nxt[3] = {1, 2, 0};
        int j = nxt[i], k = nxt[j];
        float s = std::sqrt(m->m[i][i] - m->m[j][j] - m->m[k][k] + 1.0f);
        float q[4];
        q[i] = 0.5f * s;
        if (s != 0.0f) s = 0.5f / s;
        q[3] = (m->m[j][k] - m->m[k][j]) * s;
        q[j] = (m->m[i][j] + m->m[j][i]) * s;
        q[k] = (m->m[i][k] + m->m[k][i]) * s;
        out->x = q[0]; out->y = q[1]; out->z = q[2]; out->w = q[3];
    }
    return out;
}

extern "C" DW8_WEAK_ORIG Plane* dw8_d3dx9_plane_from_points_orig_impl(Plane* out, const Vec3* v1, const Vec3* v2, const Vec3* v3) {
    float e1x = v2->x - v1->x, e1y = v2->y - v1->y, e1z = v2->z - v1->z;
    float e2x = v3->x - v1->x, e2y = v3->y - v1->y, e2z = v3->z - v1->z;
    float nx = e1y * e2z - e1z * e2y;
    float ny = e1z * e2x - e1x * e2z;
    float nz = e1x * e2y - e1y * e2x;
    float len = std::sqrt(nx*nx + ny*ny + nz*nz);
    if (len > 0.0f) { nx /= len; ny /= len; nz /= len; }
    out->a = nx; out->b = ny; out->c = nz;
    out->d = -(nx * v1->x + ny * v1->y + nz * v1->z);
    return out;
}

extern "C" DW8_WEAK_ORIG void dw8_d3dx9_matrix_transpose_orig_impl(Mat4* out, const Mat4* m) {
    Mat4 tmp;
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            tmp.m[r][c] = m->m[c][r];
        }
    }
    *out = tmp;
}

/* ---- DirectXMath SIMD (ARM64 NEON _XM_ARM_NEON_INTRINSICS_ / x86_64 SSE2) ---- */

Mat4* matrix_multiply(Mat4* out, const Mat4* m1, const Mat4* m2) {
    if (use_orig_fallback()) {
        return dw8_d3dx9_matrix_multiply_orig_impl(out, m1, m2);
    }
    using namespace DirectX;
    XMMATRIX a = XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(m1));
    XMMATRIX b = XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(m2));
    XMMATRIX r = XMMatrixMultiply(a, b);
    XMStoreFloat4x4(reinterpret_cast<XMFLOAT4X4*>(out), r);
    return out;
}

Mat4* matrix_inverse(Mat4* out, float* out_det, const Mat4* m) {
    if (use_orig_fallback()) {
        return dw8_d3dx9_matrix_inverse_orig_impl(out, out_det, m);
    }
    using namespace DirectX;
    XMMATRIX a = XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(m));
    XMVECTOR det_vec;
    XMMATRIX inv = XMMatrixInverse(&det_vec, a);
    float det = XMVectorGetX(det_vec);
    if (out_det) *out_det = det;
    if (!(std::fabs(det) > 1e-30f && std::isfinite(det))) return nullptr;
    XMStoreFloat4x4(reinterpret_cast<XMFLOAT4X4*>(out), inv);
    return out;
}

Mat4* matrix_rotation_axis(Mat4* out, const Vec3* axis, float angle) {
    if (use_orig_fallback()) {
        return dw8_d3dx9_matrix_rotation_axis_orig_impl(out, axis, angle);
    }
    using namespace DirectX;
    XMVECTOR v = XMLoadFloat3(reinterpret_cast<const XMFLOAT3*>(axis));
    XMVECTOR norm = XMVector3Normalize(v);
    XMMATRIX r = XMMatrixRotationNormal(norm, angle);
    XMStoreFloat4x4(reinterpret_cast<XMFLOAT4X4*>(out), r);
    return out;
}

Mat4* matrix_look_at_rh(Mat4* out, const Vec3* eye, const Vec3* at, const Vec3* up) {
    if (use_orig_fallback()) {
        return dw8_d3dx9_matrix_look_at_rh_orig_impl(out, eye, at, up);
    }
    using namespace DirectX;
    XMVECTOR v_eye = XMLoadFloat3(reinterpret_cast<const XMFLOAT3*>(eye));
    XMVECTOR v_at  = XMLoadFloat3(reinterpret_cast<const XMFLOAT3*>(at));
    XMVECTOR v_up  = XMLoadFloat3(reinterpret_cast<const XMFLOAT3*>(up));
    XMVECTOR dir   = XMVectorSubtract(v_eye, v_at);
    if (__builtin_expect(XMVector3Equal(dir, XMVectorZero()) || XMVector3Equal(v_up, XMVectorZero()), 0)) {
        XMVECTOR zaxis = XMVector3Normalize(dir);
        XMVECTOR xaxis = XMVector3Normalize(XMVector3Cross(v_up, zaxis));
        XMVECTOR yaxis = XMVector3Cross(zaxis, xaxis);
        XMMATRIX cols;
        cols.r[0] = XMVectorSetW(xaxis, -XMVectorGetX(XMVector3Dot(xaxis, v_eye)));
        cols.r[1] = XMVectorSetW(yaxis, -XMVectorGetX(XMVector3Dot(yaxis, v_eye)));
        cols.r[2] = XMVectorSetW(zaxis, -XMVectorGetX(XMVector3Dot(zaxis, v_eye)));
        cols.r[3] = g_XMIdentityR3.v;
        XMStoreFloat4x4(reinterpret_cast<XMFLOAT4X4*>(out), XMMatrixTranspose(cols));
        return out;
    }
    XMMATRIX r = XMMatrixLookAtRH(v_eye, v_at, v_up);
    XMStoreFloat4x4(reinterpret_cast<XMFLOAT4X4*>(out), r);
    return out;
}

Quat* quaternion_rotation_matrix(Quat* out, const Mat4* m) {
    if (use_orig_fallback()) {
        return dw8_d3dx9_quaternion_rotation_matrix_orig_impl(out, m);
    }
    using namespace DirectX;
    XMMATRIX a = XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(m));
    XMVECTOR q = XMQuaternionRotationMatrix(a);
    XMStoreFloat4(reinterpret_cast<XMFLOAT4*>(out), q);
    return out;
}

Plane* plane_from_points(Plane* out, const Vec3* v1, const Vec3* v2, const Vec3* v3) {
    if (use_orig_fallback()) {
        return dw8_d3dx9_plane_from_points_orig_impl(out, v1, v2, v3);
    }
    using namespace DirectX;
    XMVECTOR p1 = XMLoadFloat3(reinterpret_cast<const XMFLOAT3*>(v1));
    XMVECTOR p2 = XMLoadFloat3(reinterpret_cast<const XMFLOAT3*>(v2));
    XMVECTOR p3 = XMLoadFloat3(reinterpret_cast<const XMFLOAT3*>(v3));
    XMVECTOR pl = XMPlaneFromPoints(p1, p2, p3);
    XMStoreFloat4(reinterpret_cast<XMFLOAT4*>(out), pl);
    return out;
}

void matrix_transpose(Mat4* out, const Mat4* m) {
    if (use_orig_fallback()) {
        dw8_d3dx9_matrix_transpose_orig_impl(out, m);
        return;
    }
    using namespace DirectX;
    XMMATRIX a = XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(m));
    XMStoreFloat4x4(reinterpret_cast<XMFLOAT4X4*>(out), XMMatrixTranspose(a));
}

void matrix_transpose_array(Mat4* out, const Mat4* src, uint32_t count) {
    if (use_orig_fallback()) {
        for (uint32_t i = 0; i < count; ++i) {
            dw8_d3dx9_matrix_transpose_orig_impl(&out[i], &src[i]);
        }
        return;
    }
    using namespace DirectX;
    const XMFLOAT4X4* s = reinterpret_cast<const XMFLOAT4X4*>(src);
    XMFLOAT4X4*       d = reinterpret_cast<XMFLOAT4X4*>(out);
    for (uint32_t i = 0; i < count; ++i) {
        XMMATRIX a = XMLoadFloat4x4(&s[i]);
        XMStoreFloat4x4(&d[i], XMMatrixTranspose(a));
    }
}

} // namespace dw8::d3dx9
