#!/bin/bash
# Compila o motor para Android dentro do WSL: dependencias (so' na primeira vez) e a biblioteca do motor.
#   wsl -d Ubuntu -u root -- bash /mnt/d/repos/ZRPGM-Rgss-Android/build/wsl-build.sh [abis] [so-motor]
#   abis: "x86_64 arm64-v8a" (padrao). "so-motor" pula a checagem das dependencias (recompila so' o motor).
set -uo pipefail

WORK=/root/src/zrpgm-rgss-android
export ANDROID_NDK_HOME=$WORK/android-ndk-r27d
export ANDROID_NDK_ROOT=$ANDROID_NDK_HOME
ABIS_ARG="${1:-x86_64 arm64-v8a}"
MODE="${2:-tudo}"
LOG=$WORK/logs/build-$(date +%Y%m%d-%H%M%S).log

bash /mnt/d/repos/ZRPGM-Rgss-Android/build/wsl-sync.sh

cd "$WORK/mkxp-z/android"
START=$(date +%s)
if [ "$MODE" = "so-motor" ]; then
  STATUS=0
  for ABI in $ABIS_ARG; do
    export ABI
    ( source deps/vars.sh >/dev/null && cd .. && meson compile -C "android/build-$ABI" ) >>"$LOG" 2>&1 || { STATUS=1; break; }
    mkdir -p "app/src/main/jniLibs/$ABI"
    cp -f "build-$ABI/libmkxp-z.so" "app/src/main/jniLibs/$ABI/"
  done
else
  # uma chamada por ABI: dentro da mesma chamada o PATH de uma ABI vaza para a seguinte
  STATUS=0
  for ABI in $ABIS_ARG; do
    ABIS="$ABI" ./build.sh >>"$LOG" 2>&1 || { STATUS=1; break; }
  done
fi
END=$(date +%s)

echo "log: $LOG"
echo "tempo: $(( (END - START) / 60 )) min $(( (END - START) % 60 )) s | saida: $STATUS"
if [ $STATUS -ne 0 ]; then
  echo "---- fim do log"
  tail -60 "$LOG"
  exit $STATUS
fi
for ABI in $ABIS_ARG; do
  echo "[$ABI]"
  ls -la "app/src/main/jniLibs/$ABI" | awk '{print $5, $9}' | column -t
done
