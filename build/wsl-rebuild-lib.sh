#!/bin/bash
# Recompila UMA dependencia (apaga a biblioteca pronta para o make refazer so' ela) e, em seguida, o motor.
# Usa metade dos nucleos: e' para rodar com o dono usando o computador.
#   wsl -d Ubuntu -u root -- bash /mnt/d/repos/ZRPGM-Rgss-Android/build/wsl-rebuild-lib.sh libSDL2_image.so ["abis"]
set -uo pipefail

LIB="${1:?nome da biblioteca, ex.: libSDL2_image.so}"
ABIS_ARG="${2:-x86_64 arm64-v8a}"
WORK=/root/src/zrpgm-rgss-android

for ABI in $ABIS_ARG; do
  rm -f "$WORK/mkxp-z/android/deps/build-$ABI/lib/$LIB"
done

HALF=$(( $(nproc) / 2 ))
[ "$HALF" -lt 1 ] && HALF=1
# taskset limita tambem o que o make e o ninja abrem (o Makefile usa nproc, que respeita o limite)
exec taskset -c 0-$((HALF - 1)) bash /mnt/d/repos/ZRPGM-Rgss-Android/build/wsl-build.sh "$ABIS_ARG"
