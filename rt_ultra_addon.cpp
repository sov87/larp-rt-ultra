// larp-rt-ultra.addon64 — Live PC Ultra+ RT & DLSS-RR Clarity Add-on for larp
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
    "Unlocks clean PC Ultra+ ray tracing (hidden BVH quality 4, High+ Q2 hybrid with Q3 SSR/atlas upgrades "
    "and zero 8x8 reflection grid, 4K sun shadow cascades, permanent Q3 QNaN guard), sharpens LODs & textures, "
    "and tunes live SR/RTGI/ScreenProbes/RT-shadow denoisers for crisp native DLSS and clean DLSS-RR pass-through.";

namespace {

// ---------------------------------------------------------------------------
// Target build identification (PE TimeDateStamp 0x6AF783D4 / build b99f876b)
// ---------------------------------------------------------------------------
constexpr uint32_t kExpectedTimestamp = 0x6AF783D4u;
constexpr uint32_t kMinImageSize      = 0x0AC00000u;
constexpr size_t   kSettingsBlockSize = 0x6F8u;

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

// Entry 3 = Ultra (0x06B4DA60): permanent QNaN guard for degenerate +0x80/+0x90/+0xA0 = [1,1,1,1]
constexpr uintptr_t kRtQualityQ3_80      = 0x06B4DAE0; // f32[4]
constexpr uintptr_t kRtQualityQ3_90      = 0x06B4DAF0; // f32[4]
constexpr uintptr_t kRtQualityQ3_A0      = 0x06B4DB00; // f32[4]
constexpr uintptr_t kSrLiveVec160        = 0x0876E160; // f32[4] copied from Q+0x80
constexpr uintptr_t kSrLiveVec170        = 0x0876E170; // f32[4] copied from Q+0x90
constexpr uintptr_t kSrLiveVec180        = 0x0876E180; // f32[4] copied from Q+0xA0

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
constexpr uintptr_t kRtgiScreenHyst      = 0x06B4DC98; // f32 stock 0.995f (ScreenProbes temporal hysteresis!)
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

// 5 verified non-AVX hook targets (zero collisions with larp hooks, 100% MinHook HDE64 verified)
constexpr uintptr_t kFnSrFrameUpdate     = 0x0022AEE0; // void __fastcall() — 1x/frame on render thread
constexpr uintptr_t kFnSrInitReset       = 0x01EEA9E0; // void __fastcall(int64_t) — SR/RTGI init on frame reset
constexpr uintptr_t kFnBvhApplyWrap      = 0x05C13630; // int64_t __fastcall() — calls sub_145C137B0(dword_146ADE5BC)
constexpr uintptr_t kFnBvhSetGlobal      = 0x05ED8050; // void __fastcall(int32_t) — sets dword_146ADE5BC in sys_apply
constexpr uintptr_t kFnBvhPoolInit       = 0x00BFB0B0; // int64_t __fastcall(uint32_t) — BVH pool alloc on reset thread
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
constexpr size_t kRtLocalShadows     = 0x58C; // i32 (0..3; boot-only pool in sub_145B28160!)
constexpr size_t kRtLodLightShadows  = 0x590; // u8  (0..1)
constexpr size_t kRtDynamicShadows   = 0x591; // u8  (0..1)
constexpr size_t kShadowSoftShadows  = 0x5AC; // i32 (0..3; keep 0 for cleanest shadows)
constexpr size_t kWorldHeightShadow  = 0x614; // f32 (0.0..3.0)
constexpr size_t kVrsEnabled         = 0x619; // u8  (0..1)
constexpr size_t kManualMipBias      = 0x620; // f32
} // namespace set_off

enum class Preset : int {
    Vanilla         = 0,
    PcUltraDlss     = 1,
    PcUltraMax      = 2,
    DlssRrClean     = 3,
    Custom          = 4,
};

struct Config {
    bool   master_enable            = true;
    bool   auto_apply_on_attach     = false; // RAM clarity + BVH 4 always auto-apply; SettingsManager reset is manual
    int    active_preset            = static_cast<int>(Preset::PcUltraDlss);

    // Engine quality & geometry overrides (applied via SettingsManager + update-thread BVH hooks)
    bool   override_engine_settings = true;
    int    gi_quality               = 2;     // 2 = Clean High+ Hybrid (avoids Q3 full-res 8x8 grid & double-free)
    bool   q2_hybrid_upgrades       = true;  // patches Q3's clean SSR=32, Atlas=32, Roughness=[1,2] into Q2!
    bool   q2_rtgi_8px_probes       = false; // optional Q3 8px RTGI ScreenProbes (4x probe density; test separately)
    bool   fix_q3_nan_bug           = true;  // always armed if user ever runs Tier 3
    int    q3_nan_mode              = 0;     // 0 = Q1 proven [0.75..1.0], 1 = High-range [0.95..1.0]
    int    bvh_quality              = 4;     // 4 = hidden PC Ultra+ (1.0x HD meshes, 16/16 slices)
    int    dir_shadow_quality       = 3;     // 3 = 4096x16384 sun shadow cascades
    int    local_shadow_quality     = 3;     // 3 = 1024 local shadow pool
    int    rt_dir_shadows           = 3;     // 3 = Ultra (full-res RT sun shadows)
    int    rt_local_shadows         = 3;     // 1..3 when booted >0 (locked at 0 if booted at 0)
    bool   rt_lod_light_shadows     = true;
    bool   rt_dynamic_shadows       = true;
    bool   keep_soft_shadows_safe   = true;  // keeps shadow_soft_shadows = 0
    float  world_height_shadows     = 3.0f;  // 0.0..3.0 (larp settings.rs range)
    float  lod_scale                = 2.0f;  // 1.0..3.0
    float  tex_lod_scale            = 1.4f;  // 1.0..2.0 (squared internally)
    float  manual_mip_bias          = -0.5f; // -2.0..0.0
    bool   disable_vrs              = true;  // vrs_enabled = 0

