# larp-rt-ultra (v2.0)

Standalone **ReShade 6.8+ add-on** (`larp-rt-ultra.addon64`) that unlocks **True Full-Res Q3 Ray-Traced Reflections**, **hidden BVH Tier 4 (`PC Ultra+`)**, **configurable Q3 RTGI ScreenProbes (`32px / 16px / 8px`)**, **live NGX DLSS-RR/SR/FG monitoring**, and **crisp base-game SR denoiser tuning** for `larp` without modifying any title files, saves, or `larp.exe`.

- **Zero D3D12 / DXGI hooks** — fully compatible with `larp-hdr.addon64` and `larp-weather-fix.addon64`.
- **6 non-AVX MinHook detours** (+ optional `_nvngx.dll` read-only monitor) with strict PE timestamp (`0x6AF783D4`) and prologue byte verification before touching code.
- **Live ReShade ImGui dashboard** (`RT Ultra+` tab) with plain-English live status, one-click profiles, instant `32px / 16px / 8px` Q3 ScreenProbes switching, and real-time engine memory telemetry.

![Clean PC Ultra+ RT & DLSS-RR Breakdown](docs/rt_rr_breakdown.png)

---

## What's New in v2.0

### 1. True Full-Res Q3 Reflections — Fixed & Fast (`True Max Fast`)
In v1.0, enabling hidden GI/SR Tier `3` (`Ultra`) produced an 8×8 neon blue/purple dot grid on cars and reflective metal, QNaN spikes, a `SR_Destroy` double-free hazard, and a massive FPS drop from Q3's 8px RTGI ScreenProbes (`16×` more probe tiles) + 16-pass ATrous spatial blur.

v2.0 fixes every one of those root causes directly in memory:
- **Full-Res Direct SR Mode (`0x06B4DF58 = 0` at Q3):** Forces `byte_146B4DF58 = 0` whenever active GI tier (`0x06B4DEF4`) is `3` (and `1` for `Q0–Q2`), enforced every frame against timecycle overwrites (`sub_1415EB440`). This bypasses the half-res 2× SR upscaler (`sub_143597640`, which was corrupting full-res `E210` into an 8×8 dot grid) and routes SR through the engine's native full-res direct path (`sub_143591060` + inline `E710`/`E720` + direct `E210[0]` read in `sub_1404D6570`).
- **Full-Res Q3 Reflections WITHOUT the 8px ScreenProbes FPS Cliff:** Decouples Q3's full-res Stochastic Reflections (`+0x20/+0x24/+0x28 = [0, 0, 0]`) from Q3's heavy 8px ScreenProbes (`+0x00/+0x04/+0x0C = [8, 1, 4.0]`) and resets the sticky `dword_146B4DC88` minimum clamp before re-init. You get a one-click **`Q3 RTGI ScreenProbes`** selector right in the overlay:
  - **`32px Fast`** *(default)* — Full-Res Q3 reflections + Q2-speed RTGI ScreenProbes.
  - **`16px Ultra`** — Full-Res Q3 reflections + `4×` denser RTGI ScreenProbes (`4×` faster than 8px).
  - **`8px Native Q3`** — Full native Q3 `8px` ScreenProbes (`16×` probe tiles; heavy GPU load).
- **Complete Q3 QNaN Guard (`+0x60..+0xA0`):** Permanently guards all five degenerate `[1.0, 1.0, 1.0, 1.0]` Q3 vectors (`0x06B4DAC0..0x06B4DB00`) and their live copies (`0x06B4DF70`, `0x06B4DF80`, `0x06B4DF90`, `0x0876E160..0x0876E180`) using Q2's proven `[1.0, 2.0]` / `[0.0, 0.25]` ranges.
- **`SR_Destroy` Double-Free Guard (`0x0358D170`):** Pre-hook clears aliased `E640[i] == E680[i]` and `E660[i] == E6A0[i]` pointers before freeing so Q3 resets and shutdowns never double-free.
- **Clamps Q3's Stock 16-Pass ATrous Blur:** Overrides Q3's table (`+0x2C/+0x30/+0x38 = [16, 16, 16]`) and live globals (`0x06B4DF18`, `0x06B4DF1C`, `0x06B4E030`) down to `2` crisp passes.

### 2. Crisp 2-Pass SR Denoiser (Zero Speckle, Zero Smear with DLSS-RR)
Because the title composites SR reflections, RTGI, and RT shadows into a single HDR buffer *before* DLSS-RR (without separate specular/diffuse hit-distance channels), completely bypassing the base-game SR denoiser (`0x06B4DF28 = 0`, `ATrous = 0`) feeds raw 1-spp stochastic noise straight into DLSS-RR + Frame Generation, causing grain and motion smearing.

