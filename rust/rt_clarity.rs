//! Native Rust v2.0 implementation of `larp-rt-ultra`:
//! - True Full-Res Q3 Stochastic Reflections (`byte_146B4DF58 = 0` at Q3, `1` at Q0..Q2)
//! - Decoupled Q3 RTGI ScreenProbes (`32px Fast` / `16px Ultra` / `8px Native Q3`) + sticky
//!   `dword_146B4DC88` clamp reset so Q3 Full-Res SR runs at high FPS without the 8px cliff
//! - Complete Q3 QNaN guard (`+0x60/+0x70` -> `[1.0, 2.0]`, `+0x80..+0xA0` -> `[0.0, 0.25]`)
//! - `SR_Destroy` (`0x0358D170`) double-free guard for aliased Q3 `E640==E680` / `E660==E6A0`
//! - Clean `Q2+ Hybrid` (`SSR=32`, `Atlas=32`, preserving stock `Q2 +0x70` `[0.5, 0.75]`)
//! - Crisp 2-pass SR denoiser & balanced RTGI tuning (zero raw 1-spp speckle/smear before DLSS-RR)
//! - Per-frame render-thread enforcement (`on_sr_frame_update`) so timecycle (`sub_1415EB440`)
//!   never clobbers `byte_146B4DF58` or live SR denoiser globals.
//!
//! Target build: PE TimeDateStamp `0x6AF783D4` (BLAKE3 prefix `b99f876b`, image base `0x140000000`).
//! Licensed under GPL-3.0-or-later.

use std::sync::Mutex;
use std::sync::atomic::{AtomicU8, Ordering};

/// Proven finite replacements for degenerate Q3 `[1.0, 1.0, 1.0, 1.0]` table vectors.
const Q3_SAFE_ROUGH: [f32; 4] = [1.0, 2.0, 1.0, 1.0];
const Q3_SAFE_REMAP_Q2: [f32; 4] = [0.0, 0.25, 0.0, 0.0];
const STOCK_SR_MIN_ALPHA2: [f32; 2] = [0.025, 0.05];
const STOCK_SR_TRACE_DIST4: [f32; 4] = [75.0, 150.0, 75.0, 75.0];

/// Verified RVAs for build `0x6AF783D4` (`b99f876b`).
#[derive(Debug, Clone, Copy)]
pub struct RtUltraTable {
    // Q2 table row (0x06B4D960)
    pub q2_ssr_steps: usize,     // 0x06B4D9A0 (+0x40)
    pub q2_roughness70: usize,   // 0x06B4D9D0 (+0x70) — keep stock [0.5, 0.75] on Q2!
    pub q2_atlas_dim: usize,     // 0x06B4DA50 (+0xF0)

    // Q3 table row (0x06B4DA60)
    pub q3_probe_spacing: usize, // 0x06B4DA60 (+0x00) i32: 32 / 16 / 8
    pub q3_probe_mult: usize,    // 0x06B4DA64 (+0x04) i32: 4 / 2 / 1
    pub q3_probe_scale: usize,   // 0x06B4DA6C (+0x0C) f32: 2.0 / 2.0 / 4.0
    pub q3_sr_caps: [usize; 3],  // [0x06B4DA8C, 0x06B4DA90, 0x06B4DA98] (+0x2C/+0x30/+0x38)
    pub q3_rough_table: [usize; 2], // [0x06B4DAC0, 0x06B4DAD0] (+0x60/+0x70)
    pub q3_nan_table: [usize; 3],   // [0x06B4DAE0, 0x06B4DAF0, 0x06B4DB00] (+0x80/+0x90/+0xA0)
    pub sr_live_rough: [usize; 3],  // [0x06B4DF70, 0x06B4DF80, 0x06B4DF90]
    pub sr_live_vecs: [usize; 3],   // [0x0876E160, 0x0876E170, 0x0876E180]

    // Active GI tier, full-res direct SR switch, sticky ScreenProbes clamp
    pub sr_active_gi_tier: usize,  // 0x06B4DEF4 i32 (0..3)
    pub sr_upscale_mode: usize,    // 0x06B4DF58 u8  (0 = full-res direct Q3, 1 = half-res upscaler)
    pub rtgi_active_spacing: usize,// 0x06B4DC84 i32
    pub rtgi_probe_clamp: usize,   // 0x06B4DC88 i32 (sticky min clamp in sub_141EE7BC0)

