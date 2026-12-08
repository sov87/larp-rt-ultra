# Fork Author Implementation Guide (`larp-rt-ultra`)

This document is a clean-room engineering reference for **`larp` fork authors** who want to understand how `larp-rt-ultra` works and implement **PC Ultra+ Ray Tracing**, **DLSS Ray Reconstruction (DLSS-RR) pass-through clarity**, and the associated **stability & CTD fixes** natively in Rust (with zero ReShade dependency).

All offsets below target executable PE TimeDateStamp **`0x6AF783D4`** (BLAKE3 prefix `b99f876b`, image base `0x140000000`, `SizeOfImage >= 0x0AC00000`).

---

## 1. The 4-Tier RT Quality Table (`0x06B4D760`, stride `0x100`)

The renderer stores four RT / GI / Stochastic Reflection (SR) quality presets in writable `.data` starting at RVA `0x06B4D760`:

| Tier | Setting Value | Table RVA | Key Differences |
| :--- | :--- | :--- | :--- |
| `Q0` (`low`) | `0` | `0x06B4D760` | Half-res SR `[1,1,1]`, 32px RTGI, 16-probe atlas, 12 SSR steps |
| `Q1` (`medium`) | `1` | `0x06B4D860` | Half-res SR `[1,1,1]`, 32px RTGI, 16-probe atlas, 24 SSR steps |
| `Q2` (`high`) | `2` | `0x06B4D960` | Half-res SR `[1,1,1]`, secondary BVH (`+0xC2=1`), `[1.0, 2.0]` at `+0x60` |
| `Q3` (`ultra`) | `3` | `0x06B4DA60` | Full-res SR `[0,0,0]`, 8px RTGI, 32-probe atlas, 32 SSR steps — **4 bugs below** |

### Why Raw `Q3` (`global_illumination_quality = ultra`) Breaks Under `larp`

1. **QNaN Divide-by-Zero (`+0x80`, `+0x90`, `+0xA0`):**
   - `Q3` stores `[1.0, 1.0, 1.0, 1.0]` at `0x06B4DAE0`, `0x06B4DAF0`, and `0x06B4DB00`.
   - `sr_init_reset` (`RVA 0x01EEA9E0`) copies those three vectors to live globals `0x0876E160`, `0x0876E170`, and `0x0876E180`.
   - The SR constant-buffer builder (`RVA 0x0358DF90`, specifically `0x0358EB9D..0x0358EC82`) computes an **unguarded** `1 / (e1 - e0)` via `vrcpps` + Newton-Raphson, injecting **QNaN** into three CB vectors.
   - *(Note: `+0x60` and `+0x70` also hold `[1.0, 1.0, 1.0, 1.0]` in `Q3`, but those two have an explicit `a == b == 1.0 -> [1.0, 2.0]` guard in the CB builder and do not produce NaN.)*
   - **Fix (Permanent Guard):** Patch `0x06B4DAE0..0x06B4DB00` (and live `0x0876E160..0x0876E180` if already loaded) to finite `[0.75, 1.0, 0.75, 0.75]` before `sr_init_reset` runs. Never restore `[1.0, 1.0, 1.0, 1.0]`.

2. **Simultaneous UAV Aliasing + Heap Double-Free (`+0x20/+0x24/+0x28 = [0, 0, 0]`):**
   - When SR resolution equals full resolution (`sr_W >= full_W`), `sr_init_reset` skips allocating distinct half-res tile lists (`E640`/`E660`) and aliases `E640[layer] = E680[layer]` and `E660[layer] = E6A0[layer]`.
   - `CS_Tiling_Generate_Opaque` (car paint) and `CS_Tiling_Generate_Alpha` (windshields/glass) bind both UAVs concurrently to the same underlying buffer.
   - Worse, `SR_Destroy` (`RVA 0x0358D170`) unconditionally frees both pairs on frame reset or shutdown (**double-free crash hazard**).

