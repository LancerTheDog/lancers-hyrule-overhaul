// Storm runtime: weather state, wind gusts, lightning and the two draws. Included by mod.cpp.

struct StormUniforms { float worldFromProj[16]; float eye[4], wind[4], strike[4];
    float mode, cloud, rain, time, flash, pixel, day, pad; };
struct StormPayload { WGPUTextureView color, depth; uint32_t offset, size, vertOffset, vertSize, count; };

GfxDrawTypeHandle rainType = 0;
GfxStageHookHandle rainHook = 0, rainDepthHook = 0;
WGPURenderPipeline rainPipeline = nullptr, ribbonPipeline = nullptr;
uint64_t rainKey = 0, ribbonKey = 0;
WGPUTextureView stormDepth = nullptr;  // this frame only
// The HUD stage gets no game view, so the camera is saved while the world is drawn.
CameraInfo stormCam = CAMERA_INFO_INIT;

struct StormState {
    float cloud = 0, rain = 0, thunder = 0;  // eased toward the current target
    float time = 0, phaseTime = 0, nextStrike = 3;
    int phase = 0;
    float thunderIn = -1;  // seconds until the last strike is heard, -1 = nothing pending
    bool thunderNear = false;
    cXyz thunderPos;
    stormgeo::Rng rng{0x7a3c91u};
    stormgeo::Gust gusts[10];
    stormgeo::Bolt bolt;
    stormgeo::Bolt extra[3];  // Wind Waker HD: more strikes along the horizon
    float nextExtra = 1;
    std::chrono::steady_clock::time_point last{};
} storm;

void stepWeather(float dt) {
    int64_t choice = 0;
    svc_config->get_int(mod_ctx, vWeather, &choice);
    float cloud = 0, rain = 0, thunder = 0, ease = 6.f;
    if (choice == 1) { cloud = 0.80f; rain = 0.70f; }
    if (choice == 2) { cloud = rain = thunder = 1.f; }
    if (choice == 3) {  // a front rolls in, builds, breaks and clears
        struct Phase { float shortest, longest, cloud, rain, thunder; };
        static const Phase kPhases[6] = {
            {90, 180, 0.00f, 0.00f, 0}, {35, 55, 0.65f, 0.00f, 0}, {45, 90, 0.85f, 0.55f, 0},
            {70, 130, 1.00f, 1.00f, 1}, {40, 70, 0.80f, 0.45f, 0}, {30, 50, 0.45f, 0.00f, 0}};
        static float length = 120;
        storm.phaseTime += dt;
        if (storm.phaseTime > length) {
            storm.phaseTime = 0;
            storm.phase = (storm.phase + 1) % 6;
            length = storm.rng.range(kPhases[storm.phase].shortest, kPhases[storm.phase].longest);
        }
        const Phase& p = kPhases[storm.phase];
        cloud = p.cloud; rain = p.rain; thunder = p.thunder; ease = 18.f;
    }
    const float k = 1.f - std::exp(-dt / ease);
    storm.cloud += (cloud - storm.cloud) * k;
    storm.rain += (rain - storm.rain) * k;
    storm.thunder += (thunder - storm.thunder) * k;
}

void onStormDepthStage(ModContext*, const GfxStageContext* stage, void*) {
    stormDepth = nullptr;
    const int64_t look = getInt(vLook);
    if (look < 1 || look > kLookCount || indoors()) return;
    if (getInt(vWeather) == 0 && storm.cloud < 0.01f && !(look == 1 && skyOn(look))) return;
    if (!stage || !stage->game_view) return;
    stormCam = CAMERA_INFO_INIT;
    if (svc_camera->get_camera(mod_ctx, stage->game_view, &stormCam) != MOD_OK) return;
    GfxResolveDesc rd = GFX_RESOLVE_DESC_INIT;
    rd.color = false;
    rd.depth = true;
    GfxResolvedTargets t = GFX_RESOLVED_TARGETS_INIT;
    if (svc_gfx->resolve_pass(mod_ctx, &rd, &t) == MOD_OK) stormDepth = t.depth;
}