    // SR aliased tile buffer/view arrays for SR_Destroy double-free guard (0x0358D170)
    pub sr_tile_buf_a: usize,      // 0x0876E640 [u64; 3]
    pub sr_tile_view_a: usize,     // 0x0876E660 [u64; 3]
    pub sr_tile_buf_b: usize,      // 0x0876E680 [u64; 3]
    pub sr_tile_view_b: usize,     // 0x0876E6A0 [u64; 3]

    // Live SR denoiser & trace globals
    pub sr_min_alpha2: usize,      // 0x06B4DF00 [f32; 2] (8 bytes ONLY!)
    pub sr_temp_cap: [usize; 2],   // [0x06B4DF18, 0x06B4DF1C]
    pub sr_denoiser_enable: usize, // 0x06B4DF28 u8
    pub sr_min_blend_alpha: usize, // 0x06B4DF40 f32
    pub sr_temporal_ramp: usize,   // 0x06B4DF48 f32
    pub sr_trace_dist4: usize,     // 0x06B4E010 [f32; 4]
    pub sr_spatial_steps: usize,   // 0x06B4E030 i32

    // Live RTGI ScreenProbes & Radiance Cache globals
    pub rtgi_screen_weight: usize, // 0x06B4DC94 f32
    pub rtgi_screen_hyst: usize,   // 0x06B4DC98 f32
    pub rtgi_hyst: [usize; 3],     // [0x06B4DD94, 0x06B4DD9C, 0x06B4DE28]
    pub rtgi_iters: usize,         // 0x06B4DE20 i32
    pub rtgi_batch: usize,         // 0x06B4DE24 u32
}

/// Verified RVA table for PE TimeDateStamp `0x6AF783D4` (`b99f876b`).
pub const BUILD_6AF783D4: RtUltraTable = RtUltraTable {
    q2_ssr_steps: 0x06B4D9A0,
    q2_roughness70: 0x06B4D9D0,
    q2_atlas_dim: 0x06B4DA50,
    q3_probe_spacing: 0x06B4DA60,
    q3_probe_mult: 0x06B4DA64,
    q3_probe_scale: 0x06B4DA6C,
    q3_sr_caps: [0x06B4DA8C, 0x06B4DA90, 0x06B4DA98],
    q3_rough_table: [0x06B4DAC0, 0x06B4DAD0],
    q3_nan_table: [0x06B4DAE0, 0x06B4DAF0, 0x06B4DB00],
    sr_live_rough: [0x06B4DF70, 0x06B4DF80, 0x06B4DF90],
    sr_live_vecs: [0x0876E160, 0x0876E170, 0x0876E180],
    sr_active_gi_tier: 0x06B4DEF4,
    sr_upscale_mode: 0x06B4DF58,
    rtgi_active_spacing: 0x06B4DC84,
    rtgi_probe_clamp: 0x06B4DC88,
    sr_tile_buf_a: 0x0876E640,
    sr_tile_view_a: 0x0876E660,
    sr_tile_buf_b: 0x0876E680,
    sr_tile_view_b: 0x0876E6A0,
    sr_min_alpha2: 0x06B4DF00,
    sr_temp_cap: [0x06B4DF18, 0x06B4DF1C],
    sr_denoiser_enable: 0x06B4DF28,
    sr_min_blend_alpha: 0x06B4DF40,
    sr_temporal_ramp: 0x06B4DF48,
    sr_trace_dist4: 0x06B4E010,
    sr_spatial_steps: 0x06B4E030,
    rtgi_screen_weight: 0x06B4DC94,
    rtgi_screen_hyst: 0x06B4DC98,
    rtgi_hyst: [0x06B4DD94, 0x06B4DD9C, 0x06B4DE28],
    rtgi_iters: 0x06B4DE20,
    rtgi_batch: 0x06B4DE24,
};

