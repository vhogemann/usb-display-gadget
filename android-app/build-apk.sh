#!/usr/bin/env bash
# build-apk.sh — Fast, zero-Gradle Android 11 APK builder (runs inside dl165-android).
#
# Builds ALL native ABIs:
#   - x86_64       (for the suez_api30 Android 11 KVM emulator)
#   - arm64-v8a    (for modern 64-bit phones & tablets, incl. Fire HD 10 / suez)
#   - armeabi-v7a  (for older 32-bit Android tablets & phones)
#
# Output: android-app/build/dl165-display.apk
set -euo pipefail

APP_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT_DIR="${APP_DIR}/build"
SDK="${ANDROID_SDK_ROOT:-/opt/android-sdk}"
BUILD_TOOLS="${SDK}/build-tools/30.0.3"
PLATFORM_JAR="${SDK}/platforms/android-30/android.jar"
NDK="${SDK}/ndk/25.2.9519653"
TOOLCHAIN="${NDK}/build/cmake/android.toolchain.cmake"

rm -rf "$OUT_DIR"
mkdir -p "$OUT_DIR/classes" "$OUT_DIR/dex" "$OUT_DIR/apk_stage/lib"

# 1. Cross-compile libdl165_android.so for x86_64, arm64-v8a, and armeabi-v7a
for ABI in x86_64 arm64-v8a armeabi-v7a; do
  echo "==> Building native library for ${ABI}..."
  cmake -S "${APP_DIR}/jni" -B "${OUT_DIR}/native-${ABI}" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="${TOOLCHAIN}" \
    -DANDROID_ABI="${ABI}" \
    -DANDROID_PLATFORM=android-26 \
    -DCMAKE_BUILD_TYPE=Release
  cmake --build "${OUT_DIR}/native-${ABI}"
  mkdir -p "${OUT_DIR}/apk_stage/lib/${ABI}"
  cp "${OUT_DIR}/native-${ABI}/libdl165_android.so" "${OUT_DIR}/apk_stage/lib/${ABI}/"
done

# 2. Compile Java Activity against Android API 30
echo "==> Compiling Java sources..."
javac --release 8 -encoding UTF-8 \
  -classpath "${PLATFORM_JAR}" \
  -d "${OUT_DIR}/classes" \
  "${APP_DIR}/src/com/firehd10/dl165/MainActivity.java"

# 3. Convert .class bytecode to Android DEX
echo "==> Converting classes to DEX..."
"${BUILD_TOOLS}/d8" \
  --lib "${PLATFORM_JAR}" \
  --min-api 26 \
  --output "${OUT_DIR}/dex" \
  $(find "${OUT_DIR}/classes" -name '*.class')

# 4. Compile icon resources & package AndroidManifest.xml with aapt2
echo "==> Compiling Android resources..."
"${BUILD_TOOLS}/aapt2" compile --dir "${APP_DIR}/res" -o "${OUT_DIR}/res.zip"
echo "==> Linking APK resources & manifest..."
"${BUILD_TOOLS}/aapt2" link \
  -I "${PLATFORM_JAR}" \
  --manifest "${APP_DIR}/AndroidManifest.xml" \
  --min-sdk-version 26 \
  --target-sdk-version 30 \
  -o "${OUT_DIR}/unsigned.apk" \
  "${OUT_DIR}/res.zip"

# 5. Add classes.dex and native .so libraries into the APK (using Python's stdlib zipfile)
cp "${OUT_DIR}/dex/classes.dex" "${OUT_DIR}/apk_stage/classes.dex"
python3 - "${OUT_DIR}/unsigned.apk" "${OUT_DIR}/apk_stage" << 'PYEOF'
import os, sys, zipfile
apk_path, stage_dir = sys.argv[1], sys.argv[2]
with zipfile.ZipFile(apk_path, "a", compression=zipfile.ZIP_DEFLATED) as zf:
    for root, _, files in os.walk(stage_dir):
        for name in files:
            full = os.path.join(root, name)
            rel = os.path.relpath(full, stage_dir)
            zf.write(full, rel)
PYEOF

# 6. Align and sign with a persistent local debug keystore (keeps signature stable across rebuilds)
KEYSTORE="${APP_DIR}/.debug.keystore"
if [[ ! -f "${KEYSTORE}" ]]; then
  keytool -genkeypair -v -keystore "${KEYSTORE}" \
    -alias androiddebugkey -keyalg RSA -keysize 2048 -validity 10000 \
    -storepass android -keypass android \
    -dname "CN=FireHD10-DL165,O=Dev,C=US" >/dev/null 2>&1
fi

"${BUILD_TOOLS}/zipalign" -f 4 "${OUT_DIR}/unsigned.apk" "${OUT_DIR}/aligned.apk"
"${BUILD_TOOLS}/apksigner" sign \
  --ks "${KEYSTORE}" \
  --ks-pass pass:android \
  --key-pass pass:android \
  --out "${OUT_DIR}/dl165-display.apk" \
  "${OUT_DIR}/aligned.apk"

echo "==> Built signed APK: ${OUT_DIR}/dl165-display.apk"
ls -lh "${OUT_DIR}/dl165-display.apk"
