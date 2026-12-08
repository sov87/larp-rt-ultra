# larp-rt-ultra

Standalone **ReShade 6.8+ add-on** (`larp-rt-ultra.addon64`) that unlocks clean **PC Ultra+ Ray Tracing** and **DLSS Ray Reconstruction (DLSS-RR) pass-through clarity** for `larp` without modifying any title files, saves, or `larp.exe`.

- **Zero D3D12 / DXGI hooks** (`KERNEL32.dll`-only PE imports) — fully compatible with `larp-hdr.addon64` and `larp-weather-fix.addon64`.
- **5 non-AVX MinHook detours** with strict PE timestamp (`0x6AF783D4`) and prologue byte verification before touching code.
- **Live ReShade ImGui overlay** (`RT Ultra+` tab) with one-click presets, real-time in-memory telemetry, and instant zero-hitch denoiser sliders.

![Clean PC Ultra+ RT & DLSS-RR Breakdown](docs/rt_rr_breakdown.png)

---

## Key Features

### 1. Clean DLSS Ray Reconstruction Pass-Through (Zero Black Reflections)
Naively pipeline-skipping reflection resolve shaders leaves reflection UAVs empty (black cars, glass, and water). Instead, **DLSS-RR Pass-Through**:
- Keeps the stochastic reflection (SR) resolve pass running so every reflective surface stays populated.
- Disables only the 2-pass spatial ATrous blur and history/variance bind (`0x06B4DF28 = 0`, `0x06B4E030 = 0`).
- Cuts live per-frame SR temporal accumulation directly in `.data`:
  - Temporal sample cap: `2 -> 1` (`0x06B4DF18` / `0x06B4DF1C`)
  - Temporal ramp frames: `8.0 -> 1.0` (`0x06B4DF48`)
  - Min temporal blend alpha: `0.05 -> 0.40` (`0x06B4DF40`)
- Reduces **RTGI ScreenProbes** lag (`0x06B4DC98`: `0.995 -> 0.80`, `0x06B4DC94`: `8.0 -> 2.5`) and triples World Radiance Cache update rate (`6 passes/frame`, batch `24`).
- Pairs cleanly with **NVIDIA DLSS-RR Transformer Model E** (`LARP_DLSS_RR_PRESET=E`).

### 2. Clean PC Ultra+ Ray Tracing (`Q2+` Hybrid + Hidden BVH Tier 4)
Forcing raw hidden GI/SR Tier `3` (`Ultra`) triggers four separate issues in this build:
1. Degenerate `[1.0, 1.0, 1.0, 1.0]` vectors at `+0x80..+0xA0` producing an unguarded `1 / (e1 - e0)` **QNaN** in the SR constant buffer.
2. Simultaneous UAV aliasing (`E640 = E680`, `E660 = E6A0`) in `CS_Tiling_Generate_*` plus a **heap double-free** in `SR_Destroy` on reset/exit.
3. Unpatched Wave64-assumption SR prepass/binning shaders under `larp`.
4. D3D12's 65,535 `DispatchIndirect` X-group limit overflow at 1440p/4K — producing an 8×8 black/purple grid on cars and window glass.

**How `larp-rt-ultra` avoids all four bugs while maximizing quality:**
- **Q2+ High+ Hybrid Table:** Stays on bug-free Tier `2` SR (`[1, 1, 1]`) and patches Tier 3's clean upgrades into `Q2` (`0x06B4D960`):
  - **SSR max march steps:** `24 -> 32` (`+0x40`)
  - **Radiance Cache world probe atlas:** `16 -> 32` (`+0xF0`)
  - **Full RT reflection roughness range:** `[0.5, 0.75] -> [1.0, 2.0]` (`+0x70`)
  - Optional opt-in **8px RTGI ScreenProbes** toggle (`+0x00=8, +0x04=1, +0x0C=4.0`).
- **Permanent Q3 QNaN Guard:** Always keeps `0x06B4DAE0..DB00` finite (`[0.75, 1.0]`) even across resets or Vanilla mode.
- **Hidden BVH Quality Tier 4 (`PC Ultra+`):** Unlocks `1.0×` HD RT meshes and `16/16` slices, hooked on the update/reset thread at `sub_145ED8050`, `sub_140BFB0B0`, and `sub_145C13630` so it persists across SettingsManager applies.
- **Max Shadows, Trace Distance & LOD Clarity:** `4096×16384` sun shadow cascades, `1024` local shadow pool, RT Sun & RT Local Shadows Ultra (`3`), up to `3×` SR trace distance (`225m / 450m`), object LOD scale, texture LOD scale (squared internally), negative mip bias, VRS off, and optional tightened far cascade depth bias.
- **Boot-Pool CTD Guard:** `rt_local_shadows` allocates its 33-slot pool (`qword_1484CEA58`) once at boot (`1` slot if booted at `0`). Live `0 -> >0` flips are hard-blocked to prevent `sub_144EAB820` OOB crashes.

---

## Why Use This as a ReShade Add-on (vs. Why You Might Not)

