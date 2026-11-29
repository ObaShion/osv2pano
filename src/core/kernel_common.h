// Per-pixel stitching math shared by the CPU, CUDA and Metal backends.
//
// This header is compiled three ways:
//   - plain C++ (CPU backend and host-side helpers)
//   - CUDA (__CUDACC__)
//   - Metal Shading Language (__METAL_VERSION__); the Metal backend embeds this file as source text
//
// Coordinates (same as DJI's calibration):
//   panorama: x right, y down, z forward
//   body    : camera body frame; lens quaternions rotate lens -> body
//   R       : body_from_pano (per frame when leveling)
#pragma once

#if defined(__METAL_VERSION__)
#include <metal_stdlib>
using namespace metal;
#define KFN inline
#define GMEM device
#define CMEM constant
#define THR thread
typedef ushort u16;
typedef uchar u8;
typedef long koff;
#define K_FLOOR floor
#define K_SQRT sqrt
#define K_ATAN2 atan2
#define K_ASIN asin
#define K_SIN sin
#define K_COS cos
#define K_RINT rint
#elif defined(__CUDACC__)
#include <stdint.h>
#define KFN __host__ __device__ inline
#define GMEM
#define CMEM
#define THR
typedef uint16_t u16;
typedef uint8_t u8;
typedef long long koff;
#define K_FLOOR floorf
#define K_SQRT sqrtf
#define K_ATAN2 atan2f
#define K_ASIN asinf
#define K_SIN sinf
#define K_COS cosf
#define K_RINT rintf
#else
#include <cmath>
#include <cstdint>
#define KFN inline
#define GMEM
#define CMEM
#define THR
typedef uint16_t u16;
typedef uint8_t u8;
typedef long long koff;
#define K_FLOOR std::floor
#define K_SQRT std::sqrt
#define K_ATAN2 std::atan2
#define K_ASIN std::asin
#define K_SIN std::sin
#define K_COS std::cos
#define K_RINT std::rint
#endif

#define OSV_PROFILE_MAX 160
#define OSV_NPHI 720
#define OSV_PI 3.14159265358979323846f

struct KLens {
    float fx, fy, cx, cy;   // pixels at the input frame resolution
    float k1, k2, k3, k4;   // DJI / OpenCV fisheye polynomial
    float R[9];             // lens -> body, row-major
    float w, h;             // input frame size
};

struct KParams {
    float R[9];  // body_from_pano, row-major
    KLens lens[2];
    float a[3], e1[3], e2[3];  // seam axis frame
    float center, bw, gain_ramp;
    float prof_theta0, prof_step, blend_lo, blend_hi;  // degrees
    int prof_n;
    int use_seam;
    int in_w, in_h, out_w, out_h;
    // plane layout
    int ly[2], luv[2];      // input line sizes [bytes] for lens 0/1 (luv: UV plane or each of U/V)
    int in_interleaved, in_shift;
    int ly_out, luv_out, out_interleaved, out_shift;
    float prof[OSV_PROFILE_MAX];
    float seam[3 * OSV_NPHI];  // per phi: gain, du, dv
};

KFN float k_clamp(float x, float lo, float hi) { return x < lo ? lo : (x > hi ? hi : x); }
KFN float k_smooth(float w) { return w * w * (3.0f - 2.0f * w); }

// theta -> theta_d (= r / f). DJI polynomial inside, measured profile outside, smoothly blended.
KFN float k_theta_d(CMEM const KParams& P, int li, float th) {
    CMEM const KLens& L = P.lens[li];
    float t2 = th * th;
    float poly = th * (1.0f + t2 * (L.k1 + t2 * (L.k2 + t2 * (L.k3 + t2 * L.k4))));
    float deg = th * (180.0f / OSV_PI);
    float w = k_clamp((deg - P.blend_lo) / (P.blend_hi - P.blend_lo), 0.0f, 1.0f);
    if (w <= 0.0f) return poly;
    float x = (deg - P.prof_theta0) / P.prof_step;
    float i = k_clamp(K_FLOOR(x), 0.0f, (float)(P.prof_n - 2));
    float fr = x - i;
    int ii = (int)i;
    float prof = P.prof[ii] + (P.prof[ii + 1] - P.prof[ii]) * fr;  // linear extrapolation past the table
    w = k_smooth(w);
    return poly * (1.0f - w) + prof * w;
}

