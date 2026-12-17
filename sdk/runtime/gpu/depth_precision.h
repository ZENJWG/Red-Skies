#pragma once
// CPU helpers for post passes reading the reversed floating-point depth buffer.
// Matrices are row-major and act on column vectors, as in the title's c0-c3.
#include <algorithm>
#include <cmath>

namespace gpu::depth_precision {

// Recompose the small reversed depth row before rounding the mesh transform.
// Subtracting two independently rounded WVP translations can shift a distant
// receiver behind its own RT triangle. Only accept the same camera and depth range.
template<class Row>
inline bool MeshDepthRow(const float* vp, const Row* world, const Row* wvp, float* out) {
    float result[4];
    for (int c = 0; c < 4; ++c) {
        double depth = 0;
        for (int r = 0; r < 4; ++r) {
            double sum = 0, magnitude = 0;
            for (int k = 0; k < 4; ++k) {
                double term = double(vp[4*r+k]) * world[k][c];
                sum += term;
                magnitude += std::abs(term);
            }
            if (!(std::abs(sum - wvp[r][c]) <= 2e-6 * std::max(1.0, magnitude))) return false;
        }
        for (int k = 0; k < 4; ++k)
            depth += (double(vp[12+k]) - vp[8+k]) * world[k][c];
        result[c] = float(depth);
        if (!std::isfinite(result[c])) return false;
    }
    std::copy(result, result + 4, out);
    return true;
}

// Apply the same clip-space jitter as the raster vertex shaders, leaving z/w intact.
inline void JitterProjection(const float* vp, float jx, float jy, float* out) {
    for (int c = 0; c < 4; ++c) {
        out[c] = float(double(vp[c]) + double(jx) * vp[12 + c]);
        out[4 + c] = float(double(vp[4 + c]) + double(jy) * vp[12 + c]);
        out[8 + c] = vp[8 + c];
        out[12 + c] = vp[12 + c];
    }
}

// Invert the projection with clip z replaced by w-z. Do the row subtraction
// BEFORE inversion and in double precision, not 1-depth for every pixel in float.
// Near-far mapping and the actual depth buffer remain unchanged.
template <typename T>
inline bool InvertReversedProjection(const float* vp, float jx, float jy, T* out) {
    double a[4][8]{};
    for (int c = 0; c < 4; ++c) {
        a[0][c] = double(vp[c]) + double(jx) * vp[12 + c];
        a[1][c] = double(vp[4 + c]) + double(jy) * vp[12 + c];
        a[2][c] = double(vp[12 + c]) - vp[8 + c];
        a[3][c] = vp[12 + c];
    }
    for (int r = 0; r < 4; ++r) a[r][r + 4] = 1;
    for (int c = 0; c < 4; ++c) {
        int pivot = c;
        for (int r = c + 1; r < 4; ++r)
            if (std::abs(a[r][c]) > std::abs(a[pivot][c])) pivot = r;
        if (!std::isfinite(a[pivot][c]) || std::abs(a[pivot][c]) < 1e-12) return false;
        for (int k = 0; k < 8; ++k) std::swap(a[c][k], a[pivot][k]);
        const double divisor = a[c][c];
        for (double& v : a[c]) v /= divisor;
        for (int r = 0; r < 4; ++r) {
            if (r == c) continue;
            const double factor = a[r][c];
            for (int k = 0; k < 8; ++k) a[r][k] -= factor * a[c][k];
        }
    }
    T result[16];
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) {
            result[r * 4 + c] = T(a[r][c + 4]);
            if (!std::isfinite(result[r * 4 + c])) return false;
        }
    std::copy(result, result + 16, out);
    return true;
}

// Reconstruct eye-relative positions for shadow normals. Subtract the camera
// from the homogeneous inverse in double, before conversion to GPU floats.
inline bool InvertRelativeReversedProjection(const float* vp, float jx, float jy,
                                             const float* eye, float* out) {
    double inv[16];
    if (!InvertReversedProjection(vp, jx, jy, inv)) return false;
    for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) {
        const double v = inv[4*r+c] - (r < 3 ? double(eye[r])*inv[12+c] : 0.0);
        out[4*r+c] = float(v);
        if (!std::isfinite(out[4*r+c])) return false;
    }
    return true;
}

// Current reversed clip -> previous forward clip. Keep the inverse and the
// matrix product in double until the final upload, avoiding cancellation for
// stationary cameras far from the world origin.
inline bool Reprojection(const float* current, const float* previous, float* out) {
    double inv[16];
    if (!InvertReversedProjection(current, 0, 0, inv)) return false;
    float result[16];
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            double sum = 0;
            for (int k = 0; k < 4; ++k) sum += double(previous[r * 4 + k]) * inv[k * 4 + c];
            result[r * 4 + c] = float(sum);
            if (!std::isfinite(result[r * 4 + c])) return false;
        }
    }
    std::copy(result, result + 16, out);
    return true;
}

}  // namespace gpu::depth_precision
