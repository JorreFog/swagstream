#!/usr/bin/env bash
# Build the standalone video test APK (no gradle). Env: ANDROID_HOME (sdk with ndk + build-tools).
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
video="$(cd "$here/.." && pwd)"
sdk="${ANDROID_HOME:?set ANDROID_HOME}"
ndk="$(ls -d "$sdk"/ndk/* | sort -V | tail -1)"
bt="$(ls -d "$sdk"/build-tools/* | sort -V | tail -1)"
jar="$(ls -d "$sdk"/platforms/android-3[3-9] | sort -V | tail -1)/android.jar"
cxx="$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android33-clang++"
out="${OUT:-$here/build}"
export PATH="${JAVA_HOME:?set JAVA_HOME}/bin:$PATH"
mkdir -p "$out/apk/lib/arm64-v8a"
"$cxx" -std=c++20 -O2 -g -fPIC -shared -Wall -Wextra -Wno-unused-parameter \
    -I"$video/include" "$video"/swv_*.cpp "$here/main.cpp" \
    -landroid -lnativewindow -lmediandk -lEGL -lGLESv3 -llog -static-libstdc++ -Wl,--no-undefined -Wl,-z,max-page-size=16384 \
    -o "$out/apk/lib/arm64-v8a/libswvtest.so"
rm -rf "$out/classes" && mkdir -p "$out/classes" "$out/dex"
"${JAVA_HOME:?set JAVA_HOME}/bin/javac" -source 11 -target 11 -nowarn -classpath "$jar" -d "$out/classes" \
    "$here"/java/dev/swagstream/videotest/*.java
"$bt/d8" --min-api 33 --lib "$jar" --output "$out/dex" $(find "$out/classes" -name '*.class')
"$bt/aapt2" link --debug-mode -o "$out/base.apk" --manifest "$here/AndroidManifest.xml" -I "$jar"
(cd "$out/dex" && zip -q "$out/base.apk" classes.dex)
(cd "$out/apk" && zip -q -0 -r "$out/base.apk" lib)
"$bt/zipalign" -f -p 16 "$out/base.apk" "$out/aligned.apk"
ks="${KEYSTORE:-$HOME/.android/debug.keystore}"
"$bt/apksigner" sign --ks "$ks" --ks-pass pass:android --key-pass pass:android --out "$out/swvtest.apk" "$out/aligned.apk"
echo "$out/swvtest.apk"
