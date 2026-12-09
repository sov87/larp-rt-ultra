// larp-rt-ultra.addon64 — Live PC Ultra+ RT & DLSS-RR Clarity Add-on for larp (v2.0)
// Standalone ReShade 6.8+ add-on (zero D3D12/DXGI hooks — compatible with larp-hdr & larp-weather-fix).
// Zero modifications to title files, saves, or larp.exe.
// Licensed under GPL-3.0-or-later.

#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

#define ImTextureID ImU64
#include <imgui.h>
#include <reshade.hpp>

#include "MinHook.h"

extern "C" __declspec(dllexport) const char* NAME = "Larp RT Ultra+";
extern "C" __declspec(dllexport) const char* DESCRIPTION =
    "True PC Max RT: unlocks full-res Q3 GI/SR + 8px RTGI probes (with QNaN, full-res direct SR mode, and SR_Destroy double-free fixes), "
    "hidden BVH Tier 4, Ultra RT Sun/Local/Soft shadows, live NGX DLSS-RR monitoring, and crisp denoiser/RTGI tuning.";

namespace {

// ---------------------------------------------------------------------------
// Target build identification (PE TimeDateStamp 0x6AF783D4 / build b99f876b)
// ---------------------------------------------------------------------------
constexpr uint32_t kExpectedTimestamp = 0x6AF783D4u;
constexpr uint32_t kMinImageSize      = 0x0AC00000u;
constexpr size_t   kSettingsBlockSize = 0x6F8u;
constexpr int      kCurrentCfgVersion = 8;

// Known compile-time PE .data stock baselines (prevents double-scaling if another layer modified RAM)
constexpr float kStockSrMinAlpha2[2]   = { 0.025f, 0.05f };
constexpr float kStockSrTraceDist4[4]  = { 75.0f, 150.0f, 75.0f, 75.0f };
constexpr float kStockCascadeBias4[4]  = { 0.5f, 1.0f, 1.3f, 2.0f };
constexpr float kStockQ2Roughness70[4] = { 0.5f, 0.75f, 0.5f, 0.5f };

namespace rva {
// Settings manager & active runtime globals (writable .data)
constexpr uintptr_t kSettingsMgrHolder   = 0x0AAD3CE0; // ptr -> +8 = SettingsManager*
constexpr uintptr_t kBvhQualityGlobal    = 0x06ADE5BC; // i32 (0..4)
constexpr uintptr_t kLodScaleGlobal      = 0x0A15E200; // f32[0]
constexpr uintptr_t kTexLodScaleGlobal   = 0x07453E20; // f32[0] (squared in shader calc)

// 4-tier RT quality table (unk_146B4D760, stride 0x100)
// Entry 2 = High (0x06B4D960): keeps clean half-res SR [1,1,1] (zero 8x8 grid / zero double-free)
constexpr uintptr_t kRtQualityQ2_00      = 0x06B4D960; // i32 spacing (32 -> opt 8)
constexpr uintptr_t kRtQualityQ2_04      = 0x06B4D964; // i32 probes/cell (4 -> opt 1)
constexpr uintptr_t kRtQualityQ2_0C      = 0x06B4D96C; // f32 RTGI CB scale (2.0 -> opt 4.0)
constexpr uintptr_t kRtQualityQ2_40      = 0x06B4D9A0; // i32 SSR max march steps (24 -> 32)
constexpr uintptr_t kRtQualityQ2_70      = 0x06B4D9D0; // f32[4] RT reflection roughness cutoff ([0.5,0.75] -> [1.0,2.0])
constexpr uintptr_t kRtQualityQ2_F0      = 0x06B4DA50; // i32 Radiance Cache world probe atlas (16 -> 32)

// Entry 3 = Ultra (0x06B4DA60): full-res SR (+0x20/24/28 = 0,0,0) + configurable ScreenProbes + QNaN guard
constexpr uintptr_t kRtQualityQ3_00      = 0x06B4DA60; // i32 ScreenProbes spacing (stock 8; opt 32 or 16 for huge FPS gain!)
constexpr uintptr_t kRtQualityQ3_04      = 0x06B4DA64; // i32 ScreenProbes per cell (stock 1; 4 for 32px, 2 for 16px)
constexpr uintptr_t kRtQualityQ3_0C      = 0x06B4DA6C; // f32 RTGI CB scale (stock 4.0f; 2.0f for 32px/16px)
constexpr uintptr_t kRtQualityQ3_2C      = 0x06B4DA8C; // i32 SR temp sample cap 1 (stock 16 -> 2)
constexpr uintptr_t kRtQualityQ3_30      = 0x06B4DA90; // i32 SR temp sample cap 2 (stock 16 -> 2)
constexpr uintptr_t kRtQualityQ3_38      = 0x06B4DA98; // i32 SR spatial ATrous steps (stock 16 -> 2)
constexpr uintptr_t kRtQualityQ3_60      = 0x06B4DAC0; // f32[4] -> copied to DF70 & DF80
constexpr uintptr_t kRtQualityQ3_70      = 0x06B4DAD0; // f32[4] -> copied to DF90
constexpr uintptr_t kRtQualityQ3_80      = 0x06B4DAE0; // f32[4] -> copied to E160
constexpr uintptr_t kRtQualityQ3_90      = 0x06B4DAF0; // f32[4] -> copied to E170
constexpr uintptr_t kRtQualityQ3_A0      = 0x06B4DB00; // f32[4] -> copied to E180
constexpr uintptr_t kSrLiveDF70          = 0x06B4DF70; // f32[4] live copy of Q+0x60
constexpr uintptr_t kSrLiveDF80          = 0x06B4DF80; // f32[4] live copy of Q+0x60
constexpr uintptr_t kSrLiveDF90          = 0x06B4DF90; // f32[4] live copy of Q+0x70
constexpr uintptr_t kSrLiveVec160        = 0x0876E160; // f32[4] live copy of Q+0x80
constexpr uintptr_t kSrLiveVec170        = 0x0876E170; // f32[4] live copy of Q+0x90
constexpr uintptr_t kSrLiveVec180        = 0x0876E180; // f32[4] live copy of Q+0xA0

// Active ScreenProbes spacing globals (sub_141EE7BC0 clamps DC88 = min(DC88, spacing) permanently!)
constexpr uintptr_t kRtgiActiveSpacing   = 0x06B4DC84; // i32 live ScreenProbes spacing
constexpr uintptr_t kRtgiProbeClamp      = 0x06B4DC88; // i32 sticky min clamp (stock 32; must reset before re-init!)

// Active SR/GI runtime mode globals (writable .data)
constexpr uintptr_t kSrActiveGiTier      = 0x06B4DEF4; // i32 written in sr_init_reset (0..3)
constexpr uintptr_t kSrUpscaleMode       = 0x06B4DF58; // u8: 1 = half-res 2x upscaler (Q0..Q2), 0 = true full-res direct path (Q3)

// Stochastic Reflections (SR) live denoiser & trace globals (writable .data)
constexpr uintptr_t kSrMinAlpha2         = 0x06B4DF00; // f32[2] (qword load in sub_14358DF90) stock [0.025, 0.05]
constexpr uintptr_t kSrTempSampleCap1    = 0x06B4DF18; // i32    stock 2 (Q0..2) / 16 (Q3) -> CB[0x70]
constexpr uintptr_t kSrTempSampleCap2    = 0x06B4DF1C; // i32    stock 2 (Q0..2) / 16 (Q3) -> CB[0x74]
constexpr uintptr_t kSrDenoiserEnable    = 0x06B4DF28; // u8     stock 1 (0 = skips ATrous + history bind)
constexpr uintptr_t kSrMinBlendAlpha     = 0x06B4DF40; // f32    stock 0.05f -> real live min temporal blend alpha
constexpr uintptr_t kSrTemporalRamp      = 0x06B4DF48; // f32    stock 8.0f  -> CB[0x8C] real live temporal ramp
constexpr uintptr_t kSrMaxTraceDist4     = 0x06B4E010; // f32[4] stock [75, 150, 75, 75]
constexpr uintptr_t kSrSpatialSteps      = 0x06B4E030; // i32    stock 4 (Q0..2) / 16 (Q3); 0 skips ATrous

// RTGI ScreenProbes + World-Space Radiance Cache live globals (writable .data)
constexpr uintptr_t kRtgiScreenWeight    = 0x06B4DC94; // f32 stock 8.0f   (ScreenProbes temporal/spatial filter weight)
constexpr uintptr_t kRtgiScreenHyst      = 0x06B4DC98; // f32 stock 0.995f (ScreenProbes temporal hysteresis)
constexpr uintptr_t kRtgiHysteresis1     = 0x06B4DD94; // f32 stock 0.995f (Radiance Cache primary hysteresis)
constexpr uintptr_t kRtgiHysteresis2     = 0x06B4DD9C; // f32 stock 0.95f  (Radiance Cache secondary hysteresis)
constexpr uintptr_t kRtgiUpdateIters     = 0x06B4DE20; // i32 stock 1      (2*N passes/frame)
constexpr uintptr_t kRtgiUpdateBatch     = 0x06B4DE24; // u32 stock 8
constexpr uintptr_t kRtgiHysteresis3     = 0x06B4DE28; // f32 stock 0.95f  (Radiance Cache tertiary hysteresis)

// RT local shadows direct temporal blend globals (writable .data)
// Note: 0x06B53220 / 0x06B53228 are computed as (1.0f - val) in sub_1435D89F0 and are left untouched at 1.0f.
constexpr uintptr_t kRtLocalBlend1       = 0x06B531DC; // f32 stock 1.0f
constexpr uintptr_t kRtLocalBlendBase1   = 0x06B5321C; // f32 stock 0.25f
constexpr uintptr_t kRtLocalBlendBase2   = 0x06B53224; // f32 stock 0.75f

// Cascade shadow depth-bias multipliers (.rdata RO; VirtualProtect guarded)
constexpr uintptr_t kCascadeDepthBias4   = 0x063DD9B0; // f32[4] stock [0.5, 1.0, 1.3, 2.0]

// 6 verified non-AVX hook targets (zero collisions with larp hooks, 100% MinHook HDE64 verified)
constexpr uintptr_t kFnSrFrameUpdate     = 0x0022AEE0; // void __fastcall() — 1x/frame on render thread
constexpr uintptr_t kFnSrInitReset       = 0x01EEA9E0; // void __fastcall(int64_t) — SR/RTGI init on frame reset
constexpr uintptr_t kFnSrDestroy         = 0x0358D170; // int64_t __fastcall() — guards Q3 E640==E680 / E660==E6A0 double-free
constexpr uintptr_t kFnBvhApplyWrap      = 0x05C13630; // int64_t __fastcall() — calls sub_145C137B0(dword_146ADE5BC)
constexpr uintptr_t kFnBvhSetGlobal      = 0x05ED8050; // void __fastcall(int32_t) — sets dword_146ADE5BC in sys_apply
constexpr uintptr_t kFnBvhPoolInit       = 0x00BFB0B0; // int64_t __fastcall(uint32_t) — BVH pool alloc on reset thread

// SR aliased tile buffer arrays in .bss (aliased when Q3 full-res sr_W == full_W)
constexpr uintptr_t kSrTileBufA          = 0x0876E640; // qword[3]
constexpr uintptr_t kSrTileViewA         = 0x0876E660; // qword[3]
constexpr uintptr_t kSrTileBufB          = 0x0876E680; // qword[3]
constexpr uintptr_t kSrTileViewB         = 0x0876E6A0; // qword[3]
} // namespace rva

// SettingsManager struct offsets
namespace mgr_off {
constexpr size_t kCurrentBlock = 0x848;
constexpr size_t kPendingFlag  = 0x2488;
constexpr size_t kRestartFlag  = 0x248B;
constexpr size_t kVtableSet    = 0x40;
} // namespace mgr_off

// Offsets inside the outer 0x6F8 settings block
namespace set_off {
constexpr size_t kDirShadowQuality   = 0x4A0; // i32 (0..3 -> [1536,1280,2048,4096])
constexpr size_t kGiQuality          = 0x4A8; // i32 (0..3; 2 = clean High+ hybrid; 3 has full-res SR grid bug!)
constexpr size_t kLocalShadowQuality = 0x4B8; // i32 (0..3 -> [384,512,512,1024])
constexpr size_t kBvhQuality         = 0x4F8; // i32 (0..4; 4 = hidden PC Ultra+)
constexpr size_t kLodScale           = 0x524; // f32
constexpr size_t kTexLodScaleGlobal  = 0x528; // f32
constexpr size_t kRtDirShadows       = 0x588; // i32 (1..3; >=1 enables full-res RT sun shadows)
constexpr size_t kRtLocalShadows     = 0x58C; // i32 (0..3; keep 0/Low to avoid blocky local shadows; boot-only pool!)
constexpr size_t kRtLodLightShadows  = 0x590; // u8  (0..1)
constexpr size_t kRtDynamicShadows   = 0x591; // u8  (0..1)
constexpr size_t kShadowSoftShadows  = 0x5AC; // i32 (0..3; keep 0 for cleanest shadows)
constexpr size_t kWorldHeightShadow  = 0x614; // f32 (0.0..3.0)
constexpr size_t kVrsEnabled         = 0x619; // u8  (0..1)
constexpr size_t kManualMipBias      = 0x620; // f32
} // namespace set_off

// NGX feature IDs (from nvsdk_ngx_defs.h / larp dlss.rs)
constexpr int32_t kNgxFeatureSuperSampling     = 1;
constexpr int32_t kNgxFeatureFrameGeneration   = 12;
constexpr int32_t kNgxFeatureRayReconstruction = 13;

enum class Preset : int {
    Vanilla       = 0,
    BalancedUltra = 1,
    Max5090Sr     = 2,
    Max5090Rr     = 3,
    Custom        = 4,
};

struct Config {
    bool   master_enable            = true;
    bool   auto_apply_on_attach     = true;  // Auto-submit engine settings once in-game
    int    active_preset            = static_cast<int>(Preset::Max5090Rr);

    // Engine quality & geometry overrides (applied via SettingsManager + update-thread BVH hooks)
    bool   override_engine_settings = true;
    int    gi_quality               = 3;     // 3 = True Full-Res Q3 SR (direct DF58=0) + configurable ScreenProbes
    int    q3_probe_mode            = 0;     // 0 = 32px Fast (Q2 RTGI + Full-Res Q3 SR!), 1 = 16px Ultra, 2 = 8px Native Q3
    bool   q2_hybrid_upgrades       = true;  // also upgrades Q2 if user picks Q2+ Hybrid
    bool   q2_rtgi_8px_probes       = false; // only relevant when gi_quality == 2 (Q3 already uses native 8px probes)
    bool   fix_q3_nan_bug           = true;  // permanent Q3 QNaN + full-res direct SR mode guard
    int    q3_nan_mode              = 0;     // 0 = Q2 proven [0.0..0.25], 1 = Q1 [0.75..1.0]
    int    bvh_quality              = 4;     // 4 = hidden PC Ultra+ (1.0x HD meshes, 16/16 slices)
    int    dir_shadow_quality       = 3;     // 3 = 4096x16384 sun shadow cascades
    int    local_shadow_quality     = 3;     // 3 = 1024 local shadow pool
    int    rt_dir_shadows           = 3;     // 3 = Ultra (full-res RT sun shadows)
    int    rt_local_shadows         = 3;     // 3 = Ultra (Wave32-fixed shaders; requires booting >0 in settings.ini!)
    int    shadow_soft_shadows      = 3;     // 3 = Ultra (clean with LOOPS_OPEN + Wave32 shadow fixes)
    bool   rt_lod_light_shadows     = true;
    bool   rt_dynamic_shadows       = true;
    bool   keep_soft_shadows_safe   = false; // legacy 1.2.2/1.2.3 workaround (forces soft shadows Low)
    float  world_height_shadows     = 2.0f;  // 0.0..3.0
    float  lod_scale                = 1.75f; // 1.0..3.0 (crisp without CPU/geometry stall)
    float  tex_lod_scale            = 1.25f; // 1.0..2.0 (squared internally)
    float  manual_mip_bias          = -0.35f;// -2.0..0.0
    bool   disable_vrs              = true;  // vrs_enabled = 0

    // Instant RAM clarity & denoiser tuning (takes effect next frame, zero reset)
    // Note: The title composites SR + RTGI + RT Shadows into one HDR buffer BEFORE DLSS-RR,
    // so keeping a light, crisp SR denoiser (ATrous=2) prevents raw 1-spp speckle/smearing
    // while clamping Q3's stock 16-pass ATrous GPU cliff down to 2 crisp passes!
    bool   tune_sr_reflections      = true;
    bool   sr_denoiser_enable       = true;  // true = crisp 2-pass SR denoiser (prevents 1-spp speckle before DLSS-RR)
    bool   auto_protect_rr_fallback = true;  // if DLSS-RR drops to DLSS-SR, auto-restore crisp game SR denoiser
    int    sr_spatial_steps         = 2;     // 2 = crisp & fast (overrides Q3's 16-pass ATrous stall)
    int    sr_temp_sample_cap       = 2;     // 0x06B4DF18/DF1C: stock 2 (overrides Q3's 16)
    float  sr_temporal_ramp         = 3.0f;  // 0x06B4DF48: stock 8.0f -> responsive 3.0f (zero smear)
    float  sr_min_blend_alpha       = 0.15f; // 0x06B4DF40: stock 0.05f -> crisp 0.15f (no ghosting, no speckle)
    float  sr_min_alpha_scale       = 2.0f;  // multiplies stock [0.025, 0.05] at 0x06B4DF00
    float  sr_trace_dist_scale      = 1.5f;  // multiplies stock [75, 150, 75, 75] -> [112.5m, 225m]