3. **Unpatched Wave64 Shaders at Full-Res 8×8 Tiles:**
   - At `Q3`, the SR tile-dispatch flag switches all SR passes to full-res 8×8 tiles (4–8 groups per 16×16 block instead of 1–2).
   - Several SR shaders (`CS_RayPrePass_Opaque_SSR`, `CS_RayPrePass_Alpha`, `CS_GenerateRayBins`, `CS_RayBudgeting_Cull_RayBinning`, `CS_Tiling_Generate_Alpha`) assume 64-lane waves and corrupt tile borders on Wave32 NVIDIA GPUs when not in the translator's Wave64-emulation list.

4. **D3D12 65,535 `DispatchIndirect` X-Group Limit Overflow:**
   - At 2560×1440 full-res SR, `8 * ceil(W/16) * ceil(H/16)` hits **115,200 groups**, exceeding D3D12's 65,535 `DispatchIndirect` X-dimension limit on SR passes not covered by the layer's indirect-dispatch splitter — producing the visible ~8px black/purple grid across reflective cars and glass.

### Recommended Native Implementation: `Q2+` Clean Hybrid

Keep `global_illumination_quality = high` (`2`, keeping SR shifts at `[1, 1, 1]`) and patch `Q3`'s clean, bug-free upgrades into the `Q2` row (`0x06B4D960`) before `sr_init_reset` runs:

| Field | RVA (`Q2` row) | Type | Stock `Q2` | Clean `Q2+` Hybrid | Purpose |
| :--- | :--- | :--- | :--- | :--- | :--- |
| SSR max march steps | `0x06B4D9A0` (`+0x40`) | `i32` | `24` | `32` | Longer/cleaner screen-space reflection march before BVH fallback |
| RT reflection roughness cutoff | `0x06B4D9D0` (`+0x70`) | `f32[4]` | `[0.5, 0.75, 0.5, 0.5]` | `[1.0, 2.0, 1.0, 1.0]` | Extends RT reflections to rougher surfaces (matches `Q2 +0x60`, finite) |
| Radiance Cache probe atlas dim | `0x06B4DA50` (`+0xF0`) | `i32` | `16` | `32` | Doubles world-space GI probe atlas resolution |
| *(Optional)* RTGI ScreenProbes spacing | `0x06B4D960` (`+0x00/+0x04/+0x0C`) | `i32, i32, f32` | `32, 4, 2.0` | `8, 1, 4.0` | 4× RTGI ScreenProbes density (independent of SR `[1, 1, 1]`; benchmark separately) |

---

## 2. Live RT Denoiser & DLSS-RR Pass-Through Globals (`.data`)

All globals below are live, writable `.data` values read every frame with **zero frame reset** required.

### Stochastic Reflections (SR)

| RVA | Type | Stock (`Q2`) | `crisp` (DLSS/DLAA) | `rr_passthrough` (DLSS-RR) | Notes |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `0x06B4DF28` | `u8` | `1` | `1` | `0` | **`0` skips 2-pass spatial ATrous (`0x004D5D90`) & history/variance bind while keeping the resolve output UAV populated (zero black reflections).** |
| `0x06B4E030` | `i32` | `4` (`16` Q3) | `2` | `0` | Spatial ATrous step count (`0` skips ATrous). Rewritten by `sr_init_reset` — re-apply in post-hook! |
| `0x06B4DF18` | `i32` | `2` (`16` Q3) | `2` | `1` | Live SR temporal sample cap (`CB[0x70]`). Rewritten by `sr_init_reset`. |
| `0x06B4DF1C` | `i32` | `2` (`16` Q3) | `2` | `1` | Live SR temporal sample cap ×4 (`CB[0x74]`). Rewritten by `sr_init_reset`. |
| `0x06B4DF48` | `f32` | `8.0` | `2.5` | `1.0` | **Real live per-frame SR temporal ramp (`CB[0x8C]`).** |
| `0x06B4DF40` | `f32` | `0.05` | `0.18` | `0.40` | **Real live SR min temporal blend alpha.** |
| `0x06B4DF00` | `f32[2]` | `[0.025, 0.05]` | `[0.06, 0.12]` | `[0.15, 0.30]` | Loaded as a **64-bit `qword` (2 floats only)** — write only 8 bytes, not 16! |
| `0x06B4E010` | `f32[4]` | `[75, 150, 75, 75]` | `×2.0` (`[150, 300, ...]`) | `×2.5` (`[187.5, 375, ...]`) | SR max trace distance (meters). |

