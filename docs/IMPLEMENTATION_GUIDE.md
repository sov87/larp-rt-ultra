# Fork Author Implementation Guide (`larp-rt-ultra` v2.0)

This document is a clean-room engineering reference for **`larp` fork authors** who want to understand how `larp-rt-ultra` v2.0 works and implement **True Full-Res Q3 Ray-Traced Reflections**, **configurable Q3 RTGI ScreenProbes**, **hidden BVH Tier 4 (`PC Ultra+`)**, **crisp SR denoiser tuning**, and the associated **stability & DLSS-RR fixes** natively in Rust (with zero ReShade dependency).

All offsets below target executable PE TimeDateStamp **`0x6AF783D4`** (BLAKE3 prefix `b99f876b`, image base `0x140000000`, `SizeOfImage >= 0x0AC00000`).

---

## 1. The 4-Tier RT Quality Table (`0x06B4D760`, stride `0x100`)

The renderer stores four RT / GI / Stochastic Reflection (SR) quality presets in writable `.data` starting at RVA `0x06B4D760`:

| Tier | Setting Value | Table RVA | Key Differences |
| :--- | :--- | :--- | :--- |
| `Q0` (`low`) | `0` | `0x06B4D760` | Half-res SR `[1,1,1]`, 32px RTGI, 16-probe atlas, 12 SSR steps |
| `Q1` (`medium`) | `1` | `0x06B4D860` | Half-res SR `[1,1,1]`, 32px RTGI, 16-probe atlas, 24 SSR steps |
| `Q2` (`high`) | `2` | `0x06B4D960` | Half-res SR `[1,1,1]`, secondary BVH (`+0xC2=1`), `+0x60=[1,2]`, `+0x70=[0.5,0.75]`, `+0x80..+0xA0=[0,0.25]` |
| `Q3` (`ultra`) | `3` | `0x06B4DA60` | **Full-res SR `[0,0,0]`**, `8px` RTGI (`+0x00=8, +0x04=1, +0x0C=4.0`), `16` ATrous (`+0x2C/+0x30/+0x38`), `32`-probe atlas (`+0xF0`), `32` SSR steps (`+0x40`) |

### Exact Root Causes & Fixes That Unlock Clean Full-Res `Q3`

1. **Half-Res Upscaler Mismatch (`byte_146B4DF58` at RVA `0x06B4DF58` — Causes 8×8 Neon Blue/Purple Dot Grid):**
   - `byte_146B4DF58` defaults to `1` (half-res 2× SR upscaler). Even when `Q3` sets SR resolution shifts `+0x20/+0x24/+0x28 = [0, 0, 0]` (full-res `E210`), leaving `byte_146B4DF58 == 1` causes `sub_143596520` to run the hardcoded 2× half-res upscaler (`sub_143597640`, reading `E750[0]`/`[1]` with half-res `(gy*8, gx*8)` tile coords) and causes `sub_1404D6570` to sample `E310[0]` instead of `E210[0]`, while skipping `sub_143591060` on viewport 0.
   - **Fix:** Check active GI tier (`dword_146B4DEF4`, RVA `0x06B4DEF4`, written by `sr_init_reset`). When `== 3`, write **`byte_146B4DF58 = 0`** (routes SR to the native full-res direct path: `sub_143591060` + inline `E710`/`E720` in `sub_143596520` + direct `E210[0]` read in `sub_1404D6570`). When `<= 2`, write **`byte_146B4DF58 = 1`**.
   - **Timecycle persistence:** `sub_1415EB440` (timecycle/weather update) can overwrite `byte_146B4DF58`, `0x06B4DF40`, `0x06B4DF48`, `0x06B4DF00`, and `0x06B4E010`. Re-enforce `byte_146B4DF58` and SR RAM tuning once per frame on the render thread (`sr_frame_update`, RVA `0x0022AEE0`) and in `sr_init_reset` post-hook.

