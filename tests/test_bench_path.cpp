// SPDX-License-Identifier: GPL-3.0-or-later
// bbport_bench_path.h: the benchmark's camera path file and its interpolation.
#include <cassert>
#include <cmath>
#include <cstdio>
#include <string>

#include "gpu/shim/bbport_bench_path.h"

using namespace BbBenchPath;

static Sample YawSample(double t, double yaw, float x, float fov, bool mirror = false) {
    Sample s;
    s.t = t;
    s.fov = fov;
    // rows: right, up, forward (yaw about +y), then the position
    const float c = static_cast<float>(std::cos(yaw)), sn = static_cast<float>(std::sin(yaw));
    const float m[16] = {c, 0, -sn, 0, 0, 1, 0, 0, sn, 0, c, 0, x, 2, 3, 1};
    for (int i = 0; i < 16; ++i) s.m[i] = m[i];
    if (mirror) {
        for (int i = 0; i < 3; ++i) s.m[i] = -s.m[i];
    }
    return s;
}

static bool Near(double a, double b, double eps = 1e-4) { return std::fabs(a - b) < eps; }

int main() {
    // Round trip through the text format.
    Path path;
    path.samples.push_back(YawSample(0, 0.0, 0, 1.0f));
    path.samples.push_back(YawSample(1000, 1.5707963, 10, 0.5f));
    path.samples.push_back(YawSample(2000, 3.0, 20, 1.0f));
    path.end_ms = 2000;
    std::string text = std::string(Magic) + " 1\n# comment\n";
    for (const Sample& s : path.samples) text += Line(s);
    text += "end 2500\n";
    Path back;
    std::string error;
    assert(Parse(text, back, error));
    assert(back.samples.size() == 3);
    assert(Near(back.end_ms, 2500));
    assert(Near(back.samples[1].m[12], 10));

    // Endpoints, the midpoint (45 degrees of yaw, halfway in position and fov), clamping.
    Sample a = Evaluate(back, 0);
    assert(Near(a.m[0], 1) && Near(a.m[10], 1));
    Sample mid = Evaluate(back, 500);
    assert(Near(mid.m[12], 5) && Near(mid.fov, 0.75, 1e-3));
    assert(Near(mid.m[8], std::sin(0.785398), 1e-3) && Near(mid.m[10], std::cos(0.785398), 1e-3));
    assert(Near(mid.m[0], std::cos(0.785398), 1e-3) && Near(mid.m[2], -std::sin(0.785398), 1e-3));
    assert(Near(mid.m[5], 1, 1e-3) && Near(mid.m[15], 1));
    // The rows stay orthonormal everywhere.
    for (int t = 0; t <= 2000; t += 37) {
        const Sample s = Evaluate(back, t);
        const double rr = s.m[0] * s.m[0] + s.m[1] * s.m[1] + s.m[2] * s.m[2];
        const double ff = s.m[8] * s.m[8] + s.m[9] * s.m[9] + s.m[10] * s.m[10];
        const double rf = s.m[0] * s.m[8] + s.m[1] * s.m[9] + s.m[2] * s.m[10];
        assert(Near(rr, 1, 1e-3) && Near(ff, 1, 1e-3) && Near(rf, 0, 1e-3));
    }
    assert(Near(Evaluate(back, -50).m[12], 0) && Near(Evaluate(back, 99999).m[12], 20));

    // A left-handed camera (the game's right row mirrored) keeps its handedness.
    Path mirrored;
    mirrored.samples.push_back(YawSample(0, 0.0, 0, 1.0f, true));
    mirrored.samples.push_back(YawSample(1000, 1.0, 0, 1.0f, true));
    mirrored.end_ms = 1000;
    const Sample m = Evaluate(mirrored, 500);
    assert(m.m[0] < 0 && Near(m.m[0], -std::cos(0.5), 1e-3));
    assert(Near(m.m[8], std::sin(0.5), 1e-3));

    // Bad input.
    Path bad;
    assert(!Parse("nonsense\n", bad, error));
    assert(!Parse("bbbench-cam 2\n", bad, error));
    assert(!Parse("bbbench-cam 1\n0 1 " + std::string(), bad, error));
    std::printf("bench path: ok\n");
    return 0;
}
