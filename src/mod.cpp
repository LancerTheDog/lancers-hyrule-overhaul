#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#include "global.h"
#include "d/d_kankyo.h"
#include "d/d_com_inf_game.h"
#include "d/d_bg_s_lin_chk.h"
#include "d/d_drawlist.h"
#include "f_pc/f_pc_name.h"
#include "f_op/f_op_actor_iter.h"
#include "f_op/f_op_actor_mng.h"
#include "mods/service.hpp"
#include "mods/svc/camera.h"
#include "mods/svc/config.h"
#include "mods/svc/gfx.h"
#include "mods/svc/hook.h"
#include "mods/svc/hook.hpp"
#include "mods/svc/log.h"
#include "mods/svc/resource.h"
#include "mods/svc/ui.h"
#include "d/d_kankyo_wether.h"
#include "m_Do/m_Do_audio.h"
#include "storm_geo.hpp"
#include "storm_shaders.hpp"

DEFINE_MOD();
IMPORT_SERVICE(LogService, svc_log);
IMPORT_SERVICE(ConfigService, svc_config);
IMPORT_SERVICE(UiService, svc_ui);
IMPORT_SERVICE(HookService, svc_hook);
IMPORT_SERVICE_VERSION(GfxService, svc_gfx, 3);
IMPORT_SERVICE(CameraService, svc_camera);
IMPORT_SERVICE(ResourceService, svc_resource);

// The game reloads a model's lights right before drawing it. Changing them here relights the
// actual 3D models and terrain. Nothing is drawn over the finished picture.
DEFINE_HOOK(static_cast<void (dScnKy_env_light_c::*)(J3DModelData*, dKy_tevstr_c*)>(
                &dScnKy_env_light_c::setLightTevColorType_MAJI),
    ApplyLight);

// The game's skybox draw, watched so the new sky only appears in areas that have a sky.
DEFINE_HOOK_SYMBOL("daVrbox_Draw", int(void*), SkyDraw);

// The game's own sun (and night moon) and lens flare, hidden while the mod's sky is showing.
DEFINE_HOOK_SYMBOL("dKankyo_sun_Packet::draw", void(void*), GameSun);
DEFINE_HOOK_SYMBOL("dKankyo_sunlenz_Packet::draw", void(void*), GameFlare);

// Round "blob" shadows under pots and other small objects. They are projected volumes, so one
// that belongs to a hidden object can show on the wall in front of it.
DEFINE_HOOK(&dDlst_shadowControl_c::setSimple, SimpleShadow);

namespace {

ConfigVarHandle vLook, vSun, vShadow, vAir;
ConfigVarHandle vCel, vSunAngle, vSunHeight;
ConfigVarHandle vAuto, vAutoShade;  // automatic lighting, automatic shading
ConfigVarHandle vAdjust;            // off = the game's own lights and haze
ConfigVarHandle vRelight;           // how strongly the look relights, percent
ConfigVarHandle vSkyMatch;          // skies follow the game's own sky colors
ConfigVarHandle vThemed;            // game themed mod menu
ConfigVarHandle vWindHd;            // Wind Waker HD experience
ConfigVarHandle vSky[5];       // automatic sky and clouds, one switch per look
GfxDrawTypeHandle skyType = 0;
GfxStageHookHandle skyHook = 0;
WGPURenderPipeline skyPipeline = nullptr;
uint64_t skyKey = 0;
int skyFrames = 0;       // counts down after the game last drew its own sky
bool skyActive = false;  // the mod's sky was queued this frame
bool skyWatched = false;  // false if the skybox hook is unavailable
ConfigVarHandle vVibrance[5];  // automatic vibrance, one switch per look
// How bright the current scene is (0 dark, 1 full day), smoothed from the game's own haze.
float sceneBright = 1.f;
GfxDrawTypeHandle celType = 0;
GfxStageHookHandle celHook = 0;

// Optional screen filters, one set of settings per look. Off until switched on.
constexpr int kLookCount = 5;
constexpr int kKnobs = 8;
struct Knob { const char* key; const char* label; int64_t min, max; };
const Knob kKnob[kKnobs] = {
    {"Strength", "Filter strength", 0, 100}, {"Bands", "Shade bands", 0, 100},
    {"Outline", "Outlines", 0, 100},         {"Bloom", "Bloom", 0, 100},
    {"Paint", "Painterly", 0, 100},          {"Color", "Color", 0, 200},
    {"Contrast", "Contrast", 50, 150},       {"Warmth", "Warmth", -100, 100},
};
const char* const kFilterKey[kLookCount] = {"ww", "botw", "ss", "oot3d", "mm"};
const int64_t kFilterDefault[kLookCount][kKnobs] = {
    {100, 70, 45, 45, 0, 125, 105, 5},    // Wind Waker
    {100, 55, 0, 50, 30, 90, 95, 10},     // Breath of the Wild
    {100, 45, 0, 45, 75, 130, 95, 5},     // Skyward Sword
    {100, 35, 15, 45, 0, 138, 108, 20},   // Ocarina of Time 3D
    {100, 45, 30, 35, 0, 110, 118, -15},  // Majora's Mask 3D
};
ConfigVarHandle vFilterOn[kLookCount];
ConfigVarHandle vKnob[kLookCount][kKnobs];
GfxDrawTypeHandle filterType = 0;
GfxStageHookHandle filterHook = 0;
WGPURenderPipeline filterPipeline = nullptr;
uint64_t filterKey = 0;
// Scene depth and camera saved after the opaque pass for the filter's outlines (this frame only).
WGPUTextureView sceneDepth = nullptr;
float sceneViewFromProj[16];
// Touched by the render worker, released at shutdown.
WGPURenderPipeline celPipeline = nullptr;
uint64_t celKey = 0;

int64_t getInt(ConfigVarHandle var) {
    int64_t value = 0;
    svc_config->get_int(mod_ctx, var, &value);
    return value;
}

struct Rgb { float r, g, b; };
struct Look {
    Rgb shade;      // ambient light: the color of the unlit side of characters and objects
    Rgb sun;        // the lights that hit them
    Rgb ground;     // terrain color registers
    Rgb air;        // haze color in daylight
    float airMix;   // how far the game's fog color moves toward it
    float near, far;  // fog distance multipliers
};
// Matched by eye to reference screenshots. There is no Breath of the Wild reference yet.
const Look kLooks[5] = {
    // Wind Waker: cool deep shade against bright warm sun, clear air.
    {{0.72f, 0.80f, 1.05f}, {1.35f, 1.28f, 1.12f}, {1.08f, 1.10f, 1.08f}, {150, 205, 255}, 0.35f, 1.20f, 1.25f},
    // Breath of the Wild: sky-blue shade, warm sun, deep blue distance.
    {{1.12f, 1.18f, 1.32f}, {1.24f, 1.16f, 0.98f}, {1.14f, 1.12f, 1.05f}, {160, 196, 228}, 0.35f, 0.90f, 1.05f},
    // Skyward Sword: lifted violet shade, soft light, pale mint haze close in.
    {{1.35f, 1.25f, 1.45f}, {1.10f, 1.08f, 0.96f}, {1.12f, 1.14f, 1.10f}, {180, 220, 215}, 0.60f, 0.40f, 0.85f},
    // Ocarina of Time 3D: bright, clean and sunny.
    {{1.04f, 0.98f, 1.10f}, {1.36f, 1.22f, 0.96f}, {1.14f, 1.09f, 0.92f}, {140, 215, 250}, 0.40f, 0.90f, 1.05f},
    // Majora's Mask 3D: dim blue shade and blue mist.
    {{0.62f, 0.70f, 1.10f}, {1.05f, 0.95f, 0.95f}, {0.82f, 0.88f, 1.05f}, {80, 140, 200}, 0.60f, 0.45f, 0.80f},
};

// Cel shading: lights the opaque scene from its real surface normals.
const char* kCelShader = R"(
struct C { viewFromProj: mat4x4f, sun: vec4f, up: vec4f,
           mode: f32, strength: f32, rim: f32, flatten: f32,
           fix: f32, shadow: f32, hasMask: f32, actor: f32,
           key: vec4f, link: vec4f, room: vec4f,
           lightPos: array<vec4f, 8>, lightCol: array<vec4f, 8> };
@group(0) @binding(0) var colorTex: texture_2d<f32>;
@group(0) @binding(1) var depthTex: texture_2d<f32>;
@group(0) @binding(2) var<uniform> u: C;
@group(0) @binding(3) var normalTex: texture_2d<f32>;
@group(0) @binding(4) var terrainTex: texture_2d<f32>;

@vertex fn vs(@builtin(vertex_index) i: u32) -> @builtin(position) vec4f {
    let p = vec2f(f32((i << 1u) & 2u), f32(i & 2u));
    return vec4f(p * 2.0 - 1.0, 0.0, 1.0);
}
fn luma(c: vec3f) -> f32 { return dot(c, vec3f(0.2126, 0.7152, 0.0722)); }

@fragment fn fs(@builtin(position) pos: vec4f) -> @location(0) vec4f {
    let p = vec2i(pos.xy);
    let src = textureLoad(colorTex, p, 0);
    let size = vec2f(textureDimensions(colorTex));
    let np = vec2i(pos.xy / size * vec2f(textureDimensions(normalTex)));
    let enc = textureLoad(normalTex, np, 0);
    let dp = vec2i(pos.xy / size * vec2f(textureDimensions(depthTex)));
    let d = textureLoad(depthTex, dp, 0).r;
    let uv = pos.xy / size;
    let v4 = u.viewFromProj * vec4f(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, d, 1.0);
    let view = normalize(-v4.xyz / v4.w);
    // Cel bands fade out with distance, so far scenery keeps the game's own lighting.
    let fade = 1.0 - smoothstep(6000.0, 18000.0, length(v4.xyz / v4.w));
    let n = normalize(enc.xyz * 2.0 - 1.0);
    let ndl = dot(n, u.sun.xyz);
    let nv = clamp(dot(n, view), 0.0, 1.0);
    let aa = max(fwidth(ndl), 0.004);
    // Derivatives have to be taken outside the per-pixel branches below.
    let actorK = dot(n, u.key.xyz) - 0.06;
    let actorW = max(fwidth(actorK), 0.004);

    // Even out the game's smooth shading so the cel bands read, without adding new steps.
    let l = luma(src.rgb);
    let flat = src.rgb * clamp(pow(0.42 / max(l, 0.05), u.flatten * 0.4), 0.75, 1.2);

    var c: vec3f;
    let h = normalize(u.sun.xyz + view);
    let white = vec3f(1.0);
    if (u.mode > 5.5) {
        // Ocarina of Time 3D: smooth golden light over soft mauve shade.
        let lit = smoothstep(0.18, 0.82, ndl * 0.5 + 0.5);
        c = flat * mix(mix(white, vec3f(0.58, 0.46, 0.60), u.shadow), vec3f(1.18, 1.09, 0.92), lit);
        c = mix(vec3f(luma(c)), c, 1.10);
        c += vec3f(1.00, 0.86, 0.55) * pow(1.0 - nv, 3.0) * lit * u.rim * 0.40;
        c += white * pow(max(dot(n, h), 0.0), 32.0) * lit * 0.12;
    } else if (u.mode > 4.5) {
        // Wind Waker HD: a soft gradient from cool shade to warm light, with a warm rim.
        let lit = smoothstep(-0.22, 0.30, ndl);
        c = flat * mix(mix(white, vec3f(0.56, 0.60, 0.82), u.shadow), vec3f(1.14, 1.08, 0.96), lit);
        c += vec3f(1.00, 0.90, 0.68) * smoothstep(0.55, 1.0, 1.0 - nv) * lit * u.rim * 0.35;
    } else if (u.mode < 1.5) {
        // Wind Waker: exactly two flat tones with a razor edge. Hue stays true at night.
        let lit = smoothstep(-aa, aa, ndl - 0.05);
        let tone = mix(mix(white, vec3f(0.52, 0.55, 0.72), u.shadow), vec3f(1.08, 1.06, 1.00), lit);
        c = flat * tone;
    } else if (u.mode < 2.5) {
        // Breath of the Wild: slightly soft edge, sky-lit shadow, sun rim, small glint.
        let lit = smoothstep(-0.04 - aa, 0.04 + aa, ndl);
        let sky = 0.5 + 0.5 * dot(n, u.up.xyz);
        let dark = mix(vec3f(0.72, 0.72, 0.74), vec3f(0.78, 0.86, 1.06), sky);
        c = flat * mix(mix(white, dark, u.shadow), vec3f(1.16, 1.11, 0.98), lit) + vec3f(0.030, 0.036, 0.050) * (1.0 - l);
        let fres = smoothstep(0.72 - fwidth(nv), 0.78 + fwidth(nv), 1.0 - nv);
        c += vec3f(1.00, 0.92, 0.72) * fres * lit * u.rim * 0.35;
        c += vec3f(1.0, 0.96, 0.85) * smoothstep(0.985, 0.992, dot(n, h)) * lit * 0.12 * (1.0 - u.fix);
    } else if (u.mode < 3.5) {
        // Skyward Sword: three soft washes (violet shadow, half tone, warm light) and a pale rim.
        let mid = smoothstep(-0.22 - aa, -0.02 + aa, ndl);
        let full = smoothstep(0.22 - aa, 0.46 + aa, ndl);
        var tone = mix(mix(white, vec3f(0.44, 0.40, 0.76), u.shadow), vec3f(0.95, 0.93, 0.96), mid);
        tone = mix(tone, vec3f(1.14, 1.10, 0.98), full);
        c = flat * tone;
        c = mix(vec3f(luma(c)), c, 1.06);
        let fres = smoothstep(0.45, 0.95, 1.0 - nv);
        c += vec3f(1.00, 0.95, 0.82) * fres * mid * u.rim * 0.28;
    } else {
        // 3DS remakes: smooth per-pixel light, a soft edge highlight and a glossy glint.
        let lit = smoothstep(0.20, 0.85, ndl * 0.5 + 0.5);
        c = flat * mix(mix(white, vec3f(0.45, 0.42, 0.65), u.shadow), vec3f(1.12, 1.08, 1.00), lit);
        c += vec3f(0.85, 0.90, 1.00) * pow(1.0 - nv, 3.0) * u.rim * 0.40;
        c += white * pow(max(dot(n, h), 0.0), 40.0) * lit * 0.14 * (1.0 - u.fix);
    }
    // Characters and objects are whatever changed the depth after the terrain was drawn.
    var isActor = false;
    if (u.hasMask > 0.5) {
        let tp = vec2i(pos.xy / size * vec2f(textureDimensions(terrainTex)));
        let td = textureLoad(terrainTex, tp, 0).r;
        isActor = abs(td - d) > max(abs(d), 0.0001) * 0.00002;
    }
    let inside = u.room.x;
    var amount = u.strength * fade;
    if (isActor) {
        amount = u.actor;
        if (inside > 0.5) {
            // Wind Waker indoors: two crisp tones, violet-grey shade against warm light.
            c = flat * mix(vec3f(0.56, 0.53, 0.70), vec3f(1.20, 1.11, 0.98), smoothstep(-actorW, actorW, actorK));
        }
    }
    // Lit surfaces must not clip to white.
    let peak = max(c.r, max(c.g, c.b));
    let cap = max(0.92, max(src.r, max(src.g, src.b)));
    c *= min(1.0, cap / max(peak, 0.001));
    var shaded = clamp(mix(src.rgb, c, amount), vec3f(0.0), vec3f(1.0));
    if (inside > 0.5) {
        // Painted room light: warm low down, cool toward the ceiling, stepped pools at flames.
        let at = v4.xyz / v4.w;
        let h = dot(at - u.link.xyz, u.up.xyz);
        var grade = mix(vec3f(1.14, 1.04, 0.88), vec3f(0.80, 0.84, 1.04), smoothstep(0.0, 1100.0, h));
        grade *= 1.0 + 0.10 * max(dot(n, u.up.xyz), 0.0);
        let near = 1.0 - smoothstep(0.55, 0.65, length(at - u.link.xyz) / 1100.0);
        var pool = vec3f(1.0, 0.82, 0.55) * near * 0.10;
        for (var i = 0; i < 8; i++) {
            if (u.lightPos[i].w <= 0.0) { continue; }
            let to = u.lightPos[i].xyz - at;
            let r = length(to) / u.lightPos[i].w;
            let ring = 0.5 * (1.0 - smoothstep(0.96, 1.02, r)) + 0.5 * (1.0 - smoothstep(0.52, 0.58, r));
            pool += u.lightCol[i].rgb * ring * clamp(dot(n, to / max(length(to), 1.0)) + 0.4, 0.0, 1.0) * 0.55;
        }
        var room = shaded * (mix(vec3f(1.0), grade, select(1.0, 0.4, isActor)) + pool);
        room = mix(vec3f(luma(room)), room, 1.18);
        let top = max(room.r, max(room.g, room.b));
        if (top > 0.82) { room *= (0.82 + 0.14 * (1.0 - exp(-(top - 0.82) / 0.14))) / top; }
        shaded = clamp(mix(shaded, room, u.room.y), vec3f(0.0), vec3f(1.0));
    }
    // Sky and anything without a normal keeps its original color.
    return vec4f(select(shaded, src.rgb, enc.a < 0.5), src.a);
}
)";