/// Active RT denoiser clarity mode.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(u8)]
pub enum Mode {
    /// Stock console denoisers (permanent Q3 QNaN + DF58 + SR_Destroy safety guards stay armed).
    Off = 0,
    /// Recommended v2.0 default: crisp 2-pass SR denoiser (`ATrous=2`, `Ramp=3.0`, `MinA=0.15`),
    /// eliminates both console temporal blur and raw 1-spp speckle/smear before DLSS-RR.
    Crisp = 1,
    /// Experimental: raw 1-spp SR denoiser bypass (`DF28=0`, `ATrous=0`).
    RawBypass = 2,
}

impl Mode {
    pub fn from_u8(v: u8) -> Self {
        match v {
            1 => Self::Crisp,
            2 => Self::RawBypass,
            _ => Self::Off,
        }
    }
}

/// Q3 RTGI ScreenProbes spacing (independent of Q3's Full-Res Stochastic Reflections).
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(u8)]
pub enum Q3ProbeMode {
    /// `32px` (4 probes/cell, scale 2.0): Full-Res Q3 reflections at Q2 RTGI speed.
    Fast32px = 0,
    /// `16px` (2 probes/cell, scale 2.0): 4x denser RTGI than Q2, 4x faster than native 8px Q3.
    Ultra16px = 1,
    /// `8px` (1 probe/cell, scale 4.0): Native Q3 ScreenProbes (16x probe tiles — heavy GPU load).
    Native8px = 2,
}

impl Q3ProbeMode {
    pub fn from_u8(v: u8) -> Self {
        match v {
            1 => Self::Ultra16px,
            2 => Self::Native8px,
            _ => Self::Fast32px,
        }
    }

    pub const fn params(self) -> (i32, i32, f32) {
        match self {
            Self::Fast32px => (32, 4, 2.0),
            Self::Ultra16px => (16, 2, 2.0),
            Self::Native8px => (8, 1, 4.0),
        }
    }
}

#[derive(Clone, Copy)]
struct StockValues {
    q2_ssr_steps: i32,
    q2_roughness70: [f32; 4],
    q2_atlas_dim: i32,
    sr_denoiser_enable: u8,
    sr_temp_cap: [i32; 2],
    sr_min_blend_alpha: f32,
    sr_temporal_ramp: f32,
    sr_spatial_steps: i32,
    rtgi_screen_weight: f32,
    rtgi_screen_hyst: f32,
    rtgi_hyst: [f32; 3],
    rtgi_iters: i32,
    rtgi_batch: u32,
}

struct Installed {
    base: usize,
    table: &'static RtUltraTable,
    stock: StockValues,
}

static MODE: AtomicU8 = AtomicU8::new(Mode::Crisp as u8);
static Q3_PROBES: AtomicU8 = AtomicU8::new(Q3ProbeMode::Fast32px as u8);
static INSTALLED: Mutex<Option<Installed>> = Mutex::new(None);

pub fn set_mode(mode: Mode) {
    MODE.store(mode as u8, Ordering::Release);
    let guard = INSTALLED.lock().unwrap_or_else(|e| e.into_inner());
    if let Some(inst) = guard.as_ref() {
        // SAFETY: `inst` was validated against the live mapped image at init.
        unsafe { apply_all(inst, mode, q3_probe_mode(), false) };
    }
}

pub fn set_q3_probe_mode(probes: Q3ProbeMode) {
    Q3_PROBES.store(probes as u8, Ordering::Release);
    let guard = INSTALLED.lock().unwrap_or_else(|e| e.into_inner());
    if let Some(inst) = guard.as_ref() {
        // SAFETY: `inst` was validated against the live mapped image at init.
        unsafe { patch_q3_table(inst, mode(), probes, true) };
    }
}

pub fn mode() -> Mode {
    Mode::from_u8(MODE.load(Ordering::Acquire))
}

pub fn q3_probe_mode() -> Q3ProbeMode {
    Q3ProbeMode::from_u8(Q3_PROBES.load(Ordering::Acquire))
}