    bool   tune_rtgi_probes         = true;
    float  rtgi_screen_hyst         = 0.94f; // 0x06B4DC98: stock 0.995f -> stable & responsive
    float  rtgi_screen_weight       = 5.0f;  // 0x06B4DC94: stock 8.0f
    float  rtgi_hysteresis1         = 0.94f; // 0x06B4DD94: stock 0.995f
    float  rtgi_hysteresis2         = 0.90f; // 0x06B4DD9C: stock 0.95f
    float  rtgi_hysteresis3         = 0.90f; // 0x06B4DE28: stock 0.95f
    int    rtgi_update_iters        = 1;     // 0x06B4DE20: stock 1 (2 passes/frame — avoids 9x ray FPS cliff!)
    int    rtgi_update_batch        = 12;    // 0x06B4DE24: stock 8 -> 12 (+50% responsiveness without FPS cliff)

    bool   tune_rt_local_shadows    = false; // keep stock local shadow blend when rt_local_shadows = Low (0)
    float  rt_local_blend1          = 0.85f; // 0x06B531DC: stock 1.0f
    float  rt_local_blend_base1     = 0.40f; // 0x06B5321C: stock 0.25f
    float  rt_local_blend_base2     = 0.85f; // 0x06B53224: stock 0.75f

    bool   tighten_cascade_bias     = true;  // .rdata [0.5, 0.85, 1.0, 1.35]

