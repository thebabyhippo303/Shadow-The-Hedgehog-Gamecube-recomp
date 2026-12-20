# Status — Shadow the Hedgehog (`GUPE8P`)

Current bring-up and platform verification status for **Shadow the Hedgehog** (USA, `GUPE8P`).

## Intake & Boilerplate

- **Disc verified:** `GUPE8P` (`main.dol` `5,768,800` bytes, SHA-256 `c4ab471c654fea354658477a11601274b9de259fa4820eb56bd677a53cdd5d0f`, `0` REL modules, `0` unknown PowerPC opcodes).
- **Disc import (`scripts/shadowdisc.py`):** Supports `.iso`, `.gcm`, `.rvz`, `.wia`, and `.7z`/`.zip` archives containing any of those formats, writing only to `../work/disc/`.
- **Host & Launchers:** Linux x86-64 (`shadow-gc` + GTK 3 launcher), Windows 11 x64 (`shadow-gc.exe` + Tk launcher + `package_windows.ps1`), Android arm64 (`org.nimbusrecomp.shadow` `shadow.apk` + `android/make_core.sh`), and cross-platform UDP LAN lockstep (`host/gc_lan.cpp`) wired and source-gated (`gate: PASS`).

## Linux Bring-Up (Public Nimbus Lifter `70c9e2c`)

- **Lift profile (`lift/GUPE8P/`):** `dgx.json` (`gx_lib: ["80392828", "80399E4C"]`, `GXBegin: "80395B28"`,
  `GXBegin_sth: "80395BD4"`, `gxdata: [2, 4104]`, `GXBegin_count_reg: 30`, `0` nested `GXBegin` helpers),
  `lift-profile.json` (`11` Dolphin OS `OSInterrupt`/`OSThread` yield points, `0` `known_stops`), and
  `idle.txt` (`0x80377AB4:23288`, `SelectThread` idle loop: `lwz r0, 23288(r13); cmplwi r0, 0; beq 0x80377AB4`).
- **Compiled core (`GUPE8P.so`, `-O2`):** `34,454` guest functions, `508` compilation units, `305` Direct GX sites
  (`1` `gxbegin-lift`, `131` scope, `125` gpbatch, `48` gpbatch-cont), `108` static records, `18,897` thunks,
  `312 MiB` (`GUPE8P.so` SHA-256 `902cd816…2069`).
- **First boot (`scripts/run.sh` + Eye of Providence `0.1.7`, Linux x86-64):** Zero loud stops on first run.
  Dolphin SDK EXI/SI/OS/DVD/VI/GX/PAD/AR/ARQ/AI/AX/DSP/CARD initialized cleanly; April 2004 AX DSP microcode
  (`fnv 7708bdfa41638a48`) accepted by fingerprint (`AX SDLIB: allocated (921600)`). Created Game Data on
  Memory Card Slot A (`"Game Data has been created."`), played past SEGA/intro/opening cutscenes into **Westopolis**
  at **59.7–59.9 FPS** (`1280x960`, `139–164%` max headroom), ran and jumped down the highway collecting 15 rings,
  opened the in-game mission/pause menu, and quit cleanly from the Eye of Providence menu (`69,888` fields / `1,165.97`
  guest seconds, `8,947,634` typed Direct GX draws, `0` FIFO bytes, `0` loud stops).

## Platform Matrix

| Platform | Build | Gameplay Verification | Notes |
| --- | --- | --- | --- |
| Linux x86-64 | Host & lift profile verified (`34,454` funcs) | First boot Westopolis 60 FPS verified (`0` FIFO bytes); launcher & Local 2P proof next | Direct GX (`NIMBUS_GX_NO_FIFO`), Eye of Providence `0.1.7`, `--idle 0x80377AB4:23288` |
| Windows 11 x64 | `make_core.py` & `package_windows.ps1` wired | Ready for fan-out from verified `GUPE8P` source | LLVM-MinGW `20261215`, Eye of Providence `0.1.7` |
| Android arm64 | `android/make_core.sh` & `android/build.sh` wired | Cross-compile in progress from verified `GUPE8P` source | NDK r29 `arm64-v8a`, Eye of Providence `0.1.8` |
| Cross-Platform LAN | `host/gc_lan.cpp` (`SHWL` protocol) wired | Pending 2P Battle Mode verification | Periodic guest-RAM hash verification |