2. **QNaN Divide-by-Zero (`+0x60..+0xA0`):**
   - `Q3` stores degenerate `[1.0, 1.0, 1.0, 1.0]` at `+0x60` (`0x06B4DAC0`), `+0x70` (`0x06B4DAD0`), `+0x80` (`0x06B4DAE0`), `+0x90` (`0x06B4DAF0`), and `+0xA0` (`0x06B4DB00`).
   - `sr_init_reset` (`0x01EEA9E0`) copies them to live globals:
     - `Q+0x60` → `0x06B4DF70` and `0x06B4DF80`
     - `Q+0x70` → `0x06B4DF90`
     - `Q+0x80/+0x90/+0xA0` → `0x0876E160`, `0x0876E170`, `0x0876E180`
   - The SR CB builder (`0x0358DF90`) computes an unguarded `1 / (e1 - e0)` on `E160/E170/E180`, producing **QNaN**.
   - **Fix (Permanent Guard):** Patch `Q3 +0x60/+0x70` (and live `DF70/DF80/DF90`) to `[1.0, 2.0, 1.0, 1.0]` and `Q3 +0x80/+0x90/+0xA0` (and live `E160/E170/E180`) to Q2's proven `[0.0, 0.25, 0.0, 0.0]` (or Q1 `[0.75, 1.0, 0.75, 0.75]`). Never restore `[1.0, 1.0, 1.0, 1.0]`.
   - **Do NOT patch `0x0876E150`** (not a live vector copy of `Q+0x70` — `Q+0x70` copies to `0x06B4DF90`).

3. **`SR_Destroy` Double-Free Guard (`0x0358D170`) — Do NOT Break `E640`/`E680` Aliasing:**
   - At Q3 (`sr_W >= full_W`), `sr_init_reset` intentionally aliases `E640[i] = E680[i]` and `E660[i] = E6A0[i]` because `CS_Tiling_Generate_Opaque` writes only `E680` at Q3 while later passes read `E640`.
   - **Warning:** Do **NOT** NOP `jnb` at `0x01EECDE7` to force separate `E640`/`E680` allocations — leaving `E640` unpopulated turns chrome/car roofs solid neon purple!
   - **Fix:** Keep the aliasing intact and place a pre-hook on `SR_Destroy` (`0x0358D170`) that zeroes `E640[i]` when `E640[i] == E680[i]` and zeroes `E660[i]` when `E660[i] == E6A0[i]` (`i = 0..2`) before the destructor frees them.