**Common pitfalls to avoid:**
- **Do NOT tune `0x06B4E004` thinking it is the SR temporal ramp:** Disassembly of `0x0022AEE0` shows `0x06B4E004` is only a post-camera-cut fade counter (`clamp(frames_since_cut / E004, 0, 1)`) that saturates to `1.0` after 8 frames and has zero effect during gameplay.
- **Do NOT set `0x06B4E020 = 0` or pipeline-skip `TemporalResolve*` shaders:** Alpha (glass) and Water layers rely on the resolve pass to populate their reflection targets; skipping them causes black/missing reflections.
- **Do NOT overwrite `sr_spatial_steps` or `DF18/DF1C` in `Mode::Off` inside `after_sr_reset`:** Refresh your cached stock values immediately after the original `sr_init_reset` runs so switching GI tiers preserves each tier's native values.

### RTGI ScreenProbes & World Radiance Cache

| RVA | Type | Stock | `crisp` | `rr_passthrough` | Notes |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `0x06B4DC98` | `f32` | `0.995` | `0.90` | `0.80` | **ScreenProbes temporal hysteresis** (`0x03566BE0`) — major source of GI lag if missed! |
| `0x06B4DC94` | `f32` | `8.0` | `4.5` | `2.5` | **ScreenProbes temporal/spatial filter weight** (`0x03566BE0`). |
| `0x06B4DD94` | `f32` | `0.995` | `0.92` | `0.82` | Radiance Cache primary hysteresis (`0x03573AD0`). |
| `0x06B4DD9C` | `f32` | `0.95` | `0.85` | `0.78` | Radiance Cache secondary hysteresis. |
| `0x06B4DE28` | `f32` | `0.95` | `0.88` | `0.80` | Radiance Cache tertiary hysteresis. |
| `0x06B4DE20` | `i32` | `1` | `2` | `3` | Radiance Cache update iterations (`2 * N` passes/frame). |
| `0x06B4DE24` | `u32` | `8` | `16` | `24` | Radiance Cache probe batch size. |

### RT Local Shadows

| RVA | Type | Stock | `crisp` | `rr_passthrough` | Notes |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `0x06B531DC` | `f32` | `1.0` | `0.90` | `0.85` | Direct blend factor. |
| `0x06B5321C` | `f32` | `0.25` | `0.30` | `0.40` | Direct base blend 1. |
| `0x06B53224` | `f32` | `0.75` | `0.80` | `0.85` | Direct base blend 2. |

- **Pitfall:** `0x06B53220` and `0x06B53228` are subtracted from `1.0f` (`CB = 1.0 - val`, stock `1.0 - 1.0 = 0.0`) in `0x035D89F0`. Leave both untouched at `1.0f`.

---

## 3. Hidden `bvh_quality = 4` (`PC Ultra+`) & Pool Headroom

- Settings block offset: **`+0x4F8`** (`i32`, inner `+0xA8`).
- `0x05C137B0` implements `case 4`: `1.0×` HD meshes, `16/16` slices, and expanded BVH build radii (100% bounds-safe in the engine).
- **Two consumers exist in the engine:**
  1. `0x05ED8050(int32_t q)` writes `dword_146ADE5BC` (`RVA 0x06ADE5BC`), later consumed by `0x05C13630 -> 0x05C137B0`.
  2. `0x056F6CC0` reads `block[0x4F8]` directly and passes it to `0x00BFB0B0(uint32_t q)` (the BVH pool allocator).
