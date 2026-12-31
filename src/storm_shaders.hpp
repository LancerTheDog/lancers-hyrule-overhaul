// Shaders for the storm: clouds, mist, rain and splashes (full screen), then wind and lightning.
#pragma once

#define STORM_COMMON R"(
struct W { worldFromProj: mat4x4f, eye: vec4f, wind: vec4f, strike: vec4f,
           mode: f32, cloud: f32, rain: f32, time: f32,
           flash: f32, pixel: f32, day: f32, pad: f32 };
)"

inline const char* kStormShader = STORM_COMMON R"(
@group(0) @binding(0) var colorTex: texture_2d<f32>;
@group(0) @binding(1) var<uniform> u: W;
@group(0) @binding(2) var depthTex: texture_2d<f32>;

@vertex fn vs(@builtin(vertex_index) i: u32) -> @builtin(position) vec4f {
    let p = vec2f(f32((i << 1u) & 2u), f32(i & 2u));
    return vec4f(p * 2.0 - 1.0, 0.0, 1.0);
}
fn hash(p: vec2f) -> f32 {
    var q = fract(vec3f(p.xyx) * 0.1031);
    q += dot(q, q.yzx + 33.33);
    return fract((q.x + q.y) * q.z);
}
fn noise(p: vec2f) -> f32 {
    let i = floor(p);
    let f = fract(p);
    let w = f * f * (3.0 - 2.0 * f);
    return mix(mix(hash(i), hash(i + vec2f(1.0, 0.0)), w.x),
               mix(hash(i + vec2f(0.0, 1.0)), hash(i + vec2f(1.0, 1.0)), w.x), w.y);
}
fn fbm(p: vec2f) -> f32 {
    var q = p;
    var a = 0.5;
    var v = 0.0;
    for (var i = 0; i < 5; i++) {
        v += a * noise(q);
        q = q * 2.03 + vec2f(17.1, 9.2);
        a *= 0.5;
    }
    return v;
}
fn luma(c: vec3f) -> f32 { return dot(c, vec3f(0.2126, 0.7152, 0.0722)); }
fn depthAt(uv: vec2f) -> f32 {
    let s = vec2i(textureDimensions(depthTex));
    return textureLoad(depthTex, clamp(vec2i(uv * vec2f(s)), vec2i(0), s - 1), 0).r;
}
fn worldAt(uv: vec2f, d: f32) -> vec3f {
    let p = u.worldFromProj * vec4f(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, d, 1.0);
    return p.xyz / p.w;
}

struct Pal { dark: vec3f, light: vec3f, haze: vec3f, ground: vec3f, drop: vec3f };
fn palette(m: i32) -> Pal {
    if (m == 6) { return Pal(vec3f(0.23, 0.31, 0.40), vec3f(0.42, 0.52, 0.62), vec3f(0.45, 0.56, 0.65), vec3f(0.62, 0.74, 0.86), vec3f(0.70, 0.80, 0.90)); }
    if (m == 1) { return Pal(vec3f(0.07, 0.13, 0.20), vec3f(0.17, 0.29, 0.38), vec3f(0.10, 0.27, 0.34), vec3f(0.48, 0.70, 0.86), vec3f(0.62, 0.84, 0.92)); }
    if (m == 2) { return Pal(vec3f(0.17, 0.20, 0.19), vec3f(0.42, 0.47, 0.43), vec3f(0.32, 0.39, 0.35), vec3f(0.70, 0.78, 0.70), vec3f(0.80, 0.86, 0.86)); }
    if (m == 3) { return Pal(vec3f(0.34, 0.43, 0.46), vec3f(0.47, 0.62, 0.62), vec3f(0.40, 0.53, 0.55), vec3f(0.80, 0.92, 0.92), vec3f(0.78, 0.90, 0.90)); }
    if (m == 4) { return Pal(vec3f(0.12, 0.11, 0.17), vec3f(0.30, 0.28, 0.36), vec3f(0.19, 0.19, 0.26), vec3f(0.56, 0.58, 0.68), vec3f(0.64, 0.70, 0.84)); }
    return Pal(vec3f(0.10, 0.07, 0.15), vec3f(0.29, 0.22, 0.36), vec3f(0.20, 0.15, 0.29), vec3f(0.60, 0.50, 0.76), vec3f(0.66, 0.60, 0.90));
}

