// A textured 3D moon drawn over the sky and behind the scenery. Normally it takes the place of the
// game's flat night moon; optionally it hangs in place, watches Link and closes in.
// Included by mod.cpp.

ConfigVarHandle vMoon;       // Majora's Mask 3D: replace the game's moon
ConfigVarHandle vMoonStare;  // instead, stare at Link and close in over three days
ConfigVarHandle vCityYaw;    // compass direction of the City in the Sky moon, in degrees
int cityViewYaw = 0;         // where the camera last faced in the city

GfxDrawTypeHandle moonType = 0;
// Drawn in this order: glow, depth only, color, then depth put back to "sky".
enum { kGlowPass, kDepthPass, kColorPass, kResetPass, kMoonPasses };
WGPURenderPipeline moonPipelines[kMoonPasses] = {};
WGPUBindGroupLayout moonLayout = nullptr;
WGPUPipelineLayout moonPipelineLayout = nullptr;
uint64_t moonKey = 0;
ResourceBuffer moonFile = RESOURCE_BUFFER_INIT;
struct MoonHeader { uint32_t verts, indices, moonSize, teethSize; };
MoonHeader moonHead{};
WGPUBuffer moonVerts = nullptr, moonIndices = nullptr;
WGPUTexture moonTex[2] = {};
WGPUTextureView moonView[2] = {};
WGPUSampler moonSampler = nullptr;

struct MoonUniforms { float projFromWorld[16]; float center[4], right[4], up[4], face[4], tint[4], toEye[4], camRight[4], camUp[4], glow[4]; };
struct MoonPayload { uint32_t offset, size; };

const char* kMoonShader = R"(
struct M { projFromWorld: mat4x4f, center: vec4f, right: vec4f, up: vec4f, face: vec4f, tint: vec4f,
           toEye: vec4f, camRight: vec4f, camUp: vec4f, glow: vec4f };
@group(0) @binding(0) var<uniform> u: M;
@group(0) @binding(1) var samp: sampler;
@group(0) @binding(2) var moonTex: texture_2d<f32>;
@group(0) @binding(3) var teethTex: texture_2d<f32>;
struct V { @invariant @builtin(position) pos: vec4f, @location(0) uv: vec2f, @location(1) mat: f32,
           @location(2) local: vec3f };
@vertex fn vs(@location(0) p: vec3f, @location(1) uv: vec2f, @location(2) mat: f32) -> V {
    let off = u.right.xyz * p.x + u.up.xyz * p.y + u.face.xyz * p.z;
    var clip = u.projFromWorld * vec4f(u.center.xyz + u.center.w * off, 1.0);
    // Its own depth range (reversed: larger is nearer), so the far side and teeth sort properly.
    clip.z = clip.w * (0.5 + 0.3 * clamp(dot(off, u.toEye.xyz) / 1.3, -1.0, 1.0));
    return V(clip, uv, mat, p);
}
@fragment fn fs(in: V) -> @location(0) vec4f {
    let a = textureSample(moonTex, samp, in.uv);
    let b = textureSample(teethTex, samp, in.uv);
    let t = select(a, b, in.mat > 0.5);
    // Bright like a lit moon, with only a gentle falloff at the rim.
    let shade = 0.74 + 0.26 * smoothstep(-0.2, 0.9, normalize(in.local).z);
    let lit = min(pow(t.rgb, vec3f(0.85)) * 1.45 * u.tint.rgb * shade, vec3f(1.0));
    return vec4f(mix(lit, t.rgb, smoothstep(0.1, 0.5, t.a)), u.tint.w);
}
// Puts the depth back to the cleared value, so fog, weather and shading still see sky here.
@vertex fn resetVs(@location(0) p: vec3f) -> @builtin(position) vec4f {
    let off = u.right.xyz * p.x + u.up.xyz * p.y + u.face.xyz * p.z;
    var clip = u.projFromWorld * vec4f(u.center.xyz + u.center.w * off, 1.0);
    clip.z = 0.0;
    return clip;
}
@fragment fn resetFs() -> @location(0) vec4f { return vec4f(0.0); }
struct G { @builtin(position) pos: vec4f, @location(0) at: vec2f };
@vertex fn glowVs(@builtin(vertex_index) i: u32) -> G {
    var corners = array<vec2f, 6>(vec2f(-1.0, -1.0), vec2f(1.0, -1.0), vec2f(1.0, 1.0),
                                  vec2f(-1.0, -1.0), vec2f(1.0, 1.0), vec2f(-1.0, 1.0));
    let at = corners[i];
    let world = u.center.xyz + u.center.w * 2.8 * (u.camRight.xyz * at.x + u.camUp.xyz * at.y);
    var clip = u.projFromWorld * vec4f(world, 1.0);
    clip.z = clip.w * 0.5;
    return G(clip, at);
}
@fragment fn glowFs(in: G) -> @location(0) vec4f {
    let r = length(in.at) * 2.8;                      // in moon radii
    let outside = max(r - 0.95, 0.0);
    let halo = 0.55 * exp(-outside * 4.0) + 0.22 * exp(-outside * 1.3);
    let a = halo * (1.0 - smoothstep(2.0, 2.8, r)) * u.glow.w;
    let color = mix(u.glow.rgb, u.glow.rgb * vec3f(0.80, 0.55, 0.35), smoothstep(1.0, 2.2, r));
    return vec4f(color * a, a);                       // added onto the sky
}
)";