// Screen filter, drawn over the finished 3D picture and under the HUD.
const char* kFilterShader = R"(
struct F { viewFromProj: mat4x4f,
           mode: f32, strength: f32, bands: f32, outline: f32,
           bloom: f32, paint: f32, color: f32, contrast: f32,
           warmth: f32, hasDepth: f32, vibrance: f32, glare: f32 };
@group(0) @binding(0) var colorTex: texture_2d<f32>;
@group(0) @binding(1) var<uniform> u: F;
@group(0) @binding(2) var depthTex: texture_2d<f32>;

@vertex fn vs(@builtin(vertex_index) i: u32) -> @builtin(position) vec4f {
    let p = vec2f(f32((i << 1u) & 2u), f32(i & 2u));
    return vec4f(p * 2.0 - 1.0, 0.0, 1.0);
}
fn luma(c: vec3f) -> f32 { return dot(c, vec3f(0.2126, 0.7152, 0.0722)); }
fn tex(p: vec2f) -> vec3f {
    let m = vec2i(textureDimensions(colorTex)) - vec2i(1);
    return textureLoad(colorTex, clamp(vec2i(p), vec2i(0), m), 0).rgb;
}
fn dist(p: vec2f) -> f32 {
    let size = vec2f(textureDimensions(colorTex));
    let uv = clamp(p / size, vec2f(0.0), vec2f(0.9999));
    let d = textureLoad(depthTex, vec2i(uv * vec2f(textureDimensions(depthTex))), 0).r;
    let v = u.viewFromProj * vec4f(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, d, 1.0);
    return min(length(v.xyz / v.w), 100000.0);
}

// Kuwahara filter: flattens detail into brush-like patches and keeps edges.
fn painted(p: vec2f, step: f32) -> vec3f {
    var best = vec3f(0.0);
    var bestVar = 1000.0;
    for (var q = 0; q < 4; q++) {
        let dir = vec2f(select(-1.0, 1.0, (q & 1) == 1), select(-1.0, 1.0, (q & 2) == 2));
        var sum = vec3f(0.0);
        var sq = 0.0;
        for (var y = 0; y < 3; y++) {
            for (var x = 0; x < 3; x++) {
                let c = tex(p + dir * vec2f(f32(x), f32(y)) * step);
                sum += c;
                sq += luma(c) * luma(c);
            }
        }
        let mean = sum / 9.0;
        let spread = sq / 9.0 - luma(mean) * luma(mean);
        if (spread < bestVar) { bestVar = spread; best = mean; }
    }
    return best;
}

// Automatic vibrance: lifts dull colors the most and already rich ones the least, in each
// game's palette. Grays stay gray.
fn vibrant(c: vec3f, mode: i32, amount: f32) -> vec3f {
    let hi = max(c.r, max(c.g, c.b));
    let lo = min(c.r, min(c.g, c.b));
    let sat = (hi - lo) / max(hi, 0.001);
    var boost = 0.55;                          // Wind Waker: bold and clean
    var palette = vec3f(0.97, 1.04, 1.07);     // turquoise sea and leaf green
    if (mode == 2) { boost = 0.28; palette = vec3f(0.99, 1.03, 1.03); }  // natural greens and sky
    if (mode == 3) { boost = 0.60; palette = vec3f(1.05, 1.01, 1.02); }  // warm watercolor
    if (mode == 4) { boost = 0.42; palette = vec3f(1.05, 1.02, 0.95); }  // golden and sunny
    if (mode == 5) { boost = 0.48; palette = vec3f(1.03, 0.94, 1.09); }  // twilight purple and blue
    let k = boost * amount * (1.0 - sat) * smoothstep(0.03, 0.15, sat);
    let rich = vec3f(luma(c)) + (c - vec3f(luma(c))) * (1.0 + k);
    let tinted = rich * mix(vec3f(1.0), palette, amount * smoothstep(0.08, 0.35, sat));
    return clamp(tinted, vec3f(0.0), vec3f(1.0));
}

fn glow(p: vec2f, scale: f32) -> vec3f {
    var sum = vec3f(0.0);
    for (var r = 1; r <= 3; r++) {
        for (var i = 0; i < 8; i++) {
            let a = (f32(i) + f32(r) * 0.33) * 0.785398;
            let c = tex(p + vec2f(cos(a), sin(a)) * f32(r) * 6.0 * scale);
            sum += c * smoothstep(0.62, 1.0, luma(c)) * (1.0 - f32(r) * 0.2);
        }
    }
    return sum / 14.4;
}

@fragment fn fs(@builtin(position) pos: vec4f) -> @location(0) vec4f {
    let size = vec2f(textureDimensions(colorTex));
    let scale = max(size.y / 1080.0, 0.5);
    let src = textureLoad(colorTex, vec2i(pos.xy), 0);
    let mode = i32(u.mode);
    var c = src.rgb;
    let far = select(0.0, smoothstep(1500.0, 9000.0, dist(pos.xy)), u.hasDepth > 0.5);

    // Painterly. Skyward Sword gets broader strokes in the distance.
    if (u.paint > 0.0) {
        var step = 1.2 * scale;
        if (mode == 3) { step *= 1.0 + far * 1.6; }
        c = mix(c, painted(pos.xy, step), u.paint);
    }

    // Shade bands: reshape brightness and keep the hue.
    let l = luma(c);
    var banded = l;
    if (mode == 1) {         // hard, flat cel steps
        let x = l * 4.0;
        banded = (floor(x) + smoothstep(0.42, 0.58, fract(x))) / 4.0;
    } else if (mode == 2) {  // one soft-edged split between shadow and light
        banded = l * mix(0.78, 1.10, smoothstep(0.30, 0.44, l));
    } else if (mode == 3) {  // three watercolor washes
        banded = l * (0.86 + 0.14 * smoothstep(0.18, 0.34, l) + 0.12 * smoothstep(0.48, 0.68, l));
    } else {                 // smooth rounded light
        banded = mix(l, l * l * (3.0 - 2.0 * l), 0.7);
    }
    let ratio = clamp(banded / max(l, 0.02), 0.6, 1.4);
    c *= mix(1.0, ratio, u.bands);

    // Each game's shadow color.
    var shadowTint = vec3f(0.86, 0.90, 1.14);                  // Wind Waker
    if (mode == 2) { shadowTint = vec3f(0.88, 0.99, 1.16); }   // Breath of the Wild
    if (mode == 3) { shadowTint = vec3f(1.06, 0.93, 1.16); }   // Skyward Sword
    if (mode == 4) { shadowTint = vec3f(1.02, 0.98, 1.06); }   // Ocarina of Time 3D
    if (mode == 5) { shadowTint = vec3f(0.84, 0.82, 1.20); }   // Majora's Mask 3D
    c *= mix(vec3f(1.0), shadowTint, (1.0 - smoothstep(0.15, 0.55, l)) * u.bands);

    if (u.bloom > 0.0) {
        let g = glow(pos.xy, scale) * u.bloom * 1.4;
        c = 1.0 - (1.0 - clamp(c, vec3f(0.0), vec3f(1.0))) * (1.0 - clamp(g, vec3f(0.0), vec3f(1.0)));
    }

    c = mix(vec3f(luma(c)), c, u.color);
    c = (c - 0.5) * u.contrast + 0.5;
    c *= vec3f(1.0 + 0.10 * u.warmth, 1.0 + 0.02 * u.warmth, 1.0 - 0.10 * u.warmth);

    // Ink lines where depth jumps. Flat and sloped surfaces cancel out.
    if (u.outline > 0.0 && u.hasDepth > 0.5) {
        let w = max(1.0, 1.5 * scale);
        let dc = dist(pos.xy);
        let jx = abs(dist(pos.xy - vec2f(w, 0.0)) + dist(pos.xy + vec2f(w, 0.0)) - 2.0 * dc);
        let jy = abs(dist(pos.xy - vec2f(0.0, w)) + dist(pos.xy + vec2f(0.0, w)) - 2.0 * dc);
        let edge = smoothstep(0.02, 0.08, (jx + jy) / max(dc, 1.0));
        let near = 1.0 - smoothstep(5000.0, 14000.0, dc);
        c = mix(c, c * vec3f(0.12, 0.10, 0.14), edge * near * u.outline);
    }

    var out = mix(src.rgb, clamp(c, vec3f(0.0), vec3f(1.0)), u.strength);
    if (u.vibrance > 0.0) { out = vibrant(out, mode, u.vibrance); }
    // Glare guard: roll highlights off instead of letting them clip. Strongest where u.glare is
    // high (Hyrule Castle and boss rooms). A negative value switches it off.
    if (u.glare >= 0.0) {
        out *= 1.0 - 0.07 * u.glare;
        let knee = mix(0.86, 0.60, u.glare);
        let roof = mix(0.99, 0.86, u.glare);
        let peak = max(out.r, max(out.g, out.b));
        if (peak > knee) {
            let soft = knee + (roof - knee) * (1.0 - exp(-(peak - knee) / (roof - knee)));
            out *= soft / peak;
        }
    }
    return vec4f(out, src.a);
}
)";

struct FilterUniforms {
    float viewFromProj[16];
    float mode, strength, bands, outline, bloom, paint, color, contrast, warmth, hasDepth, vibrance, glare;
};
struct FilterPayload { WGPUTextureView color, depth; uint32_t offset, size; };

// Animated sky, painted over the game's sky before the world is drawn. All shapes are generated
// here from noise; no game art is used.
const char* kSkyShader = R"(
struct S { viewFromProj: mat4x4f, view0: vec4f, view1: vec4f, view2: vec4f,
           mode: f32, time: f32, hour: f32, pad: f32,
           gameTop: vec4f, gameLow: vec4f, gameCloud: vec4f, wx: vec4f };
@group(0) @binding(0) var<uniform> u: S;

