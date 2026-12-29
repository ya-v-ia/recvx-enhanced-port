#!/bin/bash
# Nintendo Switch 2 build (homebrew NRO) with the ounce devkit + drako3d + devkitPro's switch-sdl2.
#   scripts/build-switch2.sh [extra cmake -D args / ninja args after --]
# Output: build-switch2/pc/recvx-coop.nro and build-switch2/recvx-coop-VERSION-switch2.zip (for the SD card). Without an ounce devkit on this machine it runs in the Docker
# image of docker/switch2.Dockerfile (docs/SWITCH2.md), builds in the volume recvx-coop-build and
# copies recvx-coop.nro, recvx-coop.elf and the zip out.
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
dkp=${DEVKITPRO:-/opt/devkitpro}
if [ ! -d "$dkp/libounce" ]; then
  mkdir -p "$root/build-switch2/pc"
  command -v cygpath >/dev/null && root=$(cygpath -m "$root")
  MSYS_NO_PATHCONV=1 exec docker run --rm -v "$root:/src" -v "${RECVX_VOLUME:-recvx-coop-build}:/build" -e BUILD_DIR=/build -e BUILD_TYPE \
    "${RECVX_IMAGE:-recvx-switch2}" bash -c \
    'bash /src/scripts/build-switch2.sh "$@" && cp /build/pc/recvx-coop.nro /build/pc/recvx-coop.elf /src/build-switch2/pc/ && cp /build/recvx-coop-*-switch2.zip /src/build-switch2/' build "$@"
fi
export DEVKITPRO=$dkp
dir=${BUILD_DIR:-$root/build-switch2}
cargs=(); nargs=()
while [ $# -gt 0 ]; do
  if [ "$1" = -- ]; then shift; nargs=("$@"); break; fi
  cargs+=("$1"); shift
done
cmake -S "$root" -B "$dir" -G Ninja -DCMAKE_TOOLCHAIN_FILE="$dkp/libounce/cmake/Switch2.cmake" \
      -DCMAKE_BUILD_TYPE="${BUILD_TYPE:-RelWithDebInfo}" -DRECVX_64BIT=ON -DRECVX_TEST_OVERRIDES=OFF "${cargs[@]}"
ninja -C "$dir" "${nargs[@]:-switch2_package}"