WGPUTexture makeMoonTexture(WGPUDevice device, WGPUQueue queue, uint32_t size, const uint8_t*& data) {
    uint32_t levels = 0;
    for (uint32_t s = size; s; s >>= 1) levels++;
    WGPUTextureDescriptor td = WGPU_TEXTURE_DESCRIPTOR_INIT;
    td.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
    td.size = {size, size, 1};
    td.format = WGPUTextureFormat_RGBA8Unorm;
    td.mipLevelCount = levels;
    WGPUTexture tex = wgpuDeviceCreateTexture(device, &td);
    for (uint32_t level = 0, s = size; s; level++, s >>= 1) {
        WGPUTexelCopyTextureInfo dst = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
        dst.texture = tex;
        dst.mipLevel = level;
        WGPUTexelCopyBufferLayout layout = WGPU_TEXEL_COPY_BUFFER_LAYOUT_INIT;
        layout.bytesPerRow = s * 4;
        layout.rowsPerImage = s;
        const WGPUExtent3D extent{s, s, 1};
        wgpuQueueWriteTexture(queue, &dst, data, size_t(s) * s * 4, &layout, &extent);
        data += size_t(s) * s * 4;
    }
    return tex;
}

// Sends the model to the GPU the first time it is drawn.
void uploadMoon(WGPUDevice device) {
    if (moonVerts) return;
    WGPUQueue queue = wgpuDeviceGetQueue(device);
    const uint8_t* data = static_cast<const uint8_t*>(moonFile.data) + sizeof(MoonHeader);
    const auto buffer = [&](size_t bytes, WGPUBufferUsage usage) {
        WGPUBufferDescriptor bd = WGPU_BUFFER_DESCRIPTOR_INIT;
        bd.usage = usage | WGPUBufferUsage_CopyDst;
        bd.size = bytes;
        WGPUBuffer b = wgpuDeviceCreateBuffer(device, &bd);
        wgpuQueueWriteBuffer(queue, b, 0, data, bytes);
        data += bytes;
        return b;
    };
    moonVerts = buffer(size_t(moonHead.verts) * 24, WGPUBufferUsage_Vertex);
    moonIndices = buffer(size_t(moonHead.indices) * 4, WGPUBufferUsage_Index);
    moonTex[0] = makeMoonTexture(device, queue, moonHead.moonSize, data);
    moonTex[1] = makeMoonTexture(device, queue, moonHead.teethSize, data);
    for (int i = 0; i < 2; i++) moonView[i] = wgpuTextureCreateView(moonTex[i], nullptr);
    WGPUSamplerDescriptor sd = WGPU_SAMPLER_DESCRIPTOR_INIT;
    sd.magFilter = sd.minFilter = WGPUFilterMode_Linear;
    sd.mipmapFilter = WGPUMipmapFilterMode_Linear;
    moonSampler = wgpuDeviceCreateSampler(device, &sd);
    wgpuQueueRelease(queue);
}

