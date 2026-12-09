# Native Rust Implementation (`larp-rt-ultra` v2.0)

This directory contains the fully updated **v2.0** Rust code for integrating `larp-rt-ultra` directly into `larp` (`larp-dilih 1.2.4.2+`) with zero ReShade dependency.

## Files

1. **`rt_clarity.rs`** — Self-contained v2.0 Rust module (`larp-hle` drop-in) implementing:
   - True Full-Res Q3 Stochastic Reflections (`byte_146B4DF58 = 0` when active `dword_146B4DEF4 == 3`, enforced per-frame against timecycle `sub_1415EB440`)
   - Decoupled Q3 RTGI ScreenProbes (`Fast32px` / `Ultra16px` / `Native8px`) + sticky `dword_146B4DC88` clamp reset
   - Complete Q3 QNaN guard (`+0x60/+0x70` → `[1.0, 2.0]`, `+0x80..+0xA0` → `[0.0, 0.25]`) + Q3 `16 -> 2` ATrous table clamp
   - `SR_Destroy` (`0x0358D170`) double-free guard for aliased Q3 `E640==E680` / `E660==E6A0` pointers
   - Clean `Q2+ Hybrid` (`SSR = 32`, `Atlas = 32`, keeping stock `Q2 +0x70 = [0.5, 0.75]`)
   - Crisp 2-pass SR denoiser & balanced RTGI tuning (default `Mode::Crisp`, optional `Mode::RawBypass`)

2. **`larp-1.2.4.2-rt-max-v2.0.patch`** — Complete unified `git apply` patch against `larp-dilih 1.2.4.2` covering all `larp-gpu`, `larp-shader`, `larp-hle`, and `larp-game` changes:
   - `crates/larp-gpu/src/{dlss.rs, gbuffer.rs, rrdecode.rs}` — `EnvBRDFApprox` specular albedo guide, G-buffer secondary-pass area guard, `RR_BROKEN` reset recovery, Transformer Preset E default, DRS grow-only output ring
   - `crates/larp-gpu/src/rt.rs` — 2 GB lazy Sparse RT positions pool (prevents silent TLAS truncation under BVH 4) + one-shot refusal warning
   - `crates/larp-gpu/src/indirect.rs` — Explicit `OVER`-scoped indirect-dispatch splitting for all 8 Q3 SR/RTGI passes past 65,535 groups (`split_unread_indirect` default `false` to avoid unrelated global GPU barriers)
   - `crates/larp-shader/src/emit/by_hash.rs` — All 9 remaining `CS_ShadowRenderTiled*` passes added to `LOOPS_OPEN`
   - `crates/larp-game/src/settings.rs` & `crates/larp-hle/src/settings.rs` — Hidden `bvh_quality = ultra+ (4)` + `rt_local_shadows` boot-pool CTD guard

## Applying & Testing

```bash
# Apply the core larp-gpu / larp-shader / larp-hle / larp-game patch on larp-dilih 1.2.4.2:
git apply rust/larp-1.2.4.2-rt-max-v2.0.patch

# Run unit tests on the standalone v2.0 rt_clarity.rs module:
rustc --edition 2024 --test rust/rt_clarity.rs -o target/rt_clarity_test.exe && target/rt_clarity_test.exe
```

See [docs/IMPLEMENTATION_GUIDE.md](../docs/IMPLEMENTATION_GUIDE.md) for the full RVA table, verified non-AVX hook prologues, and architectural breakdown.