struct V { @builtin(position) pos: vec4f, @location(0) ndc: vec2f };
@vertex fn vs(@builtin(vertex_index) i: u32) -> V {
    let p = vec2f(f32((i << 1u) & 2u), f32(i & 2u)) * 2.0 - 1.0;
    return V(vec4f(p, 0.0, 1.0), p);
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

@fragment fn fs(in: V) -> @location(0) vec4f {
    let h4 = u.viewFromProj * vec4f(in.ndc, 0.5, 1.0);
    let v = normalize(h4.xyz / h4.w);
    let d = normalize(vec3f(dot(u.view0.xyz, v), dot(u.view1.xyz, v), dot(u.view2.xyz, v)));
    let mode = i32(u.mode);
    let t = u.time;
    let a = radians(u.hour - 90.0);          // game clock: 90 is 6 am, 180 is noon
    let day = smoothstep(-0.15, 0.25, sin(a));
    let dusk = 1.0 - smoothstep(0.05, 0.45, abs(sin(a)));
    let sunDir = normalize(vec3f(cos(a), sin(a), 0.35));

    var top = vec3f(0.05, 0.36, 0.86);       // Wind Waker
    var low = vec3f(0.55, 0.88, 0.96);
    var evening = vec3f(1.00, 0.55, 0.30);
    if (mode == 2) { top = vec3f(0.22, 0.46, 0.80); low = vec3f(0.72, 0.84, 0.92); evening = vec3f(1.00, 0.62, 0.38); }
    if (mode == 3) { top = vec3f(0.38, 0.60, 0.88); low = vec3f(0.90, 0.93, 0.86); evening = vec3f(0.96, 0.64, 0.60); }
    if (mode == 4) { top = vec3f(0.01, 0.34, 0.94); low = vec3f(0.58, 0.95, 0.99); evening = vec3f(1.00, 0.36, 0.22); }
    if (mode == 6) { top = vec3f(0.00, 0.30, 0.82); low = vec3f(0.60, 0.91, 1.00); evening = vec3f(1.00, 0.56, 0.26); }
    if (mode == 5) { top = vec3f(0.16, 0.12, 0.38); low = vec3f(0.54, 0.48, 0.72); evening = vec3f(0.86, 0.36, 0.34); }
    top = mix(vec3f(0.015, 0.025, 0.09), top, day);
    low = mix(vec3f(0.07, 0.11, 0.24), low, day);
    low = mix(low, evening, dusk * 0.8);
    if (mode == 4) { top = mix(top, vec3f(0.74, 0.07, 0.30), dusk * 0.85); }   // crimson evenings
    // Automatic sky color: lean on the colors the game itself has chosen for this moment.
    top = mix(top, u.gameTop.rgb, u.gameTop.w);
    low = mix(low, u.gameLow.rgb, u.gameLow.w);

    let up = max(d.y, 0.0);
    var c = mix(low, top, pow(up, 0.55));

    // Stars, sun and moon.
    let cell = d.xz / (abs(d.y) + 0.35) * 130.0;
    let star = step(0.992, hash(floor(cell))) * smoothstep(0.35, 0.05, length(fract(cell) - 0.5));
    c += vec3f(star) * (1.0 - day) * smoothstep(0.02, 0.2, d.y) * (0.7 + 0.3 * sin(t * 2.0 + hash(floor(cell)) * 40.0));
    let sd = dot(d, sunDir);
    c += vec3f(1.0, 0.90, 0.65) * (smoothstep(0.9990, 0.9993, sd) + pow(max(sd, 0.0), 200.0) * 0.35) * step(0.0, d.y);
    let moonSize = 0.9993;
    if (mode == 4) {
        c += vec3f(1.0, 0.62, 0.15) * (pow(max(sd, 0.0), 14.0) * 0.55 + pow(max(sd, 0.0), 90.0) * 0.6) * dusk;
    }
    if (mode != 5) {
        c = mix(c, vec3f(0.86, 0.88, 0.96), smoothstep(moonSize, moonSize + 0.0004, dot(d, -sunDir)) * (1.0 - day));
    }

    // Clouds drift on a flat layer overhead.
    var uv = d.xz / (up + 0.16);
    let wind = vec2f(t * 0.012, t * 0.004);
    let fadeIn = smoothstep(0.0, 0.10, d.y);
    var lit = mix(vec3f(0.20, 0.24, 0.40), vec3f(1.0), day);
    lit = mix(lit, evening * 1.1, dusk * 0.6);
    lit = mix(lit, u.gameCloud.rgb, u.gameCloud.w);
    let toSun = normalize(sunDir.xz + vec2f(0.001)) * 0.12;

    if (mode == 1) {             // hard-edged two-tone puffs and curling wind lines
        let q = uv * 1.4 + wind * 2.0;
        let n = fbm(q + 0.35 * vec2f(fbm(q * 2.0), fbm(q * 2.0 + 5.0)));
        let body = smoothstep(0.545, 0.56, n);
        let core = smoothstep(0.60, 0.615, fbm(q + 0.35 * vec2f(fbm(q * 2.0), fbm(q * 2.0 + 5.0)) - toSun));
        let cloud = mix(lit, lit * vec3f(0.74, 0.86, 1.0), core);
        c = mix(c, cloud, body * fadeIn);
    } else if (mode == 2) {      // layered soft cumulus under thin high wisps
        let wisp = smoothstep(0.45, 0.85, fbm(vec2f(uv.x * 0.7, uv.y * 4.0) + wind));
        c = mix(c, lit, wisp * 0.35 * fadeIn);
        let q = uv * 1.1 + wind;
        let n = fbm(q + 0.5 * fbm(q * 2.5 - wind));
        let shade = clamp((n - fbm(q + toSun + 0.5 * fbm((q + toSun) * 2.5 - wind))) * 5.0 + 0.6, 0.0, 1.0);
        c = mix(c, mix(lit * vec3f(0.58, 0.66, 0.80), lit, shade), smoothstep(0.46, 0.70, n) * fadeIn);
    } else if (mode == 3) {      // brushed pastel clouds
        let dab = vec2f(noise(uv * 14.0), noise(uv * 14.0 + 31.0)) * 0.12;
        let q = uv * 0.85 + dab + wind * 0.7;
        let n = fbm(q);
        let wash = floor(smoothstep(0.40, 0.72, n) * 3.0 + 0.5) / 3.0;
        c = mix(c, lit * mix(vec3f(0.90, 0.86, 1.0), vec3f(1.0, 0.98, 0.93), wash), wash * 0.92 * fadeIn);
    } else if (mode == 4) {      // thin streaked wisps and small broken puffs
        let s = vec2f(uv.x * 0.85 + uv.y * 0.50, uv.y * 0.85 - uv.x * 0.50) + wind * 0.8;
        let warp = fbm(s * 1.7);
        let streak = fbm(vec2f(s.x * 1.1 + warp, s.y * 4.2 + warp * 1.6));
        let patches = smoothstep(0.38, 0.66, fbm(s * 0.9 + 7.0));
        c = mix(c, lit, smoothstep(0.42, 0.78, streak) * patches * 0.85 * fadeIn);
        let puff = fbm(s * 5.5 + warp * 2.0);
        c = mix(c, lit * vec3f(0.94, 0.97, 1.0),
            smoothstep(0.52, 0.76, puff) * smoothstep(0.50, 0.70, fbm(s * 1.3 + 19.0)) * 0.7 * fadeIn);
    } else if (mode == 6) {      // full soft cumulus, lit from the sun's side
        let q = uv * 1.25 + wind * 1.6;
        let warp = 0.45 * vec2f(fbm(q * 2.2), fbm(q * 2.2 + 5.0));
        let n = fbm(q + warp);
        let shade = clamp((n - fbm(q + warp + toSun)) * 6.0 + 0.65, 0.0, 1.0);
        let body = smoothstep(0.50, 0.62, n);
        c = mix(c, mix(lit * vec3f(0.62, 0.76, 0.96), lit, shade), body * fadeIn);
    } else {                     // clouds slowly wheeling around the zenith
        let r = length(uv);
        let turn = t * 0.025 + r * 1.3;
        let q = vec2f(uv.x * cos(turn) - uv.y * sin(turn), uv.x * sin(turn) + uv.y * cos(turn));
        let n = fbm(q * 1.5 + wind);
        c = mix(c, lit * mix(vec3f(0.36, 0.26, 0.52), vec3f(0.78, 0.66, 0.86), smoothstep(0.5, 0.8, n)),
            smoothstep(0.42, 0.70, n) * fadeIn);
    }

    if (mode == 6) {
        // Sunset and night: mauve sky, orange horizon, soft slate clouds, a yellow crescent.
        let eve = max(dusk, 1.0 - day);
        var sky = mix(vec3f(1.00, 0.66, 0.42), vec3f(0.62, 0.45, 0.50), smoothstep(0.01, 0.16, d.y));
        sky = mix(sky, vec3f(0.35, 0.35, 0.45), smoothstep(0.14, 0.55, d.y));
        sky = mix(sky * vec3f(0.22, 0.26, 0.48), sky, clamp(day + dusk * 0.8, 0.0, 1.0));
        let q = vec2f(uv.x * 0.9, uv.y * 1.35) + wind * 1.2;
        let warp = 0.55 * vec2f(fbm(q * 2.4), fbm(q * 2.4 + 5.0));
        let n = fbm(q + warp);
        let belly = clamp((fbm(q + warp + uv * 0.10) - n) * 5.0 + 0.35, 0.0, 1.0);
        let slate = mix(vec3f(0.27, 0.24, 0.33), vec3f(0.62, 0.43, 0.45), belly * (1.0 - smoothstep(0.1, 0.6, d.y)));
        sky = mix(sky, slate * (0.45 + 0.55 * clamp(day + dusk, 0.0, 1.0)), smoothstep(0.44, 0.64, n) * fadeIn * 0.95);
        let md = normalize(vec3f(-cos(a) * 0.7, 0.42, 0.55));
        let right = normalize(cross(vec3f(0.0, 1.0, 0.0), md));
        let top2 = cross(md, right);
        let mp = vec2f(dot(d, right), dot(d, top2)) / 0.055;
        let front = step(0.0, dot(d, md));
        let crescent = smoothstep(1.0, 0.93, length(mp)) * smoothstep(0.82, 0.89, length(mp - vec2f(-0.34, 0.30)));
        sky = mix(sky, vec3f(1.00, 0.92, 0.45), crescent * front);
        sky += vec3f(0.30, 0.25, 0.10) * pow(max(dot(d, md), 0.0), 250.0);
        c = mix(c, sky, eve);
    }

    // Horizon scenery, seen only where the world leaves the sky open.
    let az = vec2f(d.x, d.z) / max(length(d.xz), 0.001);
    let haze = mix(vec3f(0.05, 0.08, 0.16), low, 0.45 + 0.35 * day);
    if (mode == 1 || mode == 6) {             // open sea with glints
        let sea = mix(vec3f(0.02, 0.06, 0.14), vec3f(0.05, 0.45, 0.70), day);
        let glint = step(0.78, noise(vec2f(atan2(d.z, d.x) * 90.0, d.y * 400.0 + t * 1.5)));
        c = mix(c, mix(low, sea + glint * 0.15 * day, smoothstep(0.0, 0.08, -d.y)), step(d.y, 0.0));
    } else if (mode == 3) {      // a sea of clouds
        let n = fbm(d.xz / (abs(d.y) + 0.08) * 0.9 + wind);
        let sheet = lit * mix(vec3f(0.72, 0.74, 0.92), vec3f(1.0, 0.99, 0.96), smoothstep(0.35, 0.70, n));
        c = mix(c, sheet, smoothstep(0.05, -0.01, d.y - (n - 0.5) * 0.05));
    } else {                     // distant ridges: mountains, hills or crags
        var height = 0.12;
        var rough = 4.0;
        var land = vec3f(0.30, 0.42, 0.55);
        if (mode == 4) { height = 0.085; rough = 2.2; land = vec3f(0.30, 0.52, 0.16); }
        if (mode == 5) { height = 0.11; rough = 7.0; land = vec3f(0.18, 0.12, 0.30); }
        land = mix(land * 0.25, land, day);
        let far = height * fbm(az * rough + 3.0);
        let near = height * 0.65 * fbm(az * rough * 1.7 + 11.0);
        c = mix(c, mix(land, haze, 0.6), smoothstep(far + 0.002, far - 0.002, d.y));
        c = mix(c, mix(land, haze, 0.25), smoothstep(near + 0.002, near - 0.002, d.y));
    }
    if (mode == 6) {             // a bank of tall clouds standing on the sea
        let tall = 0.03 + 0.20 * smoothstep(0.35, 0.80, fbm(az * 2.6 + 4.0));
        let puff = (fbm(vec2f(az.x + az.y, d.y * 2.0) * 11.0) - 0.5) * 0.09;
        let bank = smoothstep(tall + 0.006, tall - 0.006, d.y + puff) * step(0.0, d.y);
        c = mix(c, lit * mix(vec3f(0.70, 0.84, 0.98), vec3f(1.0), smoothstep(0.0, tall, d.y)), bank * 0.92 * (1.0 - max(dusk, 1.0 - day)));
    }
    return vec4f(clamp(c, vec3f(0.0), vec3f(1.0)), 1.0);
}
)";

struct SkyUniforms { float viewFromProj[16]; float view0[4], view1[4], view2[4]; float mode, time, hour, pad;
    float gameTop[4], gameLow[4], gameCloud[4], wx[4]; };
struct SkyPayload { uint32_t offset, size; };

ConfigVarHandle vChars;    // separate character and room shading (off: no mid-scene depth copy)
ConfigVarHandle vWeather;  // 0 off, 1 rain, 2 storm, 3 dynamic
ConfigVarHandle vThunder;  // thunder after lightning strikes
struct CelUniforms { float viewFromProj[16]; float sun[4], up[4]; float mode, strength, rim, flatten, fix, shadow, hasMask, actor;
    float key[4], link[4], room[4], lightPos[8][4], lightCol[8][4]; };
struct CelPayload { WGPUTextureView color, depth, normal, terrain; uint32_t offset, size; };

bool flag(ConfigVarHandle var) {
    bool on = false;
    svc_config->get_bool(mod_ctx, var, &on);
    return on;
}

bool stageStarts(const char* prefix) {
    const char* stage = dComIfGp_getStartStageName();
    return stage && !std::strncmp(stage, prefix, std::strlen(prefix));
}

// Dungeons, caves and houses. They have no sun, and their gloom is part of the game's lighting.
bool indoors() { return stageStarts("D_") || stageStarts("R_"); }

// How much the picture has to be held back here: Hyrule Castle fully, boss rooms nearly as much,
// other dungeons and interiors some, open areas a little.
float glareLevel() {
    if (stageStarts("D_MN09")) return 1.f;
    if (stageStarts("F_SP108")) return 0.8f;  // Faron Woods: its pale, sunlit ground blows out
    const char* stage = dComIfGp_getStartStageName();
    if (stage && stageStarts("D_MN") && std::strlen(stage) == 7) return 0.8f;  // boss arenas
    if (stageStarts("D_") || stageStarts("R_")) return 0.45f;
    return 0.2f;
}

bool windHd(int64_t look) { return look == 1 && flag(vWindHd); }
bool skyOn(int64_t look) {
    return look >= 1 && look <= kLookCount && (flag(vSky[look - 1]) || windHd(look));
}

// Lighting and shading values in use: the sliders, or in Automatic mode values that follow the
// look, the scene's brightness and the time of day. Automatic never overwrites the sliders.
struct Lighting { float sun, shade, air, cel, azimuth, height; };
Lighting lighting(int64_t look) {
    Lighting out{getInt(vSun) / 100.f, getInt(vShadow) / 100.f, getInt(vAir) / 100.f,
        getInt(vCel) / 100.f, float(getInt(vSunAngle)), float(getInt(vSunHeight))};
    const float b = sceneBright;
    if (flag(vAuto)) {
        const float time = g_env_light.daytime;  // 0..360, 15 per hour
        const float arc = std::fabs(std::sin((time - 90.f) * 0.0174532925f));
        out.sun = 0.6f + 0.4f * b;
        out.shade = 0.7f + 0.3f * b;
        out.air = 0.35f + 0.65f * b;
        out.azimuth = time;
        out.height = 15.f + 55.f * arc;
    }
    if (flag(vAutoShade)) {
        static const float cel[kLookCount] = {1.00f, 0.85f, 0.80f, 0.60f, 0.70f};
        out.cel = cel[look - 1] * (0.75f + 0.25f * b);
    }
    return out;
}

// The light each sky throws on the level, as a tint that keeps the overall brightness.
Rgb skyTint(int64_t look) {
    static const Rgb day[kLookCount] = {{0.45f, 0.72f, 0.95f}, {0.48f, 0.66f, 0.86f},
        {0.66f, 0.76f, 0.88f}, {0.40f, 0.70f, 0.96f}, {0.42f, 0.34f, 0.64f}};
    static const Rgb evening[kLookCount] = {{0.95f, 0.60f, 0.42f}, {0.95f, 0.65f, 0.46f},
        {0.90f, 0.66f, 0.64f}, {0.95f, 0.40f, 0.36f}, {0.78f, 0.38f, 0.44f}};
    const float a = (g_env_light.daytime - 90.f) * 0.0174532925f;
    const float light = std::clamp((std::sin(a) + 0.15f) / 0.40f, 0.f, 1.f);
    const float dusk = 1.f - std::clamp((std::fabs(std::sin(a)) - 0.05f) / 0.40f, 0.f, 1.f);
    const auto mixed = [&](float d, float e, float night) {
        const float c = night + (d - night) * light;
        return c + (e - c) * dusk * 0.8f;
    };
    Rgb c{mixed(day[look - 1].r, evening[look - 1].r, 0.24f),
        mixed(day[look - 1].g, evening[look - 1].g, 0.30f),
        mixed(day[look - 1].b, evening[look - 1].b, 0.55f)};
    const auto& game = g_env_light.vrbox_sky_col;
    if (flag(vSkyMatch) && game.r + game.g + game.b > 30) {
        c.r += (std::clamp(game.r / 255.f, 0.f, 1.f) - c.r) * 0.6f;
        c.g += (std::clamp(game.g / 255.f, 0.f, 1.f) - c.g) * 0.6f;
        c.b += (std::clamp(game.b / 255.f, 0.f, 1.f) - c.b) * 0.6f;
    }
    const float l = std::max(0.15f, 0.2126f * c.r + 0.7152f * c.g + 0.0722f * c.b);
    const auto limit = [l](float v) { return std::clamp(v / l, 0.6f, 1.5f); };
    return {limit(c.r), limit(c.g), limit(c.b)};
}

