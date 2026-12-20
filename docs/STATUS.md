# Status — Shadow the Hedgehog (`GUPE8P`)

Current bring-up and platform verification status for **Shadow the Hedgehog** (USA, `GUPE8P`).

## Intake & Boilerplate

- **Disc verified:** `GUPE8P` (`main.dol` `5,768,800` bytes, SHA-256 `c4ab471c654fea354658477a11601274b9de259fa4820eb56bd677a53cdd5d0f`, `0` REL modules, `0` unknown PowerPC opcodes).
- **Disc import (`scripts/shadowdisc.py`):** Supports `.iso`, `.gcm`, `.rvz`, `.wia`, and `.7z`/`.zip` archives containing any of those formats, writing only to `../work/disc/`.
- **Host & Launchers:** Linux x86-64 (`shadow-gc` + GTK 3 launcher), Windows 11 x64 (`shadow-gc.exe` + Tk launcher + `package_windows.ps1`), Android arm64 (`org.nimbusrecomp.shadow` `shadow.apk` + `android/make_core.sh`), and cross-platform UDP LAN lockstep (`host/gc_lan.cpp`) wired and source-gated (`gate: PASS`).

## Platform Matrix

| Platform | Build | Gameplay Verification | Notes |
| --- | --- | --- | --- |
| Linux x86-64 | Host & lift profile wired | Bring-up in progress | Direct GX (`NIMBUS_GX_NO_FIFO`), Eye of Providence `0.1.7` |
| Windows 11 x64 | `make_core.py` & `package_windows.ps1` wired | Pending Linux bring-up handoff | LLVM-MinGW `20261215`, Eye of Providence `0.1.7` |
| Android arm64 | `android/make_core.sh` & `android/build.sh` wired | Pending Linux bring-up handoff | NDK r29 `arm64-v8a`, Eye of Providence `0.1.8` |
| Cross-Platform LAN | `host/gc_lan.cpp` (`SHWL` protocol) wired | Pending 2P Battle Mode verification | Periodic guest-RAM hash verification |