v2.0 defaults to a **crisp 2-pass SR denoiser** (`SrDenoiserEnable = 1`, `ATrous = 2`, `Cap = 2`, `Ramp = 3.0`, `MinAlpha = 0.15`, `MinAlphaScale = 2.0x`) + fast RTGI (`Iters = 1`, `Batch = 12`, `ScreenHyst = 0.94`, `ScreenWeight = 5.0`) — eliminating both console temporal blur and raw 1-spp speckle/smear while keeping high FPS. *(Raw 1-spp bypass remains available as an explicit opt-in checkbox for testing.)*

### 3. Live NGX DLSS-RR / DLSS-SR / DLSS-FG Monitor
Hooks `_nvngx.dll` (`CreateFeature` / `EvaluateFeature` / `ReleaseFeature`) to show real-time proof of whether **DLSS Ray Reconstruction (Feature 13)** is actively evaluating, if it fell back to **DLSS Super Resolution (Feature 1)**, and whether **DLSS Frame Generation (Feature 12)** is active — plus automatic SR denoiser fallback protection if you enable experimental raw bypass and RR drops out.

### 4. Hidden BVH Tier 4 (`PC Ultra+`), Clean Q2+ Hybrid & Safety Guards
- **Hidden BVH Quality Tier 4 (`PC Ultra+`):** Unlocks `1.0×` HD RT meshes and `16/16` slices, hooked on the update/reset thread (`0x05ED8050`, `0x00BFB0B0`, `0x05C13630`).
- **Clean `Q2+ Hybrid`:** Fixes the 16×16 bright-square artifact from v1.0 by preserving `Q2 +0x70` (`[0.5, 0.75]`) while keeping `SSR = 32` (`+0x40`) and `Radiance Cache Atlas = 32` (`+0xF0`).
- **Max Shadows & Crisp LODs:** `4096×16384` sun shadow cascades, `1024` local shadow pool, Ultra RT Sun/Local/Soft shadows, tightened far cascade depth bias, `VRS = 0`, and balanced `LOD 1.75×` / `Tex 1.25×` / `-0.35` mip bias.
- **Boot-Pool CTD Guard:** `rt_local_shadows` allocates its 33-slot pool (`qword_1484CEA58`) once at boot (`1` slot if booted at `0`). Live `0 -> >0` flips are hard-blocked to prevent `sub_144EAB820` OOB crashes.

---

## Why Use This as a ReShade Add-on (vs. Why You Might Not)

