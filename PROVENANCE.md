# Provenance

Everything in this repository is GPL-3.0-only unless a file says otherwise.

## Current host

The desktop and Android builds resolve the same pinned
[Kami-No-Shinden source](https://github.com/thebabyhippo303/Kami-No-Shinden/tree/8694df3e9df9e67e0264fb220f055ea1f6aca771).
The host source tree carries its Hashi and DejaVu notices. The Android
entry point and the desktop runtime now come from that project.

## Started from

- **Dragon Ball Z: Sagas, Budokai & Budokai 2 Recomp (`v0.1.0`)** (same owner, GPL-3.0-only,
  https://github.com/thebabyhippo303/SAGAS-BK-BK2-RECOMP-Rebuilt-on-the-new-Dev-Stack-to-feed-the-other-ports-made-with-it-) at
  `9d565ee`: the GameCube C++17 host (`host/`), cross-platform UDP LAN lockstep (`host/gc_lan.cpp`),
  Linux/Windows GTK/Tk launchers (`launcher/`), Windows native `.dll` lifter/packager (`scripts/make_core.py`,
  `scripts/package_windows.ps1`), Android `arm64-v8a` app and cross-core builder (`android/`), tests, and
  source gate, adapted for **Shadow the Hedgehog** (`GUPE8P`, `shadow-gc`, `SHADOW_*`, `scripts/shadowdisc.py`),
  plus clean-room GameCube RVZ/WIA compressed disc decoding in `scripts/shadowdisc.py`.
- **Not carried over:** any other game's lift profile, Direct GX descriptor, disc identity, or screenshots.

## Verified Disc Identity

- **Shadow the Hedgehog (USA, GameCube):** Game ID `GUPE8P`, single `main.dol` (`5,768,800` bytes,
  SHA-256 `c4ab471c654fea354658477a11601274b9de259fa4820eb56bd677a53cdd5d0f`), `0` REL modules.

## Hashi

`third_party/hashi` holds Hashi components (`gc-dev`: memory card, DTK, SRAM; `gc-cheats`),
upstream https://github.com/thebabyhippo303/hashi-lib under GPL-3.0 (`third_party/hashi/LICENSE`).

## Not in this repository

No disc, executable, lifted code, core, save, or renderer cache. Everything generated from your
own disc stays in `../work`. No emulator code is used.

## Code generation

The staged paired-single pass and image builder are adapted from the
[GPL-3.0-only GameCube template](https://github.com/thebabyhippo303/Beyblade-GC-Ember1.1-Template/commit/fc110cdae561d1a0d57dc04056b7f25b0de88d7e).
They compile a separate view of the generated sources. They leave the
original lift intact. Optional unstripped libraries contain game-derived
code and stay with the local build.
