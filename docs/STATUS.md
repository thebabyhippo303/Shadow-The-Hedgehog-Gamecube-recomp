# Status — Shadow the Hedgehog (`GUPE8P`)

Current bring-up and platform verification status for **Shadow the Hedgehog** (USA, `GUPE8P`).

## Intake & Shared Host Migration

- **Disc verified:** `GUPE8P` (`main.dol` `5,768,800` bytes, SHA-256 `c4ab471c654fea354658477a11601274b9de259fa4820eb56bd677a53cdd5d0f`, `0` REL modules, `0` unknown PowerPC opcodes).
- **Disc import (`scripts/shadowdisc.py`):** Supports `.iso`, `.gcm`, `.rvz`, `.wia`, and `.7z`/`.zip` archives containing any of those formats, writing only to `../work/disc/`.
- **Shared host (`Kami-No-Shinden` via `scripts/kami.py`):** Zero duplicated `host/` or `third_party/hashi/` code in this repository. Desktop Linux (`build/kami-gc`), Windows 11 x64 (`app/bin/kami-gc.exe`), and Android arm64 (`org.nimbusrecomp.shadow` `shadow.apk`) all build from the pinned GPL-3.0 [Kami-No-Shinden](https://github.com/thebabyhippo303/Kami-No-Shinden) host (`66909d0`, verified SHA-256 tree hash, `hashi_gc_dev` + `disc_table` contract tests passing, `gate: PASS`).

## Lift Profile & Bring-Up (Public Nimbus Lifter `70c9e2c`)

- **Lift profile (`lift/GUPE8P/`):** `dgx.json` (`gx_lib: ["80392828", "80399E4C"]`, `GXBegin: "80395B28"`,
  `GXBegin_sth: "80395BD4"`, `gxdata: [2, 4104]`, `GXBegin_count_reg: 30`, `0` nested `GXBegin` helpers),
  `lift-profile.json` (`11` Dolphin OS `OSInterrupt`/`OSThread` yield points, `0` `known_stops`), and
  `idle.txt` (`0x80377AB4:23288`, `SelectThread` idle loop: `lwz r0, 23288(r13); cmplwi r0, 0; beq 0x80377AB4`).
- **Compiled baseline cores (`-O2`):** `34,454` guest functions, `508` compilation units, `305` Direct GX sites
  (`1` `gxbegin-lift`, `131` scope, `125` gpbatch, `48` gpbatch-cont), `108` static records, `18,897` thunks.
  - Linux `GUPE8P.so` (`312 MiB`, SHA-256 `902cd816…2069`)
  - Windows `GUPE8P.dll` (`305,347,072` B, `53,523` PE exports, SHA-256 `8516334e…8e5e`)
  - Android arm64 `GUPE8P.so` (`arm64-v8a`, PLT relocations reduced `37,884 → 13`, `0` lifted jump slots)
- **Linux x86-64 (`kami-gc` + Eye of Providence `0.1.7`):**
  - First boot + GTK 3 launcher proof: zero loud stops, Apr 2004 AX DSP microcode (`fnv 7708bdfa41638a48`) accepted,
    Slot A save (`GUPE8P-A.raw`) created and auto-reloaded across cold restarts, **Westopolis** at **59.4–59.9 FPS**
    (`1280x960`), `0` FIFO bytes, clean menu Quit.
  - Shared `Kami-No-Shinden` (`3a2ebd5`, latched `SelectThread` idle skip): Main Menu rose from `378%` → **`605%` max headroom** (`17%` CPU, `60.1 FPS`, `1280x960`), `5,121,722` typed Direct GX draws, `0` FIFO bytes, `0` loud stops.
- **Windows 11 x64 (`shadow-windows-x86_64.zip`, `kami-gc.exe` + Eye of Providence `0.1.7`):**
  - Tk launcher (`4/4` checks green), created Slot A save (`2,097,152` B), reached Westopolis + Sonic scene at **60.2–60.9 FPS** (`1280x960`), clean exit (`15,413` fields, `1,435,888` typed Direct GX draws, `0` FIFO bytes, `0` loud stops).
- **Cross-Platform `KMGL` LAN Lockstep (Linux x86-64 `GUPE8P.so` P1 ↔ Windows 11 x64 `GUPE8P.dll` P2):**
  - Synced Linux Slot A memory card (`2,048` KiB) over UDP, paired at 3-field input delay (`Ping 17–21 ms` direct), navigated 2P Battle Mode character select → stage select → Battle Arena with both P1 and P2 inputs in lockstep.
  - **360/360 consecutive 24 MiB guest-RAM hash checks matched** across `22,013` / `22,009` fields (`367.25 s` / `367.19 s`, `5,020,532` / `5,020,206` typed Direct GX draws, `0` FIFO bytes, `0` desyncs, `0` loud stops, clean disconnect).

## Known Open Issues

- **2P split-screen Battle Arena right half (Eye of Providence `0.1.7`):** Reproduced identically on Linux and Windows 11. P1's left half, HUD/timer, controls, and lockstep work cleanly, while P2's right half displays static guest-RAM noise behind P2's HUD. Traced to Shadow's EFB-to-texture copies (`00d49940` / `00c1d900`) being sampled at a `+0x1400` sub-offset (`00d4ad40` / `00c1ed00`), which misses Eye of Providence `0.1.7`'s exact-address `g_efbCopyTextures` lookup.
- **Windows LAN broadcast discovery:** Windows Defender Firewall drops unsolicited inbound UDP `52371` `BEACON` broadcasts by default; direct unicast `--lan-join <host-ip>` connects immediately.

## Platform Matrix

| Platform | Build | Verification | Notes |
| --- | --- | --- | --- |
| Linux x86-64 | `build/kami-gc` + `GUPE8P.so` | 1P Story + save reload + GTK 3 launcher + `KMGL` LAN P1 (`360/360` hashes) | Eye of Providence `0.1.7`, `--idle 0x80377AB4:23288`, `0` FIFO bytes |
| Windows 11 x64 | `shadow-windows-x86_64.zip` (`kami-gc.exe`) + `GUPE8P.dll` | Tk launcher + Slot A save + Westopolis 60 FPS + `KMGL` LAN P2 (`360/360` hashes) | LLVM-MinGW `20261215`, Eye of Providence `0.1.7`, `0` FIFO bytes |
| Android arm64 | Signed `shadow.apk` + `GUPE8P.so` (`arm64-v8a`) | Built on `Kami-No-Shinden`; title screen 60.0 FPS + Westopolis PMU profiled (`psfast` + fastmem upgrade in progress) | NDK r29 `arm64-v8a`, Eye of Providence `0.1.8` |
| Cross-Platform LAN | `Kami-No-Shinden` (`KMGL`) | Linux ↔ Windows 11 verified (`360/360` 24 MiB RAM hashes, `0` desyncs) | Direct unicast `--lan-join` verified; 2P right-half EFB copy bug tracked above |