// Pulls a light multiplier back where glare is a problem.
Rgb calm(const Rgb& m, float glare) {
    const auto one = [glare](float k) {
        if (k > 1.f) k = 1.f + (k - 1.f) * (1.f - 0.8f * glare);
        return k * (1.f - 0.10f * glare);
    };
    return {one(m.r), one(m.g), one(m.b)};
}

// The game's own values, put back after the model has taken the changed ones.
struct Saved {
    dKy_tevstr_c* tev = nullptr;
    GXColorS10 amb, fog, c0;
    GXColor k0, key, lights[6];
    f32 fogStart, fogEnd;
} saved;

template <class C>
void scale(C& c, const Rgb& m, float amount) {
    const auto one = [amount](int v, float k) {
        // Brightening is halved, and fades out as the game's own color nears full, so scenes that
        // are already bright don't wash out. Darkening and tints below 1 are unchanged.
        if (k > 1.f) k = 1.f + (k - 1.f) * 0.5f * std::clamp(1.f - v / 255.f, 0.f, 1.f);
        return std::clamp(int(v * (1.f + (k - 1.f) * amount) + 0.5f), v < 0 ? v : 0, v > 255 ? v : 255);
    };
    c.r = one(c.r, m.r);
    c.g = one(c.g, m.g);
    c.b = one(c.b, m.b);
}

HookAction beforeLight(ModContext*, void* args, void*, void*) {
    saved.tev = nullptr;
    const int64_t look = getInt(vLook);
    auto* t = mods::arg<dKy_tevstr_c*>(args, 2);
    if (t && (t->Type & 0x20)) {  // room terrain tells how bright the area is
        const float now = std::min(1.f, (t->FogCol.r + t->FogCol.g + t->FogCol.b) / 450.f);
        sceneBright += (now - sceneBright) * 0.02f;
    }
    // Automatic lighting adjustment off: the game's own lights and haze are left alone.
    // Indoors the lights and haze are never changed: relighting these rooms washes them out.
    if (look < 1 || look > 5 || !t || !flag(vAdjust) || indoors()) return HOOK_CONTINUE;
    const Look& l = kLooks[look - 1];
    const float glare = glareLevel();

    saved.tev = t;
    saved.amb = t->AmbCol;
    saved.fog = t->FogCol;
    saved.c0 = t->TevColor;
    saved.k0 = t->TevKColor;
    saved.key = t->mLightObj.getLightInfo()->mColor;
    for (int i = 0; i < 6; i++) saved.lights[i] = t->mLights[i].getLightInfo()->mColor;
    saved.fogStart = t->mFogStartZ;
    saved.fogEnd = t->mFogEndZ;

    const Lighting lit = lighting(look);
    const float strength = getInt(vRelight) / 100.f;
    const float shade = lit.shade * strength;
    const float sun = lit.sun * strength;
    const float air = lit.air * strength;
    const Rgb key = calm(l.sun, glare);
    scale(t->AmbCol, calm(l.shade, glare), shade);
    scale(t->mLightObj.getLightInfo()->mColor, key, sun);
    for (int i = 0; i < 6; i++) scale(t->mLights[i].getLightInfo()->mColor, key, sun);
    if (t->Type & 0x20) {  // room terrain
        // Terrain is never brightened: it is the first thing to blow out.
        Rgb ground = calm(l.ground, glare);
        ground = {std::min(1.f, ground.r), std::min(1.f, ground.g), std::min(1.f, ground.b)};
        scale(t->TevColor, ground, sun);
        scale(t->TevKColor, ground, sun);
    }

    // The sky's color spills onto the level, most of all in the City in the Sky.
    const bool city = stageStarts("D_MN07");
    if (skyOn(look) && (skyActive || city)) {
        const Rgb tint = skyTint(look);
        const float amount = (city ? 0.40f : 0.14f) * strength;
        scale(t->AmbCol, tint, amount);
        if (t->Type & 0x20) scale(t->TevKColor, tint, amount * 0.5f);
    }

    // Follow the time of day: the haze is only as bright as the game's own fog.
    const float day = std::min(1.f, (t->FogCol.r + t->FogCol.g + t->FogCol.b) / 450.f);
    const float mix = std::min(1.f, l.airMix * air * (1.f - 0.7f * glare));
    t->FogCol.r = s16(t->FogCol.r + (l.air.r * day - t->FogCol.r) * mix);
    t->FogCol.g = s16(t->FogCol.g + (l.air.g * day - t->FogCol.g) * mix);
    t->FogCol.b = s16(t->FogCol.b + (l.air.b * day - t->FogCol.b) * mix);
    t->mFogStartZ *= std::max(0.f, 1.f + (l.near - 1.f) * air);
    t->mFogEndZ *= std::max(0.1f, 1.f + (l.far - 1.f) * air);
    return HOOK_CONTINUE;
}

void afterLight(ModContext*, void*, void*, void*) {
    dKy_tevstr_c* t = saved.tev;
    if (!t) return;
    t->AmbCol = saved.amb;
    t->FogCol = saved.fog;
    t->TevColor = saved.c0;
    t->TevKColor = saved.k0;
    t->mLightObj.getLightInfo()->mColor = saved.key;
    for (int i = 0; i < 6; i++) t->mLights[i].getLightInfo()->mColor = saved.lights[i];
    t->mFogStartZ = saved.fogStart;
    t->mFogEndZ = saved.fogEnd;
    saved.tev = nullptr;
}

void buildPipeline(const GfxDrawContext* dc, const char* code, WGPURenderPipeline& pipeline,
    uint64_t& pipelineKey) {
    if (pipeline) wgpuRenderPipelineRelease(pipeline);

    WGPUShaderSourceWGSL wgsl = WGPU_SHADER_SOURCE_WGSL_INIT;
    wgsl.code = {code, WGPU_STRLEN};
    WGPUShaderModuleDescriptor md = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
    md.nextInChain = &wgsl.chain;
    WGPUShaderModule module = wgpuDeviceCreateShaderModule(dc->device, &md);

    WGPUColorTargetState targets[GFX_MAX_COLOR_ATTACHMENTS];
    const uint32_t count =
        gfx_init_color_target_states(&dc->layout, targets, nullptr, WGPUColorWriteMask_All);

    WGPUFragmentState fs = WGPU_FRAGMENT_STATE_INIT;
    fs.module = module;
    fs.entryPoint = {"fs", WGPU_STRLEN};
    fs.targetCount = count;
    fs.targets = targets;

    WGPUDepthStencilState ds = WGPU_DEPTH_STENCIL_STATE_INIT;
    ds.format = dc->layout.depth_stencil_format;
    ds.depthWriteEnabled = WGPUOptionalBool_False;
    ds.depthCompare = WGPUCompareFunction_Always;

    WGPURenderPipelineDescriptor pd = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
    pd.vertex.module = module;
    pd.vertex.entryPoint = {"vs", WGPU_STRLEN};
    pd.fragment = &fs;
    pd.multisample.count = dc->layout.sample_count;
    if (ds.format != WGPUTextureFormat_Undefined) pd.depthStencil = &ds;

    pipeline = wgpuDeviceCreateRenderPipeline(dc->device, &pd);
    pipelineKey = dc->layout.key;
    wgpuShaderModuleRelease(module);
}

void onCelDraw(ModContext*, const GfxDrawContext* dc, const void* data, size_t size, void*) {
    if (size != sizeof(CelPayload)) return;
    CelPayload pl;
    std::memcpy(&pl, data, sizeof(pl));
    if (!celPipeline || celKey != dc->layout.key)
        buildPipeline(dc, kCelShader, celPipeline, celKey);

    WGPUBindGroupEntry e[5] = {WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT,
        WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT};
    e[0].binding = 0; e[0].textureView = pl.color;
    e[1].binding = 1; e[1].textureView = pl.depth;
    e[2].binding = 2; e[2].buffer = dc->uniform_buffer;
    e[2].offset = pl.offset; e[2].size = pl.size;
    e[3].binding = 3; e[3].textureView = pl.normal;
    e[4].binding = 4; e[4].textureView = pl.terrain;

    WGPUBindGroupLayout layout = wgpuRenderPipelineGetBindGroupLayout(celPipeline, 0);
    WGPUBindGroupDescriptor bd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    bd.layout = layout;
    bd.entryCount = 5;
    bd.entries = e;
    WGPUBindGroup group = wgpuDeviceCreateBindGroup(dc->device, &bd);

    wgpuRenderPassEncoderSetPipeline(dc->pass, celPipeline);
    wgpuRenderPassEncoderSetBindGroup(dc->pass, 0, group, 0, nullptr);
    wgpuRenderPassEncoderDraw(dc->pass, 3, 1, 0, 0);

    wgpuBindGroupRelease(group);
    wgpuBindGroupLayoutRelease(layout);
}

void onSkyDraw(ModContext*, const GfxDrawContext* dc, const void* data, size_t size, void*) {
    if (size != sizeof(SkyPayload)) return;
    SkyPayload pl;
    std::memcpy(&pl, data, sizeof(pl));
    if (!skyPipeline || skyKey != dc->layout.key) buildPipeline(dc, kSkyShader, skyPipeline, skyKey);

    WGPUBindGroupEntry e = WGPU_BIND_GROUP_ENTRY_INIT;
    e.binding = 0; e.buffer = dc->uniform_buffer;
    e.offset = pl.offset; e.size = pl.size;
    WGPUBindGroupLayout layout = wgpuRenderPipelineGetBindGroupLayout(skyPipeline, 0);
    WGPUBindGroupDescriptor bd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    bd.layout = layout;
    bd.entryCount = 1;
    bd.entries = &e;
    WGPUBindGroup group = wgpuDeviceCreateBindGroup(dc->device, &bd);
    wgpuRenderPassEncoderSetPipeline(dc->pass, skyPipeline);
    wgpuRenderPassEncoderSetBindGroup(dc->pass, 0, group, 0, nullptr);
    wgpuRenderPassEncoderDraw(dc->pass, 3, 1, 0, 0);
    wgpuBindGroupRelease(group);
    wgpuBindGroupLayoutRelease(layout);
}

void afterSkyDraw(ModContext*, void*, void*, void*) {
    if (!g_env_light.hide_vrbox) skyFrames = 8;
}

HookAction beforeGameSun(ModContext*, void*, void*, void*) {
    return skyActive ? HOOK_SKIP_ORIGINAL : HOOK_CONTINUE;
}

void onSkyStage(ModContext*, const GfxStageContext* stage, void*) {
    skyActive = false;
    const int64_t look = getInt(vLook);
    if (look < 1 || look > kLookCount || !stage || !stage->game_view) return;
    const bool on = skyOn(look);
    // Hyrule Castle has its own storm-and-barrier skies. With automatic sky color on they stay.
    if (flag(vSkyMatch) && stageStarts("D_MN09")) return;
    // Areas without a sky keep their own, and so does the Twilight Realm.
    const bool hasSky = skyWatched ? skyFrames > 0 : !g_env_light.hide_vrbox;
    if (!on || !hasSky || dKy_darkworld_check()) return;

    CameraInfo cam = CAMERA_INFO_INIT;
    if (svc_camera->get_camera(mod_ctx, stage->game_view, &cam) != MOD_OK) return;

    SkyUniforms u{};
    std::memcpy(u.viewFromProj, cam.view_from_proj, sizeof(u.viewFromProj));
    for (int i = 0; i < 3; i++) {
        u.view0[i] = cam.view_from_world[i];
        u.view1[i] = cam.view_from_world[4 + i];
        u.view2[i] = cam.view_from_world[8 + i];
    }
    static const auto start = std::chrono::steady_clock::now();
    u.mode = windHd(look) ? 6.f : float(look);
    if (flag(vSkyMatch)) {
        const auto take = [](float (&out)[4], const GXColorS10& c, float weight) {
            if (c.r + c.g + c.b <= 30) return;  // not set here
            out[0] = std::clamp(c.r / 255.f, 0.f, 1.f);
            out[1] = std::clamp(c.g / 255.f, 0.f, 1.f);
            out[2] = std::clamp(c.b / 255.f, 0.f, 1.f);
            out[3] = weight;
        };
        take(u.gameTop, g_env_light.vrbox_sky_col, 0.75f);
        take(u.gameLow, g_env_light.vrbox_kasumi_outer_col, 0.65f);
        take(u.gameCloud, g_env_light.vrbox_kumo_top_col, 0.55f);
    }
    u.time = std::fmod(std::chrono::duration<float>(std::chrono::steady_clock::now() - start).count(), 3600.f);
    u.hour = g_env_light.daytime;

    GfxRange range{};
    if (svc_gfx->push_uniform(mod_ctx, &u, sizeof(u), &range) != MOD_OK) return;
    SkyPayload pl{range.offset, range.size};
    skyActive = svc_gfx->push_draw(mod_ctx, skyType, &pl, sizeof(pl)) == MOD_OK;
}

void onFilterDraw(ModContext*, const GfxDrawContext* dc, const void* data, size_t size, void*) {
    if (size != sizeof(FilterPayload)) return;
    FilterPayload pl;
    std::memcpy(&pl, data, sizeof(pl));
    if (!filterPipeline || filterKey != dc->layout.key)
        buildPipeline(dc, kFilterShader, filterPipeline, filterKey);

    WGPUBindGroupEntry e[3] = {
        WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT};
    e[0].binding = 0; e[0].textureView = pl.color;
    e[1].binding = 1; e[1].buffer = dc->uniform_buffer;
    e[1].offset = pl.offset; e[1].size = pl.size;
    e[2].binding = 2; e[2].textureView = pl.depth;

    WGPUBindGroupLayout layout = wgpuRenderPipelineGetBindGroupLayout(filterPipeline, 0);
    WGPUBindGroupDescriptor bd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    bd.layout = layout;
    bd.entryCount = 3;
    bd.entries = e;
    WGPUBindGroup group = wgpuDeviceCreateBindGroup(dc->device, &bd);

    wgpuRenderPassEncoderSetPipeline(dc->pass, filterPipeline);
    wgpuRenderPassEncoderSetBindGroup(dc->pass, 0, group, 0, nullptr);
    wgpuRenderPassEncoderDraw(dc->pass, 3, 1, 0, 0);

    wgpuBindGroupRelease(group);
    wgpuBindGroupLayoutRelease(layout);
}

bool filterOn(int64_t look) {
    if (look < 1 || look > kLookCount) return false;
    bool on = false;
    svc_config->get_bool(mod_ctx, vFilterOn[look - 1], &on);
    return on;
}