void releaseMoonPipelines() {
    for (WGPURenderPipeline& p : moonPipelines) {
        if (p) wgpuRenderPipelineRelease(p);
        p = nullptr;
    }
    if (moonPipelineLayout) wgpuPipelineLayoutRelease(moonPipelineLayout);
    if (moonLayout) wgpuBindGroupLayoutRelease(moonLayout);
    moonPipelineLayout = nullptr;
    moonLayout = nullptr;
}

// All passes share one bind group, so its layout is spelled out here.
void buildMoonPipelines(const GfxDrawContext* dc) {
    releaseMoonPipelines();
    WGPUBindGroupLayoutEntry le[4] = {WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT, WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT,
        WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT, WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT};
    for (int i = 0; i < 4; i++) { le[i].binding = i; le[i].visibility = WGPUShaderStage_Fragment; }
    le[0].visibility = WGPUShaderStage_Vertex | WGPUShaderStage_Fragment;
    le[0].buffer.type = WGPUBufferBindingType_Uniform;
    le[1].sampler.type = WGPUSamplerBindingType_Filtering;
    for (int i = 2; i < 4; i++) {
        le[i].texture.sampleType = WGPUTextureSampleType_Float;
        le[i].texture.viewDimension = WGPUTextureViewDimension_2D;
    }
    WGPUBindGroupLayoutDescriptor ld = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
    ld.entryCount = 4;
    ld.entries = le;
    moonLayout = wgpuDeviceCreateBindGroupLayout(dc->device, &ld);
    WGPUPipelineLayoutDescriptor pl = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
    pl.bindGroupLayoutCount = 1;
    pl.bindGroupLayouts = &moonLayout;
    moonPipelineLayout = wgpuDeviceCreatePipelineLayout(dc->device, &pl);

    WGPUShaderSourceWGSL wgsl = WGPU_SHADER_SOURCE_WGSL_INIT;
    wgsl.code = {kMoonShader, WGPU_STRLEN};
    WGPUShaderModuleDescriptor md = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
    md.nextInChain = &wgsl.chain;
    WGPUShaderModule module = wgpuDeviceCreateShaderModule(dc->device, &md);

    WGPUVertexAttribute attrs[3] = {WGPU_VERTEX_ATTRIBUTE_INIT, WGPU_VERTEX_ATTRIBUTE_INIT, WGPU_VERTEX_ATTRIBUTE_INIT};
    attrs[0].format = WGPUVertexFormat_Float32x3; attrs[0].offset = 0; attrs[0].shaderLocation = 0;
    attrs[1].format = WGPUVertexFormat_Float32x2; attrs[1].offset = 12; attrs[1].shaderLocation = 1;
    attrs[2].format = WGPUVertexFormat_Float32; attrs[2].offset = 20; attrs[2].shaderLocation = 2;
    WGPUVertexBufferLayout vb = WGPU_VERTEX_BUFFER_LAYOUT_INIT;
    vb.stepMode = WGPUVertexStepMode_Vertex;
    vb.arrayStride = 24;
    vb.attributeCount = 3;
    vb.attributes = attrs;

    for (int pass = 0; pass < kMoonPasses; pass++) {
        WGPUBlendState blend = WGPU_BLEND_STATE_INIT;
        const WGPUBlendFactor src = pass == kGlowPass ? WGPUBlendFactor_One : WGPUBlendFactor_SrcAlpha;
        const WGPUBlendFactor dst = pass == kGlowPass ? WGPUBlendFactor_One : WGPUBlendFactor_OneMinusSrcAlpha;
        blend.color = {WGPUBlendOperation_Add, src, dst};
        blend.alpha = {WGPUBlendOperation_Add, WGPUBlendFactor_Zero, WGPUBlendFactor_One};
        const bool color = pass == kGlowPass || pass == kColorPass;
        WGPUColorTargetState targets[GFX_MAX_COLOR_ATTACHMENTS];
        const uint32_t count = gfx_init_color_target_states(&dc->layout, targets, &blend,
            color ? WGPUColorWriteMask_All : WGPUColorWriteMask_None);
        WGPUFragmentState fs = WGPU_FRAGMENT_STATE_INIT;
        fs.module = module;
        fs.entryPoint = {pass == kGlowPass ? "glowFs" : pass == kResetPass ? "resetFs" : "fs", WGPU_STRLEN};
        fs.targetCount = count;
        fs.targets = targets;
        WGPUDepthStencilState ds = WGPU_DEPTH_STENCIL_STATE_INIT;
        ds.format = dc->layout.depth_stencil_format;
        ds.depthWriteEnabled =
            pass == kDepthPass || pass == kResetPass ? WGPUOptionalBool_True : WGPUOptionalBool_False;
        ds.depthCompare = pass == kDepthPass ? WGPUCompareFunction_Greater
            : pass == kColorPass             ? WGPUCompareFunction_Equal
                                             : WGPUCompareFunction_Always;
        WGPURenderPipelineDescriptor pd = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
        pd.layout = moonPipelineLayout;
        pd.vertex.module = module;
        pd.vertex.entryPoint = {pass == kGlowPass ? "glowVs" : pass == kResetPass ? "resetVs" : "vs", WGPU_STRLEN};
        if (pass != kGlowPass) {
            pd.vertex.bufferCount = 1;
            pd.vertex.buffers = &vb;
        }
        pd.fragment = &fs;
        pd.multisample.count = dc->layout.sample_count;
        if (ds.format != WGPUTextureFormat_Undefined) pd.depthStencil = &ds;
        moonPipelines[pass] = wgpuDeviceCreateRenderPipeline(dc->device, &pd);
    }
    moonKey = dc->layout.key;
    wgpuShaderModuleRelease(module);
}

