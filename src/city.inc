// City in the Sky has a stopped clock and a fixed sky. This gives it a day and night of its own.
// It is only visual: the game's time, date and save are not touched. Included by mod.cpp.

ConfigVarHandle vCityCycle;    // day and night in City in the Sky
ConfigVarHandle vCityMinutes;  // real minutes for one full day there
ConfigVarHandle vMoonStays;    // there, the moon holds still in the sky all day

GfxDrawTypeHandle nightType = 0;
GfxStageHookHandle nightHook = 0;
WGPURenderPipeline nightPipeline = nullptr;
uint64_t nightKey = 0;
float cityHour = -1.f;  // same scale as the game's clock; -1 = not in the city
std::chrono::steady_clock::time_point cityLast{};

// The main city only: the boss arena keeps its storm.
bool cityStage() {
    const char* stage = dComIfGp_getStartStageName();
    return stage && !std::strcmp(stage, "D_MN07");
}
bool cityCycleOn() { return cityStage() && flag(vCityCycle); }

// The time of day everything the mod draws should use.
float modHour() { return cityCycleOn() && cityHour >= 0.f ? cityHour : g_env_light.daytime; }

void stepCityClock() {
    const auto now = std::chrono::steady_clock::now();
    const float dt = std::clamp(std::chrono::duration<float>(now - cityLast).count(), 0.f, 0.1f);
    cityLast = now;
    if (!cityCycleOn()) {
        cityHour = -1.f;
        return;
    }
    if (cityHour < 0.f) cityHour = g_env_light.daytime;  // start from the time you arrived
    const float minutes = float(std::max<int64_t>(1, getInt(vCityMinutes)));
    cityHour = std::fmod(cityHour + dt * 360.f / (minutes * 60.f), 360.f);
}

const char* kNightShader = R"(
struct N { tint: vec4f };
@group(0) @binding(0) var<uniform> u: N;
@vertex fn vs(@builtin(vertex_index) i: u32) -> @builtin(position) vec4f {
    let p = vec2f(f32((i << 1u) & 2u), f32(i & 2u));
    return vec4f(p * 2.0 - 1.0, 0.0, 1.0);
}
@fragment fn fs() -> @location(0) vec4f { return u.tint; }
)";

struct NightPayload { uint32_t offset, size; };

// Multiplies the scenery by the tint. Depth 0 is the sky, so a "less" test skips it.
void buildNightPipeline(const GfxDrawContext* dc) {
    if (nightPipeline) wgpuRenderPipelineRelease(nightPipeline);
    WGPUShaderSourceWGSL wgsl = WGPU_SHADER_SOURCE_WGSL_INIT;
    wgsl.code = {kNightShader, WGPU_STRLEN};
    WGPUShaderModuleDescriptor md = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
    md.nextInChain = &wgsl.chain;
    WGPUShaderModule module = wgpuDeviceCreateShaderModule(dc->device, &md);
    WGPUBlendState blend = WGPU_BLEND_STATE_INIT;
    blend.color = {WGPUBlendOperation_Add, WGPUBlendFactor_Dst, WGPUBlendFactor_Zero};
    blend.alpha = {WGPUBlendOperation_Add, WGPUBlendFactor_Zero, WGPUBlendFactor_One};
    WGPUColorTargetState targets[GFX_MAX_COLOR_ATTACHMENTS];
    const uint32_t count = gfx_init_color_target_states(&dc->layout, targets, &blend,
        WGPUColorWriteMask_Red | WGPUColorWriteMask_Green | WGPUColorWriteMask_Blue);
    WGPUFragmentState fs = WGPU_FRAGMENT_STATE_INIT;
    fs.module = module;
    fs.entryPoint = {"fs", WGPU_STRLEN};
    fs.targetCount = count;
    fs.targets = targets;
    WGPUDepthStencilState ds = WGPU_DEPTH_STENCIL_STATE_INIT;
    ds.format = dc->layout.depth_stencil_format;
    ds.depthWriteEnabled = WGPUOptionalBool_False;
    ds.depthCompare = WGPUCompareFunction_Less;
    WGPURenderPipelineDescriptor pd = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
    pd.vertex.module = module;
    pd.vertex.entryPoint = {"vs", WGPU_STRLEN};
    pd.fragment = &fs;
    pd.multisample.count = dc->layout.sample_count;
    if (ds.format != WGPUTextureFormat_Undefined) pd.depthStencil = &ds;
    nightPipeline = wgpuDeviceCreateRenderPipeline(dc->device, &pd);
    nightKey = dc->layout.key;
    wgpuShaderModuleRelease(module);
}

