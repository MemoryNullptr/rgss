#!/bin/bash
# Recompila so' o motor (libmkxp-z.so) nas arquiteturas pedidas, usando metade dos nucleos.
#   wsl -d Ubuntu -u root -- bash /mnt/d/repos/ZRPGM-Rgss-Android/build/wsl-build-motor.sh ["abis"]
set -uo pipefail
ABIS_ARG="${1:-arm64-v8a x86_64}"
HALF=$(( $(nproc) / 2 ))
[ "$HALF" -lt 1 ] && HALF=1
exec taskset -c 0-$((HALF - 1)) bash /mnt/d/repos/ZRPGM-Rgss-Android/build/wsl-build.sh "$ABIS_ARG" so-motor