// Skyward Sword: the thick, soft teal cloud that surrounds Levias. 3D noise on the view direction
// wraps the whole view with round puffs and no horizon line or stretching.
fn hash3(p: vec3f) -> f32 {
    var q = fract(p * 0.1031);
    q += dot(q, q.zyx + 31.32);
    return fract((q.x + q.y) * q.z);
}
fn noise3(p: vec3f) -> f32 {
    let i = floor(p);
    let f = fract(p);
    let w = f * f * (3.0 - 2.0 * f);
    let a = mix(mix(hash3(i), hash3(i + vec3f(1.0, 0.0, 0.0)), w.x),
                mix(hash3(i + vec3f(0.0, 1.0, 0.0)), hash3(i + vec3f(1.0, 1.0, 0.0)), w.x), w.y);
    let b = mix(mix(hash3(i + vec3f(0.0, 0.0, 1.0)), hash3(i + vec3f(1.0, 0.0, 1.0)), w.x),
                mix(hash3(i + vec3f(0.0, 1.0, 1.0)), hash3(i + vec3f(1.0, 1.0, 1.0)), w.x), w.y);
    return mix(a, b, w.z);
}
fn billow(p: vec3f) -> f32 {
    var q = p;
    var a = 0.55;
    var v = 0.0;
    for (var i = 0; i < 4; i++) {
        v += a * noise3(q);
        q = q * 2.1 + vec3f(17.1, 9.2, 5.7);
        a *= 0.48;
    }
    return v;
}
fn levias(d: vec3f, pal: Pal) -> vec4f {
    let drift = vec3f(u.time * 0.030, u.time * 0.008, 0.0);
    let big = billow(d * 3.0 + drift);
    let puff = billow(d * 7.0 - drift * 1.7 + vec3f(31.0));
    var c = mix(pal.dark, pal.light, smoothstep(0.36, 0.66, big * 0.65 + puff * 0.35));
    c *= 0.40 + 0.60 * u.day;
    return vec4f(c, clamp(u.cloud * 1.1, 0.0, 0.98));
}

// Cloud deck: a high heavy layer and faster ragged scud under it, both driven by the wind.
fn clouds(d: vec3f, m: i32, pal: Pal) -> vec4f {
    let up = max(d.y, 0.0);
    var uv = d.xz / (up + 0.13);
    let drift = u.wind.xz * u.time;
    if (m == 5) {   // the sky slowly wheels around
        let a = u.time * 0.02 + length(uv) * 0.9;
        uv = vec2f(uv.x * cos(a) - uv.y * sin(a), uv.x * sin(a) + uv.y * cos(a));
    }
    let q = uv * 0.9 - drift * 0.035;
    let warp = vec2f(fbm(q * 1.9 + vec2f(u.time * 0.012, 0.0)), fbm(q * 1.9 + vec2f(5.2, -u.time * 0.009)));
    let n = fbm(q + warp * 0.7);
    let q2 = uv * 1.7 - drift * 0.11;
    let n2 = fbm(q2 + warp * 1.3);
    let cover = mix(0.78, 0.22, u.cloud);
    var body = smoothstep(cover, cover + 0.20, n);
    var scud = smoothstep(cover + 0.10, cover + 0.30, n2) * u.cloud;
    var shade = clamp((n - fbm(q + warp * 0.7 + vec2f(0.10, 0.07))) * 5.0 + 0.45, 0.0, 1.0);
    if (m == 1) {   // Wind Waker: flat two-tone puffs with hard edges
        body = smoothstep(cover + 0.08, cover + 0.095, n);
        scud = smoothstep(cover + 0.19, cover + 0.205, n2) * u.cloud;
        shade = smoothstep(0.50, 0.54, shade);
    } else if (m == 6) {   // Wind Waker HD: smooth, low-contrast slate overcast
        body = smoothstep(cover - 0.10, cover + 0.45, n);
        scud *= 0.35;
        shade = mix(0.35, 0.70, shade);
    } else if (m == 3) {   // brushed washes
        shade = floor(shade * 3.0 + noise(uv * 18.0) * 0.7) / 3.0;
    }
    // Under a full storm the gaps close into overcast.
    let sheet = smoothstep(0.35, 1.0, u.cloud);
    var c = mix(pal.dark, mix(pal.dark, pal.light, 0.45), n);
    c = mix(c, mix(pal.dark, pal.light, shade), body);
    c = mix(c, pal.dark * 0.8 + pal.light * 0.12, scud * 0.85);
    c *= 0.40 + 0.60 * u.day;
    // Sunrise and sunset: warm light under the clouds, strongest near the horizon.
    let glow = u.pad * (1.0 - smoothstep(0.0, 0.45, d.y));
    // Lightning lights the cloud around the strike from inside.
    let to = normalize(u.strike.xyz - u.eye.xyz + vec3f(0.0, 2500.0, 0.0));
    let near = pow(max(dot(d, to), 0.0), 9.0);
    c += vec3f(0.62, 0.66, 0.80) * u.flash * (near * (0.35 + body) + 0.10 * body);
    var a = max(max(body, scud), sheet) * u.cloud;
    a = a * smoothstep(-0.04, 0.05, d.y) + (1.0 - smoothstep(-0.04, 0.05, d.y)) * u.cloud * 0.6;
    c = mix(c, pal.haze * (0.40 + 0.60 * u.day), 1.0 - smoothstep(0.0, 0.22, d.y));
    c = mix(c, vec3f(0.78, 0.42, 0.30), glow * 0.55);
    return vec4f(c, clamp(a * (1.0 - 0.45 * glow), 0.0, 0.97));
}