void onMoonDraw(ModContext*, const GfxDrawContext* dc, const void* data, size_t size, void*) {
    if (size != sizeof(MoonPayload) || !moonFile.data) return;
    MoonPayload pl;
    std::memcpy(&pl, data, sizeof(pl));
    uploadMoon(dc->device);
    if (!moonPipelines[0] || moonKey != dc->layout.key) buildMoonPipelines(dc);

    WGPUBindGroupEntry e[4] = {WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT,
        WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT};
    e[0].binding = 0; e[0].buffer = dc->uniform_buffer; e[0].offset = pl.offset; e[0].size = pl.size;
    e[1].binding = 1; e[1].sampler = moonSampler;
    e[2].binding = 2; e[2].textureView = moonView[0];
    e[3].binding = 3; e[3].textureView = moonView[1];
    WGPUBindGroupDescriptor bd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    bd.layout = moonLayout;
    bd.entryCount = 4;
    bd.entries = e;
    WGPUBindGroup group = wgpuDeviceCreateBindGroup(dc->device, &bd);
    wgpuRenderPassEncoderSetBindGroup(dc->pass, 0, group, 0, nullptr);
    wgpuRenderPassEncoderSetVertexBuffer(dc->pass, 0, moonVerts, 0, WGPU_WHOLE_SIZE);
    wgpuRenderPassEncoderSetIndexBuffer(dc->pass, moonIndices, WGPUIndexFormat_Uint32, 0, WGPU_WHOLE_SIZE);
    for (int pass = 0; pass < kMoonPasses; pass++) {
        wgpuRenderPassEncoderSetPipeline(dc->pass, moonPipelines[pass]);
        if (pass == kGlowPass) wgpuRenderPassEncoderDraw(dc->pass, 6, 1, 0, 0);
        else wgpuRenderPassEncoderDrawIndexed(dc->pass, moonHead.indices, 1, 0, 0, 0);
    }
    wgpuBindGroupRelease(group);
}