### Why you might want the ReShade add-on
- **Drop-in on any existing `larp` build:** Works immediately on `larp-dilih` (`1.2.3`, `1.2.4.2`, etc.) without maintaining a custom Rust fork — just drop `larp-rt-ultra.addon64` into `bin\`.
- **Live tuning & real-time dashboard:** Gives you an in-game ImGui dashboard (`Home` → `RT Ultra+`) showing live DLSS-RR verification, active GI/SR tier, `DF58` full-res direct status, active RTGI probe spacing, BVH quality, and instant zero-restart A/B switching.
- **Zero rendering-API hooks in the add-on itself:** Coexists cleanly alongside `larp-hdr.addon64`, `larp-weather-fix.addon64`, and RenoDX.

### Why you might prefer NOT to use ReShade
- **Extra ReShade runtime dependency:** Requires ReShade 6.8+ (add-on build), which hooks DXGI/D3D12 itself and can occasionally conflict with third-party overlays or capture tools.
- **Cannot patch `larp-gpu` / `larp-shader` internals:** For full-res Q3 at high render resolutions, `larp-gpu` needs the 65,535 indirect-dispatch splitter entries for Q3 SR/RTGI passes (`OVER` in `indirect.rs`), 2 GB Sparse RT positions pool headroom (`LARP_RT_POSITIONS_MB=2048`), and Wave32 shadow fixes in `larp-shader` / `shader-replace`. *(Note: native 4K `DLAA` + Q3 + 4K sun shadows can also exceed the title's fixed 2,048 MB console transient render-target alias heap in `sub_142473E20` — use DLSS Quality or Balanced at 4K.)*
- **Build-specific offsets:** Targets PE TimeDateStamp `0x6AF783D4` (`b99f876b`) and aborts cleanly if loaded against a different executable build.

---

## Installation

1. Install **ReShade 6.8+** (with full add-on support) into your `larp\bin\` folder (alongside `larp.exe`).
2. Download `larp-rt-ultra.addon64` from **Releases** (or build from source with `build.cmd`) and place it in `larp\bin\`.
3. Recommended launcher / `settings.ini` setup (`larp-dilih 1.2.4.2+`):
   - **RT Local Shadows:** `ultra` *(boot at `> low` so the 33-slot RT local shadow pool allocates at startup)*.
   - **Upscaler:** `dlss-rr` (`Quality` or `Balanced` at 4K; avoid native 4K `dlaa` with Q3 due to the title's 2 GB transient render-target heap limit).
   - **Recommended env var on 24–32 GB GPUs (if not built into your `larp.exe`):**
     ```ini
     LARP_RT_POSITIONS_MB=2048
     ```
4. Launch the game and open ReShade (`Home`) → **RT Ultra+** tab:
   - The add-on auto-applies **`True Max Fast (Q3 SR + 32px)`** once in-game (`ConfigVersion=8` auto-migrates older INI files).
   - Verify `[Q3]` shows **`FULL-RES SR + 32px RTGI (SR Mode: FULL-RES DIRECT (DF58=0))`** and `[OK] Base-Game Reflection Denoiser: CRISP (ATrous=2...)`.

---

## One-Click Profiles Overview

| Profile | GI/SR Mode | RTGI ScreenProbes | SR Denoiser | BVH & Shadows |
| :--- | :--- | :--- | :--- | :--- |
| **True Max Fast (Q3 SR + 32px)** *(Default)* | **Full-Res Q3 SR** (`DF58=0`) | `32px` (fast) | Crisp (`ON`, `ATrous=2`, `Cap=2`, `Ramp=3.0`, `MinA=0.15`) | BVH `4`, Ultra RT Sun/Local/Soft, `4K` Sun, `LOD 1.75×` |
| **True Max Ultra (Q3 SR + 16px)** | **Full-Res Q3 SR** (`DF58=0`) | `16px` (`4×` denser than Q2) | Crisp (`ON`, `ATrous=2`, `Cap=2`, `Ramp=3.0`, `MinA=0.15`) | BVH `4`, Ultra RT Sun/Local/Soft, `4K` Sun, `LOD 1.75×` |
| **Q2+ Hybrid (Clean)** | Half-Res Q2 (`SSR=32`, `Atlas=32`) | `32px` | Crisp (`ON`, `ATrous=2`, `Cap=2`, `Ramp=3.0`, `MinA=0.15`) | BVH `4`, Ultra RT Sun/Local/Soft, `4K` Sun, `LOD 1.50×` |
| **Vanilla (Stock)** | Stock | Stock (`32px`) | Stock (`ON`, `ATrous=4`) | Restores stock RAM & engine settings (Q3 QNaN guard stays armed) |

---

## Building From Source

Requires **Visual Studio 2022** (Desktop development with C++, `x64` MSVC toolset).

```cmd
build.cmd
```

Produces `larp-rt-ultra.addon64` compiled with `/O2 /EHa /std:c++20 /W4 /WX /MT` (0 warnings).

---

## Native Rust Implementation (`rust/`) & Fork Author Guide

Want to run these v2.0 RT, Q3, shadow, and DLSS-RR improvements natively inside `larp` (`larp-dilih 1.2.4.2+`) with zero ReShade dependency? The complete, updated v2.0 Rust implementation is included directly in this repository:

- **[rust/rt_clarity.rs](rust/rt_clarity.rs)** — Full v2.0 Rust `larp-hle` module (Full-Res Q3 direct `DF58=0`, `32px / 16px / 8px` ScreenProbes split + sticky `DC88` clamp reset, `Q3 +0x60..+0xA0` QNaN guard, `SR_Destroy` double-free guard, crisp 2-pass SR denoiser, clean Q2+ Hybrid).
- **[rust/larp-1.2.4.2-rt-max-v2.0.patch](rust/larp-1.2.4.2-rt-max-v2.0.patch)** — Ready-to-apply unified patch against `larp-dilih 1.2.4.2` (`dlss.rs`, `gbuffer.rs`, `rrdecode.rs`, `rt.rs`, `indirect.rs`, `by_hash.rs`, `settings.rs`).
- **[docs/IMPLEMENTATION_GUIDE.md](docs/IMPLEMENTATION_GUIDE.md)** — Full clean-room RVA map, verified non-AVX hook prologues, Wave32 shadow DXIL root cause, and architectural breakdown.

---

## Compatibility & Safety

- **Target build:** PE TimeDateStamp `0x6AF783D4` (`b99f876b`). Automatically aborts cleanly without hooking if loaded against a mismatched binary.
- **No game files or saves modified:** All tuning is applied in-memory at runtime and cleanly torn down on ReShade device destroy.
- **Coexistence:** Zero D3D12/DXGI hooks — tested side-by-side with `larp-hdr.addon64` and `larp-weather-fix.addon64`.

---

## License & Third-Party Notices

- Source code in `rt_ultra_addon.cpp` is licensed under **GPL-3.0-or-later** (see [LICENSE](LICENSE)).
- Bundled third-party headers/libraries keep their original licenses (see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)):
  - **MinHook** — BSD 2-Clause License
  - **ReShade API Headers** — BSD 3-Clause License
  - **Dear ImGui Headers** — MIT License
