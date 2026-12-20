# Lift profile (`GUPE8P`)

`GUPE8P/` holds the `lift-profile.json` and Direct GX descriptor (`dgx.json`) for **Shadow the Hedgehog**
(USA, GameCube, `main.dol` SHA-256 `c4ab471c654fea354658477a11601274b9de259fa4820eb56bd677a53cdd5d0f`) with the
public [Nimbus Lifter](https://github.com/thebabyhippo303/Nimbus-Lifter) (`70c9e2c`).

- **Linux x86-64:** `scripts/make_core.sh /path/to/GUPE8P.iso` -> `../work/GUPE8P/ppc/native/GUPE8P.so`
- **Windows 11 x64:** `powershell -ExecutionPolicy Bypass -File scripts\make_core.ps1 C:\path\to\GUPE8P.iso` (or click **Set up…** in the launcher) -> `..\work\GUPE8P\ppc\native\GUPE8P.dll`
- **Android arm64:** `ANDROID_NDK=/path/to/android-ndk-r29 android/make_core.sh /path/to/GUPE8P.iso` -> `../work/GUPE8P/android-core/GUPE8P.so`