// body direction -> pixel position (u, v) on lens li (input resolution)
KFN void k_lens_px(CMEM const KParams& P, int li, float dx, float dy, float dz, THR float& u, THR float& v) {
    CMEM const KLens& L = P.lens[li];
    // lens coordinates = R^T d
    float x = L.R[0] * dx + L.R[3] * dy + L.R[6] * dz;
    float y = L.R[1] * dx + L.R[4] * dy + L.R[7] * dz;
    float z = L.R[2] * dx + L.R[5] * dy + L.R[8] * dz;
    float r = K_SQRT(x * x + y * y);
    if (r < 1e-12f) r = 1e-12f;
    float th = K_ATAN2(r, z);
    float td = k_theta_d(P, li, th);
    u = L.fx * td * x / r + L.cx;
    v = L.fy * td * y / r + L.cy;
}

// equirectangular pixel centre (i, j) of a W x H grid -> panorama direction
KFN void k_pano_dir(int i, int j, int W, int H, THR float& x, THR float& y, THR float& z) {
    float lon = ((float)j + 0.5f) / (float)W * 2.0f * OSV_PI - OSV_PI;
    float lat = OSV_PI * 0.5f - ((float)i + 0.5f) / (float)H * OSV_PI;
    float c = K_COS(lat);
    x = c * K_SIN(lon);
    y = -K_SIN(lat);
    z = c * K_COS(lon);
}

KFN u16 k_rd16(GMEM const u8* base, int pitch, int x, int y) {
    return *((GMEM const u16*)(base + (koff)y * pitch + (koff)x * 2));
}

// bilinear sample with border clamp (= torch grid_sample, align_corners=False, padding_mode=border)
KFN float k_sample1(GMEM const u8* base, int pitch, int W, int H, int shift, float u, float v, int stride, int off) {
    float x = k_clamp(u, 0.0f, (float)(W - 1));
    float y = k_clamp(v, 0.0f, (float)(H - 1));
    int x0 = (int)K_FLOOR(x), y0 = (int)K_FLOOR(y);
    int x1 = x0 + 1 < W ? x0 + 1 : W - 1;
    int y1 = y0 + 1 < H ? y0 + 1 : H - 1;
    float fx = x - (float)x0, fy = y - (float)y0;
    float a = (float)(k_rd16(base, pitch, x0 * stride + off, y0) >> shift);
    float b = (float)(k_rd16(base, pitch, x1 * stride + off, y0) >> shift);
    float c = (float)(k_rd16(base, pitch, x0 * stride + off, y1) >> shift);
    float d = (float)(k_rd16(base, pitch, x1 * stride + off, y1) >> shift);
    return (a * (1.0f - fx) + b * fx) * (1.0f - fy) + (c * (1.0f - fx) + d * fx) * fy;
}

struct KSeam {
    float w0, gain, du, dv;
};

// blend weight of the front lens and correction of the back lens for a body direction
KFN KSeam k_seam(CMEM const KParams& P, float dx, float dy, float dz) {
    float sd = k_clamp(dx * P.a[0] + dy * P.a[1] + dz * P.a[2], -1.0f, 1.0f);
    float delta = K_ASIN(sd);
    KSeam s;
    float w = k_clamp((delta - P.center) / P.bw + 0.5f, 0.0f, 1.0f);
    s.w0 = k_smooth(w);
    s.gain = 1.0f;
    s.du = 0.0f;
    s.dv = 0.0f;
    if (P.use_seam) {
        float phi = K_ATAN2(dx * P.e2[0] + dy * P.e2[1] + dz * P.e2[2], dx * P.e1[0] + dy * P.e1[1] + dz * P.e1[2]);
        float twopi = 2.0f * OSV_PI;
        float pm = phi - twopi * K_FLOOR(phi / twopi);
        float x = pm / twopi * (float)OSV_NPHI;
        float fl = K_FLOOR(x);
        float fr = x - fl;
        int i0 = ((int)fl) % OSV_NPHI;
        if (i0 < 0) i0 += OSV_NPHI;
        int i1 = (i0 + 1) % OSV_NPHI;
        float g = P.seam[i0 * 3] * (1.0f - fr) + P.seam[i1 * 3] * fr;
        float du = P.seam[i0 * 3 + 1] * (1.0f - fr) + P.seam[i1 * 3 + 1] * fr;
        float dv = P.seam[i0 * 3 + 2] * (1.0f - fr) + P.seam[i1 * 3 + 2] * fr;
        float gr = k_clamp(1.0f + (delta < 0.0f ? delta : 0.0f) / P.gain_ramp, 0.0f, 1.0f);
        s.gain = 1.0f + (g - 1.0f) * gr;
        s.du = du * gr;
        s.dv = dv * gr;
    }
    return s;
}