    // Instant RAM clarity tuning (takes effect immediately on next frame, zero reset)
    bool   tune_sr_reflections      = true;
    bool   sr_denoiser_enable       = true;  // false = clean DLSS-RR pass-through (skips ATrous + history bind)
    int    sr_spatial_steps         = 2;     // 0 = skip ATrous blur, 1..16 = active
    int    sr_temp_sample_cap       = 2;     // 0x06B4DF18/DF1C: stock 2 (Q2), 1 for DLSS-RR clean pass-through
    float  sr_temporal_ramp         = 2.5f;  // 0x06B4DF48: stock 8.0f (real live temporal ramp!)
    float  sr_min_blend_alpha       = 0.18f; // 0x06B4DF40: stock 0.05f (real live min blend alpha!)
    float  sr_min_alpha_scale       = 2.4f;  // multiplies stock [0.025, 0.05] at 0x06B4DF00
    float  sr_trace_dist_scale      = 2.0f;  // multiplies stock [75, 150, 75, 75] at 0x06B4E010

    bool   tune_rtgi_probes         = true;
    float  rtgi_screen_hyst         = 0.90f; // 0x06B4DC98: stock 0.995f (ScreenProbes temporal hysteresis!)
    float  rtgi_screen_weight       = 4.5f;  // 0x06B4DC94: stock 8.0f   (ScreenProbes filter weight!)
    float  rtgi_hysteresis1         = 0.92f; // 0x06B4DD94: stock 0.995f (Radiance Cache)
    float  rtgi_hysteresis2         = 0.85f; // 0x06B4DD9C: stock 0.95f
    float  rtgi_hysteresis3         = 0.88f; // 0x06B4DE28: stock 0.95f
    int    rtgi_update_iters        = 2;     // 0x06B4DE20: stock 1 (2*N passes/frame)
    int    rtgi_update_batch        = 16;    // 0x06B4DE24: stock 8

    bool   tune_rt_local_shadows    = true;
    float  rt_local_blend1          = 0.90f; // 0x06B531DC: stock 1.0f
    float  rt_local_blend_base1     = 0.30f; // 0x06B5321C: stock 0.25f
    float  rt_local_blend_base2     = 0.80f; // 0x06B53224: stock 0.75f

    bool   tighten_cascade_bias     = false; // optional .rdata [0.5, 0.85, 1.0, 1.35]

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
            c.rt_local_shadows         = 1;
            c.rt_lod_light_shadows     = false;
            c.rt_dynamic_shadows       = true;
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

        case Preset::PcUltraDlss:
            // Default Config{} already matches PC Ultra (Crisp Native DLSS / DLAA)
            break;

        case Preset::PcUltraMax:
            c.gi_quality               = 2;
            c.q2_hybrid_upgrades       = true;
            c.q2_rtgi_8px_probes       = false;
            c.lod_scale                = 2.5f;
            c.tex_lod_scale            = 1.6f;
            c.manual_mip_bias          = -0.65f;
            c.sr_denoiser_enable       = true;
            c.sr_spatial_steps         = 1;
            c.sr_temp_sample_cap       = 1;
            c.sr_temporal_ramp         = 2.0f;
            c.sr_min_blend_alpha       = 0.25f;
            c.sr_min_alpha_scale       = 3.0f;
            c.sr_trace_dist_scale      = 3.0f;
            c.rtgi_screen_hyst         = 0.86f;
            c.rtgi_screen_weight       = 3.5f;
            c.rtgi_hysteresis1         = 0.90f;
            c.rtgi_hysteresis2         = 0.82f;
            c.rtgi_hysteresis3         = 0.85f;
            c.rtgi_update_iters        = 3;
            c.rtgi_update_batch        = 24;
            c.rt_local_blend1          = 0.88f;
            c.rt_local_blend_base1     = 0.35f;
            c.rt_local_blend_base2     = 0.82f;
            c.tighten_cascade_bias     = true;
            break;