void onRainStage(ModContext*, const GfxStageContext*, void*) {
    const WGPUTextureView depth = stormDepth;
    stormDepth = nullptr;
    const auto now = std::chrono::steady_clock::now();
    const float dt = storm.last.time_since_epoch().count()
        ? std::clamp(std::chrono::duration<float>(now - storm.last).count(), 0.f, 0.1f) : 0.f;
    storm.last = now;
    stepWeather(dt);
    storm.time = std::fmod(storm.time + dt, 600.f);
    storm.bolt.age += dt;

    const int64_t look = getInt(vLook);
    if (!depth || look < 1 || look > kLookCount || indoors() || dKy_darkworld_check()) {
        storm.thunderIn = -1.f;  // no late thunder after going indoors
        return;
    }
    const bool wet = storm.cloud > 0.01f;
    const bool hd = windHd(look);
    const bool gusty = look == 1 && (skyOn(look) || wet);
    if (!wet && !gusty) return;
    const CameraInfo& cam = stormCam;  // valid whenever depth is

    using stormgeo::V3;
    const V3 eye{cam.eye[0], cam.eye[1], cam.eye[2]};
    // The camera's heading, from the middle of the screen.
    const float* m = cam.world_from_proj;
    const float w = m[11] * 0.5f + m[15];
    V3 forward{(m[8] * 0.5f + m[12]) / w - eye.x, 0.f, (m[10] * 0.5f + m[14]) / w - eye.z};
    const float fl = std::max(0.001f, std::hypot(forward.x, forward.z));
    forward = forward * (1.f / fl);
    float ground = eye.y - 250.f;
    if (const fopAc_ac_c* link = dComIfGp_getPlayer(0)) ground = link->current.pos.y;

    // The game's own wind where the area has one, otherwise a slowly veering breeze.
    V3 wind{std::cos(storm.time * 0.0105f), 0.f, std::sin(storm.time * 0.0105f)};
    if (const cXyz* v = dKyw_get_wind_vec()) {
        const float len = std::hypot(v->x, v->z);
        if (len > 0.3f && dKyw_get_wind_pow() > 0.05f) wind = {v->x / len, 0.f, v->z / len};
    }

    const stormgeo::View view{cam.proj_from_world, cam.aspect};
    std::vector<stormgeo::Vert> verts;
    if (gusty) {
        const int count = 5 + int(storm.thunder * 5.f);
        for (int i = 0; i < 10; i++) {
            stormgeo::Gust& g = storm.gusts[i];
            g.age += dt;
            if (g.age >= g.life) {
                if (i >= count) continue;
                g = stormgeo::Gust::spawn(storm.rng, eye, forward, wind, ground, storm.thunder);
                g.age = -storm.rng.range(0.f, 1.6f);  // stagger them
            }
            if (g.age > 0.f) g.draw(view, eye, 0.85f, verts);
        }
    }
    if (storm.thunder > 0.6f && look != 3) {  // no lightning in Levias's cloud
        storm.nextStrike -= dt;
        if (storm.nextStrike <= 0.f) {
            storm.nextStrike = storm.rng.range(2.5f, 9.f);
            // Mostly somewhere ahead, sometimes off to a side.
            const float yaw = std::atan2(forward.z, forward.x) + storm.rng.range(-0.8f, 0.8f);
            const float far = storm.rng.range(3500.f, 11000.f);
            stormgeo::Bolt& b = storm.bolt;
            b.bottom = {eye.x + std::cos(yaw) * far, ground - 150.f, eye.z + std::sin(yaw) * far};
            b.top = {b.bottom.x + storm.rng.range(-900.f, 900.f), ground + storm.rng.range(3600.f, 5200.f),
                b.bottom.z + storm.rng.range(-900.f, 900.f)};
            b.seed = storm.rng.s | 1u;
            b.age = 0.f;
            // Sound trails the flash, longer for farther strikes.
            storm.thunderIn = 0.2f + (far - 3500.f) / 7500.f * 1.8f;
            storm.thunderNear = far < 6000.f;
            storm.thunderPos.set(b.bottom.x, b.bottom.y, b.bottom.z);
        }
        storm.bolt.draw(view, eye, hd ? 6 : int(look), verts);
    }
    if (hd && storm.thunder > 0.6f) {
        storm.nextExtra -= dt;
        for (stormgeo::Bolt& b : storm.extra) {
            b.age += dt;
            if (storm.nextExtra <= 0.f && b.age >= stormgeo::Bolt::kLife) {
                storm.nextExtra = storm.rng.range(0.15f, 1.4f);
                const float yaw = std::atan2(forward.z, forward.x) + storm.rng.range(-1.1f, 1.1f);
                const float far = storm.rng.range(9000.f, 16000.f);
                b.bottom = {eye.x + std::cos(yaw) * far, ground - 300.f, eye.z + std::sin(yaw) * far};
                b.top = {b.bottom.x + storm.rng.range(-1200.f, 1200.f), ground + storm.rng.range(5000.f, 7000.f),
                    b.bottom.z + storm.rng.range(-1200.f, 1200.f)};
                b.seed = storm.rng.s | 1u;
                b.age = 0.f;
            }
            b.draw(view, eye, 6, verts);
        }
    }

    // The game's own thunder sounds, so they follow its sound volume.
    if (storm.thunderIn >= 0.f) {
        storm.thunderIn -= dt;
        if (storm.thunderIn < 0.f && flag(vThunder)) {
            if (storm.thunderNear) mDoAud_mEnvSe_startNearThunderSe();
            else mDoAud_mEnvSe_startFarThunderSe(&storm.thunderPos);
        }
    }

    GfxResolveDesc rd = GFX_RESOLVE_DESC_INIT;
    GfxResolvedTargets t = GFX_RESOLVED_TARGETS_INIT;
    if (svc_gfx->resolve_pass(mod_ctx, &rd, &t) != MOD_OK || !t.color) return;

    StormUniforms u{};
    std::memcpy(u.worldFromProj, cam.world_from_proj, sizeof(u.worldFromProj));
    u.eye[0] = eye.x; u.eye[1] = eye.y; u.eye[2] = eye.z;
    u.wind[0] = wind.x; u.wind[2] = wind.z;
    u.strike[0] = storm.bolt.bottom.x; u.strike[1] = storm.bolt.bottom.y; u.strike[2] = storm.bolt.bottom.z;
    u.mode = hd ? 6.f : float(look);
    u.cloud = storm.cloud;
    u.rain = storm.rain;
    u.time = storm.time;
    u.flash = storm.thunder > 0.6f && look != 3 ? storm.bolt.brightness() * 0.55f : 0.f;
    u.pixel = 2.f * std::tan(cam.fovy * 0.0087266463f) / 1080.f;
    const float a = (modHour() - 90.f) * 0.0174532925f;
    u.day = std::clamp((std::sin(a) + 0.15f) / 0.40f, 0.f, 1.f);
    const float low = std::clamp((std::fabs(std::sin(a)) - 0.05f) / 0.40f, 0.f, 1.f);
    u.pad = look == 3 ? 0.f : 1.f - low * low * (3.f - 2.f * low);  // 1 around sunrise and sunset

    GfxRange uniform{}, range{};
    if (svc_gfx->push_uniform(mod_ctx, &u, sizeof(u), &uniform) != MOD_OK) return;
    StormPayload pl{t.color, depth, uniform.offset, uniform.size, 0, 0, 0};
    if (!verts.empty() &&
        svc_gfx->push_storage(mod_ctx, verts.data(), verts.size() * sizeof(stormgeo::Vert), &range) == MOD_OK) {
        pl.vertOffset = range.offset;
        pl.vertSize = range.size;
        pl.count = uint32_t(verts.size());
    }
    svc_gfx->push_draw(mod_ctx, rainType, &pl, sizeof(pl));
}