### Why you might want the ReShade add-on
- **Drop-in on any existing `larp` build:** Works immediately on stock `larp-dilih` (`1.2.2`, `1.2.3`, etc.) without compiling custom Rust builds or maintaining a fork — just drop `larp-rt-ultra.addon64` into `bin\`.
- **Live tuning & real-time telemetry:** Gives you an in-game ImGui dashboard (`Home` → `RT Ultra+`) with live engine memory readouts (active GI/SR tier, BVH quality, SR denoiser state, ScreenProbes hysteresis, QNaN guard counter) and instant, zero-hitch sliders + one-click A/B switching (`Vanilla` vs. `DLSS Crisp` vs. `PC Ultra+ Max` vs. `DLSS-RR Pass-Through`).
- **Zero rendering-API hooks in the add-on itself:** `larp-rt-ultra.addon64` imports only `KERNEL32.dll` (zero D3D12/DXGI hooks) and coexists cleanly alongside `larp-hdr.addon64`, `larp-weather-fix.addon64`, and RenoDX.

### Why you might prefer NOT to use ReShade
- **Extra ReShade runtime dependency:** Requires installing ReShade 6.8+ (add-on build), which hooks DXGI/D3D12 itself and can occasionally conflict with third-party overlays, capture tools, or Frame Generation / Streamline pacing on some setups.
- **Cannot patch `larp-gpu` internals:** Because the add-on operates strictly on the game process's in-memory globals and hooks, it cannot directly fix `larp-gpu` behaviors (such as automatically defaulting DLSS-RR to Transformer Preset E, preventing smaller secondary passes from clobbering `gbuffer::SEEN`, or raising the default Sparse RT positions pool to 2 GB). You still set `RR model: E` and `LARP_RT_POSITIONS_MB=2048` in the launcher until a native upstream `larp` integration is merged.
- **Build-specific offsets:** Targets PE TimeDateStamp `0x6AF783D4` (`b99f876b`) and intentionally aborts cleanly if loaded against a different executable build.

---

## Installation

1. Install **ReShade 6.8+** (with full add-on support) into your `larp\bin\` folder (alongside `larp.exe`).
2. Download `larp-rt-ultra.addon64` from **Releases** and place it in `larp\bin\`.
3. Recommended launcher setup (`larp-dilih 1.2.3+`):
   - **Ray tracing:** `Ultra` *(so the 33-slot RT local shadow pool allocates cleanly at boot)*.
   - **Upscaler:** `NVIDIA DLSS` → **Ray Reconstruction:** `On` → **RR model:** `E` *(for DLSS-RR users)*.
   - **Advanced → Further switches (recommended on 24–32 GB GPUs):**
     ```ini
     LARP_RT_POSITIONS_MB=2048
     ```
4. Launch the game and open the ReShade overlay (`Home`) → **RT Ultra+** tab:
   - Verify `Status: Active (5/5 hooks armed...)` in green.
   - Pick **DLSS-RR Pass-Through** (for DLSS Ray Reconstruction) or **PC Ultra (DLSS Crisp)** / **PC Ultra+ Max (5090)** (for native DLSS/DLAA).
   - Once standing in-game, expand **PC Ultra+ Engine Settings** and click **Apply Engine Settings Now** to lock in `High (2)` (`Q2+ Hybrid`), `BVH Quality: PC Ultra+ (4)`, and `4K` sun shadows.

---

## Presets Overview

| Preset | Best For | SR Denoiser | RTGI & Shadows |
| :--- | :--- | :--- | :--- |
| **Vanilla (Stock)** | A/B comparison | Stock (`ON`, ATrous `4`) | Restores stock RAM globals (Q3 QNaN guard stays armed) |
| **PC Ultra (DLSS Crisp)** | Native DLSS / DLAA | Tighter (`ATrous=2`, `Ramp=2.5`, `2×` dist) | Q2+ Hybrid, BVH `4`, `4K` Sun, `LOD 2.0×`, `Tex 1.4×` |
| **PC Ultra+ Max (5090)** | High-end GPUs (24–32 GB) | Crisp (`ATrous=1`, `Cap=1`, `Ramp=2.0`, `3×` dist) | Q2+ Hybrid, BVH `4`, `4K` Sun, `LOD 2.5×`, `Tex 1.6×`, `-0.65` mip |
| **DLSS-RR Pass-Through** | NVIDIA DLSS-RR (`Model E`) | Bypass (`DF28=0`, `ATrous=0`, `Cap=1`, `Ramp=1.0`, `MinA=0.40`) | Q2+ Hybrid, BVH `4`, ScreenProbes `0.80`/`2.5`, `3×` cache rate |

> **Tip:** On RTX 5090 with DLSS-RR, you can also select **PC Ultra+ Max (5090)** and uncheck **SR Built-in Denoiser** (plus optionally set `Ramp=1.0`, `MinA=0.40`, `ScreenHyst=0.80`) for maximum LOD/trace distances paired with clean DLSS-RR pass-through.

---

## Building From Source

Requires **Visual Studio 2022** (Desktop development with C++, `x64` MSVC toolset).

```cmd
build.cmd
```

Produces `larp-rt-ultra.addon64` compiled with `/O2 /EHa /std:c++20 /W4 /WX /MT` (0 warnings, `KERNEL32.dll`-only imports).

---

## For `larp` Fork Authors (Native Rust Implementation Guide)

Want to understand every engine offset or implement these RT & DLSS-RR improvements natively inside your own `larp` fork (with zero ReShade dependency)? See the complete clean-room technical reference:

- **[docs/IMPLEMENTATION_GUIDE.md](docs/IMPLEMENTATION_GUIDE.md)** — full RVA map, `Q2+` hybrid vs. `Q3` failure-mode proofs, live SR/ScreenProbes/Radiance Cache/RT-shadow denoiser globals, hidden `bvh_quality = 4` + 2 GB Sparse pool sizing, `rt_local_shadows` boot-pool CTD guard, and `larp-gpu` DLSS-RR fixes (`dlss.rs`, `gbuffer.rs`, `rrdecode.rs`).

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
