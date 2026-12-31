// Storm geometry: wind gusts and lightning bolts, built in world space and turned into
// screen-facing ribbons. No game or GPU types here.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace stormgeo {

struct V3 { float x, y, z; };
inline V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline V3 operator*(V3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }

struct Rng {
    uint32_t s;
    float next() {  // 0..1
        s ^= s << 13; s ^= s >> 17; s ^= s << 5;
        return float(s & 0xffffff) / 16777216.f;
    }
    float range(float a, float b) { return a + (b - a) * next(); }
};

struct View {
    const float* projFromWorld;  // column-major
    float aspect;
};
// Ribbon vertex: clip-space xy, distance from the camera, edge coordinate (-1..1), color, alpha.
struct Vert { float x, y, dist, side, r, g, b, a; };
struct Point { V3 at; float width, alpha; };  // width: half width as a fraction of screen height

inline void ribbon(const View& view, const V3& eye, const std::vector<Point>& line, const float* rgb,
    std::vector<Vert>& out) {
    struct P { float x, y, dist, width, alpha; bool ok; };
    std::vector<P> p(line.size());
    const float* m = view.projFromWorld;
    for (size_t i = 0; i < line.size(); i++) {
        const V3 a = line[i].at;
        const float cx = m[0] * a.x + m[4] * a.y + m[8] * a.z + m[12];
        const float cy = m[1] * a.x + m[5] * a.y + m[9] * a.z + m[13];
        const float cw = m[3] * a.x + m[7] * a.y + m[11] * a.z + m[15];
        const V3 d = a - eye;
        p[i] = {0, 0, std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z), line[i].width, line[i].alpha, cw > 60.f};
        if (p[i].ok) { p[i].x = cx / cw; p[i].y = cy / cw; }
    }
    // One offset per point (averaged over both neighbors) so the joints have no gaps.
    std::vector<float> ox(p.size(), 0.f), oy(p.size(), 0.f);
    for (size_t i = 0; i < p.size(); i++) {
        const size_t a = i > 0 && p[i - 1].ok ? i - 1 : i;
        const size_t b = i + 1 < p.size() && p[i + 1].ok ? i + 1 : i;
        const float dx = (p[b].x - p[a].x) * view.aspect, dy = p[b].y - p[a].y;
        const float len = std::sqrt(dx * dx + dy * dy);
        if (len < 1e-6f) continue;
        ox[i] = -dy / len * p[i].width * 2.f / view.aspect;
        oy[i] = dx / len * p[i].width * 2.f;
    }
    for (size_t i = 0; i + 1 < p.size(); i++) {
        if (!p[i].ok || !p[i + 1].ok) continue;
        const auto v = [&](size_t k, float side) {
            return Vert{p[k].x + ox[k] * side, p[k].y + oy[k] * side, p[k].dist, side, rgb[0], rgb[1],
                rgb[2], p[k].alpha};
        };
        const Vert quad[6] = {v(i, -1), v(i, 1), v(i + 1, -1), v(i + 1, -1), v(i, 1), v(i + 1, 1)};
        out.insert(out.end(), quad, quad + 6);
    }
}

// A Wind Waker wind streak: a short bright trail that travels with the wind and, now and then,
// curls up and over in a full loop before carrying on.
struct Gust {
    V3 start{}, dir{};
    float age = 0, life = 0, speed = 0, loopAt = -1, loopTime = 0.5f, radius = 0, phase = 0, lean = 0;

    V3 at(float t) const {
        const V3 side{-dir.z, 0.f, dir.x};
        V3 p = start + dir * (speed * t);
        p.y += std::sin(t * 2.6f + phase) * 38.f;
        p = p + side * (std::sin(t * 1.7f + phase * 2.f) * 45.f);
        if (loopAt >= 0.f) {
            float k = std::clamp((t - loopAt) / loopTime, 0.f, 1.f);
            k = k * k * (3.f - 2.f * k) * 0.35f + k * 0.65f;
            const float a = k * 6.2831853f;
            p = p + dir * (std::sin(a) * radius);
            const float rise = (1.f - std::cos(a)) * radius;
            p.y += rise;
            p = p + side * (rise * lean);
        }
        return p;
    }