bool vibranceOn(int64_t look) {
    if (look < 1 || look > kLookCount) return false;
    bool on = false;
    svc_config->get_bool(mod_ctx, vVibrance[look - 1], &on);
    return on;
}

void onFilterStage(ModContext*, const GfxStageContext*, void*) {
    const WGPUTextureView depth = sceneDepth;
    sceneDepth = nullptr;  // resolved views are only valid for one frame
    const int64_t look = getInt(vLook);
    if (look < 1 || look > kLookCount) return;
    const bool vibrance = vibranceOn(look);
    const bool hd = windHd(look);
    const bool filter = filterOn(look) && getInt(vKnob[look - 1][0]) > 0;
    const bool guard = filter || hd || (!indoors() && (flag(vAdjust) || lighting(look).cel > 0.f));
    if (!filter && !vibrance && !hd && !guard) return;
    const ConfigVarHandle* k = vKnob[look - 1];

    GfxResolveDesc rd = GFX_RESOLVE_DESC_INIT;
    GfxResolvedTargets t = GFX_RESOLVED_TARGETS_INIT;
    if (svc_gfx->resolve_pass(mod_ctx, &rd, &t) != MOD_OK || !t.color) return;

    FilterUniforms u{};
    std::memcpy(u.viewFromProj, sceneViewFromProj, sizeof(u.viewFromProj));
    u.mode = float(look);
    u.glare = guard ? glareLevel() : -1.f;
    if (hd) {  // Wind Waker HD: heavy soft bloom and a warm, rich grade
        u.strength = 1.f;
        u.bloom = 0.60f;
        u.color = 1.15f;
        u.contrast = 1.05f;
        u.warmth = 0.18f;
    } else if (filter) {
        u.strength = getInt(k[0]) / 100.f;
        u.bands = getInt(k[1]) / 100.f;
        u.outline = getInt(k[2]) / 100.f;
        u.bloom = getInt(k[3]) / 100.f;
        u.paint = getInt(k[4]) / 100.f;
        u.color = getInt(k[5]) / 100.f;
        u.contrast = getInt(k[6]) / 100.f;
        u.warmth = getInt(k[7]) / 100.f;
    } else {  // no filter: every filter effect stays neutral
        u.color = u.contrast = 1.f;
    }
    if (guard) {  // less bloom and contrast where the picture is already bright
        u.bloom *= 1.f - 0.8f * u.glare;
        if (u.contrast > 1.f) u.contrast = 1.f + (u.contrast - 1.f) * (1.f - 0.7f * u.glare);
    }
    // A little gentler in dark areas.
    u.vibrance = vibrance ? 0.7f + 0.3f * sceneBright : 0.f;
    u.hasDepth = depth ? 1.f : 0.f;

    GfxRange range{};
    if (svc_gfx->push_uniform(mod_ctx, &u, sizeof(u), &range) != MOD_OK) return;
    // Without saved depth the color view fills the slot; the shader then ignores it.
    const FilterPayload pl{t.color, depth ? depth : t.color, range.offset, range.size};
    svc_gfx->push_draw(mod_ctx, filterType, &pl, sizeof(pl));
}

// Depth as it was with only the level drawn (this frame only).
WGPUTextureView terrainDepth = nullptr;
GfxStageHookHandle terrainHook = 0;
void onTerrainStage(ModContext*, const GfxStageContext*, void*) {
    terrainDepth = nullptr;
    if (getInt(vLook) == 0 || !flag(vChars)) return;
    GfxResolveDesc rd = GFX_RESOLVE_DESC_INIT;
    rd.color = false;
    rd.depth = true;
    GfxResolvedTargets t = GFX_RESOLVED_TARGETS_INIT;
    if (svc_gfx->resolve_pass(mod_ctx, &rd, &t) == MOD_OK) terrainDepth = t.depth;
}

// Room lights for the interior shading, moved into view space.
void fillRoom(const CameraInfo& cam, CelUniforms& u) {
    const auto toView = [&cam](const cXyz& p, float* out) {
        for (int r = 0; r < 3; r++)
            out[r] = cam.view_from_world[r] * p.x + cam.view_from_world[4 + r] * p.y +
                     cam.view_from_world[8 + r] * p.z + cam.view_from_world[12 + r];
    };
    if (const fopAc_ac_c* link = dComIfGp_getPlayer(0)) toView(link->current.pos, u.link);
    std::vector<std::pair<float, const LIGHT_INFLUENCE*>> found;
    for (const LIGHT_INFLUENCE* light : g_env_light.pointlight) {
        if (!light || light->mPow <= 1.f) continue;
        float at[4];
        toView(light->mPosition, at);
        found.push_back({std::hypot(at[0], at[1], at[2]), light});
    }
    std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    for (size_t i = 0; i < found.size() && i < 8; i++) {
        const LIGHT_INFLUENCE* light = found[i].second;
        toView(light->mPosition, u.lightPos[i]);
        u.lightPos[i][3] = std::clamp(light->mPow * 1.6f, 250.f, 1600.f);
        u.lightCol[i][0] = std::clamp(light->mColor.r / 255.f, 0.f, 1.f);
        u.lightCol[i][1] = std::clamp(light->mColor.g / 255.f, 0.f, 1.f);
        u.lightCol[i][2] = std::clamp(light->mColor.b / 255.f, 0.f, 1.f);
    }
}

void onCelStage(ModContext*, const GfxStageContext* stage, void*) {
    const WGPUTextureView terrain = terrainDepth;
    terrainDepth = nullptr;
    const int64_t look = getInt(vLook);
    if (look < 1 || look > 5 || !stage || !stage->game_view) return;
    const Lighting lit = lighting(look);
    const float strength = lit.cel;
    const bool cel = strength > 0.f;
    if (!cel && !filterOn(look)) return;

    CameraInfo cam = CAMERA_INFO_INIT;
    if (svc_camera->get_camera(mod_ctx, stage->game_view, &cam) != MOD_OK) return;

    GfxResolveDesc rd = GFX_RESOLVE_DESC_INIT;
    rd.depth = true;
    rd.normal = 1;
    GfxResolvedTargets t = GFX_RESOLVED_TARGETS_INIT;
    if (svc_gfx->resolve_pass(mod_ctx, &rd, &t) != MOD_OK || !t.color || !t.depth || !t.normal)
        return;

    sceneDepth = t.depth;
    std::memcpy(sceneViewFromProj, cam.view_from_proj, sizeof(sceneViewFromProj));
    if (!cel) return;

    CelUniforms u{};
    std::memcpy(u.viewFromProj, cam.view_from_proj, sizeof(u.viewFromProj));
    // Indoors: a steady high light, so walls are not split by the time of day.
    const bool inside = indoors();
    const float az = (inside ? 45.f : lit.azimuth) * 0.0174532925f;
    const float el = (inside ? 70.f : look == 2 ? std::max(lit.height, 40.f) : lit.height) * 0.0174532925f;
    const float w[3] = {std::cos(el) * std::sin(az), std::sin(el), std::cos(el) * std::cos(az)};
    // Column-major view matrix: rotate the world-space sun and up vectors into view space.
    for (int r = 0; r < 3; r++) {
        u.sun[r] = cam.view_from_world[r] * w[0] + cam.view_from_world[4 + r] * w[1] +
                   cam.view_from_world[8 + r] * w[2];
        u.up[r] = cam.view_from_world[4 + r];
    }
    // Cel style, shadow depth and rim light for each look.
    static const float styles[5][3] = {
        {1, 0.65f, 0.f}, {2, 0.55f, 0.50f}, {3, 0.50f, 0.55f}, {6, 0.55f, 0.55f}, {4, 0.65f, 0.55f}};
    u.mode = windHd(look) ? 5.f : styles[look - 1][0];
    u.shadow = styles[look - 1][1];
    u.rim = styles[look - 1][2];
    u.strength = strength;
    u.hasMask = terrain ? 1.f : 0.f;
    u.actor = std::min(1.f, strength * 1.4f);
    if (look == 2) u.strength *= 0.55f;  // softer on rocks and ground
    if (inside) {  // faint bands on the walls; characters keep full cel shading
        u.strength *= 0.35f;
        u.shadow *= 0.5f;
        u.rim = 0.f;
        u.room[0] = flag(vChars) ? 1.f : 0.f;
        u.room[1] = look == 1 ? 1.f : 0.6f;
    }
    const float key[3] = {-0.45f, 0.55f, 0.70f};  // from over the camera's left shoulder
    const float len = std::hypot(key[0], key[1], key[2]);
    for (int i = 0; i < 3; i++) u.key[i] = key[i] / len;
    fillRoom(cam, u);

    GfxRange range{};
    if (svc_gfx->push_uniform(mod_ctx, &u, sizeof(u), &range) != MOD_OK) return;
    const CelPayload pl{t.color, t.depth, t.normal, terrain ? terrain : t.depth, range.offset, range.size};
    svc_gfx->push_draw(mod_ctx, celType, &pl, sizeof(pl));
}

// Drops a blob shadow when both its foot and the object above it are hidden behind the level.
HookAction beforeSimpleShadow(ModContext*, void* args, void*, void*) {
    if (getInt(vLook) == 0) return HOOK_CONTINUE;
    const cXyz* pos = mods::arg<cXyz*>(args, 1);
    const f32 ground = mods::arg<f32>(args, 2);
    const view_class* view = dComIfGd_getView();
    if (!pos || !view) return HOOK_CONTINUE;
    for (const f32 up : {20.f, 70.f}) {
        cXyz from = view->lookat.eye;
        cXyz to = *pos;
        to.y = std::max(pos->y, ground) + up;
        dBgS_LinChk line;
        line.Set(&from, &to, nullptr);
        if (!dComIfG_Bgsp().LineCross(&line)) return HOOK_CONTINUE;  // in sight
    }
    return HOOK_SKIP_ORIGINAL;
}

ModResult addVar(const char* name, int64_t def, ConfigVarHandle* out) {
    ConfigVarDesc desc = CONFIG_VAR_DESC_INIT;
    desc.name = name;
    desc.type = CONFIG_VAR_INT;
    desc.default_int = def;
    return svc_config->register_var(mod_ctx, &desc, out);
}

void addNumber(UiElementHandle pane, const char* label, ConfigVarHandle var,
    int64_t min, int64_t max, int64_t step, const char* suffix) {
    UiControlDesc c = UI_CONTROL_DESC_INIT;
    c.kind = UI_CONTROL_NUMBER;
    c.label = label;
    c.binding = UI_BINDING_CONFIG_VAR;
    c.config_var = var;
    c.min = min; c.max = max; c.step = step;
    c.suffix = suffix;
    svc_ui->pane_add_control(mod_ctx, pane, &c, nullptr);
}


ModResult addSwitch(const char* name, bool def, ConfigVarHandle* out) {
    ConfigVarDesc desc = CONFIG_VAR_DESC_INIT;
    desc.name = name;
    desc.type = CONFIG_VAR_BOOL;
    desc.default_bool = def;
    return svc_config->register_var(mod_ctx, &desc, out);
}

void addButton(UiElementHandle pane, const char* label, UiPressedFn fn) {
    UiControlDesc c = UI_CONTROL_DESC_INIT;
    c.kind = UI_CONTROL_BUTTON;
    c.label = label;
    c.on_pressed = fn;
    svc_ui->pane_add_control(mod_ctx, pane, &c, nullptr);
}

void addDropdown(UiElementHandle pane, const char* label, ConfigVarHandle var,
    const char* const* options, int count) {
    UiControlDesc c = UI_CONTROL_DESC_INIT;
    c.kind = UI_CONTROL_DROPDOWN;
    c.label = label;
    c.binding = UI_BINDING_CONFIG_VAR;
    c.config_var = var;
    c.options = options;
    c.option_count = count;
    svc_ui->pane_add_control(mod_ctx, pane, &c, nullptr);
}


#include "storm.inc"

