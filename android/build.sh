#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# The Android app (arm64), as an APK: the host (libmain.so, built here with the NDK), Eye of Providence's Android
# release (the renderer, SDL3, the C++ runtime and SDL's Java side; downloaded and checked against the SHA-256 pinned
# below) and the launcher in app/.
#
#   android/build.sh            -> ../work/android/shadow.apk
#
# Environment: ANDROID_NDK (r29), ANDROID_BUILD_TOOLS (aapt2, d8, zipalign, apksigner: build-tools 35),
# ANDROID_JAR (android.jar of API 35), JAVA_HOME (JDK 17 or later),
# SHADOW_KEYSTORE / SHADOW_SIGN_PASS_FILE (the signing key: created on the first build when missing; keep it to update the app).
set -euo pipefail
umask 077
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
WORK="${SHADOW_WORK:-$(dirname "$ROOT")/work}"
OUT="$WORK/android"
B="$OUT/build"
: "${ANDROID_NDK:?set ANDROID_NDK}" "${ANDROID_BUILD_TOOLS:?set ANDROID_BUILD_TOOLS}" "${ANDROID_JAR:?set ANDROID_JAR}"
: "${JAVA_HOME:?set JAVA_HOME}"
export PATH="$JAVA_HOME/bin:$PATH"
KEYSTORE="${SHADOW_KEYSTORE:-$OUT/shadow-release.keystore}"
mkdir -p "$OUT" "$B"

EOP_VERSION=0.1.8
EOP_ZIP=eye-of-providence-$EOP_VERSION-android-arm64.zip
EOP_ZIP_SHA256=da3d67f27b9503b67682d9a7d112969de780761789dea13ec49429373e5308f4
EOP="$WORK/eye-of-providence-$EOP_VERSION-android-arm64"
if [ ! -f "$EOP/lib/arm64-v8a/libsagas_live_graphics.so" ]; then
  echo "== Eye of Providence $EOP_VERSION for Android"
  [ -f "$WORK/$EOP_ZIP" ] || curl -fL --retry 3 -o "$WORK/$EOP_ZIP" \
    "https://github.com/thebabyhippo303/eye-of-providence/releases/download/v$EOP_VERSION/$EOP_ZIP"
  echo "$EOP_ZIP_SHA256  $WORK/$EOP_ZIP" | sha256sum -c --quiet || { echo "android/build.sh: $EOP_ZIP does not match its pinned SHA-256" >&2; exit 1; }
  rm -rf "$EOP" && unzip -q "$WORK/$EOP_ZIP" -d "$WORK"
fi

echo "== host (libmain.so)"
KAMI="$(python3 -IB "$ROOT/scripts/kami.py" --work "$WORK")"
cmake -S "$ROOT/android" -DKAMI_HOST_DIR="$KAMI" -B "$B/native" -G Ninja -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-30 -DANDROID_STL=c++_shared -DCMAKE_BUILD_TYPE=Release >/dev/null
ninja -j "${JOBS:-2}" -C "$B/native" main

echo "== native libraries"
LIBS="$B/apk/lib/arm64-v8a"
rm -rf "$B/apk" && mkdir -p "$LIBS"
cp "$B/native/libmain.so" "$LIBS/"
cp "$EOP"/lib/arm64-v8a/*.so "$LIBS/"     # the renderer, SDL3 and the NDK's C++ runtime the host also uses
"$ANDROID_NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip" --strip-unneeded "$LIBS/libmain.so"

echo "== resources and Java"
RES="$B/res"
rm -rf "$RES" "$B/java" "$B/classes" && mkdir -p "$RES/values" "$RES/mipmap-xxhdpi" "$B/classes"
# Package the same per-disc idle loop specification that the desktop reads.
python3 -IB - "$ROOT/lift" "$RES/values/strings.xml" "$EOP_VERSION" <<'XML'
from pathlib import Path
import re, sys
from xml.etree import ElementTree as ET
root = ET.Element("resources")
ET.SubElement(root, "string", name="eop_version").text = sys.argv[3]
profiles = ET.SubElement(root, "string-array", name="idle_specs")
for p in sorted(Path(sys.argv[1]).glob("*/idle.txt")):
    game, spec = p.parent.name, p.read_text().strip()
    if not re.fullmatch(r"[A-Z0-9]{6}", game) or not re.fullmatch(r"0x[0-9a-fA-F]+:-?[0-9]+", spec):
        raise SystemExit(f"Invalid idle specification for {game}")
    ET.SubElement(profiles, "item").text = game + "=" + spec
ET.ElementTree(root).write(sys.argv[2], encoding="utf-8", xml_declaration=True)
XML
cp "$ROOT/android/app/icon.png" "$RES/mipmap-xxhdpi/icon.png"
"$ANDROID_BUILD_TOOLS/aapt2" compile --dir "$RES" -o "$B/res.zip"
"$ANDROID_BUILD_TOOLS/aapt2" link -o "$B/base.apk" -I "$ANDROID_JAR" --manifest "$ROOT/android/app/AndroidManifest.xml" \
  --java "$B/java" --auto-add-overlay "$B/res.zip" --min-sdk-version 30 --target-sdk-version 33
SDLJ="$EOP/java"
mapfile -d "" -t java_files < <(find "$ROOT/android/app/java" "$SDLJ" "$B/java" -name '*.java' -print0)
"$JAVA_HOME/bin/javac" -source 11 -target 11 -nowarn -encoding UTF-8 -cp "$ANDROID_JAR" -d "$B/classes" "${java_files[@]}"
mapfile -d "" -t classes < <(find "$B/classes" -name '*.class' -print0)
"$ANDROID_BUILD_TOOLS/d8" --release --min-api 30 --lib "$ANDROID_JAR" --output "$B" "${classes[@]}"

echo "== APK"
cp "$B/base.apk" "$B/unsigned.apk"
(cd "$B" && zip -qj unsigned.apk classes.dex && cd apk && zip -qr ../unsigned.apk lib)
"$ANDROID_BUILD_TOOLS/zipalign" -f -P 16 4 "$B/unsigned.apk" "$B/aligned.apk"

# Keep signing material outside the repo and the package. Retain both files for upgrades.
PASS_FILE="${SHADOW_SIGN_PASS_FILE:-$OUT/signing.pass}"
if [[ ! -f "$KEYSTORE" ]]; then
  if [[ ! -f "$PASS_FILE" ]]; then
    (set -C; python3 -IB -c 'import secrets; print(secrets.token_hex(24))' > "$PASS_FILE")
  fi
  "$JAVA_HOME/bin/keytool" -genkeypair -keystore "$KEYSTORE" -alias shadow \
    -storepass:file "$PASS_FILE" -keypass:file "$PASS_FILE" -keyalg RSA -keysize 3072 \
    -validity 20000 -dname "CN=Shadow the Hedgehog port"
fi
"$ANDROID_BUILD_TOOLS/apksigner" sign --ks "$KEYSTORE" --ks-pass "file:$PASS_FILE" --ks-key-alias shadow \
  --out "$OUT/shadow.apk" "$B/aligned.apk"
"$ANDROID_BUILD_TOOLS/apksigner" verify "$OUT/shadow.apk"
"$ANDROID_BUILD_TOOLS/zipalign" -c -P 16 4 "$OUT/shadow.apk"
ls -lh "$OUT/shadow.apk"
