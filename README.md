<div align="center">

# Shadow the Hedgehog

**Native static recompilation of *Shadow the Hedgehog* (GameCube, USA · `GUPE8P`)**

[![License: GPL-3.0-only](https://img.shields.io/badge/license-GPL--3.0--only-blue.svg)](LICENSE)
[![Platform](https://img.shields.io/badge/platform-Linux%20x86--64%20%7C%20Windows%2011%20x64%20%7C%20Android%20arm64-2f81f7.svg)](#supported-platforms)
[![Host: Kami-No-Shinden](https://img.shields.io/badge/host-Kami--No--Shinden%20dc3b262-8957e5.svg)](https://github.com/thebabyhippo303/Kami-No-Shinden)
[![Lifter: Nimbus Lifter](https://img.shields.io/badge/lifter-Nimbus%20Lifter%2070c9e2c-d29922.svg)](https://github.com/thebabyhippo303/Nimbus-Lifter)
[![Renderer: Eye of Providence](https://img.shields.io/badge/renderer-Eye%20of%20Providence%200.1.7%20%2F%200.1.8-0e8a16.svg)](https://github.com/thebabyhippo303/eye-of-providence)
[![Direct GX](https://img.shields.io/badge/Direct%20GX-0%20FIFO%20bytes-brightgreen.svg)](#architecture)

<br>

<img src="docs/screenshots/westopolis.jpg" alt="Shadow the Hedgehog running natively in Westopolis on Linux x86-64 at 59.7 FPS (2x 1280x960)" width="780">

*Westopolis running natively through **Eye of Providence 0.1.7** (Direct GX, `0` FIFO bytes) at **59.7 FPS / 100% speed** (`2x`, `1280×960`).*

</div>

---

No game code, disc image, executable, or game assets are distributed in this repository. Supply your own legally obtained USA GameCube disc (`.iso`, `.gcm`, `.rvz`, `.wia`, or `.7z`/`.zip` archive). Everything generated from your disc lives outside the repo in `../work/`.

## Screenshots

### Linux x86-64 (`kami-gc` · Eye of Providence `0.1.7`)

| Launcher (GTK 3) | Title Screen | Westopolis (2× `1280×960`) |
| :---: | :---: | :---: |
| <img src="docs/screenshots/launcher.jpg" alt="Linux GTK 3 launcher with all 4 setup checks green" width="280"> | <img src="docs/screenshots/title.jpg" alt="Title screen on Linux at 59.6 FPS" width="280"> | <img src="docs/screenshots/westopolis.jpg" alt="Westopolis gameplay on Linux at 59.7 FPS" width="280"> |
| All 4 setup checks ready (`GUPE8P`, EoP `0.1.7`, host, lifted core) | `59.6 FPS` · `16.8 ms` · `100%` speed · `212%` max headroom | `59.7 FPS` · `16.7 ms` · `100%` speed · `139%` max headroom |

### Windows 11 x64 (`kami-gc.exe` · Eye of Providence `0.1.7` · RTX 5070)

| Launcher (Tk) | Title Screen | Westopolis Gameplay | Sonic Cutscene |
| :---: | :---: | :---: | :---: |
| <img src="docs/screenshots/windows-launcher.png" alt="Windows 11 Tk launcher with all 4 setup checks green" width="220"> | <img src="docs/screenshots/windows-title.png" alt="Title screen on Windows 11 at 59.8 FPS" width="220"> | <img src="docs/screenshots/windows-westopolis.png" alt="Westopolis gameplay on Windows 11 at 60.2 FPS" width="220"> | <img src="docs/screenshots/windows-sonic.png" alt="Sonic cutscene in Westopolis on Windows 11 at 60.9 FPS" width="220"> |
| `PLAY.cmd` / Tk launcher, `GUPE8P.dll` ready | `59.8 FPS` · `100%` speed · `199%` max headroom | `60.2 FPS` · `100%` speed · `138%` max headroom | `60.9 FPS` · `100%` speed · `127%` max headroom |

### Cross-Platform `KMGL` LAN Lockstep (`Linux x86-64` ↔ `Windows 11 x64`)

| `1P` Host — Linux x86-64 (`GUPE8P.so`) | `2P` Joiner — Windows 11 x64 (`GUPE8P.dll`) |
| :---: | :---: |
| <img src="docs/screenshots/linux-lan-2p-select.jpg" alt="Linux x86-64 P1 host in 2P Battle Mode character select over KMGL LAN lockstep" width="380"> | <img src="docs/screenshots/windows-lan-2p-select.png" alt="Windows 11 x64 P2 joiner in 2P Battle Mode character select over KMGL LAN lockstep" width="380"> |
| `59.9 FPS` · `524%` max · `19% CPU` · `Ping 18 ms (p95 38) delay 3 direct` | `59.7 FPS` · `267%` max · `39% CPU` · `Ping 17 ms (p95 18) delay 3 direct` |

*Paired on `Kami-No-Shinden 3a2ebd5` (Slot A save synced over UDP, `1P` Red Shadow vs. `2P` Yellow Android Shadow → stage select → Battle Arena): **<code>360/360</code> consecutive 24 MiB guest-RAM hash checks matched** (`22,013` / `22,009` fields, `367.25 s` / `367.19 s`, `5,020,532` / `5,020,206` typed Direct GX draws, `0` FIFO bytes, `0` desyncs, clean disconnect).*

<p align="center">
  <img src="docs/screenshots/linux-2p-battle-arena.jpg" alt="Shadow the Hedgehog 2P split-screen Battle Arena fixed on Eye of Providence main 6bd56c0" width="520"><br>
  <em>2P Battle Arena on <strong>Eye of Providence <code>main</code> (<code>6bd56c0</code>)</strong> — ahead of released <code>0.1.7</code> / <code>0.1.8</code>. Both <code>1P</code> Red Shadow (left) and <code>2P</code> Yellow Android Shadow (right) render cleanly with full lighting and bloom (<code>1,054,535</code> typed draws, <code>0</code> FIFO bytes, <code>0</code> mid-game shaders/pipelines).</em>
</p>

> **Current status notes:**
> - **2P split-screen Battle Arena fix (`EoP 6bd56c0`, ahead of `0.1.7` / `0.1.8`):** Fixed upstream via general GameCube GX tiled sub-copy compositing into shared-stride parent textures (`69/69` EoP tests pass). Packaged `0.1.7` / `0.1.8` releases still show P2 right-half noise until the next Eye of Providence release tag.
> - **Direct Host IPv4 (`7ca25e2` / `993656d`):** GTK 3, Tk, and Android launchers include an optional direct Host IPv4 field (blank = UDP auto-discovery; IP = direct `--lan-join <ip>` bypassing Windows Defender Firewall blocks on UDP `52371` broadcasts) plus a same-core warning.
> - **Android arm64 RP5 B2 (`-O3` + `psfast` + cold-section split, checked memory):** Westopolis 3D gameplay jumped **`30.5 FPS` / `52%` speed → `45.9–51.2 FPS` / `77–91%` speed (`+50%` to `+75%`)**; out-of-line runtime helpers dropped `31.3%` (FMV) / `5.49%` (stage) → `1.57%`.

> *Overlay readings above are from live functional verification sessions (not formal uncapped/paced benchmark passes). The Windows run booted from `shadow-windows-x86_64.zip` (`Shadow 39b5ecc` + `Kami-No-Shinden 66b5faa` + `GUPE8P.dll` compiled at `-O2` with `llvm-mingw-20261215`), created Slot A save `GUPE8P-A.raw` (`2,097,152` B), and exited cleanly after `15,413` fields (`1,435,888` typed Direct GX draws, `0` FIFO bytes, `0` loud stops).*

---

## Supported Platforms

| Platform | Shared Host | Core | Renderer | Verified | Not Yet Verified |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **Linux x86-64** | `build/kami-gc` | `../work/GUPE8P/ppc/native/GUPE8P.so` | EoP `0.1.7` (`libsagas_live_graphics.so`) | 1P Story + Menu (`60.1 FPS` / `605%` max); `-O3`+`psfast` Westopolis (`80% → 52% CPU`, `124% → 192%` max, FMVs `58% → 100%` speed, `33,616` fields, `0` FIFO bytes); `KMGL` LAN (`360/360` hashes) | Next EoP release tag (`6bd56c0` fix verified on `main`); formal perf pass |
| **Windows 11 x64** | `app\bin\kami-gc.exe` | `work\GUPE8P\core\GUPE8P.dll` | EoP `0.1.7` (`libsagas_live_graphics.dll`) | A (`-O2`): Slot A save, Westopolis + Sonic (`15,413` fields), `KMGL` LAN (`360/360` hashes); B2 (`04e9eb6`/`8694df3`, `-O3`+`psfast`+checked mem): `4/4` checks, 2nd-boot save reload, `F5`/`F7` v2 TMEM state (`field 4203`), `5,367` fields, `0` FIFO bytes | Westopolis on B2, Local 2P, next EoP release tag (`6bd56c0` fix) |
| **Android arm64** | `shadow.apk` (`org.nimbusrecomp.shadow`) | `GUPE8P.so` (`arm64-v8a`) | EoP `0.1.8` (`libsagas_live_graphics.so`) | Initial 508-unit build reached Westopolis on a Retroid Pocket 5. The original core was CPU-bound in gameplay. | Fresh checked-memory build, local 2P and LAN |

## Verified Disc Input & Lift Profile

New builds use `-O3`, paired-single inlining and checked memory accesses.
Existing `-O2` cores are also accepted. On ELF targets the builder separates
cold fallback code. Set `SHADOW_PSFAST=0` or `SHADOW_SPLIT_COLD=0` to disable a
pass. Linux and Android can opt into experimental arena memory with
`SHADOW_FASTMEM=1`. In handheld testing, frequent memory-mapped device
accesses made this path slower. Windows uses checked memory because the
fixed arena overlaps a reserved address range.

| Field | Value |
| :--- | :--- |
| **Game / Region / ID** | *Shadow the Hedgehog* (USA) · `GUPE8P` |
| **`main.dol` size / SHA-256** | `5,768,800` B · `c4ab471c654fea354658477a11601274b9de259fa4820eb56bd677a53cdd5d0f` |
| **REL modules** | None (`main.dol` only) |
| **Lifted core** | `34,454` guest functions · `508` compilation units · `0` unknown opcodes |
| **Direct GX profile** | `305` sites (`1` `gxbegin-lift`, `131` scope, `125` gpbatch, `48` gpbatch-cont) · `108` static records |
| **Idle loop hook** | `0x80377AB4:23288` (`lift/GUPE8P/idle.txt`, `SelectThread` latch) |
| **AX DSP microcode** | Apr 2004 (`fnv 7708bdfa41638a48`), accepted by fingerprint |

## Quick Start

### Before a LAN game

Use the same disc image and build the cores from the same source revision
with the same optimization and memory settings. Windows, Linux and Android
can use their own native file formats. A mismatched build stops before the
host transfers the session card. If an older core has no build ID, rerun
setup on desktop or rebuild and reselect the Android core. A manually
supplied core takes precedence over a generated one.

Leave the host address blank for discovery, or enter the host’s IPv4 address
to join directly. On desktop, set `KAMI_LAN_NAME` before opening the launcher
to show a nickname in place of the system hostname.

### Linux x86-64

```bash
scripts/setup.sh "/path/to/Shadow the Hedgehog (USA).rvz"
scripts/launcher.sh
```

`scripts/shadowdisc.py` imports `.iso`, `.gcm`, `.rvz`, `.wia`, and `.7z`/`.zip` archives into `../work/disc/` without writing game data inside the repository.

### Windows 11 x64

From an extracted `shadow-windows-x86_64.zip` package (or a checkout after `powershell -ExecutionPolicy Bypass -File scripts\setup.ps1`):

1. Double-click `PLAY.cmd` (or `app\scripts\launcher.cmd`). Requires Python 3 with Tcl/Tk.
2. Click **Choose disc…** and select your USA *Shadow the Hedgehog* `.iso`, `.gcm`, `.rvz`, `.wia`, or `.zip`/`.7z`.
3. Click **Set up…** to lift and compile `GUPE8P.dll` locally with pinned **Nimbus Lifter `70c9e2c`** and **LLVM-MinGW `20261215`** (or place a core you built in `work\GUPE8P\core\GUPE8P.dll`).
4. Click **PLAY**, **LOCAL 2 PLAYERS**, **HOST ON LAN**, or **JOIN ON LAN**.

> Cross-building the Windows archive on Linux: `scripts/package_windows.sh` outputs `../work/windows/shadow-windows-x86_64.zip` with prebuilt `kami-gc.exe`, verified `Kami-No-Shinden` GPL-3.0 source, and SHA-256-checked Eye of Providence `0.1.7`.

### Android arm64

```bash
ANDROID_NDK=/path/to/android-ndk-r29 android/make_core.sh "/path/to/GUPE8P.iso"
ANDROID_NDK=/path/to/android-ndk-r29 ANDROID_BUILD_TOOLS=/path/to/build-tools/35.0.0 \
  ANDROID_JAR=/path/to/platforms/android-35/android.jar JAVA_HOME=/path/to/jdk-17 android/build.sh
```

Copy `../work/GUPE8P/android-core/GUPE8P.so` and your disc image to the device, install `../work/android/shadow.apk`, select disc and core once in the launcher, and press **PLAY**.

## Controls

| Keyboard | GameCube / Host |
| :--- | :--- |
| Arrow keys | Control stick |
| `X` / `Z` | `A` / `B` |
| `C` / `S` / `D` | `X` / `Y` / `Z` |
| `Q` / `W` | `L` / `R` |
| `I` / `J` / `K` / `L` | C-stick |
| `T` / `F` / `G` / `H` | D-pad |
| `Return` | Start |
| `F1` / `Escape` | Eye of Providence in-game menu (video, audio, controls, saves) |
| `Back + Start` (controller) | Eye of Providence in-game menu on controllers / Steam Deck |
| `F3` / `F11` | Performance overlay / Full screen |

## Architecture

- **Shared GameCube host (`Kami-No-Shinden`):** Fetched at pinned `KAMI_COMMIT` (`dc3b262`) via `scripts/kami.py` (`KAMI_HOST_DIR` overrides for local dev). Zero duplicated `host/` or `third_party/` code lives in this repository.
- **Zero emulation / zero GX FIFO parsing (`NIMBUS_GX_NO_FIFO`):** PowerPC code is statically lifted to portable C by [Nimbus Lifter](https://github.com/thebabyhippo303/Nimbus-Lifter) (`70c9e2c`), submitting typed `NimbusGxCmd` records directly to [Eye of Providence](https://github.com/thebabyhippo303/eye-of-providence).
- **Deterministic UDP LAN lockstep (`KMGL`):** Cross-platform 2-player input lockstep across Linux, Windows, and Android with memory-card sync and periodic 24 MiB guest-RAM hash checks. **Both players must run the same disc and matching core build.** `Kami-No-Shinden dc3b262` embeds a cross-platform per-image source-and-recipe ID (ignoring OS packaging, cold-section placement, and line endings) checked alongside guest function ranges and hashes before card transfer, and launchers reject unmarked cores for LAN.
- **Checked-memory default (`04e9eb6`):** Builders default to `-O3` + `scripts/psfast.py` paired-single register-local inlining (`1,172` functions / `6,281` sites) with checked memory enabled (`SHADOW_FASTMEM=0`): Android ART `libsigchain` intercepts `SIGSEGV` faults, and Windows 11 maps `KUSER_SHARED_DATA` at `0x7ffe0000` (blocking the `0x40000000` 4 GiB reservation). Both `-O2` and `-O3` cores are accepted by the launcher.
- **Cold save-state TMEM (`8694df3`):** `F5`/`F7` v2 states preserve preloaded texture memory across cold restarts.
- **Status & Verification Log:** See [`docs/STATUS.md`](docs/STATUS.md).

## Source Gate

```bash
scripts/gate.sh
```

## License

GNU General Public License v3.0 only (`GPL-3.0-only`). See [`LICENSE`](LICENSE) and [`PROVENANCE.md`](PROVENANCE.md).
