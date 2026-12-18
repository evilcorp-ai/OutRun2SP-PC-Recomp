# OutRun 2 SP SDX — Windows 10 & 11 Native PC Recomp

A native Windows 10 & Windows 11 (x86-64) static recompilation port of **OutRun 2 SP SDX** (Sega Lindbergh Yellow, rev `1.003`, 2006-08-31).

> **Legal Notice:** No copyrighted game binaries, textures, audio, or shaders are included in this repository. You must provide your own copy of OutRun 2 SP SDX (`or2g/disk0/Jennifer/Jennifer` and its data directories).

## Features

- **Full Static x86-32 → C11 Recompilation:** All `7,543` functions (`371,541+` instructions) lifted into native Win64 code with zero emulation interpreter overhead.
- **Hardware OpenGL Shader Pipeline, Smart Ultrawide Aspect & High-DPI / Hybrid GPU Support:** Direct WGL hardware execution of `GL_NV_vertex_program2` + `GL_NV_fragment_program2` / `GL_ARB_fragment_program`, VBO/FBO support, embedded Windows 10/11 **Per-Monitor V2 High-DPI** awareness, automatic discrete GPU routing (`NvOptimusEnablement` / `AmdPowerXpressRequestHighPerformance`), smart aspect-ratio scaling (`aspect = auto | fit | stretch` — full-bleed on `16:10`–`16:9` and clean `5:3` pillarboxing on `21:9` / `32:9` sim-rig ultrawides & `4:3`), borderless fullscreen (`F11` / `Alt+Enter`), and 60 FPS VSync.
- **48 kHz Real-Time Stereo Audio:** Zero-allocation WinMM `waveOut` PCM mixer bridging `SEGAAPI_*` and CRI ADX (`lbrna`) audio streams with automatic USB/Bluetooth audio output hot-plug recovery.
- **Controls & Persistence:** Keyboard + plug-and-play Windows 11 **Xbox Bluetooth / Wireless / Wired** controller support (all 4 XInput slots with hot-plug/wake-from-sleep reconnect, direct analog steering & triggers, optional rumble, plus WinMM HID gamepad fallback), Free Play mode, and persistent EEPROM saves (`resources/saves/eeprom.bin`).

## Controls

To use an **Xbox Bluetooth controller**, pair it in **Windows 11 Settings → Bluetooth & devices → Add device**, then launch the game (or power the controller on any time while running — it connects automatically on any slot 1–4 and shows `[Xbox Pad #N]` in the title bar).

| Action | Keyboard | Xbox Controller |
|---|---|---|
| Steer Left / Right | `A` / `D` or `←` / `→` | Left Stick (analog) / D-Pad |
| Accelerate | `W` or `↑` | `RT` (analog) or `A` |
| Brake | `S` or `↓` | `LT` (analog) or `B` / `X` |
| Shift Down / Up | `Q` / `E` (or `1`–`4`) | `LB` / `RB` |
| Start / Confirm | `Enter` or `Space` | `Start` (`Menu`) |
| View Change | `V` | `Y` |
| Insert Coin | `5` or `C` | `Back` (`View`) |
| Service / Test | `6` / `F2` | — |
| Fullscreen / Quit | `F11` (or `Alt+Enter`) / `Esc` | — |

Customize stick `deadzone` (`0.15` default) or disable vibration (`rumble = false` or `--no-rumble`) in [outrun2sp.toml](outrun2sp.toml).

### Thrustmaster Steering Wheels & Pedals (PC & Xbox)

Full plug-and-play **DirectInput 8 + Force Feedback** and **Xbox XInput Wheel** support is built in for PC and Xbox Thrustmaster hardware:

- **Wheels (PC & Xbox):** TMX, TX Racing Wheel, TS-XW Racer, T128 (PC/Xbox), T248 (PC/Xbox), T150, T300RS / GT, T500RS, TS-PC Racer, T-GT / T-GT II, T818, T80, and Ferrari 458 Spider Racing Wheel (both XInput wheel mode and PC HID/DirectInput).
- **Pedals:** Wheel-connected RJ12 pedal sets (T2PA, T3PA, T3PM, T-LCM) with automatic separate/combined and polarity auto-calibration, plus **standalone USB pedals** (T-LCM via USB and T-RJ12 USB Adapter).
- **Shifters & Force Feedback:** Left/Right wheel paddles (`Shift Down`/`Shift Up`), optional **TH8A / TH8S** USB H-shifter (gears 1–4), and **DirectInput Force Feedback** (speed-scaled self-centering spring + lateral cornering/braking resistance; auto-center is restored cleanly on exit).
- **Tuning (`outrun2sp.toml`):** Adjust `wheel_deadzone` (`0.01`), `wheel_sensitivity` (`1.0`, increase e.g. to `2.0`–`3.0` on 900°/1080° wheels for 270° arcade lock), `wheel_ffb` / `wheel_ffb_strength`, or override `wheel_gas_axis`, `wheel_brake_axis`, `wheel_invert_gas`, `wheel_invert_brake`, and `wheel_combined_pedals`.

## Quick Start (Windows 10 & Windows 11)

1. Import your game files:
   ```bat
   "Import Game.bat" "C:\Path\To\OutRun 2 SP SDX"
   ```
2. Build `outrun2sp.exe` and `test_recomp_runtime.exe`:
   ```bat
   "Build PC Port.bat"
   ```
3. Play!
   ```bat
   "Play OutRun 2 SP.bat"
   ```
   Edit [outrun2sp.toml](outrun2sp.toml) (or pass `--width 1920 --height 1080 --fullscreen --bloom 0.30`) to customize resolution, VSync, sun bloom intensity, volume, or Free Play.

See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) for technical architecture details.
