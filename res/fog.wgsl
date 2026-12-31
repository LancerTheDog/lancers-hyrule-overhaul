// Full-screen volumetric fog. Output is premultiplied: result = rgb + scene * a.
struct Uniforms {
    world_from_proj: mat4x4f,
    proj_from_world: mat4x4f,
    eye: vec4f,        // xyz camera position
    sun_dir: vec4f,    // xyz toward sun/moon, w = shaft amount (0 = off)
    sun_color: vec4f,
    // x density per unit, y 1/height, z base height, w max distance
    fog: vec4f,
    // x time (s), y noise amount, z clear radius, w sky fog amount
    extra: vec4f,
    tint: vec4f,       // rgb preset color, w strength
    style: vec4f,      // x color bands (0 = smooth), y drift speed, z max opacity, w actor count
    react: vec4f,      // x parting strength, y mist around characters
    actors: array<vec4f, 16>,  // xyz feet, w radius
    trails: array<vec4f, 16>,  // xyz where the actor just was
}

@group(0) @binding(0) var scene_depth: texture_2d<f32>;
@group(0) @binding(1) var scene_color: texture_2d<f32>;
@group(0) @binding(2) var<uniform> u: Uniforms;

struct VOut {
    @builtin(position) position: vec4f,
    @location(0) uv: vec2f,
    @location(1) @interpolate(flat) air: vec3f,
}

fn depth_at(uv: vec2f) -> f32 {
    let size = vec2i(textureDimensions(scene_depth));
    return textureLoad(scene_depth, clamp(vec2i(uv * vec2f(size)), vec2i(0), size - 1), 0).r;
}

fn color_at(uv: vec2f) -> vec3f {
    let size = vec2i(textureDimensions(scene_color));
    return textureLoad(scene_color, clamp(vec2i(uv * vec2f(size)), vec2i(0), size - 1), 0).rgb;
}

fn world_at(uv: vec2f, depth: f32) -> vec3f {
    let p = u.world_from_proj * vec4f(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth, 1.0);
    return p.xyz / p.w;
}

// The game already tints distant geometry with the area's own fog, so average the far
// pixels to get an air color that follows the area and time of day.
fn air_color() -> vec3f {
    var sum = vec3f(0.0);
    var weight = 0.0;
    var all_sum = vec3f(0.0);
    for (var y = 0; y < 6; y++) {
        for (var x = 0; x < 10; x++) {
            let uv = (vec2f(f32(x), f32(y)) + 0.5) / vec2f(10.0, 6.0);
            let d = depth_at(uv);
            let c = color_at(uv);
            var w = 0.25; // sky
            if d > 0.0 {
                w = smoothstep(1500.0, 12000.0, distance(world_at(uv, d), u.eye.xyz));
            }
            sum += c * w;
            weight += w;
            all_sum += c;
        }
    }
    let average = all_sum / 60.0;
    // Enclosed rooms have nothing far away: fall back to a muted copy of the room's color.
    let near_air = mix(average, vec3f(dot(average, vec3f(0.299, 0.587, 0.114))), 0.5) * 1.15;
    let far_air = sum / max(weight, 0.001);
    return mix(near_air, far_air, saturate(weight / 6.0));
}

@vertex
fn vs_main(@builtin(vertex_index) i: u32) -> VOut {
    var out: VOut;
    let uv = vec2f(f32((i << 1u) & 2u), f32(i & 2u));
    out.position = vec4f(uv * vec2f(2.0, -2.0) + vec2f(-1.0, 1.0), 0.0, 1.0);
    out.uv = uv;
    out.air = air_color();
    return out;
}

fn hash(p: vec3f) -> f32 {
    var q = fract(p * 0.3183099 + vec3f(0.71, 0.113, 0.419));
    q *= 17.0;
    return fract(q.x * q.y * q.z * (q.x + q.y + q.z));
}