        case Preset::DlssRrClean:
            // Clean pass-through for NVIDIA DLSS Ray Reconstruction (zero double-denoise, zero 8x8 grid!)
            c.gi_quality               = 2;
            c.q2_hybrid_upgrades       = true;
            c.q2_rtgi_8px_probes       = false;
            c.lod_scale                = 2.0f;
            c.tex_lod_scale            = 1.4f;
            c.manual_mip_bias          = -0.5f;
            c.sr_denoiser_enable       = false; // skips ATrous + history bind cleanly
            c.sr_spatial_steps         = 0;
            c.sr_temp_sample_cap       = 1;     // CB[0x70]=1.0, CB[0x74]=4.0 (1 sample per 2x2 sub-pixel!)
            c.sr_temporal_ramp         = 1.0f;  // 0x06B4DF48 real live ramp -> 1.0 (instant!)
            c.sr_min_blend_alpha       = 0.40f; // 0x06B4DF40 real live min alpha -> 0.40 (minimal smear!)
            c.sr_min_alpha_scale       = 6.0f;  // [0.15, 0.30]
            c.sr_trace_dist_scale      = 2.5f;
            c.rtgi_screen_hyst         = 0.80f; // 0x06B4DC98 ScreenProbes 99.5% -> 80%
            c.rtgi_screen_weight       = 2.5f;  // 0x06B4DC94 ScreenProbes filter 8.0 -> 2.5
            c.rtgi_hysteresis1         = 0.82f;
            c.rtgi_hysteresis2         = 0.78f;
            c.rtgi_hysteresis3         = 0.80f;
            c.rtgi_update_iters        = 3;
            c.rtgi_update_batch        = 24;
            c.rt_local_blend1          = 0.85f;
            c.rt_local_blend_base1     = 0.40f;
            c.rt_local_blend_base2     = 0.85f;
            c.tighten_cascade_bias     = true;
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
    uint8_t  sr_denoiser_on       = 1;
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
std::atomic<bool>      g_did_auto_submit{false};

std::atomic<uintptr_t> g_game_base{0};
std::atomic<uint32_t>  g_game_size{0};
std::atomic<int>       g_hooks_installed{0};
std::atomic<int32_t>   g_boot_rt_local_shadows{-1}; // -1=unknown, 0=booted off (1-slot pool, locked), >0=33-slot pool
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

std::mutex             g_status_mutex;
std::string            g_status_msg = "Scanning for target module...";
std::mutex             g_log_mutex;

// Original function pointers
using FnSrFrameUpdate = void    (__fastcall*)();
using FnSrInitReset   = void    (__fastcall*)(int64_t);
using FnBvhApplyWrap  = int64_t (__fastcall*)();
using FnBvhSetGlobal  = void    (__fastcall*)(int32_t);
using FnBvhPoolInit   = int64_t (__fastcall*)(uint32_t);
using FnMgrSet        = uint8_t (__fastcall*)(uintptr_t, const void*);

FnSrFrameUpdate g_orig_sr_frame_update = nullptr;
FnSrInitReset   g_orig_sr_init_reset   = nullptr;
FnBvhApplyWrap  g_orig_bvh_apply_wrap  = nullptr;
FnBvhSetGlobal  g_orig_bvh_set_global  = nullptr;
FnBvhPoolInit   g_orig_bvh_pool_init   = nullptr;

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
    fprintf(f, "ConfigVersion=3\n");
    fprintf(f, "MasterEnable=%d\n", c.master_enable ? 1 : 0);
    fprintf(f, "AutoApplyOnAttach=%d\n", c.auto_apply_on_attach ? 1 : 0);
    fprintf(f, "Preset=%d\n", c.active_preset);
    fprintf(f, "OverrideEngineSettings=%d\n", c.override_engine_settings ? 1 : 0);
    fprintf(f, "GiQuality=%d\n", c.gi_quality);
    fprintf(f, "Q2HybridUpgrades=%d\n", c.q2_hybrid_upgrades ? 1 : 0);
    fprintf(f, "Q2Rtgi8pxProbes=%d\n", c.q2_rtgi_8px_probes ? 1 : 0);
    fprintf(f, "FixQ3NanBug=%d\n", c.fix_q3_nan_bug ? 1 : 0);
    fprintf(f, "Q3NanMode=%d\n", c.q3_nan_mode);
    fprintf(f, "BvhQuality=%d\n", c.bvh_quality);
    fprintf(f, "DirShadowQuality=%d\n", c.dir_shadow_quality);
    fprintf(f, "LocalShadowQuality=%d\n", c.local_shadow_quality);
    fprintf(f, "RtDirShadows=%d\n", c.rt_dir_shadows);
    fprintf(f, "RtLocalShadows=%d\n", c.rt_local_shadows);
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
    c.q3_nan_mode          = std::clamp(c.q3_nan_mode, 0, 1);
    c.bvh_quality          = std::clamp(c.bvh_quality, 0, 4);
    c.dir_shadow_quality   = std::clamp(c.dir_shadow_quality, 0, 3);
    c.local_shadow_quality = std::clamp(c.local_shadow_quality, 0, 3);
    c.rt_dir_shadows       = std::clamp(c.rt_dir_shadows, 1, 3);
    c.rt_local_shadows     = std::clamp(c.rt_local_shadows, 1, 3);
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
        g_cfg = make_preset(Preset::PcUltraDlss);
        g_verbose_log.store(g_cfg.verbose_log, std::memory_order_relaxed);
        return;
    }
    Config c = make_preset(Preset::PcUltraDlss);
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
        else if (strcmp(k, "Q2HybridUpgrades") == 0)       c.q2_hybrid_upgrades = as_bool();
        else if (strcmp(k, "Q2Rtgi8pxProbes") == 0)        c.q2_rtgi_8px_probes = as_bool();
        else if (strcmp(k, "FixQ3NanBug") == 0)            c.fix_q3_nan_bug = as_bool();
        else if (strcmp(k, "Q3NanMode") == 0)              c.q3_nan_mode = as_int();
        else if (strcmp(k, "BvhQuality") == 0)             c.bvh_quality = as_int();
        else if (strcmp(k, "DirShadowQuality") == 0)       c.dir_shadow_quality = as_int();
        else if (strcmp(k, "LocalShadowQuality") == 0)     c.local_shadow_quality = as_int();
        else if (strcmp(k, "RtDirShadows") == 0)           c.rt_dir_shadows = as_int();
        else if (strcmp(k, "RtLocalShadows") == 0)         c.rt_local_shadows = as_int();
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

    if (cfg_version < 3) {
        // Migrate v1/v2 INI: disable auto-submit on load-in, migrate broken Q3 full-res SR -> clean Q2+ hybrid,
        // and refresh new SR/ScreenProbes defaults for the active preset.
        bool prev_log = c.verbose_log;
        int  prev_preset = std::clamp(c.active_preset, 0, 4);
        if (prev_preset >= 0 && prev_preset <= 3) {
            c = make_preset(static_cast<Preset>(prev_preset));
        } else {
            if (c.gi_quality == 3) c.gi_quality = 2;
            c.q2_hybrid_upgrades = true;
        }
        c.auto_apply_on_attach = false;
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

// PERMANENT Q3 QNaN guard: NEVER restores degenerate [1,1,1,1] (even on Vanilla or unload!)
static void apply_q3_nan_guard(uintptr_t base, const Config& cfg) {
    if (!g_stock_ready.load(std::memory_order_acquire)) return;
    if (!cfg.fix_q3_nan_bug) return;
    const auto safe_vec = (cfg.q3_nan_mode == 1)
        ? std::array<float, 4>{ 0.95f, 1.0f, 0.95f, 0.95f }
        : std::array<float, 4>{ 0.75f, 1.0f, 0.75f, 0.75f };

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
}

// Patch Q3's clean, bug-free upgrades into Q2 (0x06B4D960) while keeping clean half-res SR [1,1,1]
static void apply_q2_hybrid_table(uintptr_t base, const Config& cfg) {
    if (!g_stock_ready.load(std::memory_order_acquire)) return;
    if (cfg.master_enable && cfg.q2_hybrid_upgrades) {
        write_rel<int32_t>(base, rva::kRtQualityQ2_40, 32); // SSR max march steps 24 -> 32
        write_rel<int32_t>(base, rva::kRtQualityQ2_F0, 32); // Radiance Cache world probe atlas 16 -> 32
        static constexpr float kFullRough[4] = { 1.0f, 2.0f, 1.0f, 1.0f };
        std::memcpy(reinterpret_cast<void*>(base + rva::kRtQualityQ2_70), kFullRough, 16);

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
        std::memcpy(reinterpret_cast<void*>(base + rva::kRtQualityQ2_70), g_stock.q2_rough70, 16);
    }
}

static void apply_sr_ram_tuning(uintptr_t base, const Config& cfg, bool in_reset_callback) {
    if (!g_stock_ready.load(std::memory_order_acquire)) return;
    if (cfg.master_enable && cfg.tune_sr_reflections) {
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

        float dist4[4];
        for (int i = 0; i < 4; ++i) {
            dist4[i] = std::clamp(kStockSrTraceDist4[i] * cfg.sr_trace_dist_scale, 50.0f, 600.0f);
        }
        std::memcpy(reinterpret_cast<void*>(base + rva::kSrMaxTraceDist4), dist4, 16);
    } else {
        // When disabled inside sr_init_reset, leave the tier-fresh spatial steps & sample caps untouched!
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
static void patch_settings_block(uint8_t* outer_block, const Config& cfg) {
    auto put_i32 = [&](size_t off, int32_t v)  { std::memcpy(outer_block + off, &v, 4); };
    auto put_f32 = [&](size_t off, float v)    { std::memcpy(outer_block + off, &v, 4); };
    auto put_u8  = [&](size_t off, uint8_t v)  { outer_block[off] = v; };

    int32_t cur_rt_local = 0;
    std::memcpy(&cur_rt_local, outer_block + set_off::kRtLocalShadows, 4);

    put_i32(set_off::kGiQuality,          cfg.gi_quality);
    put_i32(set_off::kBvhQuality,         cfg.bvh_quality);
    put_i32(set_off::kDirShadowQuality,   cfg.dir_shadow_quality);
    put_i32(set_off::kLocalShadowQuality, cfg.local_shadow_quality);
    put_i32(set_off::kRtDirShadows,       cfg.rt_dir_shadows);

    // CRITICAL SAFETY GUARD: sub_145B28160 allocates qword_1484CEA58 ONCE at boot
    // (1 slot when rt_local_shadows==0, 33 slots when >0). Flipping 0 -> >0 live
    // causes sub_144EAB820 to index past the 1-slot pool (instant 0xC0000005 CTD).
    if (cur_rt_local > 0) {
        const int32_t safe_local = std::clamp(cfg.rt_local_shadows, 1, 3);
        put_i32(set_off::kRtLocalShadows,    safe_local);
        put_u8 (set_off::kRtLodLightShadows, cfg.rt_lod_light_shadows ? 1u : 0u);
        put_u8 (set_off::kRtDynamicShadows,  cfg.rt_dynamic_shadows ? 1u : 0u);
    }

    if (cfg.keep_soft_shadows_safe) {
        put_i32(set_off::kShadowSoftShadows, 0);
    }
    put_f32(set_off::kWorldHeightShadow,  cfg.world_height_shadows);
    put_f32(set_off::kLodScale,           cfg.lod_scale);
    put_f32(set_off::kTexLodScaleGlobal,  cfg.tex_lod_scale);
    put_f32(set_off::kManualMipBias,      cfg.manual_mip_bias);
    if (cfg.disable_vrs) {
        put_u8(set_off::kVrsEnabled, 0u);
    }
}

// Returns: 1 = submitted & accepted (or unchanged), 0 = manager busy (retry next frame), -1 = disabled/invalid
static int try_submit_settings_on_render_thread(uintptr_t base, const Config& cfg) {
    if (!cfg.master_enable || !cfg.override_engine_settings) return -1;
    uintptr_t mgr = get_settings_manager(base);
    if (!mgr) return 0;

    __try {
        const uint8_t pending = *reinterpret_cast<const uint8_t*>(mgr + mgr_off::kPendingFlag);
        const uint8_t restart = *reinterpret_cast<const uint8_t*>(mgr + mgr_off::kRestartFlag);
        if (pending != 0 || restart != 0) return 0; // retry next frame

        uint8_t block[kSettingsBlockSize];
        std::memcpy(block, reinterpret_cast<const void*>(mgr + mgr_off::kCurrentBlock), kSettingsBlockSize);

        // Ensure Q3 QNaN guard & Q2+ hybrid table are live BEFORE triggering any frame reset
        apply_q3_nan_guard(base, cfg);
        apply_q2_hybrid_table(base, cfg);
        patch_settings_block(block, cfg);

        uintptr_t vtable = *reinterpret_cast<const uintptr_t*>(mgr);
        if (vtable < 0x10000) return -1;
        auto fn_set = reinterpret_cast<FnMgrSet>(*reinterpret_cast<const uintptr_t*>(vtable + mgr_off::kVtableSet));
        if (!fn_set) return -1;

        const uint8_t changed = fn_set(mgr, block);
        if (changed != 0) {
            g_stats.mgr_submits.fetch_add(1, std::memory_order_relaxed);
            log_line("Submitted engine settings via SettingsManager (gi=%d q2hyb=%d bvh=%d sun=%d lod=%.2f tex=%.2f mip=%.2f)",
                     cfg.gi_quality, cfg.q2_hybrid_upgrades ? 1 : 0, cfg.bvh_quality, cfg.dir_shadow_quality,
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
        t.sr_denoiser_on       = read_rel<uint8_t>(base, rva::kSrDenoiserEnable);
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
            const uint32_t gen = g_cfg_generation.load(std::memory_order_acquire);

            if (gen != s_applied_gen) {
                Config cfg = snapshot_config();
                apply_all_ram_tuning(base, cfg);
                s_applied_gen = gen;
            }

            if (frame == 120 && !g_did_auto_submit.exchange(true, std::memory_order_acq_rel)) {
                Config cfg = snapshot_config();
                if (cfg.master_enable && cfg.auto_apply_on_attach && cfg.override_engine_settings) {
                    g_req_submit_settings.store(true, std::memory_order_release);
                }
            }

            if (g_req_submit_settings.load(std::memory_order_acquire)) {
                Config cfg = snapshot_config();
                const int rc = try_submit_settings_on_render_thread(base, cfg);
                if (rc != 0) {
                    // Clear on both success (1) and disabled/invalid (-1) so request never stays latched!
                    g_req_submit_settings.store(false, std::memory_order_release);
                    if (rc > 0) {
                        apply_all_ram_tuning(base, cfg);
                    }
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
        // Patch Q3 QNaN guard & Q2+ hybrid table BEFORE original reads unk_146B4D760[q]
        apply_q3_nan_guard(base, cfg);
        apply_q2_hybrid_table(base, cfg);
    }

    g_orig_sr_init_reset(a1);

    if (guard.active && base) {
        // Refresh true tier-native stock spatial steps & sample caps that original just wrote
        if (g_stock_ready.load(std::memory_order_acquire)) {
            g_stock.sr_spatial_steps = read_rel<int32_t>(base, rva::kSrSpatialSteps);
            g_stock.sr_temp_cap1     = read_rel<int32_t>(base, rva::kSrTempSampleCap1);
            g_stock.sr_temp_cap2     = read_rel<int32_t>(base, rva::kSrTempSampleCap2);
        }
        // Re-apply SR denoiser clarity overrides AFTER original overwrites E030, DF18, DF1C, DF28, E160..E180
        apply_q3_nan_guard(base, cfg);
        apply_sr_ram_tuning(base, cfg, true);
        g_stats.sr_resets_reapplied.fetch_add(1, std::memory_order_relaxed);
        log_line("Re-applied SR clarity, Q2+ hybrid & Q3 NaN guard across frame reset");
    }
}

// Called inside sub_1422434A0 on update thread right AFTER larp's frame_settings_mgr_apply hook.
// Defeats larp's (default: Low) clamp so BVH Quality 4 persists across every Apply!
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

// Called on reset/update thread via sub_1456F6CC0 -> sub_140BFB0B0(bvh_quality).
// Ensures BVH pool/buffer allocation ALSO receives BVH Quality 4 even when larp clamped block[0x4F8] to 0!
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
// Background hook installer & clean teardown (never runs under OS Loader Lock)
// ---------------------------------------------------------------------------
struct HookSpec {
    const char*    name;
    uintptr_t      rva_off;
    const uint8_t* prologue;
    size_t         prologue_len;
    void*          detour;
    void**         orig;
};

static void teardown_hooks_safely() {
    if (g_shutting_down.exchange(true, std::memory_order_acq_rel)) return;
    g_stop_thread.store(true, std::memory_order_release);

    if (g_init_thread) {
        WaitForSingleObject(g_init_thread, 2000);
        CloseHandle(g_init_thread);
        g_init_thread = nullptr;
    }

    const uintptr_t base = g_game_base.load(std::memory_order_acquire);
    if (g_hooks_installed.exchange(0, std::memory_order_acq_rel) > 0) {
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
    static constexpr uint8_t kProlSrFrame[] = { 0x56, 0x53, 0x48, 0x83, 0xEC, 0x28 };
    static constexpr uint8_t kProlSrInit[]  = { 0x55, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41 };
    static constexpr uint8_t kProlBvhWrap[] = { 0x48, 0x83, 0xEC, 0x28, 0xE8, 0x27, 0x00, 0x00, 0x00 };
    static constexpr uint8_t kProlBvhSet[]  = { 0x89, 0x0D, 0x66, 0x65, 0xC0, 0x00, 0xC3 };
    static constexpr uint8_t kProlBvhPool[] = { 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53 };

    const HookSpec specs[] = {
        { "sr_frame_update", rva::kFnSrFrameUpdate, kProlSrFrame, sizeof(kProlSrFrame), reinterpret_cast<void*>(hook_sr_frame_update), reinterpret_cast<void**>(&g_orig_sr_frame_update) },
        { "sr_init_reset",   rva::kFnSrInitReset,   kProlSrInit,  sizeof(kProlSrInit),  reinterpret_cast<void*>(hook_sr_init_reset),   reinterpret_cast<void**>(&g_orig_sr_init_reset)   },
        { "bvh_apply_wrap",  rva::kFnBvhApplyWrap,  kProlBvhWrap, sizeof(kProlBvhWrap), reinterpret_cast<void*>(hook_bvh_apply_wrap),  reinterpret_cast<void**>(&g_orig_bvh_apply_wrap)  },
        { "bvh_set_global",  rva::kFnBvhSetGlobal,  kProlBvhSet,  sizeof(kProlBvhSet),  reinterpret_cast<void*>(hook_bvh_set_global),  reinterpret_cast<void**>(&g_orig_bvh_set_global)  },
        { "bvh_pool_init",   rva::kFnBvhPoolInit,   kProlBvhPool, sizeof(kProlBvhPool), reinterpret_cast<void*>(hook_bvh_pool_init),   reinterpret_cast<void**>(&g_orig_bvh_pool_init)   },
    };

    uintptr_t base = 0;
    uint32_t  size = 0;
    while (!g_stop_thread.load(std::memory_order_acquire)) {
        base = find_target_module(&size);
        if (base != 0) break;
        Sleep(200);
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

    if (MH_Initialize() != MH_OK) {
        set_status("MinHook initialization failed.");
        return 0;
    }

    // Capture stock values & immediately arm Q3 QNaN guard + Q2+ hybrid table before enabling hooks
    capture_stock_once(base);
    {
        Config cfg = snapshot_config();
        apply_q3_nan_guard(base, cfg);
        apply_q2_hybrid_table(base, cfg);
    }

    int placed = 0;
    for (const auto& s : specs) {
        MH_STATUS st = MH_CreateHook(reinterpret_cast<void*>(base + s.rva_off), s.detour, s.orig);
        if (st != MH_OK) {
            set_status("MH_CreateHook failed for %s (%d)", s.name, static_cast<int>(st));
            MH_Uninitialize();
            return 0;
        }
        ++placed;
    }

    if (MH_EnableHook(MH_ALL_HOOKS) != MH_OK) {
        set_status("MH_EnableHook failed.");
        MH_Uninitialize();
        return 0;
    }

    g_hooks_installed.store(placed, std::memory_order_release);
    set_status("Active (%d/5 hooks armed, base 0x%llX, Q2+ hybrid & Q3 NaN guard armed)",
               placed, static_cast<unsigned long long>(base));
    log_line("Installed %d/5 hooks at base 0x%llX (size 0x%X)",
             placed, static_cast<unsigned long long>(base), size);
    return 0;
}

// ---------------------------------------------------------------------------
// ReShade ImGui Overlay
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

static void draw_rt_ultra_overlay(reshade::api::effect_runtime*) {
    std::string status;
    {
        std::lock_guard<std::mutex> lk(g_status_mutex);
        status = g_status_msg;
    }

    const int hooks = g_hooks_installed.load(std::memory_order_acquire);
    ImGui::TextColored(hooks == 5 ? ImVec4(0.35f, 0.95f, 0.45f, 1.0f) : ImVec4(1.0f, 0.80f, 0.30f, 1.0f),
                       "Status: %s", status.c_str());
    ImGui::TextDisabled("Zero D3D12/DXGI hooks — compatible with larp-hdr & larp-weather-fix.");
    ImGui::TextDisabled("Tip: Set LARP_RT_POSITIONS_MB=2048 (and LARP_DLSS_RR_PRESET=E for DLSS-RR) in launcher switches.");
    ImGui::Separator();

    bool ram_dirty = false;
    bool engine_apply_requested = false;
    bool save_ini = false;
    Config cfgCopy{};

    // One-click presets
    if (ImGui::CollapsingHeader("One-Click Presets", ImGuiTreeNodeFlags_DefaultOpen)) {
        std::lock_guard<std::mutex> lk(g_cfg_mutex);
        auto preset_btn = [&](const char* label, Preset p) {
            const bool active = (g_cfg.active_preset == static_cast<int>(p));
            if (active) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.18f, 0.52f, 0.28f, 1.0f));
            if (ImGui::Button(label)) {
                bool prev_log  = g_cfg.verbose_log;
                bool prev_auto = g_cfg.auto_apply_on_attach;
                g_cfg = make_preset(p);
                g_cfg.verbose_log          = prev_log;
                g_cfg.auto_apply_on_attach = prev_auto;
                ram_dirty = true;
                save_ini  = true;
            }
            if (active) ImGui::PopStyleColor();
        };

        preset_btn("Vanilla (Stock)", Preset::Vanilla);
        ImGui::SameLine();
        preset_btn("PC Ultra (DLSS Crisp)", Preset::PcUltraDlss);
        ImGui::SameLine();
        preset_btn("PC Ultra+ Max (5090)", Preset::PcUltraMax);
        ImGui::SameLine();
        preset_btn("DLSS-RR Pass-Through", Preset::DlssRrClean);

        ImGui::TextDisabled("Presets apply live RAM clarity immediately (zero hitch). Click 'Apply Engine Settings' below for High+ Q2 / BVH 4 / 4K shadows.");
        ImGui::TextDisabled("DLSS-RR Pass-Through: Cuts SR temporal cap/ramp, bypasses ATrous, and tightens ScreenProbes + RTGI for NVIDIA RR.");
        if (save_ini) cfgCopy = g_cfg;
    }

    // Live telemetry readout
    if (ImGui::CollapsingHeader("Live In-Memory Engine Telemetry", ImGuiTreeNodeFlags_DefaultOpen)) {
        LiveTelemetry t{};
        {
            std::lock_guard<std::mutex> lk(g_telem_mutex);
            t = g_telem;
        }
        if (!t.valid) {
            ImGui::TextDisabled("Waiting for render loop...");
        } else {
            ImGui::Text("GI / SR Tier:  %-14s   Q2+ Hybrid: SSR=%d Atlas=%d GI=%dpx",
                        quality_label(t.active_gi_quality), t.q2_ssr_steps, t.q2_atlas_dim, t.q2_rtgi_spacing);
            if (t.active_gi_quality == 3) {
                ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.35f, 1.0f),
                                   "WARN: Tier 3 (Full-Res SR) causes 8x8 car/glass grid & double-free — switch to Tier 2 (High+ Hybrid) & Apply!");
            }
            ImGui::Text("BVH Quality:   %-14s   Sun Shadows: %s   Local: %s   Soft: %d",
                        quality_label(t.active_bvh_quality), quality_label(t.active_dir_shadow),
                        quality_label(t.active_local_shadow), t.active_soft_shadow);
            ImGui::Text("RT Shadows:    Sun=%d  Local=%d  LOD=%u  Dyn=%u   Height=%.2f   VRS=%u",
                        t.active_rt_dir, t.active_rt_local, t.active_rt_lod_light, t.active_rt_dyn,
                        static_cast<double>(t.active_height_shadow), t.active_vrs);
            ImGui::Text("LOD / Sharp:   lod_scale=%.2f   tex_lod=%.2f (%.2fx dist)   mip_bias=%+.2f",
                        static_cast<double>(t.active_lod_scale),
                        static_cast<double>(t.active_tex_lod_scale),
                        static_cast<double>(t.active_tex_lod_scale * t.active_tex_lod_scale),
                        static_cast<double>(t.active_mip_bias));
            ImGui::Separator();
            const bool vec160_ok = std::fabs(t.sr_vec160_1 - t.sr_vec160_0) >= 1e-4f;
            ImGui::Text("SR Denoiser:   %s   ATrous=%d   Cap=%d   Ramp=%.1f   MinA=%.2f   Dist=[%.0f,%.0f]",
                        t.sr_denoiser_on ? "ON" : "BYPASS (RR)",
                        t.sr_spatial_steps, t.sr_temp_cap1,
                        static_cast<double>(t.sr_temporal_ramp), static_cast<double>(t.sr_min_blend),
                        static_cast<double>(t.sr_trace_dist0), static_cast<double>(t.sr_trace_dist1));
            ImGui::TextColored(vec160_ok ? ImVec4(0.45f, 0.95f, 0.55f, 1.0f) : ImVec4(1.0f, 0.30f, 0.30f, 1.0f),
                               "SR Q3 Guard:   vec160=[%.2f, %.2f] (%s)   QNaN fixes=%u",
                               static_cast<double>(t.sr_vec160_0), static_cast<double>(t.sr_vec160_1),
                               vec160_ok ? "FINITE OK" : "DEGENERATE!",
                               g_stats.q3_nan_fixes.load(std::memory_order_relaxed));
            ImGui::Text("RTGI Probes:   ScreenHyst=%.3f (wt=%.1f)   CacheHyst=%.3f   Passes=%d (2x%d)   Batch=%u",
                        static_cast<double>(t.rtgi_screen_hyst), static_cast<double>(t.rtgi_screen_wt),
                        static_cast<double>(t.rtgi_hyst1), t.rtgi_iters * 2, t.rtgi_iters, t.rtgi_batch);
            ImGui::Text("RT Local Shd:  Blend=%.2f   CascadeBias=[%.2f, %.2f, %.2f, %.2f]",
                        static_cast<double>(t.rt_local_b1),
                        static_cast<double>(t.cascade_bias[0]), static_cast<double>(t.cascade_bias[1]),
                        static_cast<double>(t.cascade_bias[2]), static_cast<double>(t.cascade_bias[3]));
            ImGui::TextDisabled("Activity: mgrSubmits=%u  bvhSet=%u  bvhPool=%u  sysApplies=%u  resetReapplies=%u  pending=%u/%u",
                                g_stats.mgr_submits.load(), g_stats.bvh_overrides.load(),
                                g_stats.bvh_pool_overrides.load(), g_stats.sys_applies.load(),
                                g_stats.sr_resets_reapplied.load(), t.mgr_pending, t.mgr_restart);
        }
    }

    // Engine Quality & Geometry Settings (requires Apply button -> SettingsManager)
    if (ImGui::CollapsingHeader("PC Ultra+ Engine Settings (Frame Reset / SettingsManager)")) {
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

        if (ImGui::Checkbox("Master Enable", &g_cfg.master_enable)) mark_custom_click();
        ImGui::SameLine();
        if (ImGui::Checkbox("Auto-Apply on Launch", &g_cfg.auto_apply_on_attach)) save_ini = true;
        ImGui::SameLine();
        if (ImGui::Checkbox("Override Engine Settings", &g_cfg.override_engine_settings)) mark_custom_click();

        if (ImGui::SliderInt("GI & SR Tier (2=Clean High+ Hybrid [Recommended])", &g_cfg.gi_quality, 0, 3)) mark_custom_drag();
        if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
        if (g_cfg.gi_quality == 3) {
            ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.35f, 1.0f),
                               "WARNING: Tier 3 full-res SR triggers 8x8 car/glass grid & SR_Destroy double-free in this build!");
        }
        if (ImGui::Checkbox("Q2+ Hybrid Upgrades (Q3 SSR=32, Atlas=32, Full Roughness)", &g_cfg.q2_hybrid_upgrades)) mark_custom_click();
        ImGui::SameLine();
        if (ImGui::Checkbox("Q2+ 8px RTGI ScreenProbes (4x GI density)", &g_cfg.q2_rtgi_8px_probes)) mark_custom_click();

        if (ImGui::Checkbox("Permanent Q3 QNaN Guard", &g_cfg.fix_q3_nan_bug)) mark_custom_click();
        ImGui::SameLine();
        const char* nan_modes[] = { "Q1 Proven [0.75..1.0]", "Max Range [0.95..1.0]" };
        if (ImGui::Combo("##q3nan", &g_cfg.q3_nan_mode, nan_modes, 2)) mark_custom_click();

        if (ImGui::SliderInt("BVH Quality (4=Hidden PC Ultra+ 1.0x HD)", &g_cfg.bvh_quality, 0, 4)) mark_custom_drag();
        if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
        if (ImGui::SliderInt("Sun Shadow Atlas (3=4096x16384)", &g_cfg.dir_shadow_quality, 0, 3)) mark_custom_drag();
        if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
        if (ImGui::SliderInt("Local Shadow Pool (3=1024)", &g_cfg.local_shadow_quality, 0, 3)) mark_custom_drag();
        if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
        if (ImGui::SliderInt("RT Sun Shadows", &g_cfg.rt_dir_shadows, 1, 3)) mark_custom_drag();
        if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;

        const int32_t boot_rt_local = g_boot_rt_local_shadows.load(std::memory_order_acquire);
        if (boot_rt_local == 0) {
            ImGui::TextColored(ImVec4(1.0f, 0.82f, 0.35f, 1.0f),
                               "RT Local Shadows: Locked at 0 (pool allocated once at boot; select Ray Tracing: Ultra in launcher)");
        } else {
            if (ImGui::SliderInt("RT Local Shadows", &g_cfg.rt_local_shadows, 1, 3)) mark_custom_drag();
            if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
            if (ImGui::Checkbox("RT Distant/LOD Shadows", &g_cfg.rt_lod_light_shadows)) mark_custom_click();
            ImGui::SameLine();
            if (ImGui::Checkbox("RT Dynamic Shadows", &g_cfg.rt_dynamic_shadows)) mark_custom_click();
            ImGui::SameLine();
        }
        if (ImGui::Checkbox("Keep Soft Shadows=0", &g_cfg.keep_soft_shadows_safe)) mark_custom_click();

        if (ImGui::SliderFloat("World Height Shadows (0..3)", &g_cfg.world_height_shadows, 0.0f, 3.0f, "%.2f")) mark_custom_drag();
        if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
        if (ImGui::SliderFloat("Object LOD Scale (live, stock 0.75-1.0)", &g_cfg.lod_scale, 1.0f, 3.0f, "%.2f")) mark_custom_drag();
        if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
        if (ImGui::SliderFloat("Texture LOD Scale (live, squared!)", &g_cfg.tex_lod_scale, 1.0f, 2.0f, "%.2f")) mark_custom_drag();
        if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
        if (ImGui::SliderFloat("Manual Texture Mip Bias", &g_cfg.manual_mip_bias, -2.0f, 0.0f, "%+.2f")) mark_custom_drag();
        if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
        if (ImGui::Checkbox("Disable Variable-Rate Shading (VRS=0)", &g_cfg.disable_vrs)) mark_custom_click();

        ImGui::Spacing();
        const bool can_apply = (g_cfg.master_enable && g_cfg.override_engine_settings);
        if (!can_apply) ImGui::BeginDisabled();
        if (ImGui::Button("Apply Engine Settings Now (Triggers Safe Frame Reset if Needed)")) {
            engine_apply_requested = true;
            ram_dirty = true;
            save_ini  = true;
        }
        if (!can_apply) ImGui::EndDisabled();
        if (save_ini) cfgCopy = g_cfg;
    }

    // Instant Live RT Denoiser & Clarity Sliders (Zero Reset!)
    if (ImGui::CollapsingHeader("Instant Live RT Denoiser & Clarity Tuning (Zero Hitch)", ImGuiTreeNodeFlags_DefaultOpen)) {
        std::lock_guard<std::mutex> lk(g_cfg_mutex);
        auto mark_ram = [&]() {
            g_cfg.active_preset = static_cast<int>(Preset::Custom);
            ram_dirty = true;
        };

        if (ImGui::Checkbox("Tune Stochastic Reflections (SR)", &g_cfg.tune_sr_reflections)) { mark_ram(); save_ini = true; }
        ImGui::Indent();
        if (ImGui::Checkbox("SR Built-in Denoiser (UNCHECK for DLSS-RR Pass-Through)", &g_cfg.sr_denoiser_enable)) { mark_ram(); save_ini = true; }
        if (ImGui::SliderInt("SR Spatial ATrous Steps (0=Off, 1-2=Crisp, 4=Stock)", &g_cfg.sr_spatial_steps, 0, 16)) mark_ram();
        if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
        if (ImGui::SliderInt("SR Temporal Sample Cap (1=RR Clean, 2=Stock Q2)", &g_cfg.sr_temp_sample_cap, 1, 16)) mark_ram();
        if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
        if (ImGui::SliderFloat("SR Temporal Ramp Frames (stock 8.0, 1.0=RR Clean)", &g_cfg.sr_temporal_ramp, 1.0f, 16.0f, "%.1f")) mark_ram();
        if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
        if (ImGui::SliderFloat("SR Min Blend Alpha (stock 0.05, 0.40=RR Clean)", &g_cfg.sr_min_blend_alpha, 0.02f, 0.75f, "%.2f")) mark_ram();
        if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
        if (ImGui::SliderFloat("SR Min Alpha Pair Multiplier (stock 1.0x)", &g_cfg.sr_min_alpha_scale, 0.5f, 8.0f, "%.2fx")) mark_ram();
        if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
        if (ImGui::SliderFloat("SR Max Trace Distance Multiplier (stock 1.0x = 75/150m)", &g_cfg.sr_trace_dist_scale, 0.5f, 4.0f, "%.2fx")) mark_ram();
        if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
        ImGui::Unindent();

        ImGui::Separator();
        if (ImGui::Checkbox("Tune RTGI ScreenProbes & Radiance Cache", &g_cfg.tune_rtgi_probes)) { mark_ram(); save_ini = true; }
        ImGui::Indent();
        if (ImGui::SliderFloat("RTGI ScreenProbes Hysteresis (stock 0.995, 0.80=RR)", &g_cfg.rtgi_screen_hyst, 0.65f, 0.995f, "%.3f")) mark_ram();
        if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
        if (ImGui::SliderFloat("RTGI ScreenProbes Filter Weight (stock 8.0, 2.5=RR)", &g_cfg.rtgi_screen_weight, 1.0f, 12.0f, "%.1f")) mark_ram();
        if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
        if (ImGui::SliderFloat("RTGI Cache Primary Hysteresis (stock 0.995)", &g_cfg.rtgi_hysteresis1, 0.70f, 0.995f, "%.3f")) mark_ram();
        if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
        if (ImGui::SliderFloat("RTGI Cache Secondary Hysteresis (stock 0.95)", &g_cfg.rtgi_hysteresis2, 0.70f, 0.99f, "%.3f")) mark_ram();
        if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
        if (ImGui::SliderFloat("RTGI Cache Tertiary Hysteresis (stock 0.95)", &g_cfg.rtgi_hysteresis3, 0.70f, 0.99f, "%.3f")) mark_ram();
        if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
        if (ImGui::SliderInt("RTGI Cache Update Iters (stock 1 -> 2xN passes/frame)", &g_cfg.rtgi_update_iters, 1, 4)) mark_ram();
        if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
        if (ImGui::SliderInt("RTGI Cache Update Batch (stock 8)", &g_cfg.rtgi_update_batch, 4, 32)) mark_ram();
        if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
        ImGui::Unindent();

        ImGui::Separator();
        if (ImGui::Checkbox("Tune RT Local Shadow Denoiser", &g_cfg.tune_rt_local_shadows)) { mark_ram(); save_ini = true; }
        ImGui::Indent();
        if (ImGui::SliderFloat("RT Local Shadow Blend 1 (stock 1.0)", &g_cfg.rt_local_blend1, 0.25f, 1.0f, "%.2f")) mark_ram();
        if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
        if (ImGui::SliderFloat("RT Local Shadow Base 1 (stock 0.25)", &g_cfg.rt_local_blend_base1, 0.05f, 1.0f, "%.2f")) mark_ram();
        if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
        if (ImGui::SliderFloat("RT Local Shadow Base 2 (stock 0.75)", &g_cfg.rt_local_blend_base2, 0.10f, 1.0f, "%.2f")) mark_ram();
        if (ImGui::IsItemDeactivatedAfterEdit()) save_ini = true;
        ImGui::Unindent();

        ImGui::Separator();
        if (ImGui::Checkbox("Tighten Far Cascade Shadow Depth Bias ([0.5, 0.85, 1.0, 1.35])", &g_cfg.tighten_cascade_bias)) {
            mark_ram();
            save_ini = true;
        }
        if (ImGui::Checkbox("Verbose Logging (larp-rt-ultra.log)", &g_cfg.verbose_log)) {
            g_verbose_log.store(g_cfg.verbose_log, std::memory_order_relaxed);
            save_ini = true;
        }

        if (save_ini) cfgCopy = g_cfg;
    }

    if (ram_dirty) {
        g_cfg_generation.fetch_add(1, std::memory_order_release);
    }
    if (engine_apply_requested) {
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
            // Never wait on worker threads or call MH_DisableHook under OS Loader Lock!
            // Normal teardown runs cleanly in on_destroy_device().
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