void buildRibbonPipeline(const GfxDrawContext* dc) {
    if (ribbonPipeline) wgpuRenderPipelineRelease(ribbonPipeline);
    WGPUShaderSourceWGSL wgsl = WGPU_SHADER_SOURCE_WGSL_INIT;
    wgsl.code = {kRibbonShader, WGPU_STRLEN};
    WGPUShaderModuleDescriptor md = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
    md.nextInChain = &wgsl.chain;
    WGPUShaderModule module = wgpuDeviceCreateShaderModule(dc->device, &md);

    WGPUBlendState blend = WGPU_BLEND_STATE_INIT;
    blend.color = {WGPUBlendOperation_Add, WGPUBlendFactor_One, WGPUBlendFactor_OneMinusSrcAlpha};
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
    ds.depthCompare = WGPUCompareFunction_Always;
    WGPURenderPipelineDescriptor pd = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
    pd.vertex.module = module;
    pd.vertex.entryPoint = {"vs", WGPU_STRLEN};
    pd.fragment = &fs;
    pd.multisample.count = dc->layout.sample_count;
    if (ds.format != WGPUTextureFormat_Undefined) pd.depthStencil = &ds;
    ribbonPipeline = wgpuDeviceCreateRenderPipeline(dc->device, &pd);
    ribbonKey = dc->layout.key;
    wgpuShaderModuleRelease(module);
}