void onNightDraw(ModContext*, const GfxDrawContext* dc, const void* data, size_t size, void*) {
    if (size != sizeof(NightPayload)) return;
    NightPayload pl;
    std::memcpy(&pl, data, sizeof(pl));
    if (!nightPipeline || nightKey != dc->layout.key) buildNightPipeline(dc);
    WGPUBindGroupEntry e = WGPU_BIND_GROUP_ENTRY_INIT;
    e.binding = 0; e.buffer = dc->uniform_buffer; e.offset = pl.offset; e.size = pl.size;
    WGPUBindGroupLayout layout = wgpuRenderPipelineGetBindGroupLayout(nightPipeline, 0);
    WGPUBindGroupDescriptor bd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    bd.layout = layout;
    bd.entryCount = 1;
    bd.entries = &e;
    WGPUBindGroup group = wgpuDeviceCreateBindGroup(dc->device, &bd);
    wgpuRenderPassEncoderSetPipeline(dc->pass, nightPipeline);
    wgpuRenderPassEncoderSetBindGroup(dc->pass, 0, group, 0, nullptr);
    wgpuRenderPassEncoderDraw(dc->pass, 3, 1, 0, 0);
    wgpuBindGroupRelease(group);
    wgpuBindGroupLayoutRelease(layout);
}

void onNightStage(ModContext*, const GfxStageContext*, void*) {
    const int64_t look = getInt(vLook);
    if (look < 1 || look > kLookCount || !cityCycleOn() || cityHour < 0.f) return;
    const float sun = std::sin((cityHour - 90.f) * 0.0174532925f);
    const float day = std::clamp((sun + 0.15f) / 0.45f, 0.f, 1.f);
    const float low = 1.f - std::clamp(std::fabs(sun) / 0.40f, 0.f, 1.f);  // sunrise and sunset
    const float night[3] = {0.42f, 0.50f, 0.78f}, warm[3] = {1.0f, 0.74f, 0.58f};
    float tint[4] = {1.f, 1.f, 1.f, 1.f};
    for (int i = 0; i < 3; i++) {
        tint[i] = night[i] + (1.f - night[i]) * day;
        tint[i] *= 1.f + (warm[i] - 1.f) * low * 0.6f;
    }
    GfxRange range{};
    if (svc_gfx->push_uniform(mod_ctx, tint, sizeof(tint), &range) != MOD_OK) return;
    NightPayload pl{range.offset, range.size};
    svc_gfx->push_draw(mod_ctx, nightType, &pl, sizeof(pl));
}

bool initCity() {
    GfxDrawTypeDesc d = GFX_DRAW_TYPE_DESC_INIT;
    d.label = "hyrule overhaul city night";
    d.draw = onNightDraw;
    GfxStageHookDesc h = GFX_STAGE_HOOK_DESC_INIT;
    h.callback = onNightStage;
    return addSwitch("cityDayNight", true, &vCityCycle) == MOD_OK &&
           addVar("cityDayMinutes", 16, &vCityMinutes) == MOD_OK &&
           addSwitch("cityMoonStays", true, &vMoonStays) == MOD_OK &&
           svc_gfx->register_draw_type(mod_ctx, &d, &nightType) == MOD_OK &&
           svc_gfx->register_stage_hook(mod_ctx, GFX_STAGE_SCENE_AFTER_OPAQUE, &h, &nightHook) == MOD_OK;
}

void shutdownCity() {
    if (nightHook) svc_gfx->unregister_stage_hook(mod_ctx, nightHook);
    if (nightType) svc_gfx->unregister_draw_type(mod_ctx, nightType);
    if (nightPipeline) wgpuRenderPipelineRelease(nightPipeline);
    nightPipeline = nullptr;
}