// Volumetric fog. Its preset follows the current look.
namespace fog {
ConfigVarHandle enabled, amount;
// Player adjustments on top of the look's preset. The first six are percentages of the preset.
ConfigVarHandle height, drift, shafts, glow, sky, tint, level, parting, mist, size;
struct Setting { const char* key; const char* label; ConfigVarHandle* var; int64_t def, min, max, step; const char* suffix; };
const Setting kSettings[] = {
    {"fogHeight", "Fog height", &height, 100, 25, 300, 25, "%"},
    {"fogLevel", "Raise or lower fog", &level, 0, -1000, 1000, 100, ""},
    {"fogDrift", "Drifting motion", &drift, 100, 0, 200, 10, "%"},
    {"fogShafts", "Light shafts", &shafts, 100, 0, 200, 10, "%"},
    {"fogGlow", "Sun and moon glow", &glow, 100, 0, 200, 10, "%"},
    {"fogSky", "Fog over the sky", &sky, 100, 0, 200, 10, "%"},
    {"fogTint", "Color tint", &tint, 100, 0, 200, 10, "%"},
    {"fogParting", "Parting around characters", &parting, 90, 0, 100, 10, "%"},
    {"fogMist", "Mist around characters", &mist, 60, 0, 100, 10, "%"},
    {"fogSize", "Character effect size", &size, 100, 50, 200, 10, "%"},
};
enum { kDensity, kHeight, kFloor, kDrift, kShafts, kGlow, kSky, kTint, kPart, kMist, kSize };
struct Preset {
    int64_t values[8];  // density, height, floor, drift, shafts, glow, sky, tint
    float color[3];
    float bands, speed, maxOpacity, clearRadius;
};
const char* const kPresetNames[] = {"Original", "OoT Remake", "OoT (N64)", "Majora's Mask",
    "The Wind Waker", "Twilight Realm", "Skyward Sword", "Breath of the Wild"};
constexpr int kPresetCount = 8;
constexpr int kDefaultPreset = 1;
const Preset kPresets[kPresetCount] = {
    {{100, 1200, -400, 60, 60, 40, 35, 0}, {1.0f, 1.0f, 1.0f}, 0, 1.0f, 0.85f, 250},
    {{110, 1200, -400, 60, 90, 60, 35, 45}, {0.72f, 0.80f, 0.66f}, 0, 1.0f, 0.85f, 250},
    {{180, 3000, -400, 0, 0, 0, 80, 60}, {0.62f, 0.66f, 0.70f}, 0, 0.0f, 0.95f, 900},
    {{220, 1600, -300, 80, 30, 20, 70, 75}, {0.42f, 0.34f, 0.52f}, 0, 0.6f, 0.92f, 300},
    {{90, 2400, -600, 20, 40, 30, 20, 80}, {0.74f, 0.91f, 0.98f}, 4, 1.6f, 0.75f, 1800},
    {{170, 1800, -400, 90, 70, 80, 60, 80}, {0.93f, 0.66f, 0.28f}, 0, 0.5f, 0.88f, 250},
    {{100, 2200, -500, 35, 50, 70, 45, 65}, {0.90f, 0.80f, 0.86f}, 0, 0.7f, 0.80f, 1200},
    {{60, 4000, -800, 25, 80, 50, 25, 55}, {0.60f, 0.76f, 0.95f}, 0, 0.8f, 0.80f, 1500},
};

// Mirror of the WGSL Uniforms struct.
struct Uniforms {
    float world_from_proj[16];
    float proj_from_world[16];
    float eye[4];
    float sun_dir[4];
    float sun_color[4];
    float fog[4];
    float extra[4];
    float tint[4];
    float style[4];
    float react[4];
    float actors[16][4];
    float trails[16][4];
};
static_assert(sizeof(Uniforms) == 768);

struct Payload {
    WGPUTextureView depth;
    WGPUTextureView color;
    GfxRange uniforms;
};
static_assert(sizeof(Payload) <= GFX_INLINE_DRAW_PAYLOAD_SIZE);

using TimeFn = int (*)();
TimeFn g_hour = nullptr;
TimeFn g_minute = nullptr;

GfxDrawTypeHandle g_drawType = 0;
GfxStageHookHandle g_stageHook = 0;
ResourceBuffer g_shader = RESOURCE_BUFFER_INIT;
WGPURenderPipeline g_pipeline = nullptr;
WGPUBindGroupLayout g_layout = nullptr;
uint64_t g_layoutKey = 0;
float value(int index);
int preset_index();
float g_floorHeight = 0.0f;
bool g_haveFloor = false;

struct Found {
    fpc_ProcID id;
    cXyz pos;
    float radius, distance;
};
struct Search {
    std::vector<Found> found;
    const float* eye;
    bool npc, link, enemy;
    float scale;
};

int visit_actor(void* pointer, void* data) {
    auto* actor = static_cast<fopAc_ac_c*>(pointer);
    auto& search = *static_cast<Search*>(data);
    float radius = 0.0f;
    if (fopAcM_GetProfName(actor) == fpcNm_ALINK_e) {
        radius = search.link ? 170.0f : 0.0f;
    } else if (fopAcM_GetGroup(actor) == fopAc_NPC_e) {
        radius = search.npc ? 190.0f : 0.0f;
    } else if (fopAcM_GetGroup(actor) == fopAc_ENEMY_e) {
        radius = search.enemy ? 210.0f : 0.0f;
    }
    if (radius > 0.0f) {
        const cXyz& p = actor->current.pos;
        const float dx = p.x - search.eye[0], dy = p.y - search.eye[1], dz = p.z - search.eye[2];
        const float distance = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (distance < 5000.0f) {
            search.found.push_back(
                {fopAcM_GetID(actor), p, radius * search.scale, distance});
        }
    }
    return 1;  // keep iterating
}

std::unordered_map<fpc_ProcID, cXyz> g_trails;

void fill_actors(Uniforms& u, const float* eye, float delta) {
    Search search{{}, eye, true, true, true,
        value(kSize) / 100.0f};
    fopAcIt_Executor(visit_actor, &search);
    std::sort(search.found.begin(), search.found.end(),
        [](const Found& a, const Found& b) { return a.distance < b.distance; });
    if (search.found.size() > 16) {
        search.found.resize(16);
    }

    std::unordered_map<fpc_ProcID, cXyz> next;
    const float follow = 1.0f - std::exp(-delta * 4.0f);
    int count = 0;
    for (const Found& f : search.found) {
        cXyz trail = f.pos;
        if (auto it = g_trails.find(f.id); it != g_trails.end()) {
            const cXyz& old = it->second;
            const float dx = f.pos.x - old.x, dy = f.pos.y - old.y, dz = f.pos.z - old.z;
            if (dx * dx + dy * dy + dz * dz < 600.0f * 600.0f) {
                trail.x = old.x + dx * follow;
                trail.y = old.y + dy * follow;
                trail.z = old.z + dz * follow;
            }
        }
        next[f.id] = trail;
        const float actor[4] = {f.pos.x, f.pos.y, f.pos.z, f.radius};
        const float behind[4] = {trail.x, trail.y, trail.z, 0.0f};
        std::memcpy(u.actors[count], actor, sizeof(actor));
        std::memcpy(u.trails[count], behind, sizeof(behind));
        ++count;
    }
    g_trails.swap(next);
    u.style[3] = static_cast<float>(count);
    u.react[0] = value(kPart) / 100.0f;
    u.react[1] = value(kMist) / 100.0f;
}

int preset_index() {
    // Off, Wind Waker, Breath of the Wild, Skyward Sword, OoT 3D, Majora's Mask
    static const int byLook[6] = {0, 4, 7, 6, 1, 3};
    return byLook[std::clamp<int64_t>(getInt(vLook), 0, 5)];
}
float value(int index) {
    if (index == kPart) return float(getInt(parting));
    if (index == kMist) return float(getInt(mist));
    if (index == kSize) return float(getInt(size));
    float v = float(kPresets[preset_index()].values[index]);
    switch (index) {
    case kDensity: v *= getInt(amount) / 100.f * (indoors() ? 0.4f : 1.f); break;
    case kHeight: v *= getInt(height) / 100.f; break;
    case kFloor: v += float(getInt(level)); break;
    case kDrift: v *= getInt(drift) / 100.f; break;
    case kShafts: v *= getInt(shafts) / 100.f; break;
    case kGlow: v *= getInt(glow) / 100.f; break;
    case kSky: v = std::min(100.f, v * getInt(sky) / 100.f); break;
    case kTint: v = std::min(100.f, v * getInt(tint) / 100.f); break;
    }
    return v;
}

void release_pipeline() {
    if (g_layout != nullptr) {
        wgpuBindGroupLayoutRelease(g_layout);
        g_layout = nullptr;
    }
    if (g_pipeline != nullptr) {
        wgpuRenderPipelineRelease(g_pipeline);
        g_pipeline = nullptr;
    }
    g_layoutKey = 0;
}

bool ensure_pipeline(WGPUDevice device, const GfxRenderTargetLayout& target) {
    if (g_pipeline != nullptr && g_layoutKey == target.key) {
        return true;
    }
    release_pipeline();

    WGPUShaderSourceWGSL wgsl = WGPU_SHADER_SOURCE_WGSL_INIT;
    wgsl.code = {static_cast<const char*>(g_shader.data), g_shader.size};
    WGPUShaderModuleDescriptor moduleDesc = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
    moduleDesc.nextInChain = &wgsl.chain;
    WGPUShaderModule module = wgpuDeviceCreateShaderModule(device, &moduleDesc);
    if (module == nullptr) {
        return false;
    }

    WGPUBlendState blend{
        .color = {.operation = WGPUBlendOperation_Add,
            .srcFactor = WGPUBlendFactor_One,
            .dstFactor = WGPUBlendFactor_SrcAlpha},
        .alpha = {.operation = WGPUBlendOperation_Add,
            .srcFactor = WGPUBlendFactor_Zero,
            .dstFactor = WGPUBlendFactor_One},
    };
    WGPUColorTargetState targets[GFX_MAX_COLOR_ATTACHMENTS];
    const uint32_t count =
        gfx_init_color_target_states(&target, targets, &blend, WGPUColorWriteMask_All);
    WGPUFragmentState fragment = WGPU_FRAGMENT_STATE_INIT;
    fragment.module = module;
    fragment.entryPoint = {"fs_main", WGPU_STRLEN};
    fragment.targetCount = count;
    fragment.targets = targets;
    WGPUDepthStencilState depthStencil = WGPU_DEPTH_STENCIL_STATE_INIT;
    depthStencil.format = target.depth_stencil_format;
    depthStencil.depthWriteEnabled = WGPUOptionalBool_False;
    depthStencil.depthCompare = WGPUCompareFunction_Always;

    WGPURenderPipelineDescriptor desc = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
    desc.label = {"volumetric fog", WGPU_STRLEN};
    desc.vertex.module = module;
    desc.vertex.entryPoint = {"vs_main", WGPU_STRLEN};
    desc.primitive.topology = WGPUPrimitiveTopology_TriangleList;
    desc.depthStencil = &depthStencil;
    desc.multisample.count = target.sample_count;
    desc.fragment = &fragment;
    g_pipeline = wgpuDeviceCreateRenderPipeline(device, &desc);
    wgpuShaderModuleRelease(module);
    if (g_pipeline == nullptr) {
        return false;
    }
    g_layout = wgpuRenderPipelineGetBindGroupLayout(g_pipeline, 0);
    g_layoutKey = target.key;
    return g_layout != nullptr;
}

// Render worker thread.
void on_draw(ModContext*, const GfxDrawContext* ctx, const void* data, size_t size, void*) {
    if (size != sizeof(Payload) || !ensure_pipeline(ctx->device, ctx->layout)) {
        return;
    }
    Payload payload;
    std::memcpy(&payload, data, sizeof(payload));

    WGPUBindGroupEntry entries[3] = {
        WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT};
    entries[0].binding = 0;
    entries[0].textureView = payload.depth;
    entries[1].binding = 1;
    entries[1].textureView = payload.color;
    entries[2].binding = 2;
    entries[2].buffer = ctx->uniform_buffer;
    entries[2].offset = payload.uniforms.offset;
    entries[2].size = payload.uniforms.size;
    WGPUBindGroupDescriptor desc = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    desc.layout = g_layout;
    desc.entryCount = 3;
    desc.entries = entries;
    WGPUBindGroup group = wgpuDeviceCreateBindGroup(ctx->device, &desc);
    if (group == nullptr) {
        return;
    }
    wgpuRenderPassEncoderSetPipeline(ctx->pass, g_pipeline);
    wgpuRenderPassEncoderSetBindGroup(ctx->pass, 0, group, 0, nullptr);
    wgpuRenderPassEncoderDraw(ctx->pass, 3, 1, 0, 0);
    wgpuBindGroupRelease(group);
}

// Same sun path the game uses; the moon takes over when the sun is below the horizon.
void sun_direction(float daytime, float out[3]) {
    auto percent = [](float max, float min, float v) {
        return std::min(1.0f - (max - v) / (max - min), 1.0f);
    };
    float angle;
    if (daytime >= 90.0f && daytime <= 270.0f) {
        angle = percent(270.0f, 90.0f, daytime) * 150.0f + 105.0f;
    } else {
        const float wrapped = daytime < 90.0f ? daytime + 360.0f : daytime;
        angle = std::fmod(percent(450.0f, 270.0f, wrapped) * 210.0f + 255.0f, 360.0f);
    }
    const float radians = angle * 3.14159265f / 180.0f;
    const float x = std::sin(radians) * 80000.0f;
    const float y = -std::cos(radians) * 80000.0f;
    const float z = std::cos(radians) * -48000.0f;
    const float length = std::sqrt(x * x + y * y + z * z);
    out[0] = x / length;
    out[1] = y / length;
    out[2] = z / length;
}

void fill_light(Uniforms& u) {
    u.sun_dir[1] = 1.0f;
    if (g_hour == nullptr || g_minute == nullptr) {
        return;  // no time of day available: plain fog, no shafts or glow
    }
    // The game's clock runs 0..360 over 24 hours.
    const float daytime = std::fmod(static_cast<float>(g_hour() * 60 + g_minute()) / 4.0f, 360.0f);
    float dir[3];
    sun_direction(daytime, dir);
    bool moon = false;
    if (dir[1] <= 0.0f) {
        sun_direction(std::fmod(daytime + 180.0f, 360.0f), dir);
        moon = true;
    }
    const float fade = std::clamp((dir[1] - 0.02f) / 0.18f, 0.0f, 1.0f);
    const float warm = std::clamp(1.0f - dir[1] * 1.8f, 0.0f, 1.0f);
    std::memcpy(u.sun_dir, dir, sizeof(dir));
    u.sun_dir[3] = value(kShafts) / 100.0f * fade * (moon ? 0.35f : 1.0f) * 0.6f;
    u.sun_color[0] = moon ? 0.35f : 1.0f;
    u.sun_color[1] = moon ? 0.45f : 0.90f - 0.30f * warm;
    u.sun_color[2] = moon ? 0.70f : 0.70f - 0.40f * warm;
    u.sun_color[3] = value(kGlow) / 100.0f * fade * (moon ? 0.3f : 1.0f);
}

void on_after_opaque(ModContext*, const GfxStageContext* stage, void*) {
    if (!flag(enabled) || getInt(vLook) == 0 || stage->game_view == nullptr) {
        return;
    }
    CameraInfo camera = CAMERA_INFO_INIT;
    if (svc_camera->get_camera(mod_ctx, stage->game_view, &camera) != MOD_OK) {
        return;
    }

    GfxResolveDesc resolve = GFX_RESOLVE_DESC_INIT;
    resolve.color = true;
    resolve.depth = true;
    GfxResolvedTargets targets = GFX_RESOLVED_TARGETS_INIT;
    if (svc_gfx->resolve_pass(mod_ctx, &resolve, &targets) != MOD_OK || targets.depth == nullptr ||
        targets.color == nullptr)
    {
        return;
    }

    // Ease the fog floor after the camera so it doesn't bob; snap on area changes.
    const float wanted = camera.eye[1] + value(kFloor);
    if (!g_haveFloor || std::fabs(wanted - g_floorHeight) > 3000.0f) {
        g_floorHeight = wanted;
        g_haveFloor = true;
    } else {
        g_floorHeight += (wanted - g_floorHeight) * 0.02f;
    }

    static const auto start = std::chrono::steady_clock::now();
    const float seconds =
        std::chrono::duration<float>(std::chrono::steady_clock::now() - start).count();

    Uniforms u{};
    std::memcpy(u.world_from_proj, camera.world_from_proj, sizeof(u.world_from_proj));
    std::memcpy(u.proj_from_world, camera.proj_from_world, sizeof(u.proj_from_world));
    std::memcpy(u.eye, camera.eye, sizeof(camera.eye));
    fill_light(u);
    if (indoors()) u.sun_dir[3] = u.sun_color[3] = 0.0f;
    u.fog[0] = value(kDensity) / 100.0f * 0.00007f;
    u.fog[1] = 1.0f / value(kHeight);
    u.fog[2] = g_floorHeight;
    u.fog[3] = 20000.0f;
    u.extra[0] = std::fmod(seconds, 3600.0f);
    u.extra[1] = value(kDrift) / 100.0f;
    u.extra[2] = 250.0f;
    u.extra[3] = value(kSky) / 100.0f;

    const Preset& preset = kPresets[preset_index()];
    std::memcpy(u.tint, preset.color, sizeof(preset.color));
    u.tint[3] = value(kTint) / 100.0f;
    u.style[0] = preset.bands;
    u.style[1] = preset.speed;
    u.style[2] = preset.maxOpacity;
    u.extra[2] = preset.clearRadius;
    static float previous = 0.0f;
    const float delta = std::clamp(seconds - previous, 0.0f, 0.1f);
    previous = seconds;
    fill_actors(u, camera.eye, delta);

    Payload payload{targets.depth, targets.color, {}};
    if (svc_gfx->push_uniform(mod_ctx, &u, sizeof(u), &payload.uniforms) != MOD_OK) {
        return;
    }
    svc_gfx->push_draw(mod_ctx, g_drawType, &payload, sizeof(payload));
}

TimeFn resolve_time(const char* name) {
    void* address = nullptr;
    if (svc_hook->resolve(mod_ctx, name, &address, nullptr) != MOD_OK) {
        svc_log->error(mod_ctx, "volumetric fog: clock not found, light shafts disabled");
        return nullptr;
    }
    return reinterpret_cast<TimeFn>(address);
}


bool init() {
    ConfigVarDesc on = CONFIG_VAR_DESC_INIT;
    on.name = "volumetricFog";
    on.type = CONFIG_VAR_BOOL;
    on.default_bool = false;
    if (svc_config->register_var(mod_ctx, &on, &enabled) != MOD_OK ||
        addVar("fogAmount", 100, &amount) != MOD_OK ||
        svc_resource->load(mod_ctx, "fog.wgsl", &g_shader) != MOD_OK || !g_shader.data)
        return false;
    for (const Setting& setting : kSettings)
        if (addVar(setting.key, setting.def, setting.var) != MOD_OK) return false;
    g_hour = resolve_time("dKy_getdaytime_hour");
    g_minute = resolve_time("dKy_getdaytime_minute");
    GfxDrawTypeDesc draw = GFX_DRAW_TYPE_DESC_INIT;
    draw.label = "volumetric fog";
    draw.draw = on_draw;
    GfxStageHookDesc stage = GFX_STAGE_HOOK_DESC_INIT;
    stage.callback = on_after_opaque;
    return svc_gfx->register_draw_type(mod_ctx, &draw, &g_drawType) == MOD_OK &&
           svc_gfx->register_stage_hook(mod_ctx, GFX_STAGE_SCENE_AFTER_OPAQUE, &stage, &g_stageHook) == MOD_OK;
}
void shutdown() {
    if (g_stageHook) svc_gfx->unregister_stage_hook(mod_ctx, g_stageHook);
    if (g_drawType) svc_gfx->unregister_draw_type(mod_ctx, g_drawType);
    release_pipeline();
    svc_resource->free(mod_ctx, &g_shader);
    g_drawType = g_stageHook = 0;
    g_haveFloor = false;
    g_trails.clear();
}
}  // namespace fog