    bool   verbose_log              = false;
};

static Config make_preset(Preset p) {
    Config c{};
    c.active_preset = static_cast<int>(p);
    switch (p) {
        case Preset::Vanilla:
            c.master_enable            = false;
            c.override_engine_settings = false;
            c.q2_hybrid_upgrades       = false;
            c.q2_rtgi_8px_probes       = false;
            c.tune_sr_reflections      = false;
            c.tune_rtgi_probes         = false;
            c.tune_rt_local_shadows    = false;
            c.tighten_cascade_bias     = false;
            c.gi_quality               = 1;
            c.bvh_quality              = 0;
            c.dir_shadow_quality       = 2;
            c.local_shadow_quality     = 2;
            c.rt_dir_shadows           = 1;
            c.rt_local_shadows         = 0;
            c.shadow_soft_shadows      = 0;
            c.rt_lod_light_shadows     = false;
            c.rt_dynamic_shadows       = true;
            c.keep_soft_shadows_safe   = false;
            c.world_height_shadows     = 0.0f;
            c.lod_scale                = 1.0f;
            c.tex_lod_scale            = 1.0f;
            c.manual_mip_bias          = 0.0f;
            c.disable_vrs              = false;
            c.sr_denoiser_enable       = true;
            c.sr_spatial_steps         = 4;
            c.sr_temp_sample_cap       = 2;
            c.sr_temporal_ramp         = 8.0f;
            c.sr_min_blend_alpha       = 0.05f;
            c.sr_min_alpha_scale       = 1.0f;
            c.sr_trace_dist_scale      = 1.0f;
            c.rtgi_screen_hyst         = 0.995f;
            c.rtgi_screen_weight       = 8.0f;
            c.rtgi_hysteresis1         = 0.995f;
            c.rtgi_hysteresis2         = 0.95f;
            c.rtgi_hysteresis3         = 0.95f;
            c.rtgi_update_iters        = 1;
            c.rtgi_update_batch        = 8;
            c.rt_local_blend1          = 1.0f;
            c.rt_local_blend_base1     = 0.25f;
            c.rt_local_blend_base2     = 0.75f;
            break;

        case Preset::BalancedUltra:
            c.gi_quality               = 2;
            c.q2_hybrid_upgrades       = true;
            c.q2_rtgi_8px_probes       = false;
            c.bvh_quality              = 4;
            c.dir_shadow_quality       = 3;
            c.local_shadow_quality     = 3;
            c.rt_dir_shadows           = 3;
            c.rt_local_shadows         = 3;
            c.shadow_soft_shadows      = 3;
            c.keep_soft_shadows_safe   = false;
            c.world_height_shadows     = 1.5f;
            c.lod_scale                = 1.5f;
            c.tex_lod_scale            = 1.2f;
            c.manual_mip_bias          = -0.25f;
            c.sr_denoiser_enable       = true;
            c.auto_protect_rr_fallback = true;
            c.sr_spatial_steps         = 2;
            c.sr_temp_sample_cap       = 2;
            c.sr_temporal_ramp         = 3.0f;
            c.sr_min_blend_alpha       = 0.15f;
            c.sr_min_alpha_scale       = 2.0f;
            c.sr_trace_dist_scale      = 1.25f;
            c.rtgi_screen_hyst         = 0.94f;
            c.rtgi_screen_weight       = 5.0f;
            c.rtgi_hysteresis1         = 0.94f;
            c.rtgi_hysteresis2         = 0.90f;
            c.rtgi_hysteresis3         = 0.90f;
            c.rtgi_update_iters        = 1;
            c.rtgi_update_batch        = 10;
            c.tune_rt_local_shadows    = false;
            c.tighten_cascade_bias     = true;
            break;

        case Preset::Max5090Sr:
            // True Max Ultra: Full-Res Q3 SR (direct DF58=0) + 16px RTGI ScreenProbes (4x denser than Q2, 4x faster than 8px)
            c.gi_quality               = 3;
            c.q3_probe_mode            = 1;
            c.q2_hybrid_upgrades       = true;
            c.q2_rtgi_8px_probes       = false;
            c.bvh_quality              = 4;
            c.dir_shadow_quality       = 3;
            c.local_shadow_quality     = 3;
            c.rt_dir_shadows           = 3;
            c.rt_local_shadows         = 3;
            c.shadow_soft_shadows      = 3;
            c.keep_soft_shadows_safe   = false;
            c.world_height_shadows     = 2.0f;
            c.lod_scale                = 1.75f;
            c.tex_lod_scale            = 1.25f;
            c.manual_mip_bias          = -0.35f;
            c.sr_denoiser_enable       = true;
            c.auto_protect_rr_fallback = true;
            c.sr_spatial_steps         = 2;
            c.sr_temp_sample_cap       = 2;
            c.sr_temporal_ramp         = 3.0f;
            c.sr_min_blend_alpha       = 0.15f;
            c.sr_min_alpha_scale       = 2.0f;
            c.sr_trace_dist_scale      = 1.5f;
            c.rtgi_screen_hyst         = 0.94f;
            c.rtgi_screen_weight       = 5.0f;
            c.rtgi_hysteresis1         = 0.94f;
            c.rtgi_hysteresis2         = 0.90f;
            c.rtgi_hysteresis3         = 0.90f;
            c.rtgi_update_iters        = 1;
            c.rtgi_update_batch        = 12;
            c.tune_rt_local_shadows    = false;
            c.tighten_cascade_bias     = true;
            break;

        case Preset::Max5090Rr:
            // Default Config{} matches True Max Fast: Full-Res Q3 SR (direct DF58=0) + 32px RTGI, BVH 4, Ultra Shadows, Crisp ATrous=2
            break;

        case Preset::Custom:
        default:
            break;
    }
    return c;
}

struct StockBackup {
    bool     captured          = false;
    int32_t  bvh_quality       = 0;
    float    lod_scale         = 1.0f;
    float    tex_lod_scale     = 1.0f;
    int32_t  q2_spacing        = 32;
    int32_t  q2_mult           = 4;
    float    q2_scale          = 2.0f;
    int32_t  q2_ssr_steps      = 24;
    int32_t  q2_atlas_dim      = 16;
    float    q2_rough70[4]     = { 0.5f, 0.75f, 0.5f, 0.5f };
    uint8_t  sr_denoiser_enable = 1;
    int32_t  sr_spatial_steps  = 4;
    int32_t  sr_temp_cap1      = 2;
    int32_t  sr_temp_cap2      = 2;
    float    sr_temporal_ramp  = 8.0f;
    float    sr_min_blend      = 0.05f;
    float    rtgi_screen_hyst  = 0.995f;
    float    rtgi_screen_wt    = 8.0f;
    float    rtgi_hyst1        = 0.995f;
    float    rtgi_hyst2        = 0.95f;
    float    rtgi_hyst3        = 0.95f;
    int32_t  rtgi_iters        = 1;
    uint32_t rtgi_batch        = 8;
    float    rt_local_b1       = 1.0f;
    float    rt_local_base1    = 0.25f;
    float    rt_local_base2    = 0.75f;
};

struct LiveTelemetry {
    bool     valid                = false;
    int32_t  active_gi_quality    = -1;
    int32_t  active_bvh_quality   = -1;
    int32_t  active_dir_shadow    = -1;
    int32_t  active_local_shadow  = -1;
    int32_t  active_soft_shadow   = -1;
    int32_t  active_rt_dir        = -1;
    int32_t  active_rt_local      = -1;
    uint8_t  active_rt_lod_light  = 0;
    uint8_t  active_rt_dyn        = 0;
    uint8_t  active_vrs           = 0;
    float    active_lod_scale     = 0.0f;
    float    active_tex_lod_scale = 0.0f;
    float    active_mip_bias      = 0.0f;
    float    active_height_shadow = 0.0f;
    int32_t  q2_ssr_steps         = 0;
    int32_t  q2_atlas_dim         = 0;
    int32_t  q2_rtgi_spacing      = 0;
    int32_t  live_rtgi_spacing    = 0;
    uint8_t  sr_denoiser_on       = 1;
    uint8_t  sr_upscale_mode      = 1;
    int32_t  sr_active_gi_tier    = -1;
    int32_t  sr_spatial_steps     = 0;
    int32_t  sr_temp_cap1         = 0;
    float    sr_temporal_ramp     = 0.0f;
    float    sr_min_blend         = 0.0f;
    float    sr_trace_dist0       = 0.0f;
    float    sr_trace_dist1       = 0.0f;
    float    sr_vec160_0          = 0.0f;
    float    sr_vec160_1          = 0.0f;
    float    rtgi_screen_hyst     = 0.0f;
    float    rtgi_screen_wt       = 0.0f;
    float    rtgi_hyst1           = 0.0f;
    int32_t  rtgi_iters           = 0;
    uint32_t rtgi_batch           = 0;
    float    rt_local_b1          = 0.0f;
    float    cascade_bias[4]{};
    uint8_t  mgr_pending          = 0;
    uint8_t  mgr_restart          = 0;
};

struct Stats {
    std::atomic<uint32_t> q3_nan_fixes{0};
    std::atomic<uint32_t> bvh_overrides{0};
    std::atomic<uint32_t> bvh_pool_overrides{0};
    std::atomic<uint32_t> sys_applies{0};
    std::atomic<uint32_t> mgr_submits{0};
    std::atomic<uint32_t> sr_resets_reapplied{0};
    std::atomic<uint32_t> frames_seen{0};
};

// ---------------------------------------------------------------------------
// Live NGX (DLSS-RR / DLSS-SR / DLSS-FG) monitor — zero D3D12/DXGI hooks
// ---------------------------------------------------------------------------
constexpr size_t kMaxNgxHandles = 32;

struct NgxHandleSlot {
    std::atomic<const void*> handle{nullptr};
    std::atomic<int32_t>     feature_id{0};
};

struct NgxState {
    std::atomic<bool>     hooked{false};
    std::atomic<bool>     dlssd_loaded{false};
    std::atomic<uint32_t> rr_creates{0};
    std::atomic<uint32_t> sr_creates{0};
    std::atomic<uint32_t> fg_creates{0};
    std::atomic<uint32_t> rr_create_fails{0};
    std::atomic<uint32_t> rr_eval_fails{0};
    std::atomic<uint64_t> rr_evals{0};
    std::atomic<uint64_t> sr_evals{0};
    std::atomic<uint64_t> fg_evals{0};
    std::atomic<uint64_t> unknown_evals{0};
    std::atomic<uint64_t> last_rr_eval_ms{0};
    std::atomic<uint64_t> last_sr_eval_ms{0};
    std::atomic<uint64_t> last_fg_eval_ms{0};
    std::atomic<uint64_t> last_unknown_eval_ms{0};
    std::atomic<uint32_t> last_rr_err{0};
    NgxHandleSlot         slots[kMaxNgxHandles];
};

enum class UpscalerLiveState : int {
    UnknownNoNgx    = 0, // _nvngx.dll not loaded / not hooked (FSR or native TAA)
    IdleNoEvals     = 1, // _nvngx.dll hooked, waiting for first upscaler dispatch (loading/menu)
    DlssRrActive    = 2, // DLSS Ray Reconstruction (Feature 13) actively evaluating
    DlssRrDrop      = 3, // DLSS-RR fell back to DLSS-SR!
    DlssSrOnly      = 4, // DLSS Super Resolution (Feature 1) running, RR not active
    DlssLateAttach  = 5, // NGX evaluating a handle created before our hook attached
};

static inline bool ngx_succeeded(uint32_t rc) {
    return (rc & 0xFFF00000u) != 0xBAD00000u;
}

// ---------------------------------------------------------------------------
// Global state
// ---------------------------------------------------------------------------
HINSTANCE              g_hinst = nullptr;
std::wstring           g_ini_path;
std::wstring           g_log_path;

std::mutex             g_cfg_mutex;
Config                 g_cfg{};
std::atomic<bool>      g_verbose_log{false};
std::atomic<uint32_t>  g_cfg_generation{1};
std::atomic<bool>      g_req_submit_settings{false};
std::atomic<bool>      g_req_submit_vanilla{false};
std::atomic<bool>      g_q2_bounce_needed{false};
std::atomic<bool>      g_q2_bounce_return{false};
std::atomic<bool>      g_did_auto_submit{false};
std::atomic<bool>      g_rr_fallback_protected{false};

std::atomic<uintptr_t> g_game_base{0};
std::atomic<uint32_t>  g_game_size{0};
std::atomic<int>       g_hooks_installed{0};
std::atomic<int32_t>   g_boot_rt_local_shadows{-1}; // -1=unknown, 0=booted off (1-slot pool), >0=33-slot pool
std::atomic<bool>      g_stop_thread{false};
std::atomic<bool>      g_shutting_down{false};
std::atomic<int32_t>   g_in_hook{0};
HANDLE                 g_init_thread = nullptr;

StockBackup            g_stock{};
std::atomic<bool>      g_stock_ready{false};
std::atomic<bool>      g_cascade_bias_patched{false};

std::mutex             g_telem_mutex;
LiveTelemetry          g_telem{};
Stats                  g_stats{};
NgxState               g_ngx{};

std::mutex             g_status_mutex;
std::string            g_status_msg = "Scanning for target module...";
std::mutex             g_log_mutex;

// Original function pointers (Game)
using FnSrFrameUpdate = void    (__fastcall*)();
using FnSrInitReset   = void    (__fastcall*)(int64_t);
using FnSrDestroy     = int64_t (__fastcall*)();
using FnBvhApplyWrap  = int64_t (__fastcall*)();
using FnBvhSetGlobal  = void    (__fastcall*)(int32_t);
using FnBvhPoolInit   = int64_t (__fastcall*)(uint32_t);
using FnMgrSet        = uint8_t (__fastcall*)(uintptr_t, const void*);

FnSrFrameUpdate g_orig_sr_frame_update = nullptr;
FnSrInitReset   g_orig_sr_init_reset   = nullptr;
FnSrDestroy     g_orig_sr_destroy      = nullptr;
FnBvhApplyWrap  g_orig_bvh_apply_wrap  = nullptr;
FnBvhSetGlobal  g_orig_bvh_set_global  = nullptr;
FnBvhPoolInit   g_orig_bvh_pool_init   = nullptr;

// Original function pointers (_nvngx.dll)
using FnNgxCreateFeature   = uint32_t (__cdecl*)(void*, int32_t, void*, void**);
using FnNgxEvaluateFeature = uint32_t (__cdecl*)(void*, const void*, const void*, const void*);
using FnNgxReleaseFeature  = uint32_t (__cdecl*)(void*);

FnNgxCreateFeature   g_orig_ngx_create   = nullptr;
FnNgxEvaluateFeature g_orig_ngx_evaluate = nullptr;
FnNgxReleaseFeature  g_orig_ngx_release  = nullptr;

struct HookGuard {
    bool active = false;
    HookGuard() {
        g_in_hook.fetch_add(1, std::memory_order_acq_rel);
        active = !g_shutting_down.load(std::memory_order_acquire);
    }
    ~HookGuard() {
        g_in_hook.fetch_sub(1, std::memory_order_release);
    }
};

// ---------------------------------------------------------------------------
// Logging & paths
// ---------------------------------------------------------------------------
static void init_paths(HINSTANCE hinst) {
    wchar_t buf[MAX_PATH] = {};
    DWORD len = GetModuleFileNameW(hinst, buf, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        g_ini_path = L"larp-rt-ultra.ini";
        g_log_path = L"larp-rt-ultra.log";
        return;
    }
    std::wstring dir(buf, len);
    size_t pos = dir.find_last_of(L"\\/");
    if (pos != std::wstring::npos) {
        dir.resize(pos + 1);
    } else {
        dir.clear();
    }
    g_ini_path = dir + L"larp-rt-ultra.ini";
    g_log_path = dir + L"larp-rt-ultra.log";
}

static void set_status(const char* fmt, ...) {
    char msg[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    std::lock_guard<std::mutex> lk(g_status_mutex);
    g_status_msg = msg;
}

static void log_line(const char* fmt, ...) {
    if (!g_verbose_log.load(std::memory_order_relaxed)) return;
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    std::lock_guard<std::mutex> lk(g_log_mutex);
    FILE* f = _wfopen(g_log_path.c_str(), L"a");
    if (f) {
        SYSTEMTIME st{};
        GetLocalTime(&st);
        fprintf(f, "[%02u:%02u:%02u.%03u] %s\n",
                st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, msg);
        fclose(f);
    }
}

// ---------------------------------------------------------------------------
// NGX Handle Tracking & Live Upscaler State
// ---------------------------------------------------------------------------
static void ngx_record_handle(const void* handle, int32_t feature_id) {
    if (!handle) return;
    // Update existing slot if address reused
    for (auto& s : g_ngx.slots) {
        if (s.handle.load(std::memory_order_acquire) == handle) {
            s.feature_id.store(feature_id, std::memory_order_release);
            return;
        }
    }
    // Insert into first empty slot
    for (auto& s : g_ngx.slots) {
        const void* expected = nullptr;
        if (s.handle.compare_exchange_strong(expected, handle, std::memory_order_acq_rel)) {
            s.feature_id.store(feature_id, std::memory_order_release);
            return;
        }
    }
}

static int32_t ngx_lookup_feature(const void* handle) {
    if (!handle) return 0;
    for (const auto& s : g_ngx.slots) {
        if (s.handle.load(std::memory_order_acquire) == handle) {
            return s.feature_id.load(std::memory_order_acquire);
        }
    }
    return 0;
}

static void ngx_forget_handle(const void* handle) {
    if (!handle) return;
    for (auto& s : g_ngx.slots) {
        if (s.handle.load(std::memory_order_acquire) == handle) {
            s.feature_id.store(0, std::memory_order_release);
            s.handle.store(nullptr, std::memory_order_release);
            return;
        }
    }
}

static uint32_t __cdecl hook_ngx_create(void* list, int32_t feature_id, void* params, void** out_handle) {
    HookGuard guard;
    const uint32_t rc = g_orig_ngx_create(list, feature_id, params, out_handle);
    if (guard.active) {
        if (ngx_succeeded(rc) && out_handle && *out_handle) {
            ngx_record_handle(*out_handle, feature_id);
            if (feature_id == kNgxFeatureRayReconstruction) {
                g_ngx.rr_creates.fetch_add(1, std::memory_order_relaxed);
                log_line("NGX CreateFeature: DLSS Ray Reconstruction (feature=13) created OK");
            } else if (feature_id == kNgxFeatureSuperSampling) {
                g_ngx.sr_creates.fetch_add(1, std::memory_order_relaxed);
                log_line("NGX CreateFeature: DLSS Super Resolution (feature=1) created OK");
            } else if (feature_id == kNgxFeatureFrameGeneration) {
                g_ngx.fg_creates.fetch_add(1, std::memory_order_relaxed);
            }
        } else if (feature_id == kNgxFeatureRayReconstruction) {
            g_ngx.rr_create_fails.fetch_add(1, std::memory_order_relaxed);
            g_ngx.last_rr_err.store(rc, std::memory_order_relaxed);
            log_line("NGX CreateFeature: DLSS Ray Reconstruction FAILED (rc=0x%08X)", rc);
        }
    }
    return rc;
}

static uint32_t __cdecl hook_ngx_evaluate(void* list, const void* handle, const void* params, const void* progress) {
    HookGuard guard;
    const int32_t feat = guard.active ? ngx_lookup_feature(handle) : 0;
    const uint32_t rc = g_orig_ngx_evaluate(list, handle, params, progress);
    if (guard.active) {
        const uint64_t now = GetTickCount64();
        if (feat == kNgxFeatureRayReconstruction) {
            if (ngx_succeeded(rc)) {
                g_ngx.rr_evals.fetch_add(1, std::memory_order_relaxed);
                g_ngx.last_rr_eval_ms.store(now, std::memory_order_release);
            } else {
                g_ngx.rr_eval_fails.fetch_add(1, std::memory_order_relaxed);
                g_ngx.last_rr_err.store(rc, std::memory_order_relaxed);
            }
        } else if (feat == kNgxFeatureSuperSampling) {
            if (ngx_succeeded(rc)) {
                g_ngx.sr_evals.fetch_add(1, std::memory_order_relaxed);
                g_ngx.last_sr_eval_ms.store(now, std::memory_order_release);
            }
        } else if (feat == kNgxFeatureFrameGeneration) {
            if (ngx_succeeded(rc)) {
                g_ngx.fg_evals.fetch_add(1, std::memory_order_relaxed);
                g_ngx.last_fg_eval_ms.store(now, std::memory_order_release);
            }
        } else if (ngx_succeeded(rc)) {
            g_ngx.unknown_evals.fetch_add(1, std::memory_order_relaxed);
            g_ngx.last_unknown_eval_ms.store(now, std::memory_order_release);
        }
    }
    return rc;
}

static uint32_t __cdecl hook_ngx_release(void* handle) {
    HookGuard guard;
    if (guard.active) {
        ngx_forget_handle(handle);
    }
    return g_orig_ngx_release(handle);
}

static UpscalerLiveState query_upscaler_live_state(bool* out_fg_active = nullptr) {
    const uint64_t now = GetTickCount64();
    const uint64_t rr_ms  = g_ngx.last_rr_eval_ms.load(std::memory_order_acquire);
    const uint64_t sr_ms  = g_ngx.last_sr_eval_ms.load(std::memory_order_acquire);
    const uint64_t fg_ms  = g_ngx.last_fg_eval_ms.load(std::memory_order_acquire);
    const uint64_t unk_ms = g_ngx.last_unknown_eval_ms.load(std::memory_order_acquire);
    const bool rr_active  = (g_ngx.rr_evals.load(std::memory_order_relaxed) > 0 && now >= rr_ms && (now - rr_ms) < 2500);
    const bool sr_active  = (g_ngx.sr_evals.load(std::memory_order_relaxed) > 0 && now >= sr_ms && (now - sr_ms) < 2500);
    const bool fg_active  = (g_ngx.fg_evals.load(std::memory_order_relaxed) > 0 && now >= fg_ms && (now - fg_ms) < 2500);
    const bool unk_active = (g_ngx.unknown_evals.load(std::memory_order_relaxed) > 0 && now >= unk_ms && (now - unk_ms) < 2500);
    if (out_fg_active) *out_fg_active = fg_active;

    if (!g_ngx.hooked.load(std::memory_order_acquire)) {
        return UpscalerLiveState::UnknownNoNgx;
    }
    if (rr_active) {
        return UpscalerLiveState::DlssRrActive;
    }
    if (sr_active) {
        const bool rr_was_tried =
            g_ngx.rr_creates.load(std::memory_order_relaxed) > 0 ||
            g_ngx.rr_create_fails.load(std::memory_order_relaxed) > 0 ||
            g_ngx.rr_eval_fails.load(std::memory_order_relaxed) > 0 ||
            g_ngx.dlssd_loaded.load(std::memory_order_relaxed);
        return rr_was_tried ? UpscalerLiveState::DlssRrDrop : UpscalerLiveState::DlssSrOnly;
    }
    if (unk_active) {
        return UpscalerLiveState::DlssLateAttach;
    }
    return UpscalerLiveState::IdleNoEvals;
}

static bool should_protect_sr_denoiser(const Config& cfg) {
    if (!cfg.master_enable || !cfg.tune_sr_reflections || cfg.sr_denoiser_enable) return false;
    if (!cfg.auto_protect_rr_fallback) return false;
    const UpscalerLiveState st = query_upscaler_live_state();
    // Only engage fallback protection when we have positive proof DLSS-SR is running instead of DLSS-RR
    return (st == UpscalerLiveState::DlssRrDrop || st == UpscalerLiveState::DlssSrOnly);
}

static std::string get_rr_preset_env_label() {
    char buf[64] = {};
    DWORD n = GetEnvironmentVariableA("LARP_DLSS_RR_PRESET", buf, static_cast<DWORD>(sizeof(buf)));
    if (n == 0 || n >= sizeof(buf)) {
        return "Driver Default";
    }
    std::string s(buf, n);
    if (s.size() == 1 && ((s[0] >= 'a' && s[0] <= 'z') || (s[0] >= 'A' && s[0] <= 'Z'))) {
        char up = static_cast<char>(s[0] >= 'a' ? s[0] - 32 : s[0]);
        return std::string("Preset ") + up;
    }
    return s;
}

// ---------------------------------------------------------------------------
// INI persistence
// ---------------------------------------------------------------------------
static char* trim_ws(char* s) {
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') ++s;
    size_t n = std::strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) {
        s[--n] = '\0';
    }
    return s;
}

static void save_config(const Config& c) {
    FILE* f = _wfopen(g_ini_path.c_str(), L"w");
    if (!f) return;
    fprintf(f, "[LarpRtUltra]\n");
    fprintf(f, "ConfigVersion=%d\n", kCurrentCfgVersion);
    fprintf(f, "MasterEnable=%d\n", c.master_enable ? 1 : 0);
    fprintf(f, "AutoApplyOnAttach=%d\n", c.auto_apply_on_attach ? 1 : 0);
    fprintf(f, "Preset=%d\n", c.active_preset);
    fprintf(f, "OverrideEngineSettings=%d\n", c.override_engine_settings ? 1 : 0);
    fprintf(f, "GiQuality=%d\n", c.gi_quality);
    fprintf(f, "Q3ProbeMode=%d\n", c.q3_probe_mode);
    fprintf(f, "Q2HybridUpgrades=%d\n", c.q2_hybrid_upgrades ? 1 : 0);
    fprintf(f, "Q2Rtgi8pxProbes=%d\n", c.q2_rtgi_8px_probes ? 1 : 0);
    fprintf(f, "FixQ3NanBug=%d\n", c.fix_q3_nan_bug ? 1 : 0);
    fprintf(f, "Q3NanMode=%d\n", c.q3_nan_mode);
    fprintf(f, "BvhQuality=%d\n", c.bvh_quality);
    fprintf(f, "DirShadowQuality=%d\n", c.dir_shadow_quality);
    fprintf(f, "LocalShadowQuality=%d\n", c.local_shadow_quality);
    fprintf(f, "RtDirShadows=%d\n", c.rt_dir_shadows);
    fprintf(f, "RtLocalShadows=%d\n", c.rt_local_shadows);
    fprintf(f, "ShadowSoftShadows=%d\n", c.shadow_soft_shadows);
    fprintf(f, "RtLodLightShadows=%d\n", c.rt_lod_light_shadows ? 1 : 0);
    fprintf(f, "RtDynamicShadows=%d\n", c.rt_dynamic_shadows ? 1 : 0);
    fprintf(f, "KeepSoftShadowsSafe=%d\n", c.keep_soft_shadows_safe ? 1 : 0);
    fprintf(f, "WorldHeightShadows=%.3f\n", static_cast<double>(c.world_height_shadows));
    fprintf(f, "LodScale=%.3f\n", static_cast<double>(c.lod_scale));
    fprintf(f, "TexLodScale=%.3f\n", static_cast<double>(c.tex_lod_scale));
    fprintf(f, "ManualMipBias=%.3f\n", static_cast<double>(c.manual_mip_bias));
    fprintf(f, "DisableVrs=%d\n", c.disable_vrs ? 1 : 0);
    fprintf(f, "TuneSrReflections=%d\n", c.tune_sr_reflections ? 1 : 0);
    fprintf(f, "SrDenoiserEnable=%d\n", c.sr_denoiser_enable ? 1 : 0);
    fprintf(f, "AutoProtectRrFallback=%d\n", c.auto_protect_rr_fallback ? 1 : 0);
    fprintf(f, "SrSpatialSteps=%d\n", c.sr_spatial_steps);
    fprintf(f, "SrTempSampleCap=%d\n", c.sr_temp_sample_cap);
    fprintf(f, "SrTemporalRamp=%.3f\n", static_cast<double>(c.sr_temporal_ramp));
    fprintf(f, "SrMinBlendAlpha=%.3f\n", static_cast<double>(c.sr_min_blend_alpha));
    fprintf(f, "SrMinAlphaScale=%.3f\n", static_cast<double>(c.sr_min_alpha_scale));
    fprintf(f, "SrTraceDistScale=%.3f\n", static_cast<double>(c.sr_trace_dist_scale));
    fprintf(f, "TuneRtgiProbes=%d\n", c.tune_rtgi_probes ? 1 : 0);
    fprintf(f, "RtgiScreenHyst=%.4f\n", static_cast<double>(c.rtgi_screen_hyst));
    fprintf(f, "RtgiScreenWeight=%.3f\n", static_cast<double>(c.rtgi_screen_weight));
    fprintf(f, "RtgiHysteresis1=%.4f\n", static_cast<double>(c.rtgi_hysteresis1));
    fprintf(f, "RtgiHysteresis2=%.4f\n", static_cast<double>(c.rtgi_hysteresis2));
    fprintf(f, "RtgiHysteresis3=%.4f\n", static_cast<double>(c.rtgi_hysteresis3));
    fprintf(f, "RtgiUpdateIters=%d\n", c.rtgi_update_iters);
    fprintf(f, "RtgiUpdateBatch=%d\n", c.rtgi_update_batch);
    fprintf(f, "TuneRtLocalShadows=%d\n", c.tune_rt_local_shadows ? 1 : 0);
    fprintf(f, "RtLocalBlend1=%.3f\n", static_cast<double>(c.rt_local_blend1));
    fprintf(f, "RtLocalBlendBase1=%.3f\n", static_cast<double>(c.rt_local_blend_base1));
    fprintf(f, "RtLocalBlendBase2=%.3f\n", static_cast<double>(c.rt_local_blend_base2));
    fprintf(f, "TightenCascadeBias=%d\n", c.tighten_cascade_bias ? 1 : 0);
    fprintf(f, "VerboseLog=%d\n", c.verbose_log ? 1 : 0);
    fclose(f);
}

static void clamp_config(Config& c) {
    c.active_preset        = std::clamp(c.active_preset, 0, 4);
    c.gi_quality           = std::clamp(c.gi_quality, 0, 3);
    c.q3_probe_mode        = std::clamp(c.q3_probe_mode, 0, 2);
    c.q3_nan_mode          = std::clamp(c.q3_nan_mode, 0, 1);
    c.bvh_quality          = std::clamp(c.bvh_quality, 0, 4);
    c.dir_shadow_quality   = std::clamp(c.dir_shadow_quality, 0, 3);
    c.local_shadow_quality = std::clamp(c.local_shadow_quality, 0, 3);
    c.rt_dir_shadows       = std::clamp(c.rt_dir_shadows, 1, 3);
    c.rt_local_shadows     = std::clamp(c.rt_local_shadows, 0, 3);
    c.shadow_soft_shadows  = std::clamp(c.shadow_soft_shadows, 0, 3);
    c.world_height_shadows = std::clamp(c.world_height_shadows, 0.0f, 3.0f);
    c.lod_scale            = std::clamp(c.lod_scale, 1.0f, 3.0f);
    c.tex_lod_scale        = std::clamp(c.tex_lod_scale, 1.0f, 2.0f);
    c.manual_mip_bias      = std::clamp(c.manual_mip_bias, -2.0f, 0.0f);
    c.sr_spatial_steps     = std::clamp(c.sr_spatial_steps, 0, 16);
    c.sr_temp_sample_cap   = std::clamp(c.sr_temp_sample_cap, 1, 16);
    c.sr_temporal_ramp     = std::clamp(c.sr_temporal_ramp, 1.0f, 16.0f);
    c.sr_min_blend_alpha   = std::clamp(c.sr_min_blend_alpha, 0.02f, 0.75f);
    c.sr_min_alpha_scale   = std::clamp(c.sr_min_alpha_scale, 0.5f, 8.0f);
    c.sr_trace_dist_scale  = std::clamp(c.sr_trace_dist_scale, 0.5f, 4.0f);
    c.rtgi_screen_hyst     = std::clamp(c.rtgi_screen_hyst, 0.65f, 0.995f);
    c.rtgi_screen_weight   = std::clamp(c.rtgi_screen_weight, 1.0f, 12.0f);
    c.rtgi_hysteresis1     = std::clamp(c.rtgi_hysteresis1, 0.70f, 0.995f);
    c.rtgi_hysteresis2     = std::clamp(c.rtgi_hysteresis2, 0.70f, 0.99f);
    c.rtgi_hysteresis3     = std::clamp(c.rtgi_hysteresis3, 0.70f, 0.99f);
    c.rtgi_update_iters    = std::clamp(c.rtgi_update_iters, 1, 4);
    c.rtgi_update_batch    = std::clamp(c.rtgi_update_batch, 4, 32);
    c.rt_local_blend1      = std::clamp(c.rt_local_blend1, 0.25f, 1.0f);
    c.rt_local_blend_base1 = std::clamp(c.rt_local_blend_base1, 0.05f, 1.0f);
    c.rt_local_blend_base2 = std::clamp(c.rt_local_blend_base2, 0.10f, 1.0f);
}

static void load_config() {
    FILE* f = _wfopen(g_ini_path.c_str(), L"r");
    if (!f) {
        std::lock_guard<std::mutex> lk(g_cfg_mutex);
        g_cfg = make_preset(Preset::Max5090Rr);
        g_verbose_log.store(g_cfg.verbose_log, std::memory_order_relaxed);
        save_config(g_cfg);
        return;
    }
    Config c = make_preset(Preset::Max5090Rr);
    int cfg_version = 1;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        char* eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        const char* k = trim_ws(line);
        const char* v = trim_ws(eq + 1);
        auto as_bool  = [&]() { return atoi(v) != 0; };
        auto as_int   = [&]() { return atoi(v); };
        auto as_float = [&]() { return static_cast<float>(atof(v)); };

        if      (strcmp(k, "ConfigVersion") == 0)          cfg_version = as_int();
        else if (strcmp(k, "MasterEnable") == 0)           c.master_enable = as_bool();
        else if (strcmp(k, "AutoApplyOnAttach") == 0)      c.auto_apply_on_attach = as_bool();
        else if (strcmp(k, "Preset") == 0)                 c.active_preset = as_int();
        else if (strcmp(k, "OverrideEngineSettings") == 0) c.override_engine_settings = as_bool();
        else if (strcmp(k, "GiQuality") == 0)              c.gi_quality = as_int();
        else if (strcmp(k, "Q3ProbeMode") == 0)            c.q3_probe_mode = as_int();
        else if (strcmp(k, "Q2HybridUpgrades") == 0)       c.q2_hybrid_upgrades = as_bool();
        else if (strcmp(k, "Q2Rtgi8pxProbes") == 0)        c.q2_rtgi_8px_probes = as_bool();
        else if (strcmp(k, "FixQ3NanBug") == 0)            c.fix_q3_nan_bug = as_bool();
        else if (strcmp(k, "Q3NanMode") == 0)              c.q3_nan_mode = as_int();
        else if (strcmp(k, "BvhQuality") == 0)             c.bvh_quality = as_int();
        else if (strcmp(k, "DirShadowQuality") == 0)       c.dir_shadow_quality = as_int();
        else if (strcmp(k, "LocalShadowQuality") == 0)     c.local_shadow_quality = as_int();
        else if (strcmp(k, "RtDirShadows") == 0)           c.rt_dir_shadows = as_int();
        else if (strcmp(k, "RtLocalShadows") == 0)         c.rt_local_shadows = as_int();
        else if (strcmp(k, "ShadowSoftShadows") == 0)      c.shadow_soft_shadows = as_int();
        else if (strcmp(k, "RtLodLightShadows") == 0)      c.rt_lod_light_shadows = as_bool();
        else if (strcmp(k, "RtDynamicShadows") == 0)       c.rt_dynamic_shadows = as_bool();
        else if (strcmp(k, "KeepSoftShadowsSafe") == 0)    c.keep_soft_shadows_safe = as_bool();
        else if (strcmp(k, "WorldHeightShadows") == 0)     c.world_height_shadows = as_float();
        else if (strcmp(k, "LodScale") == 0)               c.lod_scale = as_float();
        else if (strcmp(k, "TexLodScale") == 0)            c.tex_lod_scale = as_float();
        else if (strcmp(k, "ManualMipBias") == 0)          c.manual_mip_bias = as_float();
        else if (strcmp(k, "DisableVrs") == 0)             c.disable_vrs = as_bool();
        else if (strcmp(k, "TuneSrReflections") == 0)      c.tune_sr_reflections = as_bool();
        else if (strcmp(k, "SrDenoiserEnable") == 0)       c.sr_denoiser_enable = as_bool();
        else if (strcmp(k, "AutoProtectRrFallback") == 0)  c.auto_protect_rr_fallback = as_bool();
        else if (strcmp(k, "SrSpatialSteps") == 0)         c.sr_spatial_steps = as_int();
        else if (strcmp(k, "SrTempSampleCap") == 0)        c.sr_temp_sample_cap = as_int();
        else if (strcmp(k, "SrTemporalRamp") == 0)         c.sr_temporal_ramp = as_float();
        else if (strcmp(k, "SrMinBlendAlpha") == 0)        c.sr_min_blend_alpha = as_float();
        else if (strcmp(k, "SrMinAlphaScale") == 0)        c.sr_min_alpha_scale = as_float();
        else if (strcmp(k, "SrTraceDistScale") == 0)       c.sr_trace_dist_scale = as_float();
        else if (strcmp(k, "TuneRtgiProbes") == 0)         c.tune_rtgi_probes = as_bool();
        else if (strcmp(k, "RtgiScreenHyst") == 0)         c.rtgi_screen_hyst = as_float();
        else if (strcmp(k, "RtgiScreenWeight") == 0)       c.rtgi_screen_weight = as_float();
        else if (strcmp(k, "RtgiHysteresis1") == 0)        c.rtgi_hysteresis1 = as_float();
        else if (strcmp(k, "RtgiHysteresis2") == 0)        c.rtgi_hysteresis2 = as_float();
        else if (strcmp(k, "RtgiHysteresis3") == 0)        c.rtgi_hysteresis3 = as_float();
        else if (strcmp(k, "RtgiUpdateIters") == 0)        c.rtgi_update_iters = as_int();
        else if (strcmp(k, "RtgiUpdateBatch") == 0)        c.rtgi_update_batch = as_int();
        else if (strcmp(k, "TuneRtLocalShadows") == 0)     c.tune_rt_local_shadows = as_bool();
        else if (strcmp(k, "RtLocalBlend1") == 0)          c.rt_local_blend1 = as_float();
        else if (strcmp(k, "RtLocalBlendBase1") == 0)      c.rt_local_blend_base1 = as_float();
        else if (strcmp(k, "RtLocalBlendBase2") == 0)      c.rt_local_blend_base2 = as_float();
        else if (strcmp(k, "TightenCascadeBias") == 0)     c.tighten_cascade_bias = as_bool();
        else if (strcmp(k, "VerboseLog") == 0)             c.verbose_log = as_bool();
    }
    fclose(f);