/// Registers the live image base and verified RVA table, captures stock `.data` values,
/// arms all permanent Q3 safety guards, and applies the active mode.
///
/// # Safety
/// `base` must be the live mapped title image matching `table`.
pub unsafe fn hooked(base: usize, table: &'static RtUltraTable) {
    let stock = unsafe {
        StockValues {
            q2_ssr_steps: ((base + table.q2_ssr_steps) as *const i32).read_unaligned(),
            q2_roughness70: read_f32x4(base + table.q2_roughness70),
            q2_atlas_dim: ((base + table.q2_atlas_dim) as *const i32).read_unaligned(),
            sr_denoiser_enable: ((base + table.sr_denoiser_enable) as *const u8).read(),
            sr_temp_cap: [
                ((base + table.sr_temp_cap[0]) as *const i32).read_unaligned(),
                ((base + table.sr_temp_cap[1]) as *const i32).read_unaligned(),
            ],
            sr_min_blend_alpha: ((base + table.sr_min_blend_alpha) as *const f32).read_unaligned(),
            sr_temporal_ramp: ((base + table.sr_temporal_ramp) as *const f32).read_unaligned(),
            sr_spatial_steps: ((base + table.sr_spatial_steps) as *const i32).read_unaligned(),
            rtgi_screen_weight: ((base + table.rtgi_screen_weight) as *const f32).read_unaligned(),
            rtgi_screen_hyst: ((base + table.rtgi_screen_hyst) as *const f32).read_unaligned(),
            rtgi_hyst: [
                ((base + table.rtgi_hyst[0]) as *const f32).read_unaligned(),
                ((base + table.rtgi_hyst[1]) as *const f32).read_unaligned(),
                ((base + table.rtgi_hyst[2]) as *const f32).read_unaligned(),
            ],
            rtgi_iters: ((base + table.rtgi_iters) as *const i32).read_unaligned(),
            rtgi_batch: ((base + table.rtgi_batch) as *const u32).read_unaligned(),
        }
    };
    let inst = Installed { base, table, stock };
    unsafe {
        patch_q3_table(&inst, mode(), q3_probe_mode(), true);
        apply_all(&inst, mode(), q3_probe_mode(), false);
    }
    *INSTALLED.lock().unwrap_or_else(|e| e.into_inner()) = Some(inst);
}

/// Pre-hook on `sr_frame_update` (`0x0022AEE0`, once per frame on render thread):
/// re-enforces Q3 full-res direct SR (`byte_146B4DF58`) and live SR denoiser tuning
/// so timecycle updates (`sub_1415EB440`) can never silently revert them.
pub fn on_sr_frame_update() {
    let guard = INSTALLED.lock().unwrap_or_else(|e| e.into_inner());
    if let Some(inst) = guard.as_ref() {
        let m = mode();
        unsafe {
            patch_q3_nan_and_direct_mode(inst);
            if m != Mode::Off {
                apply_sr_tuning(inst, m, false);
            }
        }
    }
}

/// Pre-hook on `sr_init_reset` (`0x01EEA9E0`): arms Q3 QNaN guard, Q3 ScreenProbes spacing +
/// sticky `0x06B4DC88` clamp reset, and clean Q2+ hybrid fields before the engine reads the table.
pub fn before_sr_reset() {
    let guard = INSTALLED.lock().unwrap_or_else(|e| e.into_inner());
    if let Some(inst) = guard.as_ref() {
        let m = mode();
        let p = q3_probe_mode();
        unsafe {
            patch_q3_nan_and_direct_mode(inst);
            patch_q3_table(inst, m, p, true);
            patch_q2_hybrid(inst, m != Mode::Off);
        }
    }
}

/// Post-hook on `sr_init_reset` (`0x01EEA9E0`): refreshes tier-native stock spatial steps/caps
/// and re-applies `DF58` + active SR/RTGI tuning.
pub fn after_sr_reset() {
    let mut guard = INSTALLED.lock().unwrap_or_else(|e| e.into_inner());
    if let Some(inst) = guard.as_mut() {
        let b = inst.base;
        let t = inst.table;
        unsafe {
            inst.stock.sr_spatial_steps = ((b + t.sr_spatial_steps) as *const i32).read_unaligned();
            inst.stock.sr_temp_cap[0] = ((b + t.sr_temp_cap[0]) as *const i32).read_unaligned();
            inst.stock.sr_temp_cap[1] = ((b + t.sr_temp_cap[1]) as *const i32).read_unaligned();
            apply_all(inst, mode(), q3_probe_mode(), true);
        }
    }
}