    static Gust spawn(Rng& r, V3 eye, V3 forward, V3 wind, float groundY, float force) {
        Gust g;
        g.dir = wind;
        g.life = r.range(2.0f, 3.0f);
        g.speed = r.range(850.f, 1150.f) * (1.f + 0.6f * force);
        const V3 side{-forward.z, 0.f, forward.x};
        const V3 mid = eye + forward * r.range(550.f, 2300.f) + side * r.range(-1100.f, 1100.f);
        g.start = mid - wind * (g.speed * g.life * 0.5f);
        g.start.y = std::max(groundY + 90.f, eye.y + r.range(-160.f, 420.f));
        if (r.next() < 0.65f) {
            g.loopTime = r.range(0.48f, 0.62f);
            g.loopAt = r.range(0.55f, std::max(0.6f, g.life - g.loopTime - 0.3f));
            // Wide enough for the streak's head to double back at this speed, so it always curls.
            g.radius = g.speed * g.loopTime / 6.2831853f * r.range(1.35f, 1.7f);
            g.lean = r.range(-0.6f, 0.6f);
        }
        g.phase = r.range(0.f, 6.28f);
        return g;
    }

    void draw(const View& view, V3 eye, float strength, std::vector<Vert>& out) const {
        constexpr int kPoints = 40;
        constexpr float kTrail = 0.75f;  // seconds of path behind the head
        std::vector<Point> line;
        const float fade = std::clamp(age / 0.35f, 0.f, 1.f) * std::clamp((life - age) / 0.45f, 0.f, 1.f);
        for (int i = 0; i < kPoints; i++) {
            const float s = float(i) / (kPoints - 1);  // 0 tail, 1 head
            const float t = age - kTrail * (1.f - s);
            if (t < 0.f) continue;
            const float taper = std::pow(std::sin(3.1415927f * (0.04f + 0.92f * s)), 0.7f);
            line.push_back({at(t), 0.0031f * taper, fade * strength * (0.25f + 0.75f * s)});
        }
        const float white[3] = {0.97f, 0.99f, 1.f};
        ribbon(view, eye, line, white, out);
    }
};

// How each game draws its bolts: color, thickness, how ragged, how much it forks.
struct BoltStyle { float glow[3], core[3], width, jag; int levels, forks; };
inline const BoltStyle kBolts[6] = {
    {{0.62f, 0.66f, 1.00f}, {1.00f, 1.00f, 1.00f}, 0.0065f, 0.17f, 3, 1},  // Wind Waker: fat zigzags
    {{0.35f, 1.00f, 0.72f}, {0.90f, 1.00f, 0.95f}, 0.0028f, 0.12f, 6, 7},  // Breath of the Wild
    {{0.95f, 0.62f, 0.92f}, {1.00f, 0.96f, 1.00f}, 0.0045f, 0.11f, 5, 3},  // Skyward Sword
    {{0.62f, 0.55f, 1.00f}, {0.96f, 0.95f, 1.00f}, 0.0040f, 0.13f, 5, 3},  // Ocarina of Time 3D
    {{0.74f, 0.36f, 1.00f}, {0.97f, 0.90f, 1.00f}, 0.0040f, 0.14f, 5, 5},  // Majora's Mask 3D
    {{0.66f, 0.80f, 1.00f}, {1.00f, 1.00f, 1.00f}, 0.0030f, 0.13f, 6, 6},  // Wind Waker HD: thin, branching
};

