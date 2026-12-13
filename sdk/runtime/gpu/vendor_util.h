#pragma once
// helpers shared by the vendor upscalers and frame generators (upscaler.cpp, framegen.cpp)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <utility>

namespace gpu::vendor {

// the folder of the exe, where the build copies the vendors' DLLs
inline std::filesystem::path ExeDir() {
    wchar_t p[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, p, MAX_PATH);
    return std::filesystem::path(std::wstring(p, n)).parent_path();
}

inline HMODULE LoadBeside(const wchar_t* name) {
    std::filesystem::path p = ExeDir() / name;
    if (!std::filesystem::exists(p)) return nullptr;
    return LoadLibraryExW(p.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
}

template <class F>
inline F Proc(HMODULE m, const char* name) {
    return m ? reinterpret_cast<F>(reinterpret_cast<void*>(GetProcAddress(m, name))) : nullptr;
}

// 4x4, rows acting on column vectors
inline void Mul(const float* a, const float* b, float* o) {
    float t[16];
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) {
            float s = 0;
            for (int k = 0; k < 4; k++) s += a[r * 4 + k] * b[k * 4 + c];
            t[r * 4 + c] = s;
        }
    std::memcpy(o, t, sizeof(t));
}

inline bool Inverse(const float* m, float* out) {
    double a[4][8];
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 8; c++) a[r][c] = c < 4 ? m[r * 4 + c] : (c - 4 == r ? 1.0 : 0.0);
    for (int c = 0; c < 4; c++) {
        int p = c;
        for (int r = c + 1; r < 4; r++)
            if (std::fabs(a[r][c]) > std::fabs(a[p][c])) p = r;
        if (std::fabs(a[p][c]) < 1e-12) return false;
        if (p != c)
            for (int k = 0; k < 8; k++) std::swap(a[p][k], a[c][k]);
        double d = a[c][c];
        for (int k = 0; k < 8; k++) a[c][k] /= d;
        for (int r = 0; r < 4; r++) {
            if (r == c) continue;
            double f = a[r][c];
            for (int k = 0; k < 8; k++) a[r][k] -= f * a[c][k];
        }
    }
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) out[r * 4 + c] = float(a[r][c + 4]);
    return true;
}

// the camera taken apart from view x projection: a perspective projection of a view space with +z ahead, whose w row
// is the depth ahead of the eye
struct Camera {
    float fwd[3], right[3], up[3];
    float p00, p11, a, b;  // clip x = p00 x, clip y = p11 y, clip z = a z + b, clip w = z
    float near_z, far_z, fov, aspect;
};

inline Camera Decompose(const float* vp) {
    Camera c{};
    auto len = [](const float* r) { return std::sqrt(r[0] * r[0] + r[1] * r[1] + r[2] * r[2]); };
    const float* r0 = vp;
    const float* r1 = vp + 4;
    const float* r2 = vp + 8;
    const float* r3 = vp + 12;
    float s = std::max(len(r3), 1e-12f);
    float sx = std::max(len(r0), 1e-12f), sy = std::max(len(r1), 1e-12f);
    for (int i = 0; i < 3; i++) {
        c.fwd[i] = r3[i] / s;
        c.right[i] = r0[i] / sx;
        c.up[i] = r1[i] / sy;
    }
    c.p00 = sx / s;
    c.p11 = sy / s;
    float d33 = r3[0] * r3[0] + r3[1] * r3[1] + r3[2] * r3[2];
    c.a = (r2[0] * r3[0] + r2[1] * r3[1] + r2[2] * r3[2]) / d33;
    // depth ahead in view units: w / s; clip z / w = a + b / z
    c.b = (r2[3] - c.a * r3[3]) / s;
    c.near_z = std::fabs(c.a) > 1e-9f ? -c.b / c.a : 0.1f;
    c.far_z = std::fabs(1 - c.a) > 1e-9f ? c.b / (1 - c.a) : 1e6f;
    if (c.near_z <= 0) c.near_z = 0.1f;
    if (c.far_z <= c.near_z) c.far_z = c.near_z * 1e5f;
    c.fov = 2 * std::atan(1 / std::max(c.p11, 1e-6f));
    c.aspect = c.p11 / std::max(c.p00, 1e-6f);
    return c;
}

// env XBE_JITTER_SIGN "sx,sy": flips the jitter handed to the upscaler, for checking its sign convention
inline void JitterSign(float& sx, float& sy) {
    sx = sy = 1;
    char buf[32];
    if (GetEnvironmentVariableA("XBE_JITTER_SIGN", buf, sizeof(buf))) sscanf_s(buf, "%f,%f", &sx, &sy);
}

}  // namespace gpu::vendor