// Rain as concentric curtains around the camera, so drops have depth and parallax and are
// hidden by anything in front of them.
fn rainAt(dir: vec3f, limit: f32, m: i32) -> f32 {
    var spacing = 34.0; var period = 260.0; var len = 0.30; var speed = 1900.0;
    var width = 0.55; var fill = 0.55; var lean = 0.16; var gain = 0.65;
    if (m == 1) { spacing = 75.0; period = 520.0; len = 0.34; speed = 1700.0; width = 1.1; fill = 0.50; lean = 0.10; gain = 0.60; }
    if (m == 2) { spacing = 30.0; period = 230.0; len = 0.20; speed = 2300.0; width = 0.60; fill = 0.55; lean = 0.20; gain = 0.75; }
    if (m == 3) { spacing = 46.0; period = 300.0; len = 0.20; speed = 1300.0; width = 0.7; fill = 0.30; lean = 0.08; gain = 0.16; }
    if (m == 4) { spacing = 40.0; period = 340.0; len = 0.50; speed = 2100.0; width = 0.75; fill = 0.55; lean = 0.30; gain = 0.55; }
    if (m == 6) { spacing = 55.0; period = 420.0; len = 0.22; speed = 2100.0; width = 0.6; fill = 0.40; lean = 0.22; gain = 0.35; }
    if (m == 5) { spacing = 30.0; period = 300.0; len = 0.45; speed = 2000.0; width = 0.70; fill = 0.65; lean = 0.12; gain = 0.60; }
    let flatLen = length(dir.xz);
    if (flatLen < 0.20) { return 0.0; }
    let phi = atan2(dir.z, dir.x);
    let across = vec2f(-sin(phi), cos(phi));
    let push = dot(u.wind.xz, across) * lean;
    var total = 0.0;
    var radius = 210.0;
    for (var k = 0; k < 5; k++) {
        let t = radius / flatLen;
        if (t < limit) {
            let cells = floor(radius * 6.2831853 / spacing);
            let y = dir.y * t;
            let x = (phi / 6.2831853 + 0.5) * cells + y * push / spacing;
            let col = x - floor(x / cells) * cells;
            let id = floor(col) + f32(k) * 977.0;
            let fall = (u.eye.y + y + u.time * speed * (0.85 + 0.3 * hash(vec2f(id, 1.0)))) / period + hash(vec2f(id, 2.0));
            let cell = floor(fall);
            let f = fract(fall);
            let on = step(1.0 - fill * u.rain, hash(vec2f(id, cell)));
            let half = max(width, radius * u.pixel * 0.75);
            let off = abs(fract(x) - 0.2 - 0.6 * hash(vec2f(cell, id))) * spacing;
            let line = 1.0 - smoothstep(half * 0.5, half * 1.3, off);
            // Bright at the leading (lower) end, fading upward.
            let drop = smoothstep(0.0, 0.03, f) * (1.0 - smoothstep(len * 0.3, len, f));
            total += on * line * drop * min(1.0, width * 1.6 / half + 0.35) * (1.0 - f32(k) * 0.13);
        }
        radius *= 1.85;
    }
    return clamp(total * gain * (1.0 - smoothstep(0.80, 0.98, abs(dir.y))), 0.0, 0.85);
}