/// Pre-hook on `SR_Destroy` (`0x0358D170`): clears aliased `E640[i] == E680[i]` and
/// `E660[i] == E6A0[i]` pointers before freeing to prevent Q3 heap double-free on reset/exit.
pub fn before_sr_destroy() {
    let guard = INSTALLED.lock().unwrap_or_else(|e| e.into_inner());
    if let Some(inst) = guard.as_ref() {
        let b = inst.base;
        let t = inst.table;
        unsafe {
            let buf_a = (b + t.sr_tile_buf_a) as *mut u64;
            let view_a = (b + t.sr_tile_view_a) as *mut u64;
            let buf_b = (b + t.sr_tile_buf_b) as *const u64;
            let view_b = (b + t.sr_tile_view_b) as *const u64;
            for i in 0..3 {
                let a = buf_a.add(i).read_unaligned();
                if a != 0 && a == buf_b.add(i).read_unaligned() {
                    buf_a.add(i).write_unaligned(0);
                }
                let va = view_a.add(i).read_unaligned();
                if va != 0 && va == view_b.add(i).read_unaligned() {
                    view_a.add(i).write_unaligned(0);
                }
            }
        }
    }
}

unsafe fn read_f32x4(addr: usize) -> [f32; 4] {
    unsafe { (addr as *const [f32; 4]).read_unaligned() }
}

unsafe fn write_f32x4(addr: usize, vals: [f32; 4]) {
    unsafe { (addr as *mut [f32; 4]).write_unaligned(vals) };
}

unsafe fn write_f32x2(addr: usize, vals: [f32; 2]) {
    unsafe { (addr as *mut [f32; 2]).write_unaligned(vals) };
}

/// Returns true if `[e0, e1, ...]` would divide by zero in `1 / (e1 - e0)`.
pub fn is_degenerate_remap(v: [f32; 4]) -> bool {
    (v[1] - v[0]).abs() < 1e-4 && v[0] > 0.5
}

unsafe fn patch_q3_nan_and_direct_mode(inst: &Installed) {
    let b = inst.base;
    let t = inst.table;
    unsafe {
        for &rva in &t.q3_rough_table {
            let cur = read_f32x4(b + rva);
            if (cur[1] - cur[0]).abs() < 1e-4 {
                write_f32x4(b + rva, Q3_SAFE_ROUGH);
            }
        }
        for &rva in &t.sr_live_rough {
            let cur = read_f32x4(b + rva);
            if is_degenerate_remap(cur) {
                write_f32x4(b + rva, Q3_SAFE_ROUGH);
            }
        }
        for &rva in &t.q3_nan_table {
            let cur = read_f32x4(b + rva);
            if cur[0] != Q3_SAFE_REMAP_Q2[0] || cur[1] != Q3_SAFE_REMAP_Q2[1] || cur[0] >= cur[1] {
                write_f32x4(b + rva, Q3_SAFE_REMAP_Q2);
            }
        }
        for &rva in &t.sr_live_vecs {
            let cur = read_f32x4(b + rva);
            if is_degenerate_remap(cur) {
                write_f32x4(b + rva, Q3_SAFE_REMAP_Q2);
            }
        }
        // Sync byte_146B4DF58: 0 = full-res direct SR (Q3), 1 = half-res 2x upscaler (Q0..Q2)
        let active_gi = ((b + t.sr_active_gi_tier) as *const i32).read_unaligned();
        let want_upscale: u8 = if active_gi == 3 { 0 } else { 1 };
        let cur_upscale = ((b + t.sr_upscale_mode) as *const u8).read();
        if cur_upscale != want_upscale {
            ((b + t.sr_upscale_mode) as *mut u8).write(want_upscale);
        }
    }
}