// Where the game clock stands in a three-day cycle that starts at 6 am: 0 to 1.
float moonCycle() {
    const float time = g_env_light.daytime;  // 0..360, 90 is 6 am
    const int day = int(dComIfGs_getDate()) - (time < 90.f ? 1 : 0);
    const float part = std::fmod(time - 90.f + 360.f, 360.f) / 360.f;
    return (float(((day % 3) + 3) % 3) + part) / 3.f;
}

// The path the game moves its moon along, for a clock of our own.
cXyz moonPath(float hour) {
    const float time = std::fmod(hour + 180.f, 360.f);
    float angle;
    if (time >= 90.f && time <= 270.f) {
        angle = (time - 90.f) / 180.f * 150.f + 105.f;
    } else {
        angle = std::fmod((std::fmod(time + 90.f, 360.f)) / 180.f * 210.f + 255.f, 360.f);
    }
    const float a = angle * 0.0174532925f;
    return cXyz(std::sin(a) * 80000.f, -std::cos(a) * 80000.f, std::cos(a) * -48000.f);
}

// Menu button: move the city's moon to wherever the camera is facing.
void placeCityMoon(ModContext*, void*) { svc_config->set_int(mod_ctx, vCityYaw, cityViewYaw); }
bool notInCity(ModContext*, void*) { return !cityStage(); }

void queueMoon(const CameraInfo& cam) {
    if (!moonFile.data) return;
    const bool stare = flag(vMoonStare);
    const bool held = cityStage() && flag(vMoonStays);  // City in the Sky: the final-night moon, still
    constexpr float kFar = 30000.f;
    float dir[3], radius;
    bool finalNight = false;
    const auto spot = [&](float yaw, float elevation) {
        dir[0] = std::cos(elevation) * std::sin(yaw);
        dir[1] = std::sin(elevation);
        dir[2] = std::cos(elevation) * std::cos(yaw);
    };
    const auto size = [&](float cycle) { return kFar * std::tan((5.f + 12.f * cycle * cycle) * 0.0174532925f); };
    if (held) {
        finalNight = true;
        radius = size(0.95f);
        spot(float(getInt(vCityYaw)) * 0.0174532925f, 14.f * 0.0174532925f);  // low, over the horizon
    } else if (stare) {
        // It hangs in one spot of the sky, growing and sinking closer as the days run out.
        const float cycle = moonCycle();
        finalNight = cycle > 0.833f;  // the third night
        radius = size(cycle);
        spot(0.6f, (38.f - 14.f * cycle) * 0.0174532925f);
    } else {
        if (stageStarts("F_SP200")) return;
        radius = kFar * std::tan(6.f * 0.0174532925f);
        cXyz at = g_env_light.moon_pos;
        if (cityCycleOn()) at = moonPath(modHour());
        if (stageStarts("F_SP103") && dKy_daynight_check()) at.set(3900.f, 8052.f, -9072.f);
        const float len = std::sqrt(at.x * at.x + at.y * at.y + at.z * at.z);
        // Solid the whole way: it comes up from behind the horizon instead of fading in.
        if (len < 100.f || at.y / len < -0.11f) return;
        dir[0] = at.x / len; dir[1] = at.y / len; dir[2] = at.z / len;
    }
    float c[3];
    for (int i = 0; i < 3; i++) c[i] = cam.eye[i] + kFar * dir[i];
    // The staring moon turns its face to Link's head; the other simply faces the viewer.
    float at[3] = {cam.eye[0], cam.eye[1], cam.eye[2]};
    if (const fopAc_ac_c* link = stare ? dComIfGp_getPlayer(0) : nullptr) {
        at[0] = link->current.pos.x;
        at[1] = link->current.pos.y + 150.f;
        at[2] = link->current.pos.z;
    }
    const auto unit = [](float (&v)[3]) {
        const float len = std::max(0.001f, std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]));
        for (float& x : v) x /= len;
    };
    const auto cross = [](const float* a, const float* b, float (&out)[3]) {
        out[0] = a[1] * b[2] - a[2] * b[1];
        out[1] = a[2] * b[0] - a[0] * b[2];
        out[2] = a[0] * b[1] - a[1] * b[0];
    };
    const float worldUp[3] = {0.f, 1.f, 0.f};
    float f[3] = {at[0] - c[0], at[1] - c[1], at[2] - c[2]}, r[3], up[3];
    float toEye[3] = {-dir[0], -dir[1], -dir[2]}, camRight[3], camUp[3];
    unit(f);
    cross(worldUp, f, r); unit(r);
    cross(f, r, up);
    cross(worldUp, toEye, camRight); unit(camRight);
    cross(toEye, camRight, camUp);

    const float sun = std::sin((modHour() - 90.f) * 0.0174532925f);
    const float day = std::clamp((sun + 0.15f) / 0.40f, 0.f, 1.f);
    MoonUniforms u{};
    std::memcpy(u.projFromWorld, cam.proj_from_world, sizeof(u.projFromWorld));
    for (int i = 0; i < 3; i++) {
        u.center[i] = c[i]; u.right[i] = r[i]; u.up[i] = up[i]; u.face[i] = f[i];
        u.toEye[i] = toEye[i]; u.camRight[i] = camRight[i]; u.camUp[i] = camUp[i];
    }
    u.center[3] = radius;
    const float night[3] = {0.96f, 0.97f, 1.00f}, noon[3] = {1.08f, 1.05f, 1.00f}, last[3] = {1.12f, 0.80f, 0.66f};
    const float halo[3] = {1.00f, 0.97f, 0.78f};
    for (int i = 0; i < 3; i++) {
        u.tint[i] = finalNight ? last[i] : night[i] + (noon[i] - night[i]) * day;
        u.glow[i] = halo[i];
    }
    u.tint[3] = 1.f;
    u.glow[3] = stare || held ? 0.f : 1.f;  // the soft halo belongs to the game's own moon
    GfxRange range{};
    if (svc_gfx->push_uniform(mod_ctx, &u, sizeof(u), &range) != MOD_OK) return;
    MoonPayload pl{range.offset, range.size};
    svc_gfx->push_draw(mod_ctx, moonType, &pl, sizeof(pl));
}

