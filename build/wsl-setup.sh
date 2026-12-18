#!/bin/bash
# Prepara o Ubuntu (WSL) para compilar o motor: pacotes, NDK do Android e copia do codigo.
# Pode rodar de novo: cada passo pula o que ja esta feito.
#   wsl -d Ubuntu -u root -- bash /mnt/d/repos/ZRPGM-Rgss-Android/build/wsl-setup.sh
set -euo pipefail

WORK=/root/src/zrpgm-rgss-android
SRC_WIN=/mnt/d/repos/ZRPGM-Rgss-Android/mkxp-z
NDK_VER=r27d
NDK_DIR=$WORK/android-ndk-$NDK_VER
mkdir -p "$WORK/logs"

echo "== pacotes"
NEED="build-essential g++ meson ninja-build cmake autoconf automake libtool pkg-config bison flex ruby unzip zip rsync wget git python3 gperf nasm gettext autopoint xxd"
MISSING=""
for p in $NEED; do dpkg -s "$p" >/dev/null 2>&1 || MISSING="$MISSING $p"; done
if [ -n "$MISSING" ]; then
  echo "instalando:$MISSING"
  export DEBIAN_FRONTEND=noninteractive
  apt-get update -qq
  apt-get install -y -qq $MISSING
else
  echo "nada a instalar"
fi

echo "== NDK $NDK_VER"
if [ ! -x "$NDK_DIR/toolchains/llvm/prebuilt/linux-x86_64/bin/clang" ]; then
  cd "$WORK"
  [ -f ndk.zip ] || wget -q --show-progress -O ndk.zip "https://dl.google.com/android/repository/android-ndk-$NDK_VER-linux.zip"
  unzip -q -o ndk.zip
  rm -f ndk.zip
fi
"$NDK_DIR/toolchains/llvm/prebuilt/linux-x86_64/bin/clang" --version | head -1

echo "== codigo"
if [ ! -d "$WORK/mkxp-z/.git" ]; then
  git clone -q "$SRC_WIN" "$WORK/mkxp-z"
fi
cd "$WORK/mkxp-z"
git log -1 --format='%h %s'

echo "== versoes"
meson --version; ninja --version; cmake --version | head -1; ruby --version; autoconf --version | head -1
echo "PRONTO"