KFN void k_body_dir(CMEM const KParams& P, float px, float py, float pz, THR float& dx, THR float& dy, THR float& dz) {
    dx = P.R[0] * px + P.R[1] * py + P.R[2] * pz;
    dy = P.R[3] * px + P.R[4] * py + P.R[5] * pz;
    dz = P.R[6] * px + P.R[7] * py + P.R[8] * pz;
}

KFN void k_write16(GMEM u8* base, int pitch, int x, int y, float val, int shift) {
    float r = k_clamp(K_RINT(val), 0.0f, 1023.0f);
    *((GMEM u16*)(base + (koff)y * pitch + (koff)x * 2)) = (u16)(((int)r) << shift);
}

// one luma output pixel
KFN void k_stitch_y(CMEM const KParams& P, int i, int j,
                    GMEM const u8* y0, GMEM const u8* y1, GMEM u8* yo) {
    float px, py, pz, dx, dy, dz;
    k_pano_dir(i, j, P.out_w, P.out_h, px, py, pz);
    k_body_dir(P, px, py, pz, dx, dy, dz);
    KSeam s = k_seam(P, dx, dy, dz);
    float u0, v0, u1, v1;
    k_lens_px(P, 0, dx, dy, dz, u0, v0);
    k_lens_px(P, 1, dx, dy, dz, u1, v1);
    float a = k_sample1(y0, P.ly[0], P.in_w, P.in_h, P.in_shift, u0, v0, 1, 0);
    float b = k_sample1(y1, P.ly[1], P.in_w, P.in_h, P.in_shift, u1, v1, 1, 0);
    k_write16(yo, P.ly_out, j, i, a * s.w0 + b * s.gain * (1.0f - s.w0), P.out_shift);
}

// one chroma output sample (half resolution). For interleaved (P010) planes u == v == the UV plane.
KFN void k_stitch_c(CMEM const KParams& P, int i, int j,
                    GMEM const u8* u0p, GMEM const u8* v0p, GMEM const u8* u1p, GMEM const u8* v1p,
                    GMEM u8* uo, GMEM u8* vo) {
    int cw = P.in_w / 2, ch = P.in_h / 2;
    float px, py, pz, dx, dy, dz;
    k_pano_dir(i, j, P.out_w / 2, P.out_h / 2, px, py, pz);
    k_body_dir(P, px, py, pz, dx, dy, dz);
    KSeam s = k_seam(P, dx, dy, dz);
    float u0, v0, u1, v1;
    k_lens_px(P, 0, dx, dy, dz, u0, v0);
    k_lens_px(P, 1, dx, dy, dz, u1, v1);
    // luma pixel -> chroma pixel (same normalised coordinate)
    u0 = (u0 + 0.5f) * 0.5f - 0.5f; v0 = (v0 + 0.5f) * 0.5f - 0.5f;
    u1 = (u1 + 0.5f) * 0.5f - 0.5f; v1 = (v1 + 0.5f) * 0.5f - 0.5f;
    float U0, V0, U1, V1;
    if (P.in_interleaved) {
        U0 = k_sample1(u0p, P.luv[0], cw, ch, P.in_shift, u0, v0, 2, 0);
        V0 = k_sample1(u0p, P.luv[0], cw, ch, P.in_shift, u0, v0, 2, 1);
        U1 = k_sample1(u1p, P.luv[1], cw, ch, P.in_shift, u1, v1, 2, 0);
        V1 = k_sample1(u1p, P.luv[1], cw, ch, P.in_shift, u1, v1, 2, 1);
    } else {
        U0 = k_sample1(u0p, P.luv[0], cw, ch, P.in_shift, u0, v0, 1, 0);
        V0 = k_sample1(v0p, P.luv[0], cw, ch, P.in_shift, u0, v0, 1, 0);
        U1 = k_sample1(u1p, P.luv[1], cw, ch, P.in_shift, u1, v1, 1, 0);
        V1 = k_sample1(v1p, P.luv[1], cw, ch, P.in_shift, u1, v1, 1, 0);
    }
    float w = s.w0;
    float U = U0 * w + (U1 + s.du) * (1.0f - w);
    float V = V0 * w + (V1 + s.dv) * (1.0f - w);
    if (P.out_interleaved) {
        k_write16(uo, P.luv_out, 2 * j, i, U, P.out_shift);
        k_write16(uo, P.luv_out, 2 * j + 1, i, V, P.out_shift);
    } else {
        k_write16(uo, P.luv_out, j, i, U, P.out_shift);
        k_write16(vo, P.luv_out, j, i, V, P.out_shift);
    }
}