// Each tab is styled like that game's menus. The classes are set on the tab's two panes.
#define HOT(p, sel) p " " sel ":not(:disabled):hover, " p " " sel ":not(:disabled):focus-visible"

const char* const kMenuCss =
    // Wind Waker: leaf-green panels and orange action buttons.
    "window content pane.ww { decorator: vertical-gradient(#b4d85a #7aa82c);"
    " background-color: #98c044; color: #fffff0; }"
    "pane.ww section-heading { color: #ffe828; opacity: 1; font-effect: outline(2dp #241400); }"
    "window pane.ww button, window pane.ww select-button { border-radius: 2dp; border-width: 3dp;"
    " border-color: #55781a; background-color: #6c9a24; color: #fffff0; opacity: 1;"
    " font-effect: outline(1dp #243808); }"
    "window pane.ww button { decorator: vertical-gradient(#ffc61e #f58a00); border-color: #5a2400; }"
    HOT("window pane.ww", "button") ", " HOT("window pane.ww", "select-button")
    " { border-color: #ffffff; box-shadow: #ffe828 0 0 8dp 2dp; }"

    // Breath of the Wild: black panels, thin white type, square buttons with a lit frame.
    "window content pane.botw { background-color: rgba(8, 10, 9, 88%); color: #f4f2e8; }"
    "window pane.botw button, window pane.botw select-button { border-radius: 0; border-width: 1dp;"
    " border-color: rgba(255, 255, 255, 18%); background-color: rgba(0, 0, 0, 80%);"
    " color: #f4f2e8; opacity: 1; box-shadow: none; }"
    "pane.botw select-button key { text-transform: none; }"
    HOT("window pane.botw", "button") ", " HOT("window pane.botw", "select-button")
    " { border-color: #fffbe8; box-shadow: rgba(255, 244, 190, 75%) 0 0 9dp 2dp; }"

    // Ocarina of Time 3D pause screen: carved brown panel, gold frame, parchment slots, blue cursor.
    "window content pane.oot { decorator: vertical-gradient(#5a4128 #261a0e);"
    " background-color: #3c2b19; color: #f8ecc8;"
    " border-top-width: 7dp; border-top-color: #c79a3c;"
    " border-bottom-width: 7dp; border-bottom-color: #c79a3c; }"
    "pane.oot section-heading { color: #ffd75a; opacity: 1; font-effect: outline(2dp #2a1602); }"
    "window pane.oot button, window pane.oot select-button { border-radius: 6dp; border-width: 3dp;"
    " border-color: #9a7430; background-color: #cdb57c; opacity: 1; color: #2e1c06;"
    " decorator: vertical-gradient(#efdfae #b99a5c); }"
    "pane.oot select-button key { text-transform: none; }"
    HOT("window pane.oot", "button") ", " HOT("window pane.oot", "select-button")
    " { border-color: #7fd8ff; box-shadow: #38a8ff 0 0 10dp 2dp; }"

    // Majora's Mask 3D pause screen: midnight purple, gold trim, violet slots, green-gold cursor.
    "window content pane.mm { decorator: vertical-gradient(#3d2262 #120a24);"
    " background-color: #28164a; color: #efe4ff;"
    " border-top-width: 7dp; border-top-color: #b8913e;"
    " border-bottom-width: 7dp; border-bottom-color: #b8913e; }"
    "pane.mm section-heading { color: #ffcf4a; opacity: 1; font-effect: outline(2dp #1c0630); }"
    "window pane.mm button, window pane.mm select-button { border-radius: 4dp; border-width: 3dp;"
    " border-color: #a8833a; background-color: #54367e; opacity: 1; color: #ffffff;"
    " decorator: vertical-gradient(#6a48a0 #38205c); font-effect: outline(1dp #180830); }"
    "pane.mm select-button key { text-transform: none; }"
    HOT("window pane.mm", "button") ", " HOT("window pane.mm", "select-button")
    " { border-color: #f4ff8a; box-shadow: #c8e838 0 0 10dp 2dp; }"

    // Skyward Sword gear screen: teal trim, gold disc, lavender slots, cream plaques.
    "window content pane.ss { background-color: #4a4638; color: #fff8dc;"
    " border-top-width: 8dp; border-top-color: #6fb8ad;"
    " border-bottom-width: 4dp; border-bottom-color: #c9b66a;"
    " decorator: radial-gradient(circle at center, #8a7a4c, #55503c 60%, #343a3a); }"
    "pane.ss section-heading { color: #fff0a8; opacity: 1; font-effect: outline(2dp #4a3812); }"
    "window pane.ss button, window pane.ss select-button { border-radius: 10dp; border-width: 3dp;"
    " border-color: #e8e4f4; opacity: 1; color: #ffffff; background-color: #948ab8;"
    " decorator: vertical-gradient(#a9a0cc #7c719f); box-shadow: rgba(0, 0, 0, 45%) 0 3dp 4dp 0;"
    " font-effect: outline(1dp #383058); }"
    "window pane.ss button { border-radius: 20dp; border-color: #8f7a35; background-color: #d9c682;"
    " decorator: vertical-gradient(#f3e8b4 #c3ab62); color: #4a3608; font-effect: none; }"
    "pane.ss select-button key { text-transform: none; }"
    HOT("window pane.ss", "button") ", " HOT("window pane.ss", "select-button")
    " { border-color: #ffffff; box-shadow: #fff2a0 0 0 10dp 2dp; }";


const char* const kNames[] = {"Off", "Wind Waker", "Breath of the Wild", "Skyward Sword",
    "Ocarina of Time 3D", "Majora's Mask 3D"};

void use(int64_t look) {
    static const int cel[6] = {0, 100, 85, 80, 60, 70};
    svc_config->set_int(mod_ctx, vLook, look);
    svc_config->set_int(mod_ctx, vCel, cel[look]);
    for (auto v : {vSun, vShadow, vAir}) svc_config->set_int(mod_ctx, v, 100);
}
void useWind(ModContext*, void*) { use(1); }
void useBreath(ModContext*, void*) { use(2); }
void useSkyward(ModContext*, void*) { use(3); }
void useOcarina(ModContext*, void*) {
    use(4);
    for (auto v : {vSky[3], vVibrance[3], vFilterOn[3]}) svc_config->set_bool(mod_ctx, v, true);
}
void useMajora(ModContext*, void*) { use(5); }
void useOff(ModContext*, void*) { use(0); }

void addToggle(UiElementHandle pane, const char* label, ConfigVarHandle var) {
    UiControlDesc c = UI_CONTROL_DESC_INIT;
    c.kind = UI_CONTROL_TOGGLE;
    c.label = label;
    c.binding = UI_BINDING_CONFIG_VAR;
    c.config_var = var;
    svc_ui->pane_add_control(mod_ctx, pane, &c, nullptr);
}

void resetFilter(ModContext*, void* data) {
    const int i = int(reinterpret_cast<intptr_t>(data));
    for (int k = 0; k < kKnobs; k++) svc_config->set_int(mod_ctx, vKnob[i][k], kFilterDefault[i][k]);
}

// The "Filters" section of a look's tab.
void addFilters(UiElementHandle pane, int i, const char* title) {
    svc_ui->pane_add_section(mod_ctx, pane, title);
    addToggle(pane, "Filters", vFilterOn[i]);
    for (int k = 0; k < kKnobs; k++)
        addNumber(pane, kKnob[k].label, vKnob[i][k], kKnob[k].min, kKnob[k].max, 5, "%");
    UiControlDesc c = UI_CONTROL_DESC_INIT;
    c.kind = UI_CONTROL_BUTTON;
    c.label = "Reset filter sliders";
    c.on_pressed = resetFilter;
    c.user_data = reinterpret_cast<void*>(intptr_t(i));
    svc_ui->pane_add_control(mod_ctx, pane, &c, nullptr);
}

// General tab: one switch that follows whichever look is applied.
void getCurrentFilter(ModContext*, void*, UiControlValue* value) {
    value->bool_value = filterOn(getInt(vLook));
}
void setCurrentFilter(ModContext*, void*, const UiControlValue* value) {
    const int64_t look = getInt(vLook);
    if (look >= 1 && look <= kLookCount)
        svc_config->set_bool(mod_ctx, vFilterOn[look - 1], value->bool_value);
}
bool noLook(ModContext*, void*) { return getInt(vLook) == 0; }

void addSliders(UiElementHandle pane) {
    addNumber(pane, "Cel shading", vCel, 0, 100, 5, "%");
    addNumber(pane, "Sun direction", vSunAngle, 0, 345, 15, " deg");
    addNumber(pane, "Sun height", vSunHeight, 10, 80, 5, " deg");
    addNumber(pane, "Sunlight", vSun, 0, 200, 10, "%");
    addNumber(pane, "Shadow color", vShadow, 0, 200, 10, "%");
    addNumber(pane, "Haze", vAir, 0, 200, 10, "%");
}
ModResult buildPanel(ModContext*, UiElementHandle panel, void*, ModError*) {
    addDropdown(panel, "Look", vLook, kNames, 6);
    addSliders(panel);
    return MOD_OK;
}

void theme(UiElementHandle left, UiElementHandle right, const char* name, const char* help) {
    if (flag(vThemed)) {
        svc_ui->elem_set_class(mod_ctx, left, name, true);
        svc_ui->elem_set_class(mod_ctx, right, name, true);
    }
    svc_ui->pane_add_text(mod_ctx, right, help, nullptr);
}

void note(UiElementHandle pane, const char* text) { svc_ui->pane_add_text(mod_ctx, pane, text, nullptr); }
void section(UiElementHandle pane, const char* title) { svc_ui->pane_add_section(mod_ctx, pane, title); }

ModResult groupWeather(ModContext*, UiElementHandle pane, void*, ModError*) {
    section(pane, "Weather");
    static const char* const kWeather[4] = {"Off", "Rain", "Storm", "Dynamic"};
    addDropdown(pane, "Weather", vWeather, kWeather, 4);
    addToggle(pane, "Thunder sounds", vThunder);
    note(pane, "Outdoor rain and storms in the style of the current look. Needs a look applied. "
        "Thunder follows the lightning in storms.");
    return MOD_OK;
}

bool fogOff(ModContext*, void*) { return !flag(fog::enabled) || getInt(vLook) == 0; }
void resetFog(ModContext*, void*) {
    svc_config->set_int(mod_ctx, fog::amount, 100);
    for (const fog::Setting& setting : fog::kSettings) svc_config->set_int(mod_ctx, *setting.var, setting.def);
}
void addFogNumber(UiElementHandle pane, const char* label, ConfigVarHandle var,
    int64_t min, int64_t max, int64_t step, const char* suffix) {
    UiControlDesc c = UI_CONTROL_DESC_INIT;
    c.kind = UI_CONTROL_NUMBER;
    c.label = label;
    c.binding = UI_BINDING_CONFIG_VAR;
    c.config_var = var;
    c.min = min; c.max = max; c.step = step;
    c.suffix = suffix;
    c.is_disabled = fogOff;
    svc_ui->pane_add_control(mod_ctx, pane, &c, nullptr);
}
ModResult groupFog(ModContext*, UiElementHandle pane, void*, ModError*) {
    section(pane, "Volumetric fog");
    addToggle(pane, "Volumetric fog", fog::enabled);
    addFogNumber(pane, "Fog amount", fog::amount, 25, 200, 25, "%");
    for (const fog::Setting& setting : fog::kSettings)
        addFogNumber(pane, setting.label, *setting.var, setting.min, setting.max, setting.step, setting.suffix);
    addButton(pane, "Reset fog settings", resetFog);
    note(pane, "The fog's color and shape follow the current look, and these settings adjust it. "
        "Needs a look applied. Light shafts and glow are not used indoors.");
    return MOD_OK;
}

ModResult groupLighting(ModContext*, UiElementHandle pane, void*, ModError*) {
    section(pane, "Lighting");
    addToggle(pane, "Automatic lighting adjustment", vAdjust);
    addNumber(pane, "Relighting strength", vRelight, 0, 100, 5, "%");
    addToggle(pane, "Automatic lighting", vAuto);
    addNumber(pane, "Sunlight", vSun, 0, 200, 10, "%");
    addNumber(pane, "Shadow color", vShadow, 0, 200, 10, "%");
    addNumber(pane, "Haze", vAir, 0, 200, 10, "%");
    addNumber(pane, "Sun direction", vSunAngle, 0, 345, 15, " deg");
    addNumber(pane, "Sun height", vSunHeight, 10, 80, 5, " deg");
    note(pane, "Automatic lighting adjustment lets the look relight the game. Turn it off to keep "
        "the original lighting. Automatic lighting replaces the sliders while on.");
    return MOD_OK;
}

ModResult groupShading(ModContext*, UiElementHandle pane, void*, ModError*) {
    section(pane, "Cel shading");
    addNumber(pane, "Cel shading", vCel, 0, 100, 5, "%");
    addToggle(pane, "Automatic shading", vAutoShade);
    addToggle(pane, "Character and room shading", vChars);
    note(pane, "Automatic shading replaces the slider while on.");
    return MOD_OK;
}