bool initMoon() {
    // A missing or damaged model only turns the moon off.
    if (svc_resource->load(mod_ctx, "moon/moon.bin", &moonFile) == MOD_OK && moonFile.size > sizeof(MoonHeader)) {
        std::memcpy(&moonHead, moonFile.data, sizeof(moonHead));
        size_t need = sizeof(MoonHeader) + size_t(moonHead.verts) * 24 + size_t(moonHead.indices) * 4;
        for (uint32_t size : {moonHead.moonSize, moonHead.teethSize})
            for (uint32_t s = size; s; s >>= 1) need += size_t(s) * s * 4;
        if (need != moonFile.size) svc_resource->free(mod_ctx, &moonFile);
    }
    if (!moonFile.data) svc_log->info(mod_ctx, "The moon model could not be loaded");
    GfxDrawTypeDesc d = GFX_DRAW_TYPE_DESC_INIT;
    d.label = "hyrule overhaul moon";
    d.draw = onMoonDraw;
    return svc_gfx->register_draw_type(mod_ctx, &d, &moonType) == MOD_OK;
}

void shutdownMoon() {
    if (moonType) svc_gfx->unregister_draw_type(mod_ctx, moonType);
    releaseMoonPipelines();
    for (int i = 0; i < 2; i++) {
        if (moonView[i]) wgpuTextureViewRelease(moonView[i]);
        if (moonTex[i]) wgpuTextureRelease(moonTex[i]);
        moonView[i] = nullptr;
        moonTex[i] = nullptr;
    }
    if (moonSampler) wgpuSamplerRelease(moonSampler);
    if (moonVerts) wgpuBufferRelease(moonVerts);
    if (moonIndices) wgpuBufferRelease(moonIndices);
    moonSampler = nullptr;
    moonVerts = moonIndices = nullptr;
    svc_resource->free(mod_ctx, &moonFile);
}
