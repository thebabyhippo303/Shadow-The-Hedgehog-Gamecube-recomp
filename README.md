# Shadow the Hedgehog — Static Recompilation (`GUPE8P`)

GPL-3.0 standalone native GameCube static recompilation of **Shadow the Hedgehog** (USA, `GUPE8P`) built on the public [Nimbus Lifter](https://github.com/thebabyhippo303/Nimbus-Lifter) (`70c9e2c`) and the required [Eye of Providence](https://github.com/thebabyhippo303/eye-of-providence) Vulkan Direct GX renderer (`0.1.7` desktop / `0.1.8` Android).

No game code, disc image, executable, or game assets are distributed in this repository. You supply your own legally obtained USA GameCube disc (`.iso`, `.gcm`, `.rvz`, `.wia`, or `.7z`/`.zip` archive).

## Supported Platforms

| Platform | Host | Core | Renderer | Multiplayer |
| --- | --- | --- | --- | --- |
| **Linux x86-64** | `build/shadow-gc` | `../work/GUPE8P/ppc/native/GUPE8P.so` | Eye of Providence `0.1.7` (`libsagas_live_graphics.so`) | Local 2P + UDP LAN Lockstep |
| **Windows 11 x64** | `bin\shadow-gc.exe` / `build\shadow-gc.exe` | `..\work\GUPE8P\ppc\native\GUPE8P.dll` | Eye of Providence `0.1.7` (`libsagas_live_graphics.dll`) | Local 2P + Cross-Platform UDP LAN Lockstep |
| **Android arm64** | `shadow.apk` (`org.nimbusrecomp.shadow`) | `GUPE8P.so` (`arm64-v8a`) | Eye of Providence `0.1.8` (`libsagas_live_graphics.so`) | Local 2P + Cross-Platform UDP LAN Lockstep |

## Verified Disc Input

| Game | ID | `main.dol` SHA-256 | REL Modules |
| --- | --- | --- | --- |
| Shadow the Hedgehog (USA) | `GUPE8P` | `c4ab471c654fea354658477a11601274b9de259fa4820eb56bd677a53cdd5d0f` | None (`main.dol` only) |

## Quick Start (Linux x86-64)

```bash
scripts/setup.sh "/path/to/Shadow the Hedgehog (USA).rvz"
scripts/launcher.sh
```

`scripts/shadowdisc.py` imports `.iso`, `.gcm`, `.rvz`, `.wia`, and `.7z`/`.zip` archives directly into `../work/disc/` without writing any game data into the repository.

## Quick Start (Windows 11 x64)

From an extracted `shadow-windows-x86_64.zip` release package (or a git checkout after `powershell -ExecutionPolicy Bypass -File scripts\setup.ps1`):

1. Double-click `PLAY.cmd` (or `scripts\launcher.cmd`).
2. Click **Choose disc…** and select your USA Shadow the Hedgehog `.iso`, `.rvz`, or `.zip`/`.7z`.
3. Click **Set up…** to lift and compile `GUPE8P.dll` locally with the pinned Nimbus Lifter (`70c9e2c`) and LLVM-MinGW `20261215`.
4. Click **PLAY**, **LOCAL 2 PLAYERS**, **HOST ON LAN**, or **JOIN ON LAN**.

## Quick Start (Android arm64)

```bash
ANDROID_NDK=/path/to/android-ndk-r29 android/make_core.sh "/path/to/GUPE8P.iso"
ANDROID_NDK=/path/to/android-ndk-r29 ANDROID_BUILD_TOOLS=/path/to/build-tools/35.0.0 \
  ANDROID_JAR=/path/to/platforms/android-35/android.jar JAVA_HOME=/path/to/jdk-17 android/build.sh
```

Copy `../work/GUPE8P/android-core/GUPE8P.so` and your `.iso` onto the Android device, install `../work/android/shadow.apk`, choose the disc and core once in the launcher, and press **PLAY**.

## Architecture

- **Zero runtime emulation / zero GX FIFO parsing (`NIMBUS_GX_NO_FIFO`):** PowerPC code is statically lifted to portable C by `Nimbus Lifter` (`70c9e2c`), and gather-pipe sites submit typed `NimbusGxCmd` records directly into `Eye of Providence`.
- **Cross-platform LAN lockstep (`host/gc_lan.cpp`):** Deterministic 2-player UDP input lockstep across Linux, Windows, and Android with memory-card session sync and periodic guest-RAM hash verification.
- **Controller & Steam Deck UX:** `Back + Start` chord and configurable single-button `Controller menu` selector open the in-game Eye of Providence overlay on any controller.

## Source Gate

```bash
scripts/gate.sh
```

## License

GPL-3.0-only. See [`LICENSE`](LICENSE) and [`PROVENANCE.md`](PROVENANCE.md).
