# Provenance

Everything in this repository is GPL-3.0-only unless a file says otherwise.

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