// Seam measurement: for strip column n (one phi), sum over rows of the overlap strip.
// pts0/pts1: (rows * nphi) * 2 luma pixel positions; invalid points have u < -1e5.
// out[n*5 + {0..4}] = count, sum Y0, sum Y1, sum (U0-U1), sum (V0-V1)
KFN void k_strip_column(CMEM const KParams& P, int n, int rows,
                        GMEM const float* pts0, GMEM const float* pts1,
                        GMEM const u8* y0, GMEM const u8* u0p, GMEM const u8* v0p,
                        GMEM const u8* y1, GMEM const u8* u1p, GMEM const u8* v1p,
                        GMEM float* out) {
    int cw = P.in_w / 2, ch = P.in_h / 2;
    float cnt = 0.0f, s0 = 0.0f, s1 = 0.0f, su = 0.0f, sv = 0.0f;
    for (int r = 0; r < rows; ++r) {
        int idx = (r * OSV_NPHI + n) * 2;
        float a0 = pts0[idx], b0 = pts0[idx + 1], a1 = pts1[idx], b1 = pts1[idx + 1];
        if (a0 < -1e5f || a1 < -1e5f) continue;
        cnt += 1.0f;
        s0 += k_sample1(y0, P.ly[0], P.in_w, P.in_h, P.in_shift, a0, b0, 1, 0);
        s1 += k_sample1(y1, P.ly[1], P.in_w, P.in_h, P.in_shift, a1, b1, 1, 0);
        float ca0 = (a0 + 0.5f) * 0.5f - 0.5f, cb0 = (b0 + 0.5f) * 0.5f - 0.5f;
        float ca1 = (a1 + 0.5f) * 0.5f - 0.5f, cb1 = (b1 + 0.5f) * 0.5f - 0.5f;
        if (P.in_interleaved) {
            su += k_sample1(u0p, P.luv[0], cw, ch, P.in_shift, ca0, cb0, 2, 0) -
                  k_sample1(u1p, P.luv[1], cw, ch, P.in_shift, ca1, cb1, 2, 0);
            sv += k_sample1(u0p, P.luv[0], cw, ch, P.in_shift, ca0, cb0, 2, 1) -
                  k_sample1(u1p, P.luv[1], cw, ch, P.in_shift, ca1, cb1, 2, 1);
        } else {
            su += k_sample1(u0p, P.luv[0], cw, ch, P.in_shift, ca0, cb0, 1, 0) -
                  k_sample1(u1p, P.luv[1], cw, ch, P.in_shift, ca1, cb1, 1, 0);
            sv += k_sample1(v0p, P.luv[0], cw, ch, P.in_shift, ca0, cb0, 1, 0) -
                  k_sample1(v1p, P.luv[1], cw, ch, P.in_shift, ca1, cb1, 1, 0);
        }
    }
    out[n * 5 + 0] = cnt;
    out[n * 5 + 1] = s0;
    out[n * 5 + 2] = s1;
    out[n * 5 + 3] = su;
    out[n * 5 + 4] = sv;
}