ModResult groupSky(ModContext*, UiElementHandle pane, void*, ModError*) {
    section(pane, "Sky and filters");
    addToggle(pane, "Automatic skybox color change", vSkyMatch);
    UiControlDesc c = UI_CONTROL_DESC_INIT;
    c.kind = UI_CONTROL_TOGGLE;
    c.label = "Filters (current look)";
    c.get = getCurrentFilter;
    c.set = setCurrentFilter;
    c.is_disabled = noLook;
    svc_ui->pane_add_control(mod_ctx, pane, &c, nullptr);
    note(pane, "Skybox color change follows the game's sky colors and keeps Hyrule Castle's own "
        "skies. Each look's own tab has its animated sky, vibrance and filter sliders.");
    return MOD_OK;
}

ModResult groupMenu(ModContext*, UiElementHandle pane, void*, ModError*) {
    section(pane, "Menu");
    addToggle(pane, "Game themed mod menu", vThemed);
    note(pane, "Gives each game's tab its pause screen style. Switch tabs to see the change.");
    return MOD_OK;
}

ModResult buildGeneral(ModContext*, UiWindowHandle, UiElementHandle left, UiElementHandle right,
    void*, ModError*) {
    section(left, "Look");
    addDropdown(left, "Look", vLook, kNames, 6);
    addButton(left, "Turn off", useOff);
    section(left, "Settings");
    const std::pair<const char*, UiGroupBuildFn> groups[] = {
        {"Weather", groupWeather}, {"Volumetric fog", groupFog}, {"Lighting", groupLighting},
        {"Cel shading", groupShading}, {"Sky and filters", groupSky}, {"Menu", groupMenu}};
    for (const auto& [label, build] : groups) {
        UiGroupDesc group = UI_GROUP_DESC_INIT;
        group.label = label;
        group.build = build;
        svc_ui->pane_add_group(mod_ctx, left, right, &group, nullptr);
    }
    return MOD_OK;
}
ModResult buildWind(ModContext*, UiWindowHandle, UiElementHandle left, UiElementHandle right,
    void*, ModError*) {
    theme(left, right, "ww", "Cool deep shadows, bright warm sun and clear air. Sky, filters and vibrance show while this look is applied.");
    svc_ui->pane_add_text(mod_ctx, right,
        "Wind Waker HD experience adds soft gradient shading, bloom, a warm grade and the HD-style "
        "sky. While on, it is used instead of this tab's filters.", nullptr);
    addButton(left, "Apply Wind Waker look", useWind);
    addToggle(left, "Wind Waker HD experience", vWindHd);
    addSliders(left);
    addToggle(left, "Automatic sky and clouds (Wind Waker)", vSky[0]);
    addToggle(left, "Automatic vibrance (Wind Waker)", vVibrance[0]);
    addFilters(left, 0, "Wind Waker filters");
    return MOD_OK;
}
ModResult buildBreath(ModContext*, UiWindowHandle, UiElementHandle left, UiElementHandle right,
    void*, ModError*) {
    theme(left, right, "botw", "Sky-blue shadows, warm sun and a deep blue distance. Sky, filters and vibrance show while this look is applied.");
    addButton(left, "Apply Breath of the Wild look", useBreath);
    addSliders(left);
    addToggle(left, "Automatic sky and clouds (Breath of the Wild)", vSky[1]);
    addToggle(left, "Automatic vibrance (Breath of the Wild)", vVibrance[1]);
    addFilters(left, 1, "Breath of the Wild filters");
    return MOD_OK;
}
ModResult buildSkyward(ModContext*, UiWindowHandle, UiElementHandle left, UiElementHandle right,
    void*, ModError*) {
    theme(left, right, "ss", "Soft violet shadows, gentle light and pale mint haze. Sky, filters and vibrance show while this look is applied.");
    addButton(left, "Apply Skyward Sword look", useSkyward);
    addSliders(left);
    addToggle(left, "Automatic sky and clouds (Skyward Sword)", vSky[2]);
    addToggle(left, "Automatic vibrance (Skyward Sword)", vVibrance[2]);
    addFilters(left, 2, "Skyward Sword filters");
    return MOD_OK;
}
ModResult buildOcarina(ModContext*, UiWindowHandle, UiElementHandle left, UiElementHandle right,
    void*, ModError*) {
    theme(left, right, "oot", "Golden sunlight, rich color, deep blue skies and crimson evenings. Apply also turns on this look's sky, vibrance and filters.");
    addButton(left, "Apply Ocarina of Time 3D look", useOcarina);
    addSliders(left);
    addToggle(left, "Automatic sky and clouds (Ocarina of Time 3D)", vSky[3]);
    addToggle(left, "Automatic vibrance (Ocarina of Time 3D)", vVibrance[3]);
    addFilters(left, 3, "Ocarina of Time 3D filters");
    return MOD_OK;
}
ModResult buildMajora(ModContext*, UiWindowHandle, UiElementHandle left, UiElementHandle right,
    void*, ModError*) {
    theme(left, right, "mm", "Dim blue shade, blue mist and a wheeling twilight sky. Sky, filters and vibrance show while this look is applied.");
    addButton(left, "Apply Majora's Mask 3D look", useMajora);
    addSliders(left);
    addToggle(left, "Automatic sky and clouds (Majora's Mask 3D)", vSky[4]);
    addToggle(left, "Automatic vibrance (Majora's Mask 3D)", vVibrance[4]);
    addFilters(left, 4, "Majora's Mask 3D filters");
    return MOD_OK;
}

// Opens straight into the tabbed menu.
void openWindow(ModContext*, void*) {
    UiTabDesc tabs[6] = {UI_TAB_DESC_INIT, UI_TAB_DESC_INIT, UI_TAB_DESC_INIT, UI_TAB_DESC_INIT, UI_TAB_DESC_INIT, UI_TAB_DESC_INIT};
    const char* const titles[6] = {"General", "Wind Waker", "Breath of the Wild",
        "Skyward Sword", "Ocarina of Time 3D", "Majora's Mask 3D"};
    const UiTabBuildFn builds[6] = {buildGeneral, buildWind, buildBreath, buildSkyward,
        buildOcarina, buildMajora};
    for (int i = 0; i < 6; i++) {
        tabs[i].title = titles[i];
        tabs[i].build = builds[i];
    }
    UiWindowDesc desc = UI_WINDOW_DESC_INIT;
    desc.tabs = tabs;
    desc.tab_count = 6;
    desc.rcss = kMenuCss;
    UiWindowHandle window = 0;
    svc_ui->window_push(mod_ctx, &desc, &window);
}


}  // namespace

extern "C" {

MOD_EXPORT ModResult mod_initialize(ModError* error) {
    if (addVar("look", 0, &vLook) != MOD_OK || addVar("sunlight", 100, &vSun) != MOD_OK ||
        addVar("shadowColor", 100, &vShadow) != MOD_OK || addVar("haze", 100, &vAir) != MOD_OK)
        return mods::set_error(error, MOD_ERROR, "could not register settings");
    if (addVar("celShading", 85, &vCel) != MOD_OK || addVar("sunAngle", 45, &vSunAngle) != MOD_OK ||
        addVar("sunHeight", 45, &vSunHeight) != MOD_OK)
        return mods::set_error(error, MOD_ERROR, "could not register settings");

    for (int i = 0; i < kLookCount; i++) {
        const std::string prefix = std::string(kFilterKey[i]) + "Filter";
        const std::string on = prefix + "On";
        ConfigVarDesc desc = CONFIG_VAR_DESC_INIT;
        desc.name = on.c_str();
        desc.type = CONFIG_VAR_BOOL;
        desc.default_bool = false;
        if (svc_config->register_var(mod_ctx, &desc, &vFilterOn[i]) != MOD_OK)
            return mods::set_error(error, MOD_ERROR, "could not register settings");
        for (int k = 0; k < kKnobs; k++) {
            const std::string name = prefix + kKnob[k].key;
            if (addVar(name.c_str(), kFilterDefault[i][k], &vKnob[i][k]) != MOD_OK)
                return mods::set_error(error, MOD_ERROR, "could not register settings");
        }
    }

    for (int i = 0; i < kLookCount; i++) {
        const std::string name = std::string(kFilterKey[i]) + "Vibrance";
        ConfigVarDesc desc = CONFIG_VAR_DESC_INIT;
        desc.name = name.c_str();
        desc.type = CONFIG_VAR_BOOL;
        desc.default_bool = false;
        if (svc_config->register_var(mod_ctx, &desc, &vVibrance[i]) != MOD_OK)
            return mods::set_error(error, MOD_ERROR, "could not register settings");
    }

    for (int i = 0; i < kLookCount; i++) {
        const std::string name = std::string(kFilterKey[i]) + "Sky";
        ConfigVarDesc desc = CONFIG_VAR_DESC_INIT;
        desc.name = name.c_str();
        desc.type = CONFIG_VAR_BOOL;
        desc.default_bool = false;
        if (svc_config->register_var(mod_ctx, &desc, &vSky[i]) != MOD_OK)
            return mods::set_error(error, MOD_ERROR, "could not register settings");
    }
    GfxDrawTypeDesc sd = GFX_DRAW_TYPE_DESC_INIT;
    sd.label = "hyrule overhaul sky";
    sd.draw = onSkyDraw;
    GfxStageHookDesc ss = GFX_STAGE_HOOK_DESC_INIT;
    ss.callback = onSkyStage;
    if (svc_gfx->register_draw_type(mod_ctx, &sd, &skyType) != MOD_OK ||
        svc_gfx->register_stage_hook(mod_ctx, GFX_STAGE_SCENE_BEGIN, &ss, &skyHook) != MOD_OK)
        return mods::set_error(error, MOD_ERROR, "could not hook the sky");
    skyWatched = mods::hook::add_post<SkyDraw>(afterSkyDraw) == MOD_OK;

    if (addSwitch("autoLighting", false, &vAuto) != MOD_OK ||
        addSwitch("autoShading", false, &vAutoShade) != MOD_OK ||
        addSwitch("lightingAdjust", true, &vAdjust) != MOD_OK ||
        addVar("relightStrength", 100, &vRelight) != MOD_OK ||
        addSwitch("skyColorMatch", true, &vSkyMatch) != MOD_OK ||
        addSwitch("themedMenu", false, &vThemed) != MOD_OK ||
        addSwitch("windWakerHd", false, &vWindHd) != MOD_OK)
        return mods::set_error(error, MOD_ERROR, "could not register settings");

    GfxDrawTypeDesc fd = GFX_DRAW_TYPE_DESC_INIT;
    fd.label = "hyrule overhaul filter";
    fd.draw = onFilterDraw;
    GfxStageHookDesc fs = GFX_STAGE_HOOK_DESC_INIT;
    fs.callback = onFilterStage;
    if (svc_gfx->register_draw_type(mod_ctx, &fd, &filterType) != MOD_OK ||
        svc_gfx->register_stage_hook(
            mod_ctx, GFX_STAGE_FRAME_BEFORE_HUD, &fs, &filterHook) != MOD_OK)
        return mods::set_error(error, MOD_ERROR, "could not hook the filters");

    GfxDrawTypeDesc cd = GFX_DRAW_TYPE_DESC_INIT;
    cd.label = "hyrule overhaul cel";
    cd.draw = onCelDraw;
    GfxStageHookDesc cs = GFX_STAGE_HOOK_DESC_INIT;
    cs.callback = onCelStage;
    if (svc_gfx->register_draw_type(mod_ctx, &cd, &celType) != MOD_OK ||
        svc_gfx->register_stage_hook(
            mod_ctx, GFX_STAGE_SCENE_AFTER_OPAQUE, &cs, &celHook) != MOD_OK)
        return mods::set_error(error, MOD_ERROR, "could not hook cel shading");
    if (mods::hook::add_pre<ApplyLight>(beforeLight) != MOD_OK ||
        mods::hook::add_post<ApplyLight>(afterLight) != MOD_OK)
        return mods::set_error(error, MOD_ERROR, "could not hook the game's lighting");

    if (mods::hook::add_pre<SimpleShadow>(beforeSimpleShadow) != MOD_OK)
        svc_log->info(mod_ctx, "Hidden shadows cannot be removed");
    if (mods::hook::add_pre<GameSun>(beforeGameSun) != MOD_OK ||
        mods::hook::add_pre<GameFlare>(beforeGameSun) != MOD_OK)
        svc_log->info(mod_ctx, "Could not hide the game's sun");
    GfxStageHookDesc ts = GFX_STAGE_HOOK_DESC_INIT;
    ts.callback = onTerrainStage;
    if (svc_gfx->register_stage_hook(mod_ctx, GFX_STAGE_SCENE_AFTER_TERRAIN, &ts, &terrainHook) != MOD_OK)
        svc_log->info(mod_ctx, "Characters cannot be shaded separately");
    if (addSwitch("characterShading", false, &vChars) != MOD_OK || addVar("weather", 0, &vWeather) != MOD_OK ||
        addSwitch("thunderSound", true, &vThunder) != MOD_OK || !fog::init() || !initWeather())
        return mods::set_error(error, MOD_ERROR, "could not set up weather and fog");

    UiModsPanelDesc panel = UI_MODS_PANEL_DESC_INIT;
    panel.build = buildPanel;
    svc_ui->register_mods_panel(mod_ctx, &panel);

    UiMenuTabDesc tab = UI_MENU_TAB_DESC_INIT;
    tab.label = "Hyrule Overhaul";
    tab.on_selected = openWindow;
    UiMenuTabHandle handle = 0;
    svc_ui->register_menu_tab(mod_ctx, &tab, &handle);
    svc_log->info(mod_ctx, "Lancer's Hyrule Overhaul loaded");
    return MOD_OK;
}

MOD_EXPORT ModResult mod_update(ModError*) {
    if (skyFrames > 0) skyFrames--;
    return MOD_OK;
}
MOD_EXPORT ModResult mod_shutdown(ModError*) {
    fog::shutdown();
    shutdownWeather();
    if (terrainHook) svc_gfx->unregister_stage_hook(mod_ctx, terrainHook);
    if (celHook) svc_gfx->unregister_stage_hook(mod_ctx, celHook);
    if (celType) svc_gfx->unregister_draw_type(mod_ctx, celType);
    if (celPipeline) wgpuRenderPipelineRelease(celPipeline);
    celPipeline = nullptr;
    if (filterHook) svc_gfx->unregister_stage_hook(mod_ctx, filterHook);
    if (filterType) svc_gfx->unregister_draw_type(mod_ctx, filterType);
    if (filterPipeline) wgpuRenderPipelineRelease(filterPipeline);
    filterPipeline = nullptr;
    if (skyHook) svc_gfx->unregister_stage_hook(mod_ctx, skyHook);
    if (skyType) svc_gfx->unregister_draw_type(mod_ctx, skyType);
    if (skyPipeline) wgpuRenderPipelineRelease(skyPipeline);
    skyPipeline = nullptr;
    return MOD_OK;
}

}
