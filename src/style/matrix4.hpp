// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The matrix of a transform in space, by column as matrix3d() has it, and what it does to the points of a plane.
#pragma once

#include <algorithm>
#include <cmath>

namespace webkit {

struct Matrix4
{
    float m[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};

    static Matrix4 translation(float x, float y, float z = 0)
    {
        Matrix4 r;
        r.m[12] = x, r.m[13] = y, r.m[14] = z;
        return r;
    }
    static Matrix4 flat(const float (&v)[6])
    {
        Matrix4 r;
        r.m[0] = v[0], r.m[1] = v[1], r.m[4] = v[2], r.m[5] = v[3], r.m[12] = v[4], r.m[13] = v[5];
        return r;
    }
    friend Matrix4 operator*(const Matrix4& a, const Matrix4& b)
    {
        Matrix4 r;
        for (int c = 0; c < 4; ++c)
            for (int i = 0; i < 4; ++i)
                r.m[c * 4 + i] = a.m[i] * b.m[c * 4] + a.m[4 + i] * b.m[c * 4 + 1] + a.m[8 + i] * b.m[c * 4 + 2] + a.m[12 + i] * b.m[c * 4 + 3];
        return r;
    }

    /// What it shows of the plane z = 0, without a depth: the result of a flat element.
    Matrix4 flattened() const
    {
        Matrix4 r = *this;
        for (int i = 0; i < 4; ++i)
            r.m[8 + i] = r.m[2 + 4 * i] = 0;
        r.m[10] = 1;
        return r;
    }

    /// The point (x, y) of the plane z = 0. False: it is behind the eye (the point is then far away, on its side).
    bool map(float x, float y, float& outX, float& outY, float* outZ = nullptr) const
    {
        const float w = m[3] * x + m[7] * y + m[15], d = std::max(w, 1e-4f);
        outX = (m[0] * x + m[4] * y + m[12]) / d;
        outY = (m[1] * x + m[5] * y + m[13]) / d;
        if (outZ)
            *outZ = (m[2] * x + m[6] * y + m[14]) / d;
        return w > 1e-4f;
    }

    /// The point of the plane z = 0 that map() brings to (x, y). False: there is none (the plane is seen from its edge),
    /// or it is behind the eye.
    bool unmap(float x, float y, float& outX, float& outY) const
    {
        // The 3x3 matrix of the plane, and its adjugate.
        const double a = m[0], b = m[4], c = m[12], d = m[1], e = m[5], f = m[13], g = m[3], h = m[7], i = m[15];
        const double A = e * i - f * h, B = c * h - b * i, C = b * f - c * e;
        const double D = f * g - d * i, E = a * i - c * g, F = c * d - a * f;
        const double G = d * h - e * g, H = b * g - a * h, I = a * e - b * d;
        const double det = a * A + b * D + c * G, w = G * x + H * y + I;
        if (std::abs(det) < 1e-9 || std::abs(w) < 1e-12)
            return false;
        outX = float((A * x + B * y + C) / w);
        outY = float((D * x + E * y + F) / w);
        return m[3] * outX + m[7] * outY + m[15] > 0;
    }

    /// The plane z = 0 shows its back.
    bool facesAway() const
    {
        return m[0] * (m[5] * m[15] - m[13] * m[7]) - m[4] * (m[1] * m[15] - m[13] * m[3]) + m[12] * (m[1] * m[7] - m[5] * m[3]) < 0;
    }
};

}  // namespace webkit
