#include "d3dx9_math.h"
#include <cmath>
#include <cstring>

namespace dw8::d3dx9 {

static inline Vec3 vec3_sub(const Vec3& a, const Vec3& b) {
    return {a.x - b.x, a.y - b.y, a.z - b.z};
}

static inline Vec3 vec3_cross(const Vec3& a, const Vec3& b) {
    return {
        a.y * b.z - a.z * b.y,
        a.z * b.x - a.x * b.z,
        a.x * b.y - a.y * b.x
    };
}

static inline float vec3_dot(const Vec3& a, const Vec3& b) {
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

static inline Vec3 vec3_normalize(const Vec3& v) {
    float len = std::sqrt(vec3_dot(v, v));
    if (len < 1e-12f) return {0.0f, 0.0f, 0.0f};
    float inv = 1.0f / len;
    return {v.x * inv, v.y * inv, v.z * inv};
}

Mat4* matrix_multiply(Mat4* out, const Mat4* m1, const Mat4* m2) {
    Mat4 tmp{};
    for (int i = 0; i < 4; ++i) {
        for (int j = 0; j < 4; ++j) {
            tmp.m[i][j] = m1->m[i][0] * m2->m[0][j] +
                          m1->m[i][1] * m2->m[1][j] +
                          m1->m[i][2] * m2->m[2][j] +
                          m1->m[i][3] * m2->m[3][j];
        }
    }
    *out = tmp;
    return out;
}

Mat4* matrix_inverse(Mat4* out, float* out_det, const Mat4* m) {
    const float* a = &m->m[0][0];
    float inv[16];

    inv[0] = a[5]  * a[10] * a[15] - a[5]  * a[11] * a[14] -
             a[9]  * a[6]  * a[15] + a[9]  * a[7]  * a[14] +
             a[13] * a[6]  * a[11] - a[13] * a[7]  * a[10];

    inv[4] = -a[4]  * a[10] * a[15] + a[4]  * a[11] * a[14] +
              a[8]  * a[6]  * a[15] - a[8]  * a[7]  * a[14] -
              a[12] * a[6]  * a[11] + a[12] * a[7]  * a[10];

    inv[8] = a[4]  * a[9] * a[15] - a[4]  * a[11] * a[13] -
             a[8]  * a[5] * a[15] + a[8]  * a[7]  * a[13] +
             a[12] * a[5] * a[11] - a[12] * a[7]  * a[9];

    inv[12] = -a[4]  * a[9] * a[14] + a[4]  * a[10] * a[13] +
               a[8]  * a[5] * a[14] - a[8]  * a[6]  * a[13] -
               a[12] * a[5] * a[10] + a[12] * a[6]  * a[9];

    inv[1] = -a[1]  * a[10] * a[15] + a[1]  * a[11] * a[14] +
              a[9]  * a[2]  * a[15] - a[9]  * a[3]  * a[14] -
              a[13] * a[2]  * a[11] + a[13] * a[3]  * a[10];

    inv[5] = a[0]  * a[10] * a[15] - a[0]  * a[11] * a[14] -
             a[8]  * a[2]  * a[15] + a[8]  * a[3]  * a[14] +
             a[12] * a[2]  * a[11] - a[12] * a[3]  * a[10];

    inv[9] = -a[0]  * a[9] * a[15] + a[0]  * a[11] * a[13] +
              a[8]  * a[1] * a[15] - a[8]  * a[3]  * a[13] -
              a[12] * a[1] * a[11] + a[12] * a[3]  * a[9];

    inv[13] = a[0]  * a[9] * a[14] - a[0]  * a[10] * a[13] -
              a[8]  * a[1] * a[14] + a[8]  * a[2]  * a[13] +
              a[12] * a[1] * a[10] - a[12] * a[2]  * a[9];

    inv[2] = a[1]  * a[6] * a[15] - a[1]  * a[7] * a[14] -
             a[5]  * a[2] * a[15] + a[5]  * a[3] * a[14] +
             a[13] * a[2] * a[7]  - a[13] * a[3] * a[6];

    inv[6] = -a[0]  * a[6] * a[15] + a[0]  * a[7] * a[14] +
              a[4]  * a[2] * a[15] - a[4]  * a[3] * a[14] -
              a[12] * a[2] * a[7]  + a[12] * a[3] * a[6];

    inv[10] = a[0]  * a[5] * a[15] - a[0]  * a[7] * a[13] -
              a[4]  * a[1] * a[15] + a[4]  * a[3] * a[13] +
              a[12] * a[1] * a[7]  - a[12] * a[3] * a[5];

    inv[14] = -a[0]  * a[5] * a[14] + a[0]  * a[6] * a[13] +
               a[4]  * a[1] * a[14] - a[4]  * a[2] * a[13] -
               a[12] * a[1] * a[6]  + a[12] * a[2] * a[5];

    inv[3] = -a[1] * a[6] * a[11] + a[1] * a[7] * a[10] +
              a[5] * a[2] * a[11] - a[5] * a[3] * a[10] -
              a[9] * a[2] * a[7]  + a[9] * a[3] * a[6];

    inv[7] = a[0] * a[6] * a[11] - a[0] * a[7] * a[10] -
             a[4] * a[2] * a[11] + a[4] * a[3] * a[10] +
             a[8] * a[2] * a[7]  - a[8] * a[3] * a[6];

    inv[11] = -a[0] * a[5] * a[11] + a[0] * a[7] * a[9] +
               a[4] * a[1] * a[11] - a[4] * a[3] * a[9] -
               a[8] * a[1] * a[7]  + a[8] * a[3] * a[5];

    inv[15] = a[0] * a[5] * a[10] - a[0] * a[6] * a[9] -
              a[4] * a[1] * a[10] + a[4] * a[2] * a[9] +
              a[8] * a[1] * a[6]  - a[8] * a[2] * a[5];

    float det = a[0] * inv[0] + a[1] * inv[4] + a[2] * inv[8] + a[3] * inv[12];
    if (out_det) *out_det = det;
    if (std::fabs(det) < 1e-12f) return nullptr;

    float inv_det = 1.0f / det;
    float* dst = &out->m[0][0];
    for (int i = 0; i < 16; ++i) dst[i] = inv[i] * inv_det;
    return out;
}

// D3DX row-vector convention: rotation around arbitrary axis
Mat4* matrix_rotation_axis(Mat4* out, const Vec3* axis, float angle) {
    Vec3 v = vec3_normalize(*axis);
    float c = std::cos(angle);
    float s = std::sin(angle);
    float t = 1.0f - c;

    out->m[0][0] = t * v.x * v.x + c;
    out->m[0][1] = t * v.x * v.y + s * v.z;
    out->m[0][2] = t * v.x * v.z - s * v.y;
    out->m[0][3] = 0.0f;

    out->m[1][0] = t * v.x * v.y - s * v.z;
    out->m[1][1] = t * v.y * v.y + c;
    out->m[1][2] = t * v.y * v.z + s * v.x;
    out->m[1][3] = 0.0f;

    out->m[2][0] = t * v.x * v.z + s * v.y;
    out->m[2][1] = t * v.y * v.z - s * v.x;
    out->m[2][2] = t * v.z * v.z + c;
    out->m[2][3] = 0.0f;

    out->m[3][0] = 0.0f;
    out->m[3][1] = 0.0f;
    out->m[3][2] = 0.0f;
    out->m[3][3] = 1.0f;
    return out;
}

Mat4* matrix_look_at_rh(Mat4* out, const Vec3* eye, const Vec3* at, const Vec3* up) {
    Vec3 zaxis = vec3_normalize(vec3_sub(*eye, *at));
    Vec3 xaxis = vec3_normalize(vec3_cross(*up, zaxis));
    Vec3 yaxis = vec3_cross(zaxis, xaxis);

    out->m[0][0] = xaxis.x; out->m[0][1] = yaxis.x; out->m[0][2] = zaxis.x; out->m[0][3] = 0.0f;
    out->m[1][0] = xaxis.y; out->m[1][1] = yaxis.y; out->m[1][2] = zaxis.y; out->m[1][3] = 0.0f;
    out->m[2][0] = xaxis.z; out->m[2][1] = yaxis.z; out->m[2][2] = zaxis.z; out->m[2][3] = 0.0f;
    out->m[3][0] = -vec3_dot(xaxis, *eye);
    out->m[3][1] = -vec3_dot(yaxis, *eye);
    out->m[3][2] = -vec3_dot(zaxis, *eye);
    out->m[3][3] = 1.0f;
    return out;
}

// D3DX row-vector convention quaternion extraction from rotation matrix
Quat* quaternion_rotation_matrix(Quat* out, const Mat4* m) {
    float trace = m->m[0][0] + m->m[1][1] + m->m[2][2];
    if (trace > 0.0f) {
        float s = std::sqrt(trace + 1.0f);
        out->w = 0.5f * s;
        float inv = 0.5f / s;
        out->x = (m->m[1][2] - m->m[2][1]) * inv;
        out->y = (m->m[2][0] - m->m[0][2]) * inv;
        out->z = (m->m[0][1] - m->m[1][0]) * inv;
    } else {
        int i = 0;
        if (m->m[1][1] > m->m[0][0]) i = 1;
        if (m->m[2][2] > m->m[i][i]) i = 2;
        static const int nxt[3] = {1, 2, 0};
        int j = nxt[i];
        int k = nxt[j];
        float s = std::sqrt((m->m[i][i] - (m->m[j][j] + m->m[k][k])) + 1.0f);
        float q[4];
        q[i] = 0.5f * s;
        float inv = (s != 0.0f) ? (0.5f / s) : 0.0f;
        q[3] = (m->m[j][k] - m->m[k][j]) * inv;
        q[j] = (m->m[i][j] + m->m[j][i]) * inv;
        q[k] = (m->m[i][k] + m->m[k][i]) * inv;
        out->x = q[0];
        out->y = q[1];
        out->z = q[2];
        out->w = q[3];
    }
    return out;
}

Plane* plane_from_points(Plane* out, const Vec3* v1, const Vec3* v2, const Vec3* v3) {
    Vec3 e1 = vec3_sub(*v2, *v1);
    Vec3 e2 = vec3_sub(*v3, *v1);
    Vec3 n = vec3_normalize(vec3_cross(e1, e2));
    out->a = n.x;
    out->b = n.y;
    out->c = n.z;
    out->d = -vec3_dot(n, *v1);
    return out;
}

} // namespace dw8::d3dx9