fn noise(p: vec3f) -> f32 {
    let i = floor(p);
    let f = fract(p);
    let s = f * f * (3.0 - 2.0 * f);
    return mix(
        mix(mix(hash(i), hash(i + vec3f(1, 0, 0)), s.x),
            mix(hash(i + vec3f(0, 1, 0)), hash(i + vec3f(1, 1, 0)), s.x), s.y),
        mix(mix(hash(i + vec3f(0, 0, 1)), hash(i + vec3f(1, 0, 1)), s.x),
            mix(hash(i + vec3f(0, 1, 1)), hash(i + vec3f(1, 1, 1)), s.x), s.y),
        s.z);
}

fn density_at(p: vec3f) -> f32 {
    let height = exp(-max(p.y - u.fog.z, 0.0) * u.fog.y);
    let drift = vec3f(u.extra.x * 0.11, 0.0, u.extra.x * 0.05) * u.style.y;
    let q = p / 900.0 + drift;
    let n = noise(q) * 0.7 + noise(q * 2.7 + drift) * 0.3;
    return u.fog.x * height * mix(1.0, smoothstep(0.2, 0.8, n) * 2.0, u.extra.y);
}

// Optical depth added or removed around one character: the fog parts where they walk and
// curls into a swirling ring at the edge, with a short wake behind.
fn disturb(i: u32, dir: vec3f, reach: f32, jitter: f32) -> f32 {
    let feet = u.actors[i].xyz;
    let radius = u.actors[i].w;
    let back = u.trails[i].xyz - feet;
    let middle = feet + back * 0.5 + vec3f(0.0, radius * 0.4, 0.0);
    let bound = radius * 1.3 + length(back) * 0.5;
    let oc = u.eye.xyz - middle;
    let b = dot(oc, dir);
    let h = b * b - dot(oc, oc) + bound * bound;
    if h <= 0.0 {
        return 0.0;
    }
    let near = max(-b - sqrt(h), 0.0);
    let far = min(-b + sqrt(h), reach);
    if far <= near {
        return 0.0;
    }
    let step_len = (far - near) / 10.0;
    var sum = 0.0;
    for (var s = 0; s < 10; s++) {
        let p = u.eye.xyz + dir * (near + (f32(s) + jitter) * step_len);
        let along = clamp(dot(p.xz - feet.xz, back.xz) / max(dot(back.xz, back.xz), 1.0), 0.0, 1.0);
        let off = p - (feet + back * along);
        let r = length(off.xz) / (radius * (1.0 - 0.4 * along));
        let up = off.y / radius;
        if r >= 1.3 || up < -0.3 || up > 1.3 {
            continue;
        }
        // Rotate the noise around the character so the ring visibly curls.
        let turn = u.extra.x * 1.4 - r * 3.0;
        let c = cos(turn);
        let sn = sin(turn);
        let q = vec2f(off.x * c - off.z * sn, off.x * sn + off.z * c) / (radius * 0.35);
        let wisp = smoothstep(0.25, 0.75, noise(vec3f(q.x, up * 3.0 - u.extra.x * 0.4, q.y)));
        let low = 1.0 - smoothstep(0.1, 0.9, up);
        let hole = (1.0 - smoothstep(0.35, 0.9, r)) * (1.0 - smoothstep(0.8, 1.3, up));
        let ring = smoothstep(0.35, 0.8, r) * (1.0 - smoothstep(0.8, 1.3, r));
        let mist = u.react.y * 0.006 * low * ring * wisp * (1.0 - 0.5 * along);
        sum += (mist - density_at(p) * hole * u.react.x) * step_len;
    }
    return sum;
}