- **Native Rust integration:** Simply add `("ultra+", 4.0)` to `QUALITY_BVH` in `larp-game/src/settings.rs` and let `applying()` write `4` directly (no detours needed when integrated natively!).
- **`larp-gpu` RT Positions Pool (`crates/larp-gpu/src/rt.rs`):**
  - Default `POOL_MB = 512` can silently exhaust under `bvh_quality = 4` (36 bytes/triangle + fragmentation), causing TLAS builds to drop their host structure silently in release builds.
  - Because `rt.rs` uses a `Sparse` reserved buffer mapped in 1 MiB chunks on demand (**0 extra physical VRAM until used**), raising the default `POOL_MB` to **`2048`** when `Sparse` is supported (keeping a `512` fallback for non-sparse) + adding a one-shot `tracing::warn!` on first refusal eliminates silent BVH 4 truncation.

---

## 4. Critical `rt_local_shadows` Boot-Only Pool CTD Guard

- Settings block offset: **`+0x58C`** (`i32`, inner `+0x13C`).
- `0x05B28160` allocates `qword_1484CEA58` **exactly once at boot** (`if (qword_1484CEA58 == 0)`):
  - If booted with `rt_local_shadows == 0` (`low` / `default`): allocates **1 slot**.
  - If booted with `rt_local_shadows > 0` (`medium` / `high` / `ultra`): allocates **33 slots**.
- Flipping `rt_local_shadows` from `0 -> >0` live (via F10 or `SettingsManager::Set`) sets `word_148D59C28 = 257` without reallocating `qword_1484CEA58`, causing `0x04EAB820` (`RVA 0x04EAB9B4`) to read out of bounds on a job worker thread → **instant `0xC0000005` CTD**.
- **Native Rust fix (`larp-hle/src/settings.rs`):** Record the effective boot value of `rt_local_shadows` on the first `applying()` call. If `boot_value == Some(0.0)`, report `When::Start(...)` in `Opt::when()` and refuse to write `> 0.0` in `asking()` (saving the change to `settings.ini` for the next launch). Do **not** statically change `Setting.when` to `When::Start` if your `at_launch()` ignores `settings.ini` for `When::Start` options!
- **Related `settings.rs` fix:** Apply `floor()` inside `asking()` as well as `applying()`, otherwise reverting `bvh_quality` or `shadow_soft_shadows` back to `default` in F10 writes the un-floored title value and gets stuck.

---

## 5. `larp-gpu` DLSS Ray Reconstruction Fixes for Fork Authors

Inspecting `crates/larp-gpu/src/{dlss.rs, gbuffer.rs, rrdecode.rs}` revealed five concrete bugs that degrade DLSS-RR quality or reliability:

1. **Default DLSS-RR Model Preset (`dlss.rs`):**
   - `LARP_DLSS_RR_PRESET` defaults to `0` (driver default / older model) even though DLSS-SR explicitly defaults to Transformer Presets `M`/`K` and shipped `nvngx_dlssd.dll` (`v310.9.16.0`) includes Transformer Presets `D`, `E`, and `F`.
   - **Fix:** Default `LARP_DLSS_RR_PRESET` to **`5` (Preset E)** and format `0` as `"default"` in `preset_name()`.
2. **G-Buffer Secondary-Pass Clobbering & Reset Staleness (`gbuffer.rs` + `dlss.rs`):**
   - `gbuffer::targets_bound()` unconditionally overwrites `SEEN` when any smaller pass (mirror/probe) binds the same 6-target format signature, causing `usable()` to fail and thrashing NGX feature destroy/recreate every frame.
   - `SEEN` is never cleared on `dlss::resetting()` or `dlss::destroy_context()`, and `gbuffer::watch(false)` is never called in `destroy_context()`.
   - **Fix:** Ignore same-frame binds with a smaller pixel area than `SEEN`, add `gbuffer::clear()`, call it in `resetting()` and `destroy_context()`, and call `gbuffer::watch(false)` in `destroy_context()`.