void stormDraw(const GfxDrawContext* dc, WGPURenderPipeline pipeline, const WGPUBindGroupEntry* e,
    uint32_t entries, uint32_t vertices) {
    WGPUBindGroupLayout layout = wgpuRenderPipelineGetBindGroupLayout(pipeline, 0);
    WGPUBindGroupDescriptor bd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    bd.layout = layout;
    bd.entryCount = entries;
    bd.entries = e;
    WGPUBindGroup group = wgpuDeviceCreateBindGroup(dc->device, &bd);
    wgpuRenderPassEncoderSetPipeline(dc->pass, pipeline);
    wgpuRenderPassEncoderSetBindGroup(dc->pass, 0, group, 0, nullptr);
    wgpuRenderPassEncoderDraw(dc->pass, vertices, 1, 0, 0);
    wgpuBindGroupRelease(group);
    wgpuBindGroupLayoutRelease(layout);
}

void onRainDraw(ModContext*, const GfxDrawContext* dc, const void* data, size_t size, void*) {
    if (size != sizeof(StormPayload)) return;
    StormPayload pl;
    std::memcpy(&pl, data, sizeof(pl));
    WGPUBindGroupEntry e[3] = {WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT};

    if (!rainPipeline || rainKey != dc->layout.key) buildPipeline(dc, kStormShader, rainPipeline, rainKey);
    e[0].binding = 0; e[0].textureView = pl.color;
    e[1].binding = 1; e[1].buffer = dc->uniform_buffer; e[1].offset = pl.offset; e[1].size = pl.size;
    e[2].binding = 2; e[2].textureView = pl.depth;
    stormDraw(dc, rainPipeline, e, 3, 3);

    if (!pl.count) return;
    if (!ribbonPipeline || ribbonKey != dc->layout.key) buildRibbonPipeline(dc);
    e[0] = e[1];
    e[0].binding = 0;
    e[1] = WGPU_BIND_GROUP_ENTRY_INIT;
    e[1].binding = 1; e[1].buffer = dc->storage_buffer; e[1].offset = pl.vertOffset; e[1].size = pl.vertSize;
    stormDraw(dc, ribbonPipeline, e, 3, pl.count);
}

bool initWeather() {
    GfxDrawTypeDesc dd = GFX_DRAW_TYPE_DESC_INIT;
    dd.label = "hyrule overhaul weather";
    dd.draw = onRainDraw;
    GfxStageHookDesc hd = GFX_STAGE_HOOK_DESC_INIT;
    hd.callback = onRainStage;
    GfxStageHookDesc dh = GFX_STAGE_HOOK_DESC_INIT;
    dh.callback = onStormDepthStage;
    return svc_gfx->register_draw_type(mod_ctx, &dd, &rainType) == MOD_OK &&
           svc_gfx->register_stage_hook(mod_ctx, GFX_STAGE_SCENE_AFTER_OPAQUE, &dh, &rainDepthHook) == MOD_OK &&
           svc_gfx->register_stage_hook(mod_ctx, GFX_STAGE_FRAME_BEFORE_HUD, &hd, &rainHook) == MOD_OK;
}
void shutdownWeather() {
    if (rainHook) svc_gfx->unregister_stage_hook(mod_ctx, rainHook);
    if (rainDepthHook) svc_gfx->unregister_stage_hook(mod_ctx, rainDepthHook);
    if (rainType) svc_gfx->unregister_draw_type(mod_ctx, rainType);
    if (rainPipeline) wgpuRenderPipelineRelease(rainPipeline);
    if (ribbonPipeline) wgpuRenderPipelineRelease(ribbonPipeline);
    rainPipeline = ribbonPipeline = nullptr;
}