4. **Decoupling Q3 Full-Res Reflections from the 8px ScreenProbes FPS Cliff (`+0x00/+0x04/+0x0C` & Sticky `0x06B4DC88`):**
   - Native Q3 sets ScreenProbes spacing `+0x00 = 8`, `+0x04 = 1`, `+0x0C = 4.0f` (`16×` more ScreenProbe tiles than Q2's `32, 4, 2.0f`), which alone can cost ~25+ ms/frame even on an RTX 5090.
   - **Sticky clamp pitfall:** `sub_141EE7BC0` (ScreenProbes init) executes `v47 = min(dword_146B4DC88, spacing); dword_146B4DC88 = v47;`. Once Q3 runs with `spacing = 8`, `dword_146B4DC88` (`RVA 0x06B4DC88`, stock `32`) stays permanently clamped to `8` unless explicitly reset!
   - **Fix:** Patch `Q3 +0x00/+0x04/+0x0C` (`0x06B4DA60`, `0x06B4DA64`, `0x06B4DA6C`) to `(32, 4, 2.0f)` for fast Full-Res Q3 SR, or `(16, 2, 2.0f)` for `4×`-denser RTGI, and reset `0x06B4DC88` to the target spacing before triggering frame reset. Live active spacing is readable at `0x06B4DC84`.
   - Also clamp `Q3 +0x2C/+0x30/+0x38` (`0x06B4DA8C`, `0x06B4DA90`, `0x06B4DA98`, stock `[16, 16, 16]`) to `[2, 2, 2]` before `sr_init_reset`.

5. **D3D12 65,535 `DispatchIndirect` X-Group Limit (`larp-gpu/src/indirect.rs`):**
   - At 1440p/4K full-res Q3, these 8 SR/RTGI indirect dispatches can exceed D3D12's 65,535 X-group limit and should be added to `OVER`:
     - `03e3e26783a5799b` (`CS_RayBudgeting_Cull_RayBinning`)
     - `63381c3250b287fa` (`SpatialFilter_Std` — remove from `BOUNDED`)
     - `6d7fe7745ab9c6d8` (`RaytraceVBuffer_RayBinning_ShaderBinning_Mixed_WithFar`)
     - `7168dd781ca7efb9` (`CS_RayPrePass_Opaque_SSR`)
     - `d2b169b82f67ec5b` (`CS_RayPrePass_Alpha`)
     - `dd411d22d78b3625` (`CS_GenerateRayBins`)
     - `f22a76fcb967ee59` (`ScreenProbes_TraceRays_RayBinning_BVH_Mixed_ShaderBinning_WithFar`)
     - `ff6fdf23ce0b9048` (`SpatialFilter` — remove from `BOUNDED`)
   - **Performance warning:** Keep indirect splitting scoped strictly to `OVER` (do **not** enable blanket splitting for uncatalogued indirect dispatches — each split injects a compute clamp pass + global GPU pipeline barrier `Wait::ClampAfter` + 4× `ExecuteIndirect`).

6. **Console 2,048 MB Transient Render-Target Alias Heap Cap (`sub_142473E20`, RVA `0x02473E88`):**
   - `sub_142473E20` asserts `requested_bytes <= (qword_1475EAEB8 << 16)` (`0x80000000` = `2,048 MB`, allocated once at boot in `sub_141D488A0`). Native 4K (`DLAA`) + Full-Res Q3 + `4096×16384` sun shadows requests ~`2,360 MB` and hits `__debugbreak()`. Using DLSS Quality/Balanced at 4K stays safely under 2,048 MB.

7. **Clean `Q2+` Hybrid Pitfall:**
   - If keeping `Q2` (`gi_quality = 2`) with half-res SR, you can safely upgrade `Q2 +0x40` (`24 -> 32` SSR steps) and `Q2 +0xF0` (`16 -> 32` Radiance Cache atlas), but **do NOT overwrite `Q2 +0x70`** (`[0.5, 0.75]` → `[1.0, 2.0]`): forcing full roughness through Q2's half-res SR upscaler triggers bright 16×16 squares on glossy car paint.

---

## 2. Live RT Denoiser & Clarity Globals (`.data`)

All globals below are live, writable `.data` values read every frame with **zero frame reset** required.

### Why Crisp 2-Pass SR Beats Full Bypass with DLSS-RR
The title composites SR reflections, RTGI, and RT shadows into a single HDR buffer **before** DLSS-RR runs (there are no separate diffuse/specular/hit-distance inputs to NGX). Setting `0x06B4DF28 = 0` and `ATrous = 0` dumps raw 1-spp stochastic reflection noise directly into DLSS-RR + Frame Generation, causing visible grain and motion smearing. Keeping a light, crisp **2-pass** SR denoiser eliminates both console blur and raw 1-spp speckle/smear while clamping Q3's stock 16-pass ATrous stall.

### Stochastic Reflections (SR)

| RVA | Type | Stock (`Q2` / `Q3`) | v2.0 Crisp Default | Experimental Bypass | Notes |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `0x06B4DF28` | `u8` | `1` | **`1`** | `0` | `0` skips spatial ATrous & history/variance bind (experimental raw 1-spp). |
| `0x06B4E030` | `i32` | `4` / `16` | **`2`** | `0` | Spatial ATrous step count. Rewritten by `sr_init_reset` — clamp in Q3 table & post-hook! |
| `0x06B4DF18` | `i32` | `2` / `16` | **`2`** | `1` | Live SR temporal sample cap (`CB[0x70]`). Rewritten by `sr_init_reset`. |
| `0x06B4DF1C` | `i32` | `2` / `16` | **`2`** | `1` | Live SR temporal sample cap ×4 (`CB[0x74]`). Rewritten by `sr_init_reset`. |
| `0x06B4DF48` | `f32` | `8.0` | **`3.0`** | `1.5` | Real live per-frame SR temporal ramp (`CB[0x8C]`). Rewritten by timecycle (`sub_1415EB440`) — enforce per-frame. |
| `0x06B4DF40` | `f32` | `0.05` | **`0.15`** | `0.30` | Real live SR min temporal blend alpha. Enforce per-frame. |
| `0x06B4DF00` | `f32[2]` | `[0.025, 0.05]` | **`×2.0`** (`[0.05, 0.10]`) | `×4.0` | Loaded as a **64-bit `qword` (2 floats only)** — write only 8 bytes! |
| `0x06B4E010` | `f32[4]` | `[75, 150, 75, 75]` | **`×1.5`** (`[112.5, 225, ...]`) | `×1.5` | SR max trace distance (meters). `3.0×` adds heavy BVH traversal cost. |

**Common pitfalls to avoid:**
- **Do NOT tune `0x06B4E004` thinking it is the SR temporal ramp:** It is only a post-camera-cut fade counter (`clamp(frames_since_cut / E004, 0, 1)`).
- **Do NOT set `0x06B4E020 = 0` or pipeline-skip `TemporalResolve*` shaders:** Alpha (glass) and Water layers rely on the resolve pass; skipping them produces black reflections.

### RTGI ScreenProbes & World Radiance Cache

| RVA | Type | Stock | v2.0 Balanced Crisp | Notes |
| :--- | :--- | :--- | :--- | :--- |
| `0x06B4DC98` | `f32` | `0.995` | **`0.94`** | ScreenProbes temporal hysteresis (`0x03566BE0`). |
| `0x06B4DC94` | `f32` | `8.0` | **`5.0`** | ScreenProbes temporal/spatial filter weight. |
| `0x06B4DD94` | `f32` | `0.995` | **`0.94`** | Radiance Cache primary hysteresis (`0x03573AD0`). |
| `0x06B4DD9C` | `f32` | `0.95` | **`0.90`** | Radiance Cache secondary hysteresis. |
| `0x06B4DE28` | `f32` | `0.95` | **`0.90`** | Radiance Cache tertiary hysteresis. |
| `0x06B4DE20` | `i32` | `1` | **`1`** | Radiance Cache update iterations (`2 * N` passes/frame). Avoid `3` + `batch=24` (`9×` ray spike). |
| `0x06B4DE24` | `u32` | `8` | **`12`** | Radiance Cache probe batch size (`+50%` responsiveness without FPS cliff). |

### RT Local Shadows

| RVA | Type | Stock | Notes |
| :--- | :--- | :--- | :--- |
| `0x06B531DC` | `f32` | `1.0` | Direct blend factor. |
| `0x06B5321C` | `f32` | `0.25` | Direct base blend 1. |
| `0x06B53224` | `f32` | `0.75` | Direct base blend 2. |

- **Pitfall:** `0x06B53220` and `0x06B53228` are subtracted from `1.0f` in `0x035D89F0`. Leave both untouched at `1.0f`.
- **Wave32 blocky local shadows root cause (for `larp` shader/translator authors):**
  - Two shipped RT local shadow replacement compute shaders (`07c93bfb77fecebb.compute.dxil` and `4e816e1ef600ddcf.compute.dxil`) were compiled at `NumThreads=(64,1,1)` without `groupshared` cross-wave reductions (so on NVIDIA `Wave32`, Wave 0 and Wave 1 compute independent 32-lane sums and divide by `64.0`, creating hard 8×4/8×8 shadow blocks on headlights/local lights). Adding `groupshared` 64-lane cross-wave exchange (`or`, `fadd`, `UMin`, `FMin`, 64-lane `Countbits`) with barriers fixes both cleanly.
  - Additionally, 9 of the 18 `CS_ShadowRenderTiled*` passes (`0xab5455fc6abb804f`, `0x191ecaed66eea3b1`, `0x31d703207b51549a`, `0x56f3bf2d9388e5a7`, `0x804b342cb4b9d1e9`, `0x1d44a723bdebbf27`, `0x240cb516c1af0bc3`, `0x466ec41d3f9d24c0`, `0x65de113e23fa4fdd`) should be included in `LOOPS_OPEN` in `larp-shader/src/emit/by_hash.rs`.

---

## 3. Hidden `bvh_quality = 4` (`PC Ultra+`) & Pool Headroom

- Settings block offset: **`+0x4F8`** (`i32`, inner `+0xA8`).
- `0x05C137B0` implements `case 4`: `1.0×` HD meshes, `16/16` slices, and expanded BVH build radii (bounds-safe in the engine).
- **Two consumers exist in the engine:**
  1. `0x05ED8050(int32_t q)` writes `dword_146ADE5BC` (`RVA 0x06ADE5BC`), consumed by `0x05C13630 -> 0x05C137B0`.
  2. `0x056F6CC0` reads `block[0x4F8]` directly and passes it to `0x00BFB0B0(uint32_t q)` (the BVH pool allocator).
- **`larp-gpu` RT Positions Pool (`crates/larp-gpu/src/rt.rs`):**
  - Default `POOL_MB = 512` can silently exhaust under `bvh_quality = 4` (36 bytes/triangle + fragmentation).
  - Raising the default `Sparse` reserved pool to **`2048` MiB** (mapped lazily in 1 MiB chunks, keeping `512` MiB fallback for non-sparse) + logging a one-shot `tracing::warn!` on refusal prevents silent TLAS truncation.

---

## 4. Critical `rt_local_shadows` Boot-Only Pool CTD Guard

- Settings block offset: **`+0x58C`** (`i32`, inner `+0x13C`).
- `0x05B28160` allocates `qword_1484CEA58` **once at boot** (`1` slot if `rt_local_shadows == 0`, `33` slots if `> 0`).
- Flipping `rt_local_shadows` from `0 -> >0` live causes an immediate `0xC0000005` OOB read in `0x04EAB820` (`RVA 0x04EAB9B4`).
- **Fix:** Record the effective boot value of `rt_local_shadows` on first apply and refuse live `0 -> >0` transitions (save for next launch).

---

## 5. `larp-gpu` DLSS Ray Reconstruction Fixes for Fork Authors

1. **Default DLSS-RR Model Preset (`dlss.rs`):** Default `LARP_DLSS_RR_PRESET` to **`5` (Transformer Preset E)** and format `0` as `"default"`.
2. **G-Buffer Secondary-Pass Clobbering & Reset Staleness (`gbuffer.rs` + `dlss.rs`):** Ignore same-frame binds with a smaller pixel area than `SEEN`, clear `SEEN` on `resetting()` and `destroy_context()`, and call `gbuffer::watch(false)` in `destroy_context()`.
3. **Permanent Session Kill on Transient Reset Errors (`dlss.rs`):** Treat transient guide lookup failures during resets as a single-frame fallback instead of permanently setting `RR_BROKEN = true`; clear `RR_BROKEN` on `resetting()` / `create_context()`.
4. **Sticky `auto_exposure` Check (`dlss.rs`):** Check `f.auto_exposure == auto_exposure`.
5. **DRS Guide Texture Churn (`rrdecode.rs`):** Grow-only `Outputs` allocation (`>= target_size`) + `EnvBRDFApprox(F0, roughness, NoV)` specular albedo guide.

---

## 6. Verified Non-AVX Hook Targets (For Standalone / C++ Add-ons)

All 6 targets below have verified non-AVX prologues safe for MinHook v1.3.3 HDE64:

| Function | RVA | Verified Non-AVX Prologue | Thread | Role |
| :--- | :--- | :--- | :--- | :--- |
| `sr_frame_update` | `0x0022AEE0` | `56 53 48 83 EC 28` | Render | 1×/frame `DF58` + SR RAM sync (guards against `sub_1415EB440`) & telemetry |
| `sr_init_reset` | `0x01EEA9E0` | `55 41 57 41 56 41 55 41` | Reset | Pre-hook Q3 QNaN/table + sticky `DC88` reset + Q2+ hybrid; post-hook refresh & re-apply |
| `sr_destroy` | `0x0358D170` | `41 57 41 56 41 55 41 54 56 57 55 53 48 83 EC 28` | Reset/Exit | Clears aliased `E640==E680` / `E660==E6A0` pointers to prevent Q3 double-free |
| `bvh_apply_wrap` | `0x05C13630` | `48 83 EC 28 E8 27 00 00 00` | Update/Reset | Syncs `dword_146ADE5BC` before `sub_145C137B0` |
| `bvh_set_global` | `0x05ED8050` | `89 0D 66 65 C0 00 C3` | Update | Overrides `bvh_quality` right after `frame_settings_mgr_apply` |
| `bvh_pool_init` | `0x00BFB0B0` | `41 57 41 56 41 55 41 54 56 57 55 53` | Update/Reset | Overrides `bvh_quality` passed to BVH pool allocator |
