#!/usr/bin/env bash
# Из корня чистого экспорта: ANDROID_NDK_HOME=... bash scripts/build_max_fork.sh v2.0.49-fork.1 /tmp/max
set -euo pipefail
tag=${1:?Нужен тег тестового выпуска}
out=${2:?Нужен новый каталог для результата}
ndk=${ANDROID_NDK_HOME:?Нужен Android NDK r28c}
[[ $tag =~ ^v2\.0\.49-fork\.[1-9][0-9]*$ ]] || { echo 'Неверная версия Max' >&2; exit 1; }
grep -Eq '^Pkg.Revision *= *28\.2\.13676358[[:space:]]*$' "$ndk/source.properties" || { echo 'Нужен NDK r28c' >&2; exit 1; }
mkdir "$out"
build=$(mktemp -d)
cmake -S daemon -B "$build" -DCMAKE_TOOLCHAIN_FILE="$ndk/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-28 -DANDROID_STL=c++_static \
    -DCMAKE_BUILD_TYPE=Release -DOPENSTATION_BUILD_TESTS=OFF -DOPENSTATION_RUST_CORE=ON \
    -DOPENSTATION_FORK_TAG="$tag"
cmake --build "$build" --target openstationd -j"${JOBS:-$(nproc)}"
"$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip" --strip-unneeded \
    -o "$out/openstationd" "$build/openstationd"
readelf -l "$out/openstationd" | grep -F '/system/bin/linker64'
readelf -d "$out/openstationd" | grep NEEDED
sha256sum "$out/openstationd"