3. **Permanent Session Kill on Transient Reset Errors (`dlss.rs`):**
   - Any single transient `rr_guides()` failure during a frame reset (e.g., a G-buffer target freed mid-reset) sets `RR_BROKEN = true` permanently for the rest of the session.
   - **Fix:** Treat transient guide lookup failures as a soft single-frame fallback (`rr_fell_back(Some(why))`), and clear `RR_BROKEN` on `resetting()` / `create_context()`.
4. **Sticky `auto_exposure` Check (`dlss.rs`):**
   - `(f.auto_exposure || !auto_exposure)` leaves the feature stuck in `DLSS_AUTO_EXPOSURE` forever if frame 1 lacked `ExposureTexture` even when frame 2+ supplies it.
   - **Fix:** Check `f.auto_exposure == auto_exposure`.
5. **DRS Guide Texture Churn (`rrdecode.rs`):**
   - Allocate `Outputs` using `wanted_render` (grow-only `>= target_size`) instead of exact `== size` so dynamic resolution scaling doesn't reallocate three `RGBA16F` targets on every scale step.
6. **Future High-Value Improvements (`rrdecode.rs` / `dlss.rs`):**
   - `rrdecode.rs` currently outputs raw `F0` (`~0.04` for dielectrics) as `DLSS.Input.SpecularAlbedo` instead of view-dependent pre-integrated `EnvBRDFApprox(F0, roughness, NoV)` (can be computed using depth + camera matrices already available in `dlssfg.rs`).
   - `dlss.rs` does not yet pass `SpecularHitDistance`, `DiffuseHitDistance`, or `MotionVectorsReflection` (all supported by `nvngx_dlssd.dll`).

---

## 6. Verified Non-AVX Hook Targets (For Standalone / C++ Add-ons)

If hooking via MinHook (v1.3.3 HDE64 cannot relocate AVX `VEX` instructions inside the first 5–14 bytes — which is why `0x022434A0` and `0x05C137B0` fail with `MH_ERROR_UNSUPPORTED_FUNCTION` when a 14-byte jump is needed):

| Function | RVA | Verified Non-AVX Prologue | Thread | Role |
| :--- | :--- | :--- | :--- | :--- |
| `sr_frame_update` | `0x0022AEE0` | `56 53 48 83 EC 28` | Render | 1×/frame RAM clarity sync & live telemetry |
| `sr_init_reset` | `0x01EEA9E0` | `55 41 57 41 56 41 55 41` | Reset | Pre-hook Q3 QNaN + Q2+ hybrid; post-hook refresh stock & re-apply SR tuning |
| `bvh_apply_wrap` | `0x05C13630` | `48 83 EC 28 E8 27 00 00 00` | Update/Reset | Syncs `dword_146ADE5BC` before `sub_145C137B0` |
| `bvh_set_global` | `0x05ED8050` | `89 0D 66 65 C0 00 C3` | Update | Overrides `bvh_quality` right after `frame_settings_mgr_apply` |
| `bvh_pool_init` | `0x00BFB0B0` | `41 57 41 56 41 55 41 54 56 57 55 53` | Update/Reset | Overrides `bvh_quality` passed to BVH pool allocator |

All 10 other engine settings in `patch_settings_block` (`gi_quality`, `dir_shadow_quality`, `local_shadow_quality`, `rt_dir_shadows`, `world_height_shadows` [`0..3`], `lod_scale`, `tex_lod_scale_global`, `manual_mip_bias`, `vrs_enabled`, `shadow_soft_shadows`) were verified in disassembly to have **no** boot-only allocators and are live/reset-safe.
