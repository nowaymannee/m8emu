# m8emu (Android & Multi-Firmware Proof of Concept)

Independent proof-of-concept fork of [karimkfoure/m8emu](https://github.com/karimkfoure/m8emu) built specifically for **Android physical-keyboard phones (`arm64-v8a`)** to run Dirtywave M8 Headless firmware fullscreen with **any Teensy 4.1 M8 Headless release** — no hardcoded firmware symbols, no bundled binaries, and no on-screen touch keypad.

Designed and tuned around physical QWERTY devices (tested on the Unihertz Titan 2). Not affiliated with Dirtywave.

## Bring Your Own Firmware

This repository and its release APKs contain **no firmware binaries** (`.hex`/`.bin`) and **no SD card images**.

On first launch, Android opens the system document picker (`ACTION_OPEN_DOCUMENT`) so you can select your own Teensy 4.1 M8 Headless `.hex` or `.bin` file (including `.hex.txt` downloads). The selected file is copied into private app storage and reused on subsequent launches.

> **Recommended firmware:** **`M8_V6_5_2C_HEADLESS.hex` (`v6.5.2C`)** — matches the iOS app and delivers the highest performance and battery headroom (`local_tap=1` + exact firmware hooks, **`5.11x`** median on macOS). Newer releases like `v6.6.5` also run firmware-agnostically (`3.99x` median on macOS).

## Tested M8 Headless Firmware Matrix

Verified without per-version symbol patches across five major Teensy 4.1 Headless eras:

| Firmware | Profile | Status | macOS Speed | Notes |
| --- | --- | --- | --- | --- |
| `v6.6.5` | `generic-rt1062` | Boots & plays (`0` xruns) | `3.99x` median (`4.17x` peak, `99.8%` JIT) | `143.9% – 148.4%` realtime, `0` xruns, `79.2 MiB` PSS on Unihertz Titan 2 (pre-Wave 2 fastmem build) |
| `v6.5.2C` | `6.5.2C` (`local_tap=1`) | **Recommended** (`0` xruns) | **`5.11x` median** (`7.73x` peak) | Matches iOS app; fastest performance, exact local tap & session determinism |
| `v5.0.1` | `generic-rt1062` | Boots & plays (`0` xruns) | `2.95x` (`99.63%` JIT) | UAC1 `1.0 ms` EP5 IN |
| `v4.0.2` | `generic-rt1062` | Boots & plays (`0` xruns) | `2.40x` (`99.17%` JIT) | UAC1 `1.0 ms` EP5 IN |
| `v3.3.3` | `generic-rt1062` | Boots & plays (`0` xruns) | `2.87x` (`99.62%` JIT) | UAC1 `1.0 ms` EP5 IN |
| `v2.7.8` | `generic-rt1062` | Boots & plays (WAVSYNTH probe) | — | Pre-`0xff` identity packet; `LPSPI4->SR` modeled |

**Scope limits:**
- Targets Teensy 4.1 (`i.MX RT1062`) **Headless** firmware releases only. Physical Model:01 and Model:02 hardware firmware builds are not supported.
- M8 song formats migrate forward only; opening a song saved by newer firmware in an older release may ignore or break newer fields.

## Changes Over Upstream

### Android (`arm64-v8a`) Port
- Standalone native APK bundling `libSDL3.so`, `libm8rt.so`, and `libmain.so` (`minSdk 29`, `targetSdk 35`, `-O3 -flto=thin`).
- `48 kHz` low-latency AAudio FastMixer output (`burst 256`).
- Direct file-backed SD card storage (`pread`/`pwrite` + `1 MiB` 16×64 KiB write-through cache) — multi-GB FAT32 `card.img` images (up to 32 GiB) use ~1 MiB of RAM instead of loading the entire card into memory, with instant pause/exit and no multi-GB session dumps.
- Android USB MIDI hot-plug support (`AMidi`).
- Pure-black fullscreen display with dirty-only rendering, single-pass nearest-neighbor scaling (`integer_scaling=1` skips m8c's intermediate `1440×960` `hd_texture` FBO pass), and background checkpoint pause/resume.
- Theme-matched letterbox bars and Android status/navigation bar tinting via `0x8001` (with automatic light/dark system bar icons and a toggle in Settings).
- Native Android **Settings** menu (`Back` / `ESC` / footer `> settings <`): toggle on-screen multi-touch keypad, cycle the 5 keypad skins, toggle theme-matched bars, switch/migrate SD card folder, swap firmware, cold-boot reset, and clean quit.
- Smart keypad default: stays pure fullscreen on physical QWERTY keyboard phones and automatically enables the multi-touch on-screen keypad on touchscreen-only slab phones.

### Native ARM64 Thumb-2 JIT & Scheduler Tuning
- Firmware-agnostic basic-block Thumb-2 → ARM64 JIT with direct block chaining (target PC load moved off the linked hot path), 4 KiB page-straddling 32-bit decode, a block-local VFP register cache, and a shared FPSR sync trampoline.
- 4 GiB `PROT_NONE` sparse guest fastmem arena with self-healing MMIO traps (zero extra physical RAM, automatic compact fallback) and inline DTCM/OCRAM write checks.
- Native ARM64 lowering for `LDREX`/`STREX`/`LDREXB`/`LDREXH`/`STREXB`/`STREXH`/`CLREX`, fixed-point `VCVT`, `DSB`/`DMB`/`ISB`, and `CPSID`/`CPSIE`.
- Zero-hot-overhead cold-stub trampolines for `DWT` (`0xe0001000..0xe0001fff`) and aligned 32-bit `NVIC->ISER/ICER` accesses.
- Dynamic post-boot idle tick quantum (`main_quantum`), ADPF performance hint session, and big-core thread pinning on Android.

### Generic RT1062 / Multi-Version Hardware Modeling
- ARMv7-M `EPSR.IT` clear/restore, `STKALIGN`, and lazy 104-byte FPU exception framing on generic profiles.
- Read-only RT1062 silicon ID and peripheral status registers: `SCB_CPUID` (`0x411fc272`), `OCOTP_CFG0/1`, `OCOTP_MAC0/1` (PJRC OUI `04:E9:E5`), and `LPSPI1..4 SR`.
- Thread-mode-gated generic tick pumping with a 2 CPI startup clock while SAI eDMA is armed prior to first CDC output.
- Adaptive USB Audio EP5 IN isochronous period (`250 µs` for v6.x 44/48-byte packets vs `1.0 ms` for v2–v5 172/180-byte packets) and descriptor-driven `SET_INTERFACE(alt=1)` on UAC1/UAC2 AudioStreaming interfaces.

## Controls (Keyboard Phones / Unihertz Titan 2)

Input assumes a physical QWERTY keyboard (there is no on-screen touch keypad overlay).

| M8 Button | Keys |
| --- | --- |
| D-pad (Up / Left / Down / Right) | `W` / `A` / `S` / `D` |
| OPT | `K` / `I` |
| EDIT | `L` / `O` |
| SHIFT | `LSHIFT` / `V` / `B` (chord-safe 3-key mask) |
| PLAY | `SPACE` / `ENTER` |
| DELETE | `BACKSPACE` |
| RESET | `R` |

## SD Card (`card.img`)

- First boot seeds a **`128 MiB` FAT16** `card.img` (large enough for the M8 Community Starter Pack, bundles, themes, and sample libraries).
- On first launch, Android can grant **All files access** (`MANAGE_EXTERNAL_STORAGE`) so `card.img` lives in a visible folder directly accessible from any on-device file manager with **no PC and no root**:
  - Default: `/sdcard/m8emu/card.img`
  - Or pick any custom local/removable folder during setup via the system folder picker.
- If **All files access** is declined, `card.img` falls back to `/sdcard/Android/data/com.m8emu.app/files/card.img` and remains exposed via **Files** under the **m8emu** provider (`M8DocumentsProvider`).
- Replacing `card.img` externally automatically clears stale session snapshots (`card.img.session*`) on next launch so the new card loads cleanly.
- Upgrading from `v0.4.0-android.1` or `v0.4.0-android.2` automatically migrates existing `card.img` and `card.img.settings.nor` data into the chosen folder on first launch.

## Install

Grab the signed firmware-free `arm64-v8a` APK from [Releases](https://github.com/nowaymannee/m8emu/releases/tag/v0.4.0-android.7).

If upgrading from a debug-signed build, back up `card.img` and uninstall the debug APK first (different signing key).

## Build

### Android (`arm64-v8a`)
```bash
cd hosts/android
JAVA_HOME=/path/to/jdk17 ANDROID_HOME=/path/to/android-sdk ANDROID_NDK_HOME=/path/to/ndk/27.2.12479018 ./gradlew assembleRelease
```

### macOS Runtime-Only CLI
```bash
cmake --preset macos-runtime
cmake --build build/macos-runtime
ctest --test-dir build/macos-runtime --output-on-failure
```