// Screen-space light shafts: how much open sky lies between this pixel and the sun.
fn shaft(uv: vec2f, jitter: f32) -> f32 {
    if u.sun_dir.w <= 0.0 {
        return 0.0;
    }
    let clip = u.proj_from_world * vec4f(u.eye.xyz + u.sun_dir.xyz * 50000.0, 1.0);
    if clip.w <= 0.0 {
        return 0.0;
    }
    let sun = vec2f(0.5 + 0.5 * clip.x / clip.w, 0.5 - 0.5 * clip.y / clip.w);
    let off = max(max(-sun.x, sun.x - 1.0), max(-sun.y, sun.y - 1.0));
    let on_screen = 1.0 - smoothstep(0.0, 0.5, off);
    if on_screen <= 0.0 {
        return 0.0;
    }
    let delta = (sun - uv) / 40.0;
    var p = uv + delta * jitter;
    var lit = 0.0;
    var total = 0.0;
    var weight = 1.0;
    for (var i = 0; i < 40; i++) {
        if all(p >= vec2f(0.0)) && all(p <= vec2f(1.0)) {
            lit += select(0.0, weight, depth_at(p) <= 0.0);
            total += weight;
        }
        p += delta;
        weight *= 0.95;
    }
    return lit / max(total, 0.001) * on_screen;
}

@fragment
fn fs_main(in: VOut) -> @location(0) vec4f {
    let depth = depth_at(in.uv);
    let sky = depth <= 0.0;
    // For sky pixels any depth in front of the camera gives the right ray direction.
    let target_pos = world_at(in.uv, select(depth, 0.5, sky));
    let ray = target_pos - u.eye.xyz;
    let len = length(ray);
    let dir = ray / max(len, 0.001);
    let reach = select(min(len, u.fog.w), u.fog.w, sky);
    let start = min(u.extra.z, reach);

    let jitter = fract(52.9829189 * fract(dot(in.position.xy, vec2f(0.06711056, 0.00583715))));
    var optical = 0.0;
    var previous = start;
    for (var i = 1; i <= 24; i++) {
        // Shorter steps near the camera, where detail is visible.
        let t = mix(start, reach, pow(f32(i) / 24.0, 1.6));
        let step_len = t - previous;
        let p = u.eye.xyz + dir * (previous + step_len * jitter);
        optical += density_at(p) * step_len;
        previous = t;
    }

    for (var i = 0u; i < u32(u.style.w); i++) {
        optical += disturb(i, dir, reach, jitter);
    }
    var opacity = min(1.0 - exp(-max(optical, 0.0)), u.style.z);
    if sky {
        // Full fog at the horizon (so it meets the terrain), thinning higher up.
        opacity *= mix(1.0, u.extra.w, smoothstep(0.0, 0.2, dir.y));
    }

    // Cel-shaded presets step the fog into flat bands.
    if u.style.x > 0.0 {
        let level = opacity * u.style.x;
        opacity = (floor(level) + smoothstep(0.4, 0.6, fract(level))) / u.style.x;
    }
    // Preset color, still dimmed by how bright the area is so nights stay dark.
    let brightness = clamp(dot(in.air, vec3f(0.299, 0.587, 0.114)) * 1.6, 0.12, 1.0);
    let air = mix(in.air, u.tint.rgb * brightness, u.tint.w);

    // Forward scattering: fog glows when looking toward the light.
    let g = 0.6;
    let cos_angle = dot(dir, u.sun_dir.xyz);
    let phase = min((1.0 - g * g) / pow(1.0 + g * g - 2.0 * g * cos_angle, 1.5) * 0.25, 0.8);
    let glow = phase * u.sun_color.a * opacity * 0.5;
    // Rays stay near the light so an open sky doesn't wash out.
    let rays = shaft(in.uv, jitter) * u.sun_dir.w * pow(max(cos_angle, 0.0), 6.0)
        * (1.0 - exp(-reach * u.fog.x * 3.0)) * select(1.0, 0.4, sky);
    // Soft limit on the added light.
    let light = u.sun_color.rgb * 0.4 * (1.0 - exp(-(glow + rays) / 0.4));

    return vec4f(air * opacity + light, 1.0 - opacity);
}