unsafe fn patch_q3_table(inst: &Installed, mode: Mode, probes: Q3ProbeMode, reset_sticky_clamp: bool) {
    let b = inst.base;
    let t = inst.table;
    let (spacing, mult, scale) = if mode == Mode::Off { (8, 1, 4.0) } else { probes.params() };
    unsafe {
        ((b + t.q3_probe_spacing) as *mut i32).write_unaligned(spacing);
        ((b + t.q3_probe_mult) as *mut i32).write_unaligned(mult);
        ((b + t.q3_probe_scale) as *mut f32).write_unaligned(scale);

        let (cap, steps) = match mode {
            Mode::Off => (16, 16),
            Mode::Crisp => (2, 2),
            Mode::RawBypass => (1, 0),
        };
        ((b + t.q3_sr_caps[0]) as *mut i32).write_unaligned(cap);
        ((b + t.q3_sr_caps[1]) as *mut i32).write_unaligned(cap);
        ((b + t.q3_sr_caps[2]) as *mut i32).write_unaligned(steps);

        if reset_sticky_clamp {
            let active_gi = ((b + t.sr_active_gi_tier) as *const i32).read_unaligned();
            let target_clamp = if mode != Mode::Off && active_gi == 3 { spacing } else { 32 };
            ((b + t.rtgi_probe_clamp) as *mut i32).write_unaligned(target_clamp);
        }
    }
}

/// Clean Q2+ Hybrid: upgrades SSR steps (24 -> 32) and Radiance Cache atlas (16 -> 32)
/// while preserving stock `Q2 +0x70` (`[0.5, 0.75]`) to prevent 16x16 bright squares.
unsafe fn patch_q2_hybrid(inst: &Installed, enable: bool) {
    let b = inst.base;
    let t = inst.table;
    let s = inst.stock;
    unsafe {
        write_f32x4(b + t.q2_roughness70, s.q2_roughness70);
        if enable {
            ((b + t.q2_ssr_steps) as *mut i32).write_unaligned(32);
            ((b + t.q2_atlas_dim) as *mut i32).write_unaligned(32);
        } else {
            ((b + t.q2_ssr_steps) as *mut i32).write_unaligned(s.q2_ssr_steps);
            ((b + t.q2_atlas_dim) as *mut i32).write_unaligned(s.q2_atlas_dim);
        }
    }
}

unsafe fn apply_sr_tuning(inst: &Installed, mode: Mode, in_reset: bool) {
    let b = inst.base;
    let t = inst.table;
    let s = inst.stock;
    unsafe {
        match mode {
            Mode::Off => {
                if !in_reset {
                    ((b + t.sr_denoiser_enable) as *mut u8).write(s.sr_denoiser_enable);
                    ((b + t.sr_spatial_steps) as *mut i32).write_unaligned(s.sr_spatial_steps);
                    ((b + t.sr_temp_cap[0]) as *mut i32).write_unaligned(s.sr_temp_cap[0]);
                    ((b + t.sr_temp_cap[1]) as *mut i32).write_unaligned(s.sr_temp_cap[1]);
                }
                write_f32x2(b + t.sr_min_alpha2, STOCK_SR_MIN_ALPHA2);
                ((b + t.sr_min_blend_alpha) as *mut f32).write_unaligned(s.sr_min_blend_alpha);
                ((b + t.sr_temporal_ramp) as *mut f32).write_unaligned(s.sr_temporal_ramp);
                write_f32x4(b + t.sr_trace_dist4, STOCK_SR_TRACE_DIST4);
            }
            Mode::Crisp => {
                let alpha = STOCK_SR_MIN_ALPHA2.map(|v| (v * 2.0).clamp(0.005, 0.50));
                let dist = STOCK_SR_TRACE_DIST4.map(|v| (v * 1.5).clamp(50.0, 600.0));
                write_f32x2(b + t.sr_min_alpha2, alpha);
                ((b + t.sr_denoiser_enable) as *mut u8).write(1);
                ((b + t.sr_spatial_steps) as *mut i32).write_unaligned(2);
                ((b + t.sr_temp_cap[0]) as *mut i32).write_unaligned(2);
                ((b + t.sr_temp_cap[1]) as *mut i32).write_unaligned(2);
                ((b + t.sr_min_blend_alpha) as *mut f32).write_unaligned(0.15);
                ((b + t.sr_temporal_ramp) as *mut f32).write_unaligned(3.0);
                write_f32x4(b + t.sr_trace_dist4, dist);
            }
            Mode::RawBypass => {
                let alpha = STOCK_SR_MIN_ALPHA2.map(|v| (v * 4.0).clamp(0.005, 0.50));
                let dist = STOCK_SR_TRACE_DIST4.map(|v| (v * 1.5).clamp(50.0, 600.0));
                write_f32x2(b + t.sr_min_alpha2, alpha);
                ((b + t.sr_denoiser_enable) as *mut u8).write(0);
                ((b + t.sr_spatial_steps) as *mut i32).write_unaligned(0);
                ((b + t.sr_temp_cap[0]) as *mut i32).write_unaligned(1);
                ((b + t.sr_temp_cap[1]) as *mut i32).write_unaligned(1);
                ((b + t.sr_min_blend_alpha) as *mut f32).write_unaligned(0.30);
                ((b + t.sr_temporal_ramp) as *mut f32).write_unaligned(1.5);
                write_f32x4(b + t.sr_trace_dist4, dist);
            }
        }
    }
}

