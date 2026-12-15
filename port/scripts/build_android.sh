#!/usr/bin/env bash
# Android APK: the runtime + game as libmain.so per ABI (NDK, CMake), packaged
# with SDL3's Java glue by Gradle (android/).
#
#   scripts/build_android.sh [ABI ...]     # default: arm64-v8a x86_64
#       -> android/app/build/outputs/apk/{debug,release}/*.apk (all five PAL releases)
#
# Env: ANDROID_HOME (SDK with NDK r30), JAVA_HOME (JDK 17), SDL3_SRC (SDL3
# source tree, psxrecomp/tools/ci/prefetch_sdl3.sh), HERC_KEYSTORE +
# HERC_KEYSTORE_PASS to also sign a release APK (only where the key is).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
: "${ANDROID_HOME:?set ANDROID_HOME}" "${SDL3_SRC:?set SDL3_SRC}"
NDK="${ANDROID_NDK:-$ANDROID_HOME/ndk/30.0.16248370}"
ABIS=("$@"); [ ${#ABIS[@]} -gt 0 ] || ABIS=(arm64-v8a x86_64)
STRIP="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip"

# Every PAL release is its own library (the launcher restarts the app into
# the one for the chosen language): libmain.so = SCES-00893 (German, from
# here), libmain_<id>.so from versions/<id>/. HERC_ANDROID_RELEASES limits it.
RELEASES=(${HERC_ANDROID_RELEASES:-SCES-00893 SCES-00891 SCES-00892 SCES-00894 SCES-00895})
for rel in "${RELEASES[@]}"; do
  if [ "$rel" = SCES-00893 ]; then src=.; lib=libmain.so; pre=build-android
  else src="versions/$rel"; lib="libmain_$rel.so"; pre="build-android-$rel"; fi
  for abi in "${ABIS[@]}"; do
    b="$pre-$abi"
    cmake -S "$src" -B "$b" -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" \
      -DANDROID_ABI="$abi" -DANDROID_PLATFORM=android-29 -DANDROID_STL=c++_static \
      -DPSX_ENABLE_VULKAN=OFF -DPSX_RECOMP_UI=OFF -DCMAKE_DISABLE_FIND_PACKAGE_OpenSSL=TRUE \
      -DFETCHCONTENT_SOURCE_DIR_SDL3="$SDL3_SRC" ${HERC_ANDROID_CMAKE_ARGS:-}
    cmake --build "$b" --target psx-runtime
    mkdir -p "android/app/libs/$abi"
    "$STRIP" --strip-unneeded -o "android/app/libs/$abi/$lib" "$b/libHercules_Recompiled.so"
  done
done

# Each release's runtime files (the same for every ABI) as APK assets:
# runtime/ (German) and runtime-<id>/; files.txt lists them, stamp.txt hashes
# them; the app writes them into its files folder (the others into lang/<id>/)
# when the stamp changes (main.cpp android_install_runtime_files). Never the
# disc or anything the player owns.
rm -rf android/app/src/main/assets/runtime android/app/src/main/assets/runtime-*
for rel in "${RELEASES[@]}"; do
  if [ "$rel" = SCES-00893 ]; then R=android/app/src/main/assets/runtime; b="build-android-${ABIS[0]}"
  else R="android/app/src/main/assets/runtime-$rel"; b="build-android-$rel-${ABIS[0]}"; fi
  mkdir -p "$R"
  (cd "$b" && cp -r --parents assets bios game.toml game_options.toml \
     psx_game_version.txt mods/README.md mods/bundled "$ROOT/$R/")
  (cd "$R" && find . -type f ! -name files.txt ! -name stamp.txt | sed 's#^\./##' | LC_ALL=C sort > files.txt &&
     xargs -d '\n' sha256sum < files.txt | sha256sum | cut -c1-16 > stamp.txt)
  echo "$rel runtime files: $(wc -l < "$R/files.txt"), stamp $(cat "$R/stamp.txt")"
done

# Gradle wrapper and SDL's colors from its android-project (the app icon is
# our own: android/app/src/main/res/mipmap-*).
T="$SDL3_SRC/android-project"
cp -r "$T/gradle" "$T/gradlew" android/
cp "$T/app/src/main/res/values/colors.xml" android/app/src/main/res/values/
# App icon: the mipmap PNGs are the game's Hercules sprite and stay out of the
# public repo; without them the build uses SDL's placeholder icon.
for d in mdpi hdpi xhdpi xxhdpi xxxhdpi; do
  r="android/app/src/main/res/mipmap-$d"
  [ -f "$r/ic_launcher.png" ] || { mkdir -p "$r"; cp "$T/app/src/main/res/mipmap-$d/ic_launcher.png" "$r/"; }
  [ -f "$r/ic_launcher_foreground.png" ] || cp "$r/ic_launcher.png" "$r/ic_launcher_foreground.png"
done
echo "sdk.dir=$ANDROID_HOME" > android/local.properties
(cd android && ./gradlew --no-daemon -q ${HERC_GRADLE_ARGS:-} assembleDebug $( [ -n "${HERC_KEYSTORE:-}" ] && echo assembleRelease ))
ls -la android/app/build/outputs/apk/*/*.apk
