// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: the in-game benchmark's camera path (bbport_bench.cpp): a list of timed camera samples (world matrix,
// field of view), its text file format, and the interpolation between samples. No dependencies, so a host test can
// run it (tests/test_bench_path.cpp).
//
// File format, text, versioned (one sample per line, lines starting with '#' are comments):
//     bbbench-cam 1
//     <t_ms> <fov> <m0> ... <m15>      the render camera's 4x4 world matrix as the game keeps it (rows: right, up,
//                                       forward, position), times in ms from the start of the recording
//     end <t_ms>                        optional: the path's length (default: the last sample's time)
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace BbBenchPath {

struct Sample {
    double t = 0;   ///< ms
    float fov = 0;
    float m[16] = {};
};

struct Path {
    std::vector<Sample> samples;
    double end_ms = 0; ///< the path's length

    bool Valid() const { return samples.size() >= 2 && end_ms > 0; }
};

constexpr const char* Magic = "bbbench-cam";
constexpr int Version = 1;

/// Parses the file's text. False with `error` set when it is not a version-1 camera path.
inline bool Parse(const std::string& text, Path& out, std::string& error) {
    out = Path{};
    std::size_t at = 0;
    bool header = false;
    double declared_end = 0;
    while (at < text.size()) {
        std::size_t eol = text.find('\n', at);
        if (eol == std::string::npos) eol = text.size();
        const std::string line = text.substr(at, eol - at);
        at = eol + 1;
        if (line.empty() || line[0] == '#' || line[0] == '\r') continue;
        if (!header) {
            int version = 0;
            char word[32] = {};
            if (std::sscanf(line.c_str(), "%31s %d", word, &version) != 2 || std::strcmp(word, Magic) != 0) {
                error = "not a camera path file (first line must be 'bbbench-cam 1')";
                return false;
            }
            if (version != Version) {
                error = "camera path version " + std::to_string(version) + " (this build reads " + std::to_string(Version) + ")";
                return false;
            }
            header = true;
            continue;
        }
        if (line.compare(0, 4, "end ") == 0) {
            declared_end = std::strtod(line.c_str() + 4, nullptr);
            continue;
        }
        Sample s;
        const char* p = line.c_str();
        char* next = nullptr;
        s.t = std::strtod(p, &next);
        if (next == p) continue;
        p = next;
        s.fov = std::strtof(p, &next);
        if (next == p) continue;
        p = next;
        int got = 0;
        for (int i = 0; i < 16; ++i) {
            s.m[i] = std::strtof(p, &next);
            if (next == p) break;
            p = next;
            ++got;
        }
        if (got != 16) continue;
        bool finite = std::isfinite(s.t) && std::isfinite(s.fov);
        for (float v : s.m) finite = finite && std::isfinite(v);
        if (!finite) continue;
        if (!out.samples.empty() && s.t <= out.samples.back().t) continue; // times must rise
        out.samples.push_back(s);
    }
    if (!header) {
        error = "empty file";
        return false;
    }
    if (out.samples.size() < 2) {
        error = "fewer than 2 samples";
        return false;
    }
    out.end_ms = std::max(declared_end, out.samples.back().t);
    return true;
}

/// One sample as a file line.
inline std::string Line(const Sample& s) {
    char buf[512];
    int n = std::snprintf(buf, sizeof(buf), "%.1f %.6g", s.t, static_cast<double>(s.fov));
    for (int i = 0; i < 16 && n > 0 && n < static_cast<int>(sizeof(buf)) - 20; ++i) {
        n += std::snprintf(buf + n, sizeof(buf) - static_cast<std::size_t>(n), " %.7g", static_cast<double>(s.m[i]));
    }
    return std::string(buf) + "\n";
}

namespace detail {
struct Quat {
    double w, x, y, z;
};

/// det of the 3x3 whose rows are the matrix's first three rows.
inline double Det(const float* m) {
    return double(m[0]) * (double(m[5]) * m[10] - double(m[6]) * m[9]) - double(m[1]) * (double(m[4]) * m[10] - double(m[6]) * m[8]) +
           double(m[2]) * (double(m[4]) * m[9] - double(m[5]) * m[8]);
}

/// Rotation (rows r0 r1 r2 of `r`, 3x3 row-major) to a quaternion (Shepperd).
inline Quat FromRows(const double r[9]) {
    const double trace = r[0] + r[4] + r[8];
    Quat q{};
    if (trace > 0) {
        const double s = std::sqrt(trace + 1.0) * 2;
        q.w = 0.25 * s;
        q.x = (r[7] - r[5]) / s;
        q.y = (r[2] - r[6]) / s;
        q.z = (r[3] - r[1]) / s;
    } else if (r[0] > r[4] && r[0] > r[8]) {
        const double s = std::sqrt(1.0 + r[0] - r[4] - r[8]) * 2;
        q.w = (r[7] - r[5]) / s;
        q.x = 0.25 * s;
        q.y = (r[1] + r[3]) / s;
        q.z = (r[2] + r[6]) / s;
    } else if (r[4] > r[8]) {
        const double s = std::sqrt(1.0 + r[4] - r[0] - r[8]) * 2;
        q.w = (r[2] - r[6]) / s;
        q.x = (r[1] + r[3]) / s;
        q.y = 0.25 * s;
        q.z = (r[5] + r[7]) / s;
    } else {
        const double s = std::sqrt(1.0 + r[8] - r[0] - r[4]) * 2;
        q.w = (r[3] - r[1]) / s;
        q.x = (r[2] + r[6]) / s;
        q.y = (r[5] + r[7]) / s;
        q.z = 0.25 * s;
    }
    const double n = std::sqrt(q.w * q.w + q.x * q.x + q.y * q.y + q.z * q.z);
    if (n > 0) {
        q.w /= n;
        q.x /= n;
        q.y /= n;
        q.z /= n;
    }
    return q;
}

/// The inverse of FromRows.
inline void ToRows(const Quat& q, double r[9]) {
    const double xx = q.x * q.x, yy = q.y * q.y, zz = q.z * q.z;
    const double xy = q.x * q.y, xz = q.x * q.z, yz = q.y * q.z, wx = q.w * q.x, wy = q.w * q.y, wz = q.w * q.z;
    r[0] = 1 - 2 * (yy + zz);
    r[1] = 2 * (xy - wz);
    r[2] = 2 * (xz + wy);
    r[3] = 2 * (xy + wz);
    r[4] = 1 - 2 * (xx + zz);
    r[5] = 2 * (yz - wx);
    r[6] = 2 * (xz - wy);
    r[7] = 2 * (yz + wx);
    r[8] = 1 - 2 * (xx + yy);
}

inline Quat Slerp(Quat a, Quat b, double f) {
    double dot = a.w * b.w + a.x * b.x + a.y * b.y + a.z * b.z;
    if (dot < 0) {
        b = {-b.w, -b.x, -b.y, -b.z};
        dot = -dot;
    }
    double wa, wb;
    if (dot > 0.9995) {
        wa = 1 - f;
        wb = f;
    } else {
        const double theta = std::acos(std::min(1.0, dot));
        const double s = std::sin(theta);
        wa = std::sin((1 - f) * theta) / s;
        wb = std::sin(f * theta) / s;
    }
    Quat q{wa * a.w + wb * b.w, wa * a.x + wb * b.x, wa * a.y + wb * b.y, wa * a.z + wb * b.z};
    const double n = std::sqrt(q.w * q.w + q.x * q.x + q.y * q.y + q.z * q.z);
    if (n > 0) {
        q.w /= n;
        q.x /= n;
        q.y /= n;
        q.z /= n;
    }
    return q;
}

/// The sample's rotation as a quaternion; `mirror` is -1 when the three rows are left-handed (their first row is
/// negated for the quaternion, and negated again on the way out).
inline Quat Rotation(const Sample& s, double& mirror) {
    mirror = Det(s.m) < 0 ? -1.0 : 1.0;
    double r[9] = {mirror * s.m[0], mirror * s.m[1], mirror * s.m[2], s.m[4], s.m[5], s.m[6], s.m[8], s.m[9], s.m[10]};
    return FromRows(r);
}
} // namespace detail

/// The camera at `t_ms` (clamped to the path): positions and the field of view are linear, the orientation is a
/// spherical interpolation. `out.t` is the clamped time.
inline Sample Evaluate(const Path& path, double t_ms) {
    const auto& s = path.samples;
    if (s.empty()) return Sample{};
    t_ms = std::clamp(t_ms, s.front().t, std::max(s.front().t, s.back().t));
    auto it = std::upper_bound(s.begin(), s.end(), t_ms, [](double t, const Sample& x) { return t < x.t; });
    if (it == s.begin()) {
        Sample first = s.front();
        first.t = t_ms;
        return first;
    }
    if (it == s.end()) {
        Sample last = s.back();
        last.t = t_ms;
        return last;
    }
    const Sample& b = *it;
    const Sample& a = *(it - 1);
    const double f = b.t > a.t ? (t_ms - a.t) / (b.t - a.t) : 0.0;
    Sample out;
    out.t = t_ms;
    out.fov = static_cast<float>(a.fov + (b.fov - a.fov) * f);
    double mirror_a = 1, mirror_b = 1;
    const detail::Quat qa = detail::Rotation(a, mirror_a), qb = detail::Rotation(b, mirror_b);
    const detail::Quat q = detail::Slerp(qa, qb, f);
    double r[9];
    detail::ToRows(q, r);
    const double mirror = f < 0.5 ? mirror_a : mirror_b;
    for (int i = 0; i < 3; ++i) {
        out.m[i] = static_cast<float>(mirror * r[i]);
        out.m[4 + i] = static_cast<float>(r[3 + i]);
        out.m[8 + i] = static_cast<float>(r[6 + i]);
        out.m[12 + i] = static_cast<float>(a.m[12 + i] + (b.m[12 + i] - a.m[12 + i]) * f);
    }
    out.m[3] = out.m[7] = out.m[11] = 0.0f;
    out.m[15] = 1.0f;
    return out;
}

} // namespace BbBenchPath
