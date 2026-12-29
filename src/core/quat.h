// Quaternion and vector helpers shared by the core modules. Every quaternion is float[4] in w x y z order, the same order as
// game::placement_t's qw qx qy qz and the OTP wire (otp.h). The game's forward is local -Z, yaw is CCW about +Y.
// Some helpers come in two variants that agree mathematically but round differently (double vs float, closed form vs
// rotate); each caller keeps the one it had, so results stay bit-identical.
#pragma once
#include <math.h>
#include <string.h>
#include "game.h"

struct vec3 {
    double x, y, z;
};

// Yaw `angle` (radians, CCW about +Y) -> quaternion; forward (-Z) maps to (-sin a, 0, -cos a). Matches telemetry heading*2pi.
inline void yaw_quat(double angle, float *q) {
    q[0] = (float)cos(angle / 2);
    q[1] = 0;
    q[2] = (float)sin(angle / 2);
    q[3] = 0;
}

inline void quat_of(const game::placement_t &p, float q[4]) {
    q[0] = p.qw;
    q[1] = p.qx;
    q[2] = p.qy;
    q[3] = p.qz;
}
inline void quat_conj(const float q[4], float out[4]) {
    out[0] = q[0];
    out[1] = -q[1];
    out[2] = -q[2];
    out[3] = -q[3];
}
// out = a * b (apply b first, then a). out must not alias a or b.
inline void quat_mul(const float *a, const float *b, float *out) {
    out[0] = a[0] * b[0] - a[1] * b[1] - a[2] * b[2] - a[3] * b[3];
    out[1] = a[0] * b[1] + a[1] * b[0] + a[2] * b[3] - a[3] * b[2];
    out[2] = a[0] * b[2] - a[1] * b[3] + a[2] * b[0] + a[3] * b[1];
    out[3] = a[0] * b[3] + a[1] * b[2] - a[2] * b[1] + a[3] * b[0];
}
// quat_mul, then normalized (a zero result stays as it is). out may alias a or b.
inline void quat_mul_normalized(const float a[4], const float b[4], float out[4]) {
    float w = a[0] * b[0] - a[1] * b[1] - a[2] * b[2] - a[3] * b[3];
    float x = a[0] * b[1] + a[1] * b[0] + a[2] * b[3] - a[3] * b[2];
    float y = a[0] * b[2] - a[1] * b[3] + a[2] * b[0] + a[3] * b[1];
    float z = a[0] * b[3] + a[1] * b[2] - a[2] * b[1] + a[3] * b[0];
    float len = sqrtf(w * w + x * x + y * y + z * z);
    if (len < 1e-6f) len = 1;
    out[0] = w / len;
    out[1] = x / len;
    out[2] = y / len;
    out[3] = z / len;
}
// Rotate a local vector into the parent frame (double precision).
inline vec3 quat_rotate(const float q[4], vec3 v) {
    double w = q[0], x = q[1], y = q[2], z = q[3];
    double tx = 2 * (y * v.z - z * v.y), ty = 2 * (z * v.x - x * v.z), tz = 2 * (x * v.y - y * v.x);
    return {v.x + w * tx + (y * tz - z * ty), v.y + w * ty + (z * tx - x * tz), v.z + w * tz + (x * ty - y * tx)};
}
// Same rotation in single precision: v rotated by unit quaternion q.
inline void quat_rotate_f(const float q[4], const float v[3], float out[3]) {
    float w = q[0], x = q[1], y = q[2], z = q[3];
    float tx = 2 * (y * v[2] - z * v[1]), ty = 2 * (z * v[0] - x * v[2]), tz = 2 * (x * v[1] - y * v[0]);
    out[0] = v[0] + w * tx + (y * tz - z * ty);
    out[1] = v[1] + w * ty + (z * tx - x * tz);
    out[2] = v[2] + w * tz + (x * ty - y * tx);
}
// Heading of local -Z, same convention as yaw_quat(): rotates (0, 0, -1) with quat_rotate.
inline double quat_yaw(const float q[4]) {
    vec3 forward = quat_rotate(q, {0, 0, -1});
    return atan2(-forward.x, -forward.z);
}
// The same heading from the closed-form forward vector (double precision throughout).
inline double quat_heading(const float q[4]) {
    double w = q[0], x = q[1], y = q[2], z = q[3];
    double forward_x = -2 * (x * z + w * y), forward_z = -(1 - 2 * (x * x + y * y));
    return atan2(-forward_x, -forward_z);
}
// Local -Z of a placement in world XZ (the products are float, as placement_t's fields).
inline void quat_forward(const game::placement_t &p, double *forward_x, double *forward_z) {
    *forward_x = -2.0 * (p.qx * p.qz + p.qw * p.qy);
    *forward_z = -(1.0 - 2.0 * (p.qx * p.qx + p.qy * p.qy));
}

// Normalized lerp between quaternions a and b, taking the short way round.
inline void nlerp(const float *a, const float *b, double t, float *out) {
    float sign = (a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3]) < 0 ? -1.f : 1.f;
    float len = 0;
    for (int i = 0; i < 4; i++) {
        out[i] = (float)(a[i] + (sign * b[i] - a[i]) * t);
        len += out[i] * out[i];
    }
    len = sqrtf(len);
    if (len < 1e-6f) {
        memcpy(out, a, 16);
        return;
    }
    for (int i = 0; i < 4; i++) out[i] /= len;
}
// q advanced by angular velocity omega (rad/s, world axes) for t seconds.
inline void quat_step(const float *q, const float *omega, double t, float *out) {
    float rate = sqrtf(omega[0] * omega[0] + omega[1] * omega[1] + omega[2] * omega[2]);
    if (rate < 1e-6f) {
        memcpy(out, q, 16);
        return;
    }
    float half = (float)(rate * t * 0.5), sin_scaled = sinf(half) / rate,
          delta[4] = {cosf(half), omega[0] * sin_scaled, omega[1] * sin_scaled, omega[2] * sin_scaled};
    quat_mul(delta, q, out);
}