    if (cfg_version < kCurrentCfgVersion) {
        // Migrate v1-v3 INI to clean v4 defaults: block-free RT local shadows=0, auto-apply on launch,
        // and clean 5090 DLSS-RR Pass-Through with live NGX auto-protection.
        bool prev_log = c.verbose_log;
        c = make_preset(Preset::Max5090Rr);
        c.auto_apply_on_attach = true;
        c.verbose_log = prev_log;
        save_config(c);
    }

    clamp_config(c);
    std::lock_guard<std::mutex> lk(g_cfg_mutex);
    g_cfg = c;
    g_verbose_log.store(c.verbose_log, std::memory_order_relaxed);
}

static Config snapshot_config() {
    std::lock_guard<std::mutex> lk(g_cfg_mutex);
    return g_cfg;
}

// ---------------------------------------------------------------------------
// SEH-guarded memory helpers & PE module discovery
// ---------------------------------------------------------------------------
static bool seh_check_pe(uintptr_t base, uint32_t* out_size) {
    __try {
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
        if (dos->e_lfanew <= 0 || dos->e_lfanew > 0x1000) return false;
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
        if (nt->FileHeader.TimeDateStamp != kExpectedTimestamp) return false;
        if (nt->OptionalHeader.SizeOfImage < kMinImageSize) return false;
        if (out_size) *out_size = nt->OptionalHeader.SizeOfImage;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool seh_match_bytes(uintptr_t addr, const uint8_t* expected, size_t len) {
    __try {
        return std::memcmp(reinterpret_cast<const void*>(addr), expected, len) == 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static uintptr_t find_target_module(uint32_t* out_size) {
    HMODULE mods[1024];
    DWORD needed = 0;
    if (EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &needed)) {
        size_t count = std::min<size_t>(needed / sizeof(HMODULE), 1024);
        for (size_t i = 0; i < count; ++i) {
            auto base = reinterpret_cast<uintptr_t>(mods[i]);
            uint32_t sz = 0;
            if (seh_check_pe(base, &sz)) {
                if (out_size) *out_size = sz;
                return base;
            }
        }
    }
    MEMORY_BASIC_INFORMATION mbi{};
    uintptr_t cur = 0x10000;
    while (VirtualQuery(reinterpret_cast<LPCVOID>(cur), &mbi, sizeof(mbi)) == sizeof(mbi)) {
        if (mbi.State == MEM_COMMIT &&
            (mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE)) &&
            !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) &&
            mbi.BaseAddress == mbi.AllocationBase) {
            auto base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
            uint32_t sz = 0;
            if (seh_check_pe(base, &sz)) {
                if (out_size) *out_size = sz;
                return base;
            }
        }
        uintptr_t next = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (next <= cur || next > 0x00007FFFFFFFFFFFULL) break;
        cur = next;
    }
    return 0;
}

template <typename T>
static T read_rel(uintptr_t base, uintptr_t rva_off) {
    return *reinterpret_cast<const T*>(base + rva_off);
}

template <typename T>
static void write_rel(uintptr_t base, uintptr_t rva_off, T val) {
    *reinterpret_cast<T*>(base + rva_off) = val;
}

static bool write_ro_f32x4(uintptr_t addr, const float vals[4]) {
    DWORD oldProt = 0;
    if (!VirtualProtect(reinterpret_cast<LPVOID>(addr), 16, PAGE_READWRITE, &oldProt)) {
        return false;
    }
    std::memcpy(reinterpret_cast<void*>(addr), vals, 16);
    DWORD dummy = 0;
    VirtualProtect(reinterpret_cast<LPVOID>(addr), 16, oldProt, &dummy);
    return true;
}

static uintptr_t get_settings_manager(uintptr_t base) {
    __try {
        uintptr_t holder = *reinterpret_cast<const uintptr_t*>(base + rva::kSettingsMgrHolder);
        if (holder < 0x10000) return 0;
        uintptr_t mgr = *reinterpret_cast<const uintptr_t*>(holder + 8);
        if (mgr < 0x10000) return 0;
        return mgr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

// ---------------------------------------------------------------------------
// Stock backup (SEH-guarded), permanent Q3 QNaN guard, Q2+ hybrid, RAM clarity
// ---------------------------------------------------------------------------
static bool seh_capture_stock(uintptr_t base, StockBackup* out) {
    __try {
        out->bvh_quality       = read_rel<int32_t>(base, rva::kBvhQualityGlobal);
        out->lod_scale         = read_rel<float>(base, rva::kLodScaleGlobal);
        out->tex_lod_scale     = read_rel<float>(base, rva::kTexLodScaleGlobal);
        if (out->lod_scale <= 0.01f || out->lod_scale > 8.0f) out->lod_scale = 1.0f;
        if (out->tex_lod_scale <= 0.01f || out->tex_lod_scale > 8.0f) out->tex_lod_scale = 1.0f;

        out->q2_spacing        = read_rel<int32_t>(base, rva::kRtQualityQ2_00);
        out->q2_mult           = read_rel<int32_t>(base, rva::kRtQualityQ2_04);
        out->q2_scale          = read_rel<float>(base, rva::kRtQualityQ2_0C);
        out->q2_ssr_steps      = read_rel<int32_t>(base, rva::kRtQualityQ2_40);
        out->q2_atlas_dim      = read_rel<int32_t>(base, rva::kRtQualityQ2_F0);
        std::memcpy(out->q2_rough70, kStockQ2Roughness70, 16);

        out->sr_denoiser_enable = 1;
        out->sr_spatial_steps   = read_rel<int32_t>(base, rva::kSrSpatialSteps);
        out->sr_temp_cap1       = read_rel<int32_t>(base, rva::kSrTempSampleCap1);
        out->sr_temp_cap2       = read_rel<int32_t>(base, rva::kSrTempSampleCap2);
        out->sr_temporal_ramp   = 8.0f;
        out->sr_min_blend       = 0.05f;

        out->rtgi_screen_hyst   = 0.995f;
        out->rtgi_screen_wt     = 8.0f;
        out->rtgi_hyst1         = 0.995f;
        out->rtgi_hyst2         = 0.95f;
        out->rtgi_hyst3         = 0.95f;
        out->rtgi_iters         = 1;
        out->rtgi_batch         = 8;

        out->rt_local_b1        = 1.0f;
        out->rt_local_base1     = 0.25f;
        out->rt_local_base2     = 0.75f;
        out->captured           = true;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static void capture_stock_once(uintptr_t base) {
    if (g_stock_ready.load(std::memory_order_acquire)) return;
    StockBackup sb{};
    if (seh_capture_stock(base, &sb)) {
        g_stock = sb;
        g_stock_ready.store(true, std::memory_order_release);
    }
}

// PERMANENT Q3 QNaN + Full-Res Direct SR Mode guard:
// 1) NEVER restores degenerate [1,1,1,1] in Q3+0x60/+0x70/+0x80/+0x90/+0xA0 (even on Vanilla/unload!)
// 2) Sets byte_146B4DF58 = 0 when active GI tier == 3 so SR takes the true full-res direct path
//    (sub_143591060 + inline full-res E710/E720 + direct E210[0] read in sub_1404D6570) instead of
//    running the half-res 2x upscaler (sub_143597640) on full-res buffers (which caused the 8x8 dot grid!).
static void apply_q3_nan_guard(uintptr_t base, const Config& cfg) {
    if (!g_stock_ready.load(std::memory_order_acquire)) return;
    if (!cfg.fix_q3_nan_bug) return;
    const auto safe_vec = (cfg.q3_nan_mode == 1)
        ? std::array<float, 4>{ 0.75f, 1.0f, 0.75f, 0.75f }
        : std::array<float, 4>{ 0.0f, 0.25f, 0.0f, 0.0f };

    // Keep Q3 +0x60 and +0x70 non-degenerate [1.0, 2.0, 1.0, 1.0] (matching Q2 +0x60; avoids 1/epsilon spikes)
    static constexpr float kSafeQ3Rough[4] = { 1.0f, 2.0f, 1.0f, 1.0f };
    auto fix_rough_table = [&](uintptr_t off) {
        float cur[4];
        std::memcpy(cur, reinterpret_cast<const void*>(base + off), 16);
        if (std::fabs(cur[1] - cur[0]) < 1e-4f) {
            std::memcpy(reinterpret_cast<void*>(base + off), kSafeQ3Rough, 16);
            g_stats.q3_nan_fixes.fetch_add(1, std::memory_order_relaxed);
        }
    };
    auto fix_rough_live = [&](uintptr_t off) {
        float cur[4];
        std::memcpy(cur, reinterpret_cast<const void*>(base + off), 16);
        if (std::fabs(cur[1] - cur[0]) < 1e-4f && cur[0] > 0.5f) {
            std::memcpy(reinterpret_cast<void*>(base + off), kSafeQ3Rough, 16);
            g_stats.q3_nan_fixes.fetch_add(1, std::memory_order_relaxed);
        }
    };
    fix_rough_table(rva::kRtQualityQ3_60);
    fix_rough_table(rva::kRtQualityQ3_70);
    fix_rough_live(rva::kSrLiveDF70);
    fix_rough_live(rva::kSrLiveDF80);
    fix_rough_live(rva::kSrLiveDF90);

    auto fix_if_degenerate = [&](uintptr_t off) {
        float cur[4];
        std::memcpy(cur, reinterpret_cast<const void*>(base + off), 16);
        if (cur[0] != safe_vec[0] || cur[1] != safe_vec[1] || cur[0] >= cur[1]) {
            std::memcpy(reinterpret_cast<void*>(base + off), safe_vec.data(), 16);
            g_stats.q3_nan_fixes.fetch_add(1, std::memory_order_relaxed);
        }
    };
    fix_if_degenerate(rva::kRtQualityQ3_80);
    fix_if_degenerate(rva::kRtQualityQ3_90);
    fix_if_degenerate(rva::kRtQualityQ3_A0);

    auto fix_live_if_nan_prone = [&](uintptr_t off) {
        float cur[4];
        std::memcpy(cur, reinterpret_cast<const void*>(base + off), 16);
        if (std::fabs(cur[1] - cur[0]) < 1e-4f && cur[0] > 0.5f) {
            std::memcpy(reinterpret_cast<void*>(base + off), safe_vec.data(), 16);
            g_stats.q3_nan_fixes.fetch_add(1, std::memory_order_relaxed);
        }
    };
    fix_live_if_nan_prone(rva::kSrLiveVec160);
    fix_live_if_nan_prone(rva::kSrLiveVec170);
    fix_live_if_nan_prone(rva::kSrLiveVec180);

    // Sync byte_146B4DF58 to active GI tier: 0 = full-res direct SR (Q3), 1 = half-res 2x upscaler (Q0..Q2)
    const int32_t active_gi = read_rel<int32_t>(base, rva::kSrActiveGiTier);
    const uint8_t want_upscale = (active_gi == 3) ? 0u : 1u;
    if (read_rel<uint8_t>(base, rva::kSrUpscaleMode) != want_upscale) {
        write_rel<uint8_t>(base, rva::kSrUpscaleMode, want_upscale);
    }
}

// Configure Q3 table ScreenProbes density (+0x00/+0x04/+0x0C) & SR caps (+0x2C/+0x30/+0x38)
// while keeping Q3's full-res SR (+0x20/+0x24/+0x28 = 0,0,0) intact!
// Also resets sticky dword_146B4DC88 before re-init so sub_141EE7BC0 never stays trapped at 8px.
static void apply_q3_table_tuning(uintptr_t base, const Config& cfg, bool reset_sticky_clamp) {
    if (!g_stock_ready.load(std::memory_order_acquire)) return;
    int32_t spacing = 8;
    int32_t mult    = 1;
    float   scale   = 4.0f;
    if (cfg.master_enable) {
        if (cfg.q3_probe_mode == 0) {
            spacing = 32; mult = 4; scale = 2.0f;
        } else if (cfg.q3_probe_mode == 1) {
            spacing = 16; mult = 2; scale = 2.0f;
        }
    }
    write_rel<int32_t>(base, rva::kRtQualityQ3_00, spacing);
    write_rel<int32_t>(base, rva::kRtQualityQ3_04, mult);
    write_rel<float>(base,   rva::kRtQualityQ3_0C, scale);

    if (cfg.master_enable && cfg.tune_sr_reflections) {
        const int32_t steps = cfg.sr_denoiser_enable ? cfg.sr_spatial_steps : 0;
        write_rel<int32_t>(base, rva::kRtQualityQ3_2C, cfg.sr_temp_sample_cap);
        write_rel<int32_t>(base, rva::kRtQualityQ3_30, cfg.sr_temp_sample_cap);
        write_rel<int32_t>(base, rva::kRtQualityQ3_38, steps);
    } else {
        write_rel<int32_t>(base, rva::kRtQualityQ3_2C, 16);
        write_rel<int32_t>(base, rva::kRtQualityQ3_30, 16);
        write_rel<int32_t>(base, rva::kRtQualityQ3_38, 16);
    }

    if (reset_sticky_clamp) {
        const int32_t target_clamp = (cfg.master_enable && cfg.gi_quality == 3) ? spacing : 32;
        write_rel<int32_t>(base, rva::kRtgiProbeClamp, target_clamp);
    }
}

// Patch Q3's clean upgrades into Q2 (0x06B4D960) while keeping Q2's stock [0.5,0.75] roughness
// (overwriting Q2 +0x70 to [1.0,2.0] triggers bright 16x16 squares in Q2's half-res SR upscaler!).
static void apply_q2_hybrid_table(uintptr_t base, const Config& cfg) {
    if (!g_stock_ready.load(std::memory_order_acquire)) return;
    std::memcpy(reinterpret_cast<void*>(base + rva::kRtQualityQ2_70), g_stock.q2_rough70, 16);
    if (cfg.master_enable && cfg.q2_hybrid_upgrades) {
        write_rel<int32_t>(base, rva::kRtQualityQ2_40, 32); // SSR max march steps 24 -> 32
        write_rel<int32_t>(base, rva::kRtQualityQ2_F0, 32); // Radiance Cache world probe atlas 16 -> 32

        if (cfg.q2_rtgi_8px_probes) {
            write_rel<int32_t>(base, rva::kRtQualityQ2_00, 8);
            write_rel<int32_t>(base, rva::kRtQualityQ2_04, 1);
            write_rel<float>(base,   rva::kRtQualityQ2_0C, 4.0f);
        } else {
            write_rel<int32_t>(base, rva::kRtQualityQ2_00, g_stock.q2_spacing);
            write_rel<int32_t>(base, rva::kRtQualityQ2_04, g_stock.q2_mult);
            write_rel<float>(base,   rva::kRtQualityQ2_0C, g_stock.q2_scale);
        }
    } else {
        write_rel<int32_t>(base, rva::kRtQualityQ2_00, g_stock.q2_spacing);
        write_rel<int32_t>(base, rva::kRtQualityQ2_04, g_stock.q2_mult);
        write_rel<float>(base,   rva::kRtQualityQ2_0C, g_stock.q2_scale);
        write_rel<int32_t>(base, rva::kRtQualityQ2_40, g_stock.q2_ssr_steps);
        write_rel<int32_t>(base, rva::kRtQualityQ2_F0, g_stock.q2_atlas_dim);
    }
}

static void apply_sr_ram_tuning(uintptr_t base, const Config& cfg, bool in_reset_callback) {
    if (!g_stock_ready.load(std::memory_order_acquire)) return;
    if (cfg.master_enable && cfg.tune_sr_reflections) {
        const bool rr_protect = should_protect_sr_denoiser(cfg);
        g_rr_fallback_protected.store(rr_protect, std::memory_order_release);

        if (rr_protect) {
            // DLSS-RR dropped / not running -> auto-protect crisp SR denoiser so reflections stay clean
            write_rel<uint8_t>(base, rva::kSrDenoiserEnable, 1u);
            write_rel<int32_t>(base, rva::kSrSpatialSteps,   1);
            write_rel<int32_t>(base, rva::kSrTempSampleCap1, 1);
            write_rel<int32_t>(base, rva::kSrTempSampleCap2, 1);
            write_rel<float>(base,   rva::kSrTemporalRamp,   2.0f);
            write_rel<float>(base,   rva::kSrMinBlendAlpha,  0.25f);
            float alpha2[2] = { kStockSrMinAlpha2[0] * 3.0f, kStockSrMinAlpha2[1] * 3.0f };
            std::memcpy(reinterpret_cast<void*>(base + rva::kSrMinAlpha2), alpha2, 8);
        } else {
            write_rel<uint8_t>(base, rva::kSrDenoiserEnable, cfg.sr_denoiser_enable ? 1u : 0u);
            write_rel<int32_t>(base, rva::kSrSpatialSteps,   cfg.sr_denoiser_enable ? cfg.sr_spatial_steps : 0);
            write_rel<int32_t>(base, rva::kSrTempSampleCap1, cfg.sr_temp_sample_cap);
            write_rel<int32_t>(base, rva::kSrTempSampleCap2, cfg.sr_temp_sample_cap);
            write_rel<float>(base,   rva::kSrTemporalRamp,   cfg.sr_temporal_ramp);
            write_rel<float>(base,   rva::kSrMinBlendAlpha,  cfg.sr_min_blend_alpha);

            // 0x06B4DF00 is loaded as a 64-bit qword (2 floats) in sub_14358DF90 — write ONLY 8 bytes!
            float alpha2[2];
            for (int i = 0; i < 2; ++i) {
                alpha2[i] = std::clamp(kStockSrMinAlpha2[i] * cfg.sr_min_alpha_scale, 0.005f, 0.50f);
            }
            std::memcpy(reinterpret_cast<void*>(base + rva::kSrMinAlpha2), alpha2, 8);
        }

        float dist4[4];
        for (int i = 0; i < 4; ++i) {
            dist4[i] = std::clamp(kStockSrTraceDist4[i] * cfg.sr_trace_dist_scale, 50.0f, 600.0f);
        }
        std::memcpy(reinterpret_cast<void*>(base + rva::kSrMaxTraceDist4), dist4, 16);
    } else {
        g_rr_fallback_protected.store(false, std::memory_order_release);
        if (!in_reset_callback) {
            write_rel<uint8_t>(base, rva::kSrDenoiserEnable, g_stock.sr_denoiser_enable);
            write_rel<int32_t>(base, rva::kSrSpatialSteps,   g_stock.sr_spatial_steps);
            write_rel<int32_t>(base, rva::kSrTempSampleCap1, g_stock.sr_temp_cap1);
            write_rel<int32_t>(base, rva::kSrTempSampleCap2, g_stock.sr_temp_cap2);
        }
        write_rel<float>(base, rva::kSrTemporalRamp,  g_stock.sr_temporal_ramp);
        write_rel<float>(base, rva::kSrMinBlendAlpha, g_stock.sr_min_blend);
        std::memcpy(reinterpret_cast<void*>(base + rva::kSrMinAlpha2), kStockSrMinAlpha2, 8);
        std::memcpy(reinterpret_cast<void*>(base + rva::kSrMaxTraceDist4), kStockSrTraceDist4, 16);
    }
}

static void apply_all_ram_tuning(uintptr_t base, const Config& cfg) {
    if (!g_stock_ready.load(std::memory_order_acquire)) return;
    apply_q3_nan_guard(base, cfg);
    apply_q3_table_tuning(base, cfg, false);
    apply_q2_hybrid_table(base, cfg);
    apply_sr_ram_tuning(base, cfg, false);

    if (cfg.master_enable && cfg.tune_rtgi_probes) {
        write_rel<float>(base,    rva::kRtgiScreenHyst,   cfg.rtgi_screen_hyst);
        write_rel<float>(base,    rva::kRtgiScreenWeight, cfg.rtgi_screen_weight);
        write_rel<float>(base,    rva::kRtgiHysteresis1,  cfg.rtgi_hysteresis1);
        write_rel<float>(base,    rva::kRtgiHysteresis2,  cfg.rtgi_hysteresis2);
        write_rel<float>(base,    rva::kRtgiHysteresis3,  cfg.rtgi_hysteresis3);
        write_rel<int32_t>(base,  rva::kRtgiUpdateIters,  cfg.rtgi_update_iters);
        write_rel<uint32_t>(base, rva::kRtgiUpdateBatch,  static_cast<uint32_t>(cfg.rtgi_update_batch));
    } else {
        write_rel<float>(base,    rva::kRtgiScreenHyst,   g_stock.rtgi_screen_hyst);
        write_rel<float>(base,    rva::kRtgiScreenWeight, g_stock.rtgi_screen_wt);
        write_rel<float>(base,    rva::kRtgiHysteresis1,  g_stock.rtgi_hyst1);
        write_rel<float>(base,    rva::kRtgiHysteresis2,  g_stock.rtgi_hyst2);
        write_rel<float>(base,    rva::kRtgiHysteresis3,  g_stock.rtgi_hyst3);
        write_rel<int32_t>(base,  rva::kRtgiUpdateIters,  g_stock.rtgi_iters);
        write_rel<uint32_t>(base, rva::kRtgiUpdateBatch,  g_stock.rtgi_batch);
    }

    if (cfg.master_enable && cfg.tune_rt_local_shadows) {
        write_rel<float>(base, rva::kRtLocalBlend1,     cfg.rt_local_blend1);
        write_rel<float>(base, rva::kRtLocalBlendBase1, cfg.rt_local_blend_base1);
        write_rel<float>(base, rva::kRtLocalBlendBase2, cfg.rt_local_blend_base2);
    } else {
        write_rel<float>(base, rva::kRtLocalBlend1,     g_stock.rt_local_b1);
        write_rel<float>(base, rva::kRtLocalBlendBase1, g_stock.rt_local_base1);
        write_rel<float>(base, rva::kRtLocalBlendBase2, g_stock.rt_local_base2);
    }

    if (cfg.master_enable && cfg.override_engine_settings) {
        write_rel<float>(base, rva::kLodScaleGlobal,    cfg.lod_scale);
        write_rel<float>(base, rva::kTexLodScaleGlobal, cfg.tex_lod_scale);
    } else {
        write_rel<float>(base, rva::kLodScaleGlobal,    g_stock.lod_scale);
        write_rel<float>(base, rva::kTexLodScaleGlobal, g_stock.tex_lod_scale);
    }

    const bool want_bias = (cfg.master_enable && cfg.tighten_cascade_bias);
    if (want_bias && !g_cascade_bias_patched.load(std::memory_order_acquire)) {
        static constexpr float kTightBias[4] = { 0.5f, 0.85f, 1.0f, 1.35f };
        if (write_ro_f32x4(base + rva::kCascadeDepthBias4, kTightBias)) {
            g_cascade_bias_patched.store(true, std::memory_order_release);
        }
    } else if (!want_bias && g_cascade_bias_patched.load(std::memory_order_acquire)) {
        if (write_ro_f32x4(base + rva::kCascadeDepthBias4, kStockCascadeBias4)) {
            g_cascade_bias_patched.store(false, std::memory_order_release);
        }
    }
}

static void restore_all_stock(uintptr_t base) {
    if (!base || !g_stock_ready.load(std::memory_order_acquire)) return;
    Config off = make_preset(Preset::Vanilla);
    // Keep Q3 QNaN guard armed even on Vanilla/unload so Tier 3 can never produce QNaN
    off.fix_q3_nan_bug = true;
    apply_all_ram_tuning(base, off);
}

// ---------------------------------------------------------------------------
// Settings block writer & safe SettingsManager submission
// ---------------------------------------------------------------------------
static void patch_settings_block(uint8_t* outer_block, const Config& cfg, int32_t override_gi_opt = -1) {
    auto put_i32 = [&](size_t off, int32_t v)  { std::memcpy(outer_block + off, &v, 4); };
    auto put_f32 = [&](size_t off, float v)    { std::memcpy(outer_block + off, &v, 4); };
    auto put_u8  = [&](size_t off, uint8_t v)  { outer_block[off] = v; };

    int32_t cur_rt_local = 0;
    std::memcpy(&cur_rt_local, outer_block + set_off::kRtLocalShadows, 4);

    const int32_t target_gi = (override_gi_opt >= 0) ? override_gi_opt : cfg.gi_quality;
    put_i32(set_off::kGiQuality,          target_gi);
    put_i32(set_off::kBvhQuality,         cfg.bvh_quality);
    put_i32(set_off::kDirShadowQuality,   cfg.dir_shadow_quality);
    put_i32(set_off::kLocalShadowQuality, cfg.local_shadow_quality);
    put_i32(set_off::kRtDirShadows,       cfg.rt_dir_shadows);

    // CRITICAL SAFETY GUARD: sub_145B28160 allocates qword_1484CEA58 ONCE at boot
    // (1 slot when rt_local_shadows==0, 33 slots when >0). Flipping 0 -> >0 live crashes!
    // Flipping >0 -> 0 (down to clean Low) is safe because the 33-slot pool is already allocated.
    if (cur_rt_local > 0) {
        const int32_t safe_local = std::clamp(cfg.rt_local_shadows, 0, 3);
        put_i32(set_off::kRtLocalShadows,    safe_local);
        put_u8 (set_off::kRtLodLightShadows, (safe_local > 0 && cfg.rt_lod_light_shadows) ? 1u : 0u);
    } else {
        put_i32(set_off::kRtLocalShadows,    0);
        put_u8 (set_off::kRtLodLightShadows, 0u);
    }
    put_u8(set_off::kRtDynamicShadows, cfg.rt_dynamic_shadows ? 1u : 0u);

    const int32_t target_soft = cfg.keep_soft_shadows_safe ? 0 : std::clamp(cfg.shadow_soft_shadows, 0, 3);
    put_i32(set_off::kShadowSoftShadows,  target_soft);
    put_f32(set_off::kWorldHeightShadow,  cfg.world_height_shadows);
    put_f32(set_off::kLodScale,           cfg.lod_scale);
    put_f32(set_off::kTexLodScaleGlobal,  cfg.tex_lod_scale);
    put_f32(set_off::kManualMipBias,      cfg.manual_mip_bias);
    put_u8 (set_off::kVrsEnabled,         cfg.disable_vrs ? 0u : 1u);
}

// Returns: 1 = submitted & accepted (or unchanged), 0 = manager busy (retry next frame), -1 = disabled/invalid
static int try_submit_settings_on_render_thread(uintptr_t base, const Config& cfg, bool is_vanilla_revert) {
    if (!is_vanilla_revert && (!cfg.master_enable || !cfg.override_engine_settings)) return -1;
    uintptr_t mgr = get_settings_manager(base);
    if (!mgr) return 0;

    __try {
        const uint8_t pending = *reinterpret_cast<const uint8_t*>(mgr + mgr_off::kPendingFlag);
        const uint8_t restart = *reinterpret_cast<const uint8_t*>(mgr + mgr_off::kRestartFlag);
        if (pending != 0 || restart != 0) return 0; // retry next frame

        uint8_t block[kSettingsBlockSize];
        std::memcpy(block, reinterpret_cast<const void*>(mgr + mgr_off::kCurrentBlock), kSettingsBlockSize);

        int32_t cur_gi = -1;
        std::memcpy(&cur_gi, block + set_off::kGiQuality, 4);

        // Ensure Q3 QNaN guard, Q3 probe table (plus sticky DC88 clamp reset) & Q2+ hybrid table are live BEFORE frame reset
        apply_q3_nan_guard(base, cfg);
        apply_q3_table_tuning(base, cfg, true);
        apply_q2_hybrid_table(base, cfg);

        // If user changed Q2/Q3 table parameters (e.g. Q3 32px/16px/8px ScreenProbes) while ALREADY on that tier,
        // bounce GI tier (Q3 -> Q2 -> Q3 or Q2 -> Q1 -> Q2) so SettingsManager triggers a clean probe re-init!
        int32_t override_gi = -1;
        if (!is_vanilla_revert && g_q2_bounce_needed.load(std::memory_order_acquire) &&
            ((cur_gi == 2 && cfg.gi_quality == 2) || (cur_gi == 3 && cfg.gi_quality == 3))) {
            override_gi = (cur_gi == 3) ? 2 : 1;
            g_q2_bounce_needed.store(false, std::memory_order_release);
            g_q2_bounce_return.store(true, std::memory_order_release);
            log_line("RT table changed while already on Q%d — bouncing Q%d -> Q%d -> Q%d for clean probe re-init",
                     cur_gi, cur_gi, override_gi, cur_gi);
        } else {
            g_q2_bounce_needed.store(false, std::memory_order_release);
        }

        patch_settings_block(block, cfg, override_gi);

        uintptr_t vtable = *reinterpret_cast<const uintptr_t*>(mgr);
        if (vtable < 0x10000) return -1;
        auto fn_set = reinterpret_cast<FnMgrSet>(*reinterpret_cast<const uintptr_t*>(vtable + mgr_off::kVtableSet));
        if (!fn_set) return -1;

        const uint8_t changed = fn_set(mgr, block);
        if (changed != 0) {
            g_stats.mgr_submits.fetch_add(1, std::memory_order_relaxed);
            log_line("Submitted engine settings via SettingsManager (gi=%d q2hyb=%d 8px=%d bvh=%d sun=%d rtloc=%d lod=%.2f tex=%.2f mip=%.2f)",
                     (override_gi >= 0 ? override_gi : cfg.gi_quality),
                     cfg.q2_hybrid_upgrades ? 1 : 0, cfg.q2_rtgi_8px_probes ? 1 : 0,
                     cfg.bvh_quality, cfg.dir_shadow_quality, cfg.rt_local_shadows,
                     static_cast<double>(cfg.lod_scale), static_cast<double>(cfg.tex_lod_scale),
                     static_cast<double>(cfg.manual_mip_bias));
        } else {
            log_line("SettingsManager::Set returned unchanged (0) — engine settings already match");
        }
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

static bool seh_capture_telemetry(uintptr_t base, LiveTelemetry* out) {
    LiveTelemetry t{};
    __try {
        t.active_bvh_quality   = read_rel<int32_t>(base, rva::kBvhQualityGlobal);
        t.active_lod_scale     = read_rel<float>(base, rva::kLodScaleGlobal);
        t.active_tex_lod_scale = read_rel<float>(base, rva::kTexLodScaleGlobal);
        t.q2_ssr_steps         = read_rel<int32_t>(base, rva::kRtQualityQ2_40);
        t.q2_atlas_dim         = read_rel<int32_t>(base, rva::kRtQualityQ2_F0);
        t.q2_rtgi_spacing      = read_rel<int32_t>(base, rva::kRtQualityQ2_00);
        t.live_rtgi_spacing    = read_rel<int32_t>(base, rva::kRtgiActiveSpacing);
        t.sr_denoiser_on       = read_rel<uint8_t>(base, rva::kSrDenoiserEnable);
        t.sr_upscale_mode      = read_rel<uint8_t>(base, rva::kSrUpscaleMode);
        t.sr_active_gi_tier    = read_rel<int32_t>(base, rva::kSrActiveGiTier);
        t.sr_spatial_steps     = read_rel<int32_t>(base, rva::kSrSpatialSteps);
        t.sr_temp_cap1         = read_rel<int32_t>(base, rva::kSrTempSampleCap1);
        t.sr_temporal_ramp     = read_rel<float>(base, rva::kSrTemporalRamp);
        t.sr_min_blend         = read_rel<float>(base, rva::kSrMinBlendAlpha);
        float d4[4];
        std::memcpy(d4, reinterpret_cast<const void*>(base + rva::kSrMaxTraceDist4), 16);
        t.sr_trace_dist0 = d4[0];
        t.sr_trace_dist1 = d4[1];
        float v160[4];
        std::memcpy(v160, reinterpret_cast<const void*>(base + rva::kSrLiveVec160), 16);
        t.sr_vec160_0 = v160[0];
        t.sr_vec160_1 = v160[1];
        t.rtgi_screen_hyst = read_rel<float>(base, rva::kRtgiScreenHyst);
        t.rtgi_screen_wt   = read_rel<float>(base, rva::kRtgiScreenWeight);
        t.rtgi_hyst1       = read_rel<float>(base, rva::kRtgiHysteresis1);
        t.rtgi_iters       = read_rel<int32_t>(base, rva::kRtgiUpdateIters);
        t.rtgi_batch       = read_rel<uint32_t>(base, rva::kRtgiUpdateBatch);
        t.rt_local_b1      = read_rel<float>(base, rva::kRtLocalBlend1);
        std::memcpy(t.cascade_bias, reinterpret_cast<const void*>(base + rva::kCascadeDepthBias4), 16);

        uintptr_t mgr = get_settings_manager(base);
        if (mgr) {
            const uint8_t* blk = reinterpret_cast<const uint8_t*>(mgr + mgr_off::kCurrentBlock);
            std::memcpy(&t.active_dir_shadow,    blk + set_off::kDirShadowQuality,   4);
            std::memcpy(&t.active_gi_quality,    blk + set_off::kGiQuality,          4);
            std::memcpy(&t.active_local_shadow,  blk + set_off::kLocalShadowQuality, 4);
            std::memcpy(&t.active_soft_shadow,   blk + set_off::kShadowSoftShadows,  4);
            std::memcpy(&t.active_rt_dir,        blk + set_off::kRtDirShadows,       4);
            std::memcpy(&t.active_rt_local,      blk + set_off::kRtLocalShadows,     4);
            if (g_boot_rt_local_shadows.load(std::memory_order_relaxed) < 0) {
                g_boot_rt_local_shadows.store(t.active_rt_local, std::memory_order_release);
            }
            t.active_rt_lod_light = blk[set_off::kRtLodLightShadows];
            t.active_rt_dyn       = blk[set_off::kRtDynamicShadows];
            t.active_vrs          = blk[set_off::kVrsEnabled];
            std::memcpy(&t.active_mip_bias,      blk + set_off::kManualMipBias,      4);
            std::memcpy(&t.active_height_shadow, blk + set_off::kWorldHeightShadow,  4);
            t.mgr_pending = *reinterpret_cast<const uint8_t*>(mgr + mgr_off::kPendingFlag);
            t.mgr_restart = *reinterpret_cast<const uint8_t*>(mgr + mgr_off::kRestartFlag);
        }
        t.valid = true;
        *out = t;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out->valid = false;
        return false;
    }
}

static void capture_telemetry(uintptr_t base) {
    LiveTelemetry t{};
    seh_capture_telemetry(base, &t);
    std::lock_guard<std::mutex> lk(g_telem_mutex);
    g_telem = t;
}

// ---------------------------------------------------------------------------
// Detours (5 verified non-AVX engine functions — zero larp hook collisions)
// ---------------------------------------------------------------------------
static void __fastcall hook_sr_frame_update() {
    HookGuard guard;
    if (guard.active) {
        const uintptr_t base = g_game_base.load(std::memory_order_acquire);
        if (base) {
            capture_stock_once(base);
            const uint32_t frame = g_stats.frames_seen.fetch_add(1, std::memory_order_relaxed);
            static uint32_t s_applied_gen = 0;
            static Config   s_cached_cfg{};
            const uint32_t gen = g_cfg_generation.load(std::memory_order_acquire);

            if (gen != s_applied_gen) {
                s_cached_cfg = snapshot_config();
                apply_all_ram_tuning(base, s_cached_cfg);
                s_applied_gen = gen;
            } else {
                // Re-enforce Q3 full-res direct SR mode (byte_146B4DF58) and SR RAM tuning every frame
                // because timecycle (sub_1415EB440) can rewrite SR globals on weather/time changes.
                apply_q3_nan_guard(base, s_cached_cfg);
                if (s_cached_cfg.master_enable && s_cached_cfg.tune_sr_reflections) {
                    apply_sr_ram_tuning(base, s_cached_cfg, false);
                }
            }

            if (frame == 120 && !g_did_auto_submit.exchange(true, std::memory_order_acq_rel)) {
                Config cfg = snapshot_config();
                if (cfg.master_enable && cfg.auto_apply_on_attach && cfg.override_engine_settings) {
                    g_req_submit_settings.store(true, std::memory_order_release);
                }
            }

            if (g_q2_bounce_return.load(std::memory_order_acquire)) {
                Config cfg = snapshot_config();
                const int rc = try_submit_settings_on_render_thread(base, cfg, false);
                if (rc != 0) {
                    g_q2_bounce_return.store(false, std::memory_order_release);
                    if (rc > 0) apply_all_ram_tuning(base, cfg);
                }
            } else if (g_req_submit_vanilla.load(std::memory_order_acquire)) {
                Config van = make_preset(Preset::Vanilla);
                const int rc = try_submit_settings_on_render_thread(base, van, true);
                if (rc != 0) {
                    g_req_submit_vanilla.store(false, std::memory_order_release);
                    if (rc > 0) apply_all_ram_tuning(base, van);
                }
            } else if (g_req_submit_settings.load(std::memory_order_acquire)) {
                Config cfg = snapshot_config();
                const int rc = try_submit_settings_on_render_thread(base, cfg, false);
                if (rc != 0) {
                    g_req_submit_settings.store(false, std::memory_order_release);
                    if (rc > 0) apply_all_ram_tuning(base, cfg);
                }
            }

            if ((frame & 7u) == 0u) {
                capture_telemetry(base);
            }
        }
    }
    g_orig_sr_frame_update();
}

static void __fastcall hook_sr_init_reset(int64_t a1) {
    HookGuard guard;
    const uintptr_t base = g_game_base.load(std::memory_order_acquire);
    Config cfg{};
    if (guard.active && base) {
        capture_stock_once(base);
        cfg = snapshot_config();
        apply_q3_nan_guard(base, cfg);
        apply_q3_table_tuning(base, cfg, true);
        apply_q2_hybrid_table(base, cfg);
    }

    g_orig_sr_init_reset(a1);

    if (guard.active && base) {
        if (g_stock_ready.load(std::memory_order_acquire)) {
            g_stock.sr_spatial_steps = read_rel<int32_t>(base, rva::kSrSpatialSteps);
            g_stock.sr_temp_cap1     = read_rel<int32_t>(base, rva::kSrTempSampleCap1);
            g_stock.sr_temp_cap2     = read_rel<int32_t>(base, rva::kSrTempSampleCap2);
        }
        apply_q3_nan_guard(base, cfg);
        apply_sr_ram_tuning(base, cfg, true);
        g_stats.sr_resets_reapplied.fetch_add(1, std::memory_order_relaxed);
        log_line("Re-applied SR clarity, Q2+ hybrid & Q3 NaN guard across frame reset");
    }
}

// Pre-hook on SR_Destroy (0x0358D170): prevents heap double-free when Q3 full-res SR
// aliases E640[i] == E680[i] and E660[i] == E6A0[i] during frame reset or shutdown.
static int64_t __fastcall hook_sr_destroy() {
    HookGuard guard;
    if (guard.active) {
        const uintptr_t base = g_game_base.load(std::memory_order_acquire);
        if (base) {
            auto* bufA  = reinterpret_cast<uint64_t*>(base + rva::kSrTileBufA);
            auto* viewA = reinterpret_cast<uint64_t*>(base + rva::kSrTileViewA);
            auto* bufB  = reinterpret_cast<uint64_t*>(base + rva::kSrTileBufB);
            auto* viewB = reinterpret_cast<uint64_t*>(base + rva::kSrTileViewB);
            int cleared = 0;
            for (int i = 0; i < 3; ++i) {
                if (bufA[i] != 0 && bufA[i] == bufB[i]) {
                    bufA[i] = 0;
                    ++cleared;
                }
                if (viewA[i] != 0 && viewA[i] == viewB[i]) {
                    viewA[i] = 0;
                    ++cleared;
                }
            }
            if (cleared > 0) {
                log_line("SR_Destroy double-free guard: cleared %d aliased Q3 tile pointer(s)", cleared);
            }
        }
    }
    return g_orig_sr_destroy();
}

static void __fastcall hook_bvh_set_global(int32_t quality) {
    HookGuard guard;
    if (guard.active) {
        Config cfg = snapshot_config();
        g_stats.sys_applies.fetch_add(1, std::memory_order_relaxed);
        if (cfg.master_enable && cfg.override_engine_settings) {
            quality = cfg.bvh_quality;
            g_stats.bvh_overrides.fetch_add(1, std::memory_order_relaxed);
        }
    }
    g_orig_bvh_set_global(quality);
}

static int64_t __fastcall hook_bvh_pool_init(uint32_t quality) {
    HookGuard guard;
    if (guard.active) {
        Config cfg = snapshot_config();
        if (cfg.master_enable && cfg.override_engine_settings) {
            quality = static_cast<uint32_t>(cfg.bvh_quality);
            g_stats.bvh_pool_overrides.fetch_add(1, std::memory_order_relaxed);
        }
    }
    return g_orig_bvh_pool_init(quality);
}

static int64_t __fastcall hook_bvh_apply_wrap() {
    HookGuard guard;
    if (guard.active) {
        Config cfg = snapshot_config();
        if (cfg.master_enable && cfg.override_engine_settings) {
            const uintptr_t base = g_game_base.load(std::memory_order_acquire);
            if (base) {
                write_rel<int32_t>(base, rva::kBvhQualityGlobal, cfg.bvh_quality);
                write_rel<float>(base,   rva::kLodScaleGlobal,   cfg.lod_scale);
                write_rel<float>(base,   rva::kTexLodScaleGlobal, cfg.tex_lod_scale);
            }
            g_stats.bvh_overrides.fetch_add(1, std::memory_order_relaxed);
        }
    }
    return g_orig_bvh_apply_wrap();
}

// ---------------------------------------------------------------------------
// Background hook installer (game hooks + _nvngx.dll monitor) & clean teardown
// ---------------------------------------------------------------------------
struct HookSpec {
    const char*    name;
    uintptr_t      rva_off;
    const uint8_t* prologue;
    size_t         prologue_len;
    void*          detour;
    void**         orig;
};

static bool try_install_ngx_hooks() {
    if (g_ngx.hooked.load(std::memory_order_acquire)) return true;
    if (GetModuleHandleW(L"nvngx_dlssd.dll") != nullptr) {
        g_ngx.dlssd_loaded.store(true, std::memory_order_release);
    }
    HMODULE ngx = GetModuleHandleW(L"_nvngx.dll");
    if (!ngx) ngx = GetModuleHandleW(L"nvngx.dll");
    if (!ngx) return false;

    void* p_create = reinterpret_cast<void*>(GetProcAddress(ngx, "NVSDK_NGX_D3D12_CreateFeature"));
    void* p_eval   = reinterpret_cast<void*>(GetProcAddress(ngx, "NVSDK_NGX_D3D12_EvaluateFeature"));
    void* p_rel    = reinterpret_cast<void*>(GetProcAddress(ngx, "NVSDK_NGX_D3D12_ReleaseFeature"));
    if (!p_create || !p_eval || !p_rel) return false;

    if (MH_CreateHook(p_create, reinterpret_cast<void*>(hook_ngx_create), reinterpret_cast<void**>(&g_orig_ngx_create)) != MH_OK) {
        return false;
    }
    if (MH_CreateHook(p_eval, reinterpret_cast<void*>(hook_ngx_evaluate), reinterpret_cast<void**>(&g_orig_ngx_evaluate)) != MH_OK) {
        MH_RemoveHook(p_create);
        return false;
    }
    if (MH_CreateHook(p_rel, reinterpret_cast<void*>(hook_ngx_release), reinterpret_cast<void**>(&g_orig_ngx_release)) != MH_OK) {
        MH_RemoveHook(p_create);
        MH_RemoveHook(p_eval);
        return false;
    }

    if (MH_QueueEnableHook(p_create) != MH_OK ||
        MH_QueueEnableHook(p_eval)   != MH_OK ||
        MH_QueueEnableHook(p_rel)    != MH_OK ||
        MH_ApplyQueued()             != MH_OK) {
        MH_RemoveHook(p_create);
        MH_RemoveHook(p_eval);
        MH_RemoveHook(p_rel);
        return false;
    }

    g_ngx.hooked.store(true, std::memory_order_release);
    log_line("NGX monitor armed on _nvngx.dll (live DLSS-RR / DLSS-SR / DLSS-FG detection active)");
    return true;
}

static void teardown_hooks_safely() {
    if (g_shutting_down.exchange(true, std::memory_order_acq_rel)) return;
    g_stop_thread.store(true, std::memory_order_release);

    if (g_init_thread) {
        WaitForSingleObject(g_init_thread, 2000);
        CloseHandle(g_init_thread);
        g_init_thread = nullptr;
    }

    const uintptr_t base = g_game_base.load(std::memory_order_acquire);
    const bool any_hooks = (g_hooks_installed.exchange(0, std::memory_order_acq_rel) > 0) ||
                           g_ngx.hooked.exchange(false, std::memory_order_acq_rel);
    if (any_hooks) {
        MH_DisableHook(MH_ALL_HOOKS);
        for (int i = 0; i < 200 && g_in_hook.load(std::memory_order_acquire) > 0; ++i) {
            Sleep(1);
        }
        restore_all_stock(base);
        if (g_in_hook.load(std::memory_order_acquire) == 0) {
            MH_Uninitialize();
        }
    } else {
        restore_all_stock(base);
    }
}

static void on_destroy_device(reshade::api::device*) {
    teardown_hooks_safely();
}

static DWORD WINAPI install_hooks_worker(LPVOID) {
    static constexpr uint8_t kProlSrFrame[]   = { 0x56, 0x53, 0x48, 0x83, 0xEC, 0x28 };
    static constexpr uint8_t kProlSrInit[]    = { 0x55, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41 };
    static constexpr uint8_t kProlSrDestroy[] = { 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x28 };
    static constexpr uint8_t kProlBvhWrap[]   = { 0x48, 0x83, 0xEC, 0x28, 0xE8, 0x27, 0x00, 0x00, 0x00 };
    static constexpr uint8_t kProlBvhSet[]    = { 0x89, 0x0D, 0x66, 0x65, 0xC0, 0x00, 0xC3 };
    static constexpr uint8_t kProlBvhPool[]   = { 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53 };

    const HookSpec specs[] = {
        { "sr_frame_update", rva::kFnSrFrameUpdate, kProlSrFrame,   sizeof(kProlSrFrame),   reinterpret_cast<void*>(hook_sr_frame_update), reinterpret_cast<void**>(&g_orig_sr_frame_update) },
        { "sr_init_reset",   rva::kFnSrInitReset,   kProlSrInit,    sizeof(kProlSrInit),    reinterpret_cast<void*>(hook_sr_init_reset),   reinterpret_cast<void**>(&g_orig_sr_init_reset)   },
        { "sr_destroy",      rva::kFnSrDestroy,     kProlSrDestroy, sizeof(kProlSrDestroy), reinterpret_cast<void*>(hook_sr_destroy),      reinterpret_cast<void**>(&g_orig_sr_destroy)      },
        { "bvh_apply_wrap",  rva::kFnBvhApplyWrap,  kProlBvhWrap,   sizeof(kProlBvhWrap),   reinterpret_cast<void*>(hook_bvh_apply_wrap),  reinterpret_cast<void**>(&g_orig_bvh_apply_wrap)  },
        { "bvh_set_global",  rva::kFnBvhSetGlobal,  kProlBvhSet,    sizeof(kProlBvhSet),    reinterpret_cast<void*>(hook_bvh_set_global),  reinterpret_cast<void**>(&g_orig_bvh_set_global)  },
        { "bvh_pool_init",   rva::kFnBvhPoolInit,   kProlBvhPool,   sizeof(kProlBvhPool),   reinterpret_cast<void*>(hook_bvh_pool_init),   reinterpret_cast<void**>(&g_orig_bvh_pool_init)   },
    };

    if (MH_Initialize() != MH_OK) {
        set_status("MinHook initialization failed.");
        return 0;
    }

    uintptr_t base = 0;
    uint32_t  size = 0;
    while (!g_stop_thread.load(std::memory_order_acquire)) {
        // Attach NGX monitor as early as _nvngx.dll appears (before first CreateFeature!)
        try_install_ngx_hooks();
        if (base == 0) {
            base = find_target_module(&size);
            if (base != 0) break;
        }
        Sleep(10);
    }
    if (base == 0 || g_stop_thread.load(std::memory_order_acquire)) return 0;

    g_game_base.store(base, std::memory_order_release);
    g_game_size.store(size, std::memory_order_release);

    for (const auto& s : specs) {
        if (!seh_match_bytes(base + s.rva_off, s.prologue, s.prologue_len)) {
            set_status("Build mismatch at %s (RVA 0x%llX) — hooks aborted safely.",
                       s.name, static_cast<unsigned long long>(s.rva_off));
            log_line("Prologue mismatch at %s RVA 0x%llX", s.name, static_cast<unsigned long long>(s.rva_off));
            return 0;
        }
    }

    // Capture stock values & immediately arm Q3 QNaN/table tuning & Q2+ hybrid table
    capture_stock_once(base);
    {
        Config cfg = snapshot_config();
        apply_q3_nan_guard(base, cfg);
        apply_q3_table_tuning(base, cfg, true);
        apply_q2_hybrid_table(base, cfg);
    }

    int placed = 0;
    for (const auto& s : specs) {
        MH_STATUS st = MH_CreateHook(reinterpret_cast<void*>(base + s.rva_off), s.detour, s.orig);
        if (st != MH_OK) {
            set_status("MH_CreateHook failed for %s (%d)", s.name, static_cast<int>(st));
            return 0;
        }
        if (MH_QueueEnableHook(reinterpret_cast<void*>(base + s.rva_off)) != MH_OK) {
            set_status("MH_QueueEnableHook failed for %s", s.name);
            return 0;
        }
        ++placed;
    }

    if (MH_ApplyQueued() != MH_OK) {
        set_status("MH_ApplyQueued failed.");
        return 0;
    }

    g_hooks_installed.store(placed, std::memory_order_release);
    set_status("Active (%d/6 game hooks armed, Q2+/Q3 NaN & SR_Destroy double-free guards ready)", placed);
    log_line("Installed %d/6 game hooks at base 0x%llX (size 0x%X)",
             placed, static_cast<unsigned long long>(base), size);

    // Continue watching for _nvngx.dll / nvngx_dlssd.dll (often loads 3-10s after D3D12CreateDevice)
    for (int i = 0; i < 1200 && !g_stop_thread.load(std::memory_order_acquire); ++i) {
        if (GetModuleHandleW(L"nvngx_dlssd.dll") != nullptr) {
            g_ngx.dlssd_loaded.store(true, std::memory_order_release);
        }
        if (try_install_ngx_hooks() && g_ngx.dlssd_loaded.load(std::memory_order_relaxed)) {
            break;
        }
        Sleep(50);
    }
    return 0;
}

// ---------------------------------------------------------------------------
// ReShade ImGui Overlay — Crystal-Clear Dashboard + Simple Controls
// ---------------------------------------------------------------------------
static const char* quality_label(int q) {
    switch (q) {
        case 0: return "Low (0)";
        case 1: return "Medium (1)";
        case 2: return "High (2)";
        case 3: return "Ultra (3)";
        case 4: return "PC Ultra+ (4)";
        default: return "Unknown";
    }
}

static bool engine_settings_match_live(const Config& cfg, const LiveTelemetry& t) {
    if (!t.valid) return true;
    if (!cfg.master_enable || !cfg.override_engine_settings) return true;
    if (t.active_gi_quality != cfg.gi_quality) return false;
    if (t.active_bvh_quality != cfg.bvh_quality) return false;
    if (t.active_dir_shadow != cfg.dir_shadow_quality) return false;
    if (t.active_local_shadow != cfg.local_shadow_quality) return false;
    if (t.active_rt_dir != cfg.rt_dir_shadows) return false;
    const int32_t want_soft = cfg.keep_soft_shadows_safe ? 0 : cfg.shadow_soft_shadows;
    if (t.active_soft_shadow != want_soft) return false;
    const int32_t boot_local = g_boot_rt_local_shadows.load(std::memory_order_acquire);
    const int32_t want_local = (boot_local == 0) ? 0 : cfg.rt_local_shadows;
    if (t.active_rt_local != want_local) return false;
    if (cfg.disable_vrs && t.active_vrs != 0) return false;
    return true;
}

static void draw_rt_ultra_overlay(reshade::api::effect_runtime*) {
    const ImVec4 kGreen (0.30f, 0.95f, 0.45f, 1.0f);
    const ImVec4 kCyan  (0.35f, 0.85f, 1.00f, 1.0f);
    const ImVec4 kYellow(1.00f, 0.82f, 0.25f, 1.0f);
    const ImVec4 kRed   (1.00f, 0.32f, 0.32f, 1.0f);
    const ImVec4 kMuted (0.65f, 0.68f, 0.72f, 1.0f);

    LiveTelemetry t{};
    {
        std::lock_guard<std::mutex> lk(g_telem_mutex);
        t = g_telem;
    }
    Config cfgSnap = snapshot_config();

    const int hooks = g_hooks_installed.load(std::memory_order_acquire);
    if (hooks != 6) {
        std::string status;
        {
            std::lock_guard<std::mutex> lk(g_status_mutex);
            status = g_status_msg;
        }
        ImGui::TextColored(kYellow, "Status: %s", status.c_str());
        ImGui::Separator();
    }

    // -----------------------------------------------------------------------
    // 1. LIVE STATUS DASHBOARD (Plain English, Instant At-A-Glance)
    // -----------------------------------------------------------------------
    bool fg_active = false;
    const UpscalerLiveState up_state = query_upscaler_live_state(&fg_active);
    const std::string rr_preset_str = get_rr_preset_env_label();

    ImGui::TextUnformatted("LIVE STATUS");
    ImGui::Separator();

    // Line A: DLSS Ray Reconstruction status
    switch (up_state) {
        case UpscalerLiveState::DlssRrActive:
            ImGui::TextColored(kGreen, "[OK]   DLSS Ray Reconstruction: ACTIVE & WORKING  (Model %s, %llu frames%s)",
                               rr_preset_str.c_str(),
                               static_cast<unsigned long long>(g_ngx.rr_evals.load(std::memory_order_relaxed)),
                               fg_active ? ", DLSS-FG ON" : "");
            break;
        case UpscalerLiveState::DlssRrDrop:
            ImGui::TextColored(kRed, "[WARN] DLSS Ray Reconstruction: FELL BACK TO DLSS-SR!  (RR failed or lost G-buffer)");
            break;
        case UpscalerLiveState::DlssSrOnly:
            ImGui::TextColored(kCyan, "[INFO] Upscaler: DLSS Super Resolution  (Ray Reconstruction is OFF%s)",
                               fg_active ? ", DLSS-FG ON" : "");
            break;
        case UpscalerLiveState::DlssLateAttach:
            ImGui::TextColored(kYellow, "[INFO] DLSS Active (attached after init — toggle Upscaler Mode once in F10 to read RR vs SR%s)",
                               g_ngx.dlssd_loaded.load(std::memory_order_relaxed) ? "; dlssd.dll loaded" : "");
            break;
        case UpscalerLiveState::IdleNoEvals:
            ImGui::TextColored(kMuted, "[WAIT] DLSS / NGX Monitor Armed — waiting for in-game frame...");
            break;
        case UpscalerLiveState::UnknownNoNgx:
        default:
            ImGui::TextColored(kMuted, "[INFO] Upscaler: FSR or Native TAA  (NVIDIA NGX / DLSS not loaded)");
            break;
    }

    // Line B: Base Game Reflection Denoiser status
    if (t.valid) {
        // Line B: Base Game Reflection Denoiser status
        const bool prot = g_rr_fallback_protected.load(std::memory_order_acquire);
        if (t.sr_denoiser_on == 0 && t.sr_spatial_steps == 0) {
            if (up_state == UpscalerLiveState::DlssRrActive ||
                up_state == UpscalerLiveState::IdleNoEvals ||
                up_state == UpscalerLiveState::DlssLateAttach) {
                ImGui::TextColored(kYellow, "[RAW]  Base-Game Reflection Denoiser: BYPASSED  (Experimental raw 1-spp — can look grainy/smeary before DLSS-RR)");
            } else {
                ImGui::TextColored(kRed, "[WARN] Base-Game Reflection Denoiser: OFF while DLSS-RR is NOT active! (Reflections will look noisy)");
            }
        } else if (prot) {
            ImGui::TextColored(kYellow, "[SAFE] Base-Game Reflection Denoiser: AUTO-PROTECTED ON  (RR isn't active, preventing raw noise)");
        } else if (t.sr_spatial_steps <= 2) {
            ImGui::TextColored(kGreen, "[OK]   Base-Game Reflection Denoiser: CRISP (ATrous=%d, Ramp=%.1f, MinA=%.2f — prevents 1-spp speckle before DLSS-RR)",
                               t.sr_spatial_steps, static_cast<double>(t.sr_temporal_ramp), static_cast<double>(t.sr_min_blend));
        } else {
            ImGui::TextColored(kYellow, "[NOTE] Base-Game Reflection Denoiser: HEAVY (ATrous=%d, Ramp=%.1f — higher blur / GPU cost)",
                               t.sr_spatial_steps, static_cast<double>(t.sr_temporal_ramp));
        }

        // Line C: Shadows status
        const int32_t boot_local = g_boot_rt_local_shadows.load(std::memory_order_acquire);
        if (boot_local == 0 && cfgSnap.rt_local_shadows > 0 && cfgSnap.master_enable) {
            ImGui::TextColored(kYellow, "[BOOT] RT Local Shadows: Low (booted at 0 -> 1-slot pool). Set rt_local_shadows = ultra in F10 & restart once!");
        } else {
            ImGui::TextColored(kGreen, "[OK]   Shadows: RT Sun=%s | RT Local=%s | Soft=%s | Sun Atlas=%s",
                               quality_label(t.active_rt_dir), quality_label(t.active_rt_local),
                               quality_label(t.active_soft_shadow), quality_label(t.active_dir_shadow));
        }

        if (t.active_gi_quality == 3) {
            const bool direct_ok = (t.sr_upscale_mode == 0);
            ImGui::TextColored(direct_ok ? kGreen : kYellow,
                               "[Q3]   GI & Reflections: FULL-RES SR + %dpx RTGI  (SR Mode: %s | QNaN + SR_Destroy guards)",
                               t.live_rtgi_spacing,
                               direct_ok ? "FULL-RES DIRECT (DF58=0)" : "HALF-RES UPSCALER (DF58=1!)");
        } else if (t.active_gi_quality == 2) {
            ImGui::TextColored(kCyan, "[Q2+]  GI & Reflections: High+ Q2 Hybrid  (SSR=%d, Atlas=%d, RTGI=%dpx probes)",
                               t.q2_ssr_steps, t.q2_atlas_dim, t.q2_rtgi_spacing);
        } else {
            ImGui::TextColored(kYellow, "[NOTE] GI & Reflections: Stock %s  (Engine settings not applied yet — click a profile below!)",
                               quality_label(t.active_gi_quality));
        }

        // Line D: Active RT / Shadow / LOD summary
        const bool in_sync = engine_settings_match_live(cfgSnap, t);
        ImGui::TextColored(in_sync ? kCyan : kYellow,
                           "Active: BVH=%s | Sun=%s | Local=%s | VRS=%s | LOD=%.2fx | Tex=%.2fx | Mip=%+.2f",
                           quality_label(t.active_bvh_quality),
                           quality_label(t.active_dir_shadow),
                           quality_label(t.active_local_shadow),
                           t.active_vrs ? "ON" : "OFF",
                           static_cast<double>(t.active_lod_scale),
                           static_cast<double>(t.active_tex_lod_scale),
                           static_cast<double>(t.active_mip_bias));
    } else {
        ImGui::TextDisabled("Waiting for render loop telemetry...");
    }

    ImGui::Spacing();
    ImGui::Separator();

    // -----------------------------------------------------------------------
    // 2. ONE-CLICK PROFILES (Applies BOTH RAM + Engine Settings immediately!)
    // -----------------------------------------------------------------------
    bool ram_dirty = false;
    bool engine_apply_requested = false;
    bool vanilla_apply_requested = false;
    bool q2_table_changed = false;
    bool save_ini = false;
    Config cfgCopy{};

    ImGui::TextUnformatted("ONE-CLICK PROFILES (Applies RT, Shadows, Denoiser & LODs Immediately)");
    {
        std::lock_guard<std::mutex> lk(g_cfg_mutex);
        auto preset_btn = [&](const char* label, Preset p, const char* tip) {
            const bool active = (g_cfg.active_preset == static_cast<int>(p));
            if (active) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.16f, 0.56f, 0.28f, 1.0f));
            if (ImGui::Button(label)) {
                bool prev_log   = g_cfg.verbose_log;
                bool prev_auto  = g_cfg.auto_apply_on_attach;
                bool prev_8px   = g_cfg.q2_rtgi_8px_probes;
                bool prev_hyb   = g_cfg.q2_hybrid_upgrades;
                int  prev_q3pm  = g_cfg.q3_probe_mode;
                g_cfg = make_preset(p);
                g_cfg.verbose_log          = prev_log;
                g_cfg.auto_apply_on_attach = prev_auto;
                ram_dirty = true;
                save_ini  = true;
                if (p == Preset::Vanilla) {
                    vanilla_apply_requested = true;
                } else {
                    engine_apply_requested = true;
                    if (g_cfg.q2_rtgi_8px_probes != prev_8px ||
                        g_cfg.q2_hybrid_upgrades != prev_hyb ||
                        g_cfg.q3_probe_mode      != prev_q3pm) {
                        q2_table_changed = true;
                    }
                }
            }
            if (active) ImGui::PopStyleColor();
            if (ImGui::IsItemHovered() && tip) {
                ImGui::SetTooltip("%s", tip);
            }
        };

        preset_btn("True Max Fast (Q3 SR + 32px)", Preset::Max5090Rr,
                   "Recommended Maximum Quality + High FPS: True Full-Res Q3 Reflections (direct DF58=0, zero squares/purple) with 32px RTGI ScreenProbes (avoids Q3's 16x 8px probe FPS cliff!), Hidden BVH Tier 4, Ultra RT Sun/Local/Soft Shadows, Crisp 2-pass SR Denoiser.");
        ImGui::SameLine();
        preset_btn("True Max Ultra (Q3 SR + 16px)", Preset::Max5090Sr,
                   "Heavier RTGI: True Full-Res Q3 Reflections (direct DF58=0) + 16px RTGI ScreenProbes (4x denser RTGI than Q2, 4x faster than native 8px Q3), Hidden BVH Tier 4, Ultra Shadows.");
        ImGui::SameLine();
        preset_btn("Q2+ Hybrid (Clean)", Preset::BalancedUltra,
                   "Half-res Q2 SR (stock [0.5,0.75] roughness so zero squares), SSR=32, Atlas=32, 32px RTGI, BVH Tier 4, Ultra Shadows.");
        ImGui::SameLine();
        preset_btn("Vanilla (Stock)", Preset::Vanilla,
                   "Reverts both live RAM tuning and Engine Settings back to vanilla stock for clean A/B comparison.");

        ImGui::Spacing();

        // Direct Q3 ScreenProbes density selector (instant Q3->Q2->Q3 bounce on click!)
        const char* probe_modes[] = {
            "32px Fast (Full-Res Q3 SR + Q2 RTGI speed)",
            "16px Ultra (Full-Res Q3 SR + 4x RTGI density)",
            "8px Native Q3 (16x probe tiles — very heavy!)"
        };
        if (ImGui::Combo("Q3 RTGI ScreenProbes", &g_cfg.q3_probe_mode, probe_modes, 3)) {
            g_cfg.master_enable = true;
            g_cfg.override_engine_settings = true;
            g_cfg.gi_quality = 3;
            g_cfg.active_preset = static_cast<int>(Preset::Custom);
            q2_table_changed = true;
            engine_apply_requested = true;
            ram_dirty = true;
            save_ini = true;
        }

        // -------------------------------------------------------------------
        // 3. SIMPLE ESSENTIALS (Clean Controls — No Jargon, No Experimental Traps)
        // -------------------------------------------------------------------
        bool bypass_denoiser = !g_cfg.sr_denoiser_enable;
        if (ImGui::Checkbox("Experimental: Bypass Base-Game Reflection Denoiser (Raw 1-spp)", &bypass_denoiser)) {
            g_cfg.master_enable = true;
            g_cfg.tune_sr_reflections = true;
            g_cfg.sr_denoiser_enable = !bypass_denoiser;
            if (bypass_denoiser) {
                g_cfg.sr_spatial_steps   = 0;
                g_cfg.sr_temp_sample_cap = 1;
                g_cfg.sr_temporal_ramp   = 1.5f;
                g_cfg.sr_min_blend_alpha = 0.30f;
                g_cfg.sr_min_alpha_scale = 4.0f;
            } else {
                g_cfg.sr_spatial_steps   = 2;
                g_cfg.sr_temp_sample_cap = 2;
                g_cfg.sr_temporal_ramp   = 3.0f;
                g_cfg.sr_min_blend_alpha = 0.15f;
                g_cfg.sr_min_alpha_scale = 2.0f;
            }
            g_cfg.active_preset = static_cast<int>(Preset::Custom);
            ram_dirty = true;
            save_ini  = true;
        }
        ImGui::SameLine();
        if (ImGui::Checkbox("Auto-protect if RR drops", &g_cfg.auto_protect_rr_fallback)) {
            ram_dirty = true;
            save_ini  = true;
        }

        if (ImGui::Checkbox("Auto-Apply on Game Launch", &g_cfg.auto_apply_on_attach)) {
            save_ini = true;
        }
        ImGui::SameLine();
        const bool needs_sync = t.valid && !engine_settings_match_live(g_cfg, t);
        if (needs_sync) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.75f, 0.50f, 0.08f, 1.0f));
        if (ImGui::Button(needs_sync ? "Apply Engine Settings Now (Out of Sync!)" : "Re-Apply Engine Settings")) {
            g_cfg.master_enable = true;
            g_cfg.override_engine_settings = true;
            engine_apply_requested = true;
            ram_dirty = true;
            save_ini  = true;
        }
        if (needs_sync) ImGui::PopStyleColor();

        if (ImGui::SliderFloat("Object LOD Distance", &g_cfg.lod_scale, 1.0f, 3.0f, "%.2fx")) {
            g_cfg.active_preset = static_cast<int>(Preset::Custom);
            ram_dirty = true;
        }
        if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;

        if (ImGui::SliderFloat("Texture LOD Distance", &g_cfg.tex_lod_scale, 1.0f, 2.0f, "%.2fx")) {
            g_cfg.active_preset = static_cast<int>(Preset::Custom);
            ram_dirty = true;
        }
        if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;

        if (save_ini) cfgCopy = g_cfg;
    }

    ImGui::Spacing();

    // -----------------------------------------------------------------------
    // 4. ADVANCED TUNING & RAW TELEMETRY (Collapsed by Default)
    // -----------------------------------------------------------------------
    if (ImGui::CollapsingHeader("Advanced Tuning & Raw Engine Telemetry")) {
        std::lock_guard<std::mutex> lk(g_cfg_mutex);
        auto mark_custom_click = [&]() {
            g_cfg.active_preset = static_cast<int>(Preset::Custom);
            ram_dirty = true;
            save_ini  = true;
        };
        auto mark_custom_drag = [&]() {
            g_cfg.active_preset = static_cast<int>(Preset::Custom);
            ram_dirty = true;
        };

        if (ImGui::TreeNode("Engine Settings (Requires Apply)")) {
            if (ImGui::Checkbox("Master Enable", &g_cfg.master_enable)) mark_custom_click();
            ImGui::SameLine();
            if (ImGui::Checkbox("Override Engine Settings", &g_cfg.override_engine_settings)) mark_custom_click();

            if (ImGui::SliderInt("GI & SR Tier (3=Full-Res Q3, 2=Q2+ Hybrid)", &g_cfg.gi_quality, 0, 3)) mark_custom_drag();
            if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
            if (g_cfg.gi_quality == 3) {
                ImGui::TextColored(kCyan, "Tier 3 (Full-Res SR + 8px RTGI): QNaN + full-res direct SR (DF58=0) + SR_Destroy guards armed");
            }
            if (ImGui::Checkbox("Q2+ Hybrid Upgrades (SSR=32, Atlas=32, Full Roughness)", &g_cfg.q2_hybrid_upgrades)) {
                mark_custom_click();
                q2_table_changed = true;
            }
            if (ImGui::Checkbox("Experimental: 8px RTGI ScreenProbes (can overflow 65,535 groups at 4K on stock larp)", &g_cfg.q2_rtgi_8px_probes)) {
                mark_custom_click();
                q2_table_changed = true;
            }
            if (ImGui::Checkbox("Permanent Q3 QNaN & Full-Res Direct Guard", &g_cfg.fix_q3_nan_bug)) mark_custom_click();
            ImGui::SameLine();
            const char* nan_modes[] = { "Q2 Proven [0.00..0.25]", "Q1 Range [0.75..1.00]" };
            if (ImGui::Combo("##q3nan", &g_cfg.q3_nan_mode, nan_modes, 2)) mark_custom_click();

            if (ImGui::SliderInt("BVH Quality (4=PC Ultra+ 1.0x HD)", &g_cfg.bvh_quality, 0, 4)) mark_custom_drag();
            if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
            if (ImGui::SliderInt("Sun Shadow Atlas (3=4096x16384)", &g_cfg.dir_shadow_quality, 0, 3)) mark_custom_drag();
            if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
            if (ImGui::SliderInt("Local Shadow Pool (3=1024)", &g_cfg.local_shadow_quality, 0, 3)) mark_custom_drag();
            if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
            if (ImGui::SliderInt("RT Sun Shadows (3=Ultra, Clean)", &g_cfg.rt_dir_shadows, 1, 3)) mark_custom_drag();
            if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;

            const int32_t boot_rt_local = g_boot_rt_local_shadows.load(std::memory_order_acquire);
            if (boot_rt_local == 0) {
                ImGui::TextColored(kYellow, "RT Local Shadows: Booted at Low (0 -> 1-slot pool; set ultra in F10 & restart once to unlock)");
            } else {
                if (ImGui::SliderInt("RT Local Shadows (3=Ultra)", &g_cfg.rt_local_shadows, 0, 3)) mark_custom_drag();
                if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
                if (ImGui::Checkbox("RT Distant/LOD Shadows", &g_cfg.rt_lod_light_shadows)) mark_custom_click();
                ImGui::SameLine();
                if (ImGui::Checkbox("RT Dynamic Shadows", &g_cfg.rt_dynamic_shadows)) mark_custom_click();
            }
            if (ImGui::SliderInt("Soft Shadows (3=Ultra; clean on 1.2.4.2)", &g_cfg.shadow_soft_shadows, 0, 3)) mark_custom_drag();
            if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
            if (ImGui::Checkbox("Legacy 1.2.2/1.2.3 Workaround: Force Soft Shadows = Low", &g_cfg.keep_soft_shadows_safe)) mark_custom_click();
            if (ImGui::SliderFloat("World Height Shadows (0..3)", &g_cfg.world_height_shadows, 0.0f, 3.0f, "%.2f")) mark_custom_drag();
            if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
            if (ImGui::SliderFloat("Manual Texture Mip Bias", &g_cfg.manual_mip_bias, -2.0f, 0.0f, "%+.2f")) mark_custom_drag();
            if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
            if (ImGui::Checkbox("Disable Variable-Rate Shading (VRS=0)", &g_cfg.disable_vrs)) mark_custom_click();

            if (ImGui::Button("Apply Custom Engine Settings")) {
                engine_apply_requested = true;
                ram_dirty = true;
                save_ini  = true;
            }
            ImGui::TreePop();
        }

        if (ImGui::TreeNode("Live SR / RTGI / Shadow Denoiser Sliders")) {
            auto mark_ram = [&]() {
                g_cfg.active_preset = static_cast<int>(Preset::Custom);
                ram_dirty = true;
            };
            if (ImGui::Checkbox("Tune Stochastic Reflections (SR)", &g_cfg.tune_sr_reflections)) { mark_ram(); save_ini = true; }
            if (ImGui::SliderInt("SR Spatial ATrous Steps (0=Off, 1-2=Crisp, 4=Stock)", &g_cfg.sr_spatial_steps, 0, 16)) mark_ram();
            if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
            if (ImGui::SliderInt("SR Temporal Sample Cap (1=RR Clean, 2=Stock)", &g_cfg.sr_temp_sample_cap, 1, 16)) mark_ram();
            if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
            if (ImGui::SliderFloat("SR Temporal Ramp Frames (1.0=RR, 8.0=Stock)", &g_cfg.sr_temporal_ramp, 1.0f, 16.0f, "%.1f")) mark_ram();
            if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
            if (ImGui::SliderFloat("SR Min Blend Alpha (0.40=RR, 0.05=Stock)", &g_cfg.sr_min_blend_alpha, 0.02f, 0.75f, "%.2f")) mark_ram();
            if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
            if (ImGui::SliderFloat("SR Min Alpha Pair Multiplier", &g_cfg.sr_min_alpha_scale, 0.5f, 8.0f, "%.2fx")) mark_ram();
            if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
            if (ImGui::SliderFloat("SR Max Trace Distance Multiplier (stock 75/150m)", &g_cfg.sr_trace_dist_scale, 0.5f, 4.0f, "%.2fx")) mark_ram();
            if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;

            ImGui::Separator();
            if (ImGui::Checkbox("Tune RTGI ScreenProbes & Radiance Cache", &g_cfg.tune_rtgi_probes)) { mark_ram(); save_ini = true; }
            if (ImGui::SliderFloat("RTGI ScreenProbes Hysteresis (0.80=RR, 0.995=Stock)", &g_cfg.rtgi_screen_hyst, 0.65f, 0.995f, "%.3f")) mark_ram();
            if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
            if (ImGui::SliderFloat("RTGI ScreenProbes Filter Weight (2.5=RR, 8.0=Stock)", &g_cfg.rtgi_screen_weight, 1.0f, 12.0f, "%.1f")) mark_ram();
            if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
            if (ImGui::SliderFloat("RTGI Cache Primary Hysteresis", &g_cfg.rtgi_hysteresis1, 0.70f, 0.995f, "%.3f")) mark_ram();
            if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
            if (ImGui::SliderFloat("RTGI Cache Secondary Hysteresis", &g_cfg.rtgi_hysteresis2, 0.70f, 0.99f, "%.3f")) mark_ram();
            if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
            if (ImGui::SliderFloat("RTGI Cache Tertiary Hysteresis", &g_cfg.rtgi_hysteresis3, 0.70f, 0.99f, "%.3f")) mark_ram();
            if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
            if (ImGui::SliderInt("RTGI Cache Update Iters (2xN passes/frame)", &g_cfg.rtgi_update_iters, 1, 4)) mark_ram();
            if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
            if (ImGui::SliderInt("RTGI Cache Update Batch (stock 8)", &g_cfg.rtgi_update_batch, 4, 32)) mark_ram();
            if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;

            ImGui::Separator();
            if (ImGui::Checkbox("Tighten Far Cascade Shadow Depth Bias", &g_cfg.tighten_cascade_bias)) { mark_ram(); save_ini = true; }
            if (ImGui::Checkbox("Verbose Logging (larp-rt-ultra.log)", &g_cfg.verbose_log)) {
                g_verbose_log.store(g_cfg.verbose_log, std::memory_order_relaxed);
                save_ini = true;
            }
            ImGui::TreePop();
        }

        if (ImGui::TreeNode("Raw Engine & NGX Telemetry")) {
            ImGui::Text("NGX Hooks: %s | dlssd.dll: %s | RR creates=%u evals=%llu fails=%u/%u | SR evals=%llu | FG evals=%llu",
                        g_ngx.hooked.load() ? "YES" : "NO",
                        g_ngx.dlssd_loaded.load() ? "LOADED" : "no",
                        g_ngx.rr_creates.load(),
                        static_cast<unsigned long long>(g_ngx.rr_evals.load()),
                        g_ngx.rr_create_fails.load(), g_ngx.rr_eval_fails.load(),
                        static_cast<unsigned long long>(g_ngx.sr_evals.load()),
                        static_cast<unsigned long long>(g_ngx.fg_evals.load()));
            if (t.valid) {
                const bool vec160_ok = std::fabs(t.sr_vec160_1 - t.sr_vec160_0) >= 1e-4f;
                ImGui::Text("SR RAM: den=%u df58=%u(gi=%d) ATrous=%d Cap=%d Ramp=%.1f MinA=%.2f Dist=[%.0f,%.0f] vec160=[%.2f,%.2f](%s)",
                            t.sr_denoiser_on, t.sr_upscale_mode, t.sr_active_gi_tier,
                            t.sr_spatial_steps, t.sr_temp_cap1,
                            static_cast<double>(t.sr_temporal_ramp), static_cast<double>(t.sr_min_blend),
                            static_cast<double>(t.sr_trace_dist0), static_cast<double>(t.sr_trace_dist1),
                            static_cast<double>(t.sr_vec160_0), static_cast<double>(t.sr_vec160_1),
                            vec160_ok ? "OK" : "NaN!");
                ImGui::Text("RTGI RAM: ScreenHyst=%.3f wt=%.1f CacheHyst=%.3f Passes=%d Batch=%u | CascadeBias=[%.2f,%.2f,%.2f,%.2f]",
                            static_cast<double>(t.rtgi_screen_hyst), static_cast<double>(t.rtgi_screen_wt),
                            static_cast<double>(t.rtgi_hyst1), t.rtgi_iters * 2, t.rtgi_batch,
                            static_cast<double>(t.cascade_bias[0]), static_cast<double>(t.cascade_bias[1]),
                            static_cast<double>(t.cascade_bias[2]), static_cast<double>(t.cascade_bias[3]));
                ImGui::TextDisabled("Activity: mgrSubmits=%u bvhSet=%u bvhPool=%u sysApplies=%u resets=%u q3NaN=%u pending=%u/%u",
                                    g_stats.mgr_submits.load(), g_stats.bvh_overrides.load(),
                                    g_stats.bvh_pool_overrides.load(), g_stats.sys_applies.load(),
                                    g_stats.sr_resets_reapplied.load(), g_stats.q3_nan_fixes.load(),
                                    t.mgr_pending, t.mgr_restart);
            }
            ImGui::TreePop();
        }

        if (save_ini) cfgCopy = g_cfg;
    }

    if (ram_dirty) {
        g_cfg_generation.fetch_add(1, std::memory_order_release);
    }
    if (q2_table_changed) {
        g_q2_bounce_needed.store(true, std::memory_order_release);
    }
    if (vanilla_apply_requested) {
        g_req_submit_settings.store(false, std::memory_order_release);
        g_req_submit_vanilla.store(true, std::memory_order_release);
    } else if (engine_apply_requested) {
        g_req_submit_vanilla.store(false, std::memory_order_release);
        g_req_submit_settings.store(true, std::memory_order_release);
    }
    if (save_ini) {
        save_config(cfgCopy);
    }
}

} // namespace

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID lpReserved) {
    switch (reason) {
        case DLL_PROCESS_ATTACH:
            g_hinst = hinst;
            DisableThreadLibraryCalls(hinst);
            init_paths(hinst);
            if (!reshade::register_addon(hinst)) return FALSE;
            load_config();
            reshade::register_event<reshade::addon_event::destroy_device>(on_destroy_device);
            reshade::register_overlay("RT Ultra+", draw_rt_ultra_overlay);
            reshade::register_overlay(nullptr, draw_rt_ultra_overlay);
            g_stop_thread.store(false, std::memory_order_relaxed);
            g_shutting_down.store(false, std::memory_order_relaxed);
            g_init_thread = CreateThread(nullptr, 0, install_hooks_worker, nullptr, 0, nullptr);
            break;

        case DLL_PROCESS_DETACH:
            g_stop_thread.store(true, std::memory_order_release);
            g_shutting_down.store(true, std::memory_order_release);
            if (lpReserved == nullptr) {
                reshade::unregister_event<reshade::addon_event::destroy_device>(on_destroy_device);
                reshade::unregister_overlay("RT Ultra+", draw_rt_ultra_overlay);
                reshade::unregister_overlay(nullptr, draw_rt_ultra_overlay);
                reshade::unregister_addon(hinst);
            }
            break;
    }
    return TRUE;
}