unsafe fn apply_all(inst: &Installed, mode: Mode, probes: Q3ProbeMode, in_reset: bool) {
    let b = inst.base;
    let t = inst.table;
    let s = inst.stock;
    unsafe {
        patch_q3_nan_and_direct_mode(inst);
        patch_q3_table(inst, mode, probes, false);
        patch_q2_hybrid(inst, mode != Mode::Off);
        apply_sr_tuning(inst, mode, in_reset);

        match mode {
            Mode::Off => {
                ((b + t.rtgi_screen_weight) as *mut f32).write_unaligned(s.rtgi_screen_weight);
                ((b + t.rtgi_screen_hyst) as *mut f32).write_unaligned(s.rtgi_screen_hyst);
                for i in 0..3 {
                    ((b + t.rtgi_hyst[i]) as *mut f32).write_unaligned(s.rtgi_hyst[i]);
                }
                ((b + t.rtgi_iters) as *mut i32).write_unaligned(s.rtgi_iters);
                ((b + t.rtgi_batch) as *mut u32).write_unaligned(s.rtgi_batch);
            }
            Mode::Crisp | Mode::RawBypass => {
                ((b + t.rtgi_screen_weight) as *mut f32).write_unaligned(5.0);
                ((b + t.rtgi_screen_hyst) as *mut f32).write_unaligned(0.94);
                let hyst = [0.94f32, 0.90, 0.90];
                for i in 0..3 {
                    ((b + t.rtgi_hyst[i]) as *mut f32).write_unaligned(hyst[i]);
                }
                ((b + t.rtgi_iters) as *mut i32).write_unaligned(1);
                ((b + t.rtgi_batch) as *mut u32).write_unaligned(12);
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn degenerate_q3_vectors_are_detected_and_safe_replacements_are_finite() {
        assert!(is_degenerate_remap([1.0, 1.0, 1.0, 1.0]));
        assert!(!is_degenerate_remap(Q3_SAFE_ROUGH));
        assert!(!is_degenerate_remap(Q3_SAFE_REMAP_Q2));
        assert!(!is_degenerate_remap([0.0, 0.0, 0.0, 0.0]));
        let d_rough = Q3_SAFE_ROUGH[1] - Q3_SAFE_ROUGH[0];
        let d_remap = Q3_SAFE_REMAP_Q2[1] - Q3_SAFE_REMAP_Q2[0];
        assert!(d_rough > 0.0 && (1.0 / d_rough).is_finite());
        assert!(d_remap > 0.0 && (1.0 / d_remap).is_finite());
    }

    #[test]
    fn probe_modes_and_clarity_modes_roundtrip() {
        assert_eq!(Q3ProbeMode::from_u8(0).params(), (32, 4, 2.0));
        assert_eq!(Q3ProbeMode::from_u8(1).params(), (16, 2, 2.0));
        assert_eq!(Q3ProbeMode::from_u8(2).params(), (8, 1, 4.0));
        assert_eq!(Mode::from_u8(0), Mode::Off);
        assert_eq!(Mode::from_u8(1), Mode::Crisp);
        assert_eq!(Mode::from_u8(2), Mode::RawBypass);
    }
}