@fragment fn fs(@builtin(position) pos: vec4f) -> @location(0) vec4f {
    let size = vec2f(textureDimensions(colorTex));
    let uv = pos.xy / size;
    let src = textureLoad(colorTex, vec2i(pos.xy), 0);
    let m = i32(u.mode);
    let pal = palette(m);
    let depth = depthAt(uv);
    let sky = depth <= 0.0;
    let at = worldAt(uv, select(depth, 0.5, sky));
    let ray = at - u.eye.xyz;
    let dir = ray / max(length(ray), 0.001);
    let dist = select(length(ray), 1000000.0, sky);
    let light = 0.40 + 0.60 * u.day;
    var c = src.rgb;

    if (sky) {
        var cl: vec4f;
        if (m == 3) { cl = levias(dir, pal); } else { cl = clouds(dir, m, pal); }
        c = mix(c, cl.rgb, cl.a);
    } else {
        // Overcast light: duller, cooler ground.
        let grey = vec3f(luma(c));
        c = mix(c, grey, u.cloud * select(0.30, 0.10, m == 1));
        c *= mix(vec3f(1.0), pal.ground, u.cloud * 0.85 * (1.0 - 0.6 * u.pad));
        // Mist that drifts in sheets on the wind.
        let sheet = fbm((at.xz - u.wind.xz * u.time * 420.0) / 1400.0 + vec2f(at.y / 900.0, 0.0));
        var mist = (1.0 - exp(-max(dist - 500.0, 0.0) / select(11000.0, 6500.0, m == 2))) * u.rain;
        mist *= 0.55 + 0.9 * sheet;
        c = mix(c, mix(pal.haze * light, vec3f(0.55, 0.34, 0.30), u.pad * 0.6), clamp(mist, 0.0, 0.80));
        // Splash rings on flat ground.
        if (dist < 2600.0 && u.rain > 0.05) {
            let px = vec2f(1.0) / size;
            let ax = worldAt(uv + vec2f(px.x, 0.0), depthAt(uv + vec2f(px.x, 0.0))) - at;
            let ay = worldAt(uv + vec2f(0.0, px.y), depthAt(uv + vec2f(0.0, px.y))) - at;
            let nrm = normalize(cross(ax, ay));
            if (abs(nrm.y) > 0.75) {
                let g = at.xz / 62.0;
                let id = floor(g);
                let clock = u.time * 2.6 + hash(id);
                let k = floor(clock);
                let f = fract(clock);
                let centre = vec2f(0.25) + 0.5 * vec2f(hash(id + k), hash(id - k));
                let r = length(fract(g) - centre);
                let ring = (1.0 - smoothstep(0.02, 0.07, abs(r - f * 0.24))) * step(1.0 - 0.5 * u.rain, hash(id * 1.7 + k));
                c = mix(c, pal.drop, ring * (1.0 - f) * 0.55 * (1.0 - smoothstep(1400.0, 2600.0, dist)));
            }
        }
        // The strike throws light across the land around it.
        let reach = exp(-length(at - u.strike.xyz) / 2600.0);
        c += (src.rgb * 0.9 + vec3f(0.10)) * vec3f(0.75, 0.82, 1.0) * u.flash * (0.18 + 1.1 * reach);
    }
    if (u.rain > 0.02) {
        c = mix(c, pal.drop * (0.55 + 0.45 * u.day) + vec3f(u.flash * 0.3), rainAt(dir, dist, m));
    }
    return vec4f(clamp(c, vec3f(0.0), vec3f(1.0)), src.a);
}
)";

inline const char* kRibbonShader = STORM_COMMON R"(
struct R { x: f32, y: f32, dist: f32, side: f32, r: f32, g: f32, b: f32, a: f32 };
@group(0) @binding(0) var<uniform> u: W;
@group(0) @binding(1) var<storage, read> verts: array<R>;
@group(0) @binding(2) var depthTex: texture_2d<f32>;
struct V { @builtin(position) pos: vec4f, @location(0) ndc: vec2f, @location(1) dist: f32,
           @location(2) side: f32, @location(3) color: vec4f };
@vertex fn vs(@builtin(vertex_index) i: u32) -> V {
    let v = verts[i];
    return V(vec4f(v.x, v.y, 0.5, 1.0), vec2f(v.x, v.y), v.dist, v.side, vec4f(v.r, v.g, v.b, v.a));
}
@fragment fn fs(in: V) -> @location(0) vec4f {
    let s = vec2i(textureDimensions(depthTex));
    let uv = vec2f(0.5 + 0.5 * in.ndc.x, 0.5 - 0.5 * in.ndc.y);
    let d = textureLoad(depthTex, clamp(vec2i(uv * vec2f(s)), vec2i(0), s - 1), 0).r;
    var seen = 1.0;
    if (d > 0.0) {
        let p = u.worldFromProj * vec4f(in.ndc, d, 1.0);
        if (length(p.xyz / p.w - u.eye.xyz) < in.dist) { seen = 0.0; }
    }
    let a = in.color.a * (1.0 - smoothstep(0.45, 1.0, abs(in.side))) * seen;
    return vec4f(in.color.rgb * a, a);
}
)";