// Wind Waker's bolts: a few hard, straight zigs and zags.
inline std::vector<V3> zigzag(Rng& r, V3 a, V3 b, V3 across) {
    constexpr int kSteps = 6;
    const V3 d = b - a;
    const float size = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
    std::vector<V3> pts{a};
    for (int i = 1; i < kSteps; i++) {
        const float side = (i & 1 ? 1.f : -1.f) * r.range(0.07f, 0.12f) * size;
        pts.push_back(a + d * ((float(i) + r.range(-0.2f, 0.2f)) / kSteps) + across * side);
    }
    pts.push_back(b);
    return pts;
}

// Midpoint displacement between two points.
inline std::vector<V3> jagged(Rng& r, V3 a, V3 b, int levels, float jag) {
    std::vector<V3> pts{a, b};
    const V3 d = b - a;
    float spread = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z) * jag;
    for (int l = 0; l < levels; l++) {
        std::vector<V3> next{pts[0]};
        for (size_t i = 1; i < pts.size(); i++) {
            V3 m = (pts[i - 1] + pts[i]) * 0.5f;
            m.x += r.range(-spread, spread);
            m.y += r.range(-spread, spread) * 0.35f;
            m.z += r.range(-spread, spread);
            next.push_back(m);
            next.push_back(pts[i]);
        }
        pts = std::move(next);
        spread *= 0.52f;
    }
    return pts;
}

struct Bolt {
    V3 top{}, bottom{};
    uint32_t seed = 1;
    float age = 10.f;
    static constexpr float kLife = 0.75f;

    // A first stroke, a gap, then two weaker return strokes.
    float brightness() const {
        if (age < 0.f || age >= kLife) return 0.f;
        if (age < 0.12f) return 1.f;
        if (age < 0.20f) return 0.12f;
        if (age < 0.32f) return 0.85f;
        if (age < 0.40f) return 0.2f;
        return 0.6f * (1.f - (age - 0.40f) / (kLife - 0.40f));
    }

    void draw(const View& view, V3 eye, int look, std::vector<Vert>& out) const {
        const float b = brightness();
        if (b <= 0.01f) return;
        const BoltStyle& s = kBolts[look - 1];
        Rng r{seed};
        V3 across{-(bottom.z - eye.z), 0.f, bottom.x - eye.x};  // sideways as the camera sees it
        across = across * (1.f / std::max(1.f, std::hypot(across.x, across.z)));
        const std::vector<V3> trunk =
            look == 1 ? zigzag(r, top, bottom, across) : jagged(r, top, bottom, s.levels, s.jag);
        std::vector<std::vector<V3>> paths{trunk};
        const float height = top.y - bottom.y;
        for (int i = 0; i < s.forks; i++) {
            const size_t from = 1 + size_t(r.next() * float(trunk.size() - 2) * 0.75f);
            V3 end = trunk[from];
            end.x += r.range(-0.3f, 0.3f) * height;
            end.z += r.range(-0.3f, 0.3f) * height;
            end.y -= r.range(0.12f, 0.34f) * height;
            paths.push_back(look == 1 ? zigzag(r, trunk[from], end, across)
                                      : jagged(r, trunk[from], end, std::max(2, s.levels - 2), s.jag));
        }
        const float widths[3] = {5.5f, 2.2f, 0.7f};
        const float alphas[3] = {0.16f, 0.55f, 1.0f};
        for (int layer = 0; layer < 3; layer++) {
            for (size_t k = 0; k < paths.size(); k++) {
                std::vector<Point> line;
                const size_t n = paths[k].size();
                for (size_t i = 0; i < n; i++) {
                    const float along = float(i) / float(n - 1);
                    const float thin = k == 0 ? 1.f - 0.35f * along : 0.55f * (1.f - 0.85f * along);
                    line.push_back({paths[k][i], s.width * widths[layer] * thin, b * alphas[layer]});
                }
                ribbon(view, eye, line, layer == 2 ? s.core : s.glow, out);
            }
        }
    }
};

}  // namespace stormgeo
