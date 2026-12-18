#!/bin/bash
# Leva o codigo editado no Windows (D:\repos\ZRPGM-Rgss-Android\mkxp-z) para a copia de compilacao no WSL.
# Nao toca no que a compilacao gerou (dependencias baixadas, pastas build-*, jniLibs).
set -euo pipefail
SRC=/mnt/d/repos/ZRPGM-Rgss-Android/mkxp-z/
DST=/root/src/zrpgm-rgss-android/mkxp-z/
# Sem preservar a hora (-t): o que mudou ganha a hora de agora, senao o ninja acha que o arquivo
# e' mais velho que o que ja compilou e nao recompila. --checksum deixa o que nao mudou como esta.
rsync -rl --checksum --chmod=F644,D755 \
  --exclude '.git/' \
  --exclude 'android/deps/*/' \
  --exclude 'android/build-*/' \
  --exclude 'android/app/src/main/jniLibs/' \
  --exclude 'android/app/build/' \
  --exclude 'android/.gradle/' \
  --exclude 'android/build/' \
  "$SRC" "$DST"
chmod +x "$DST"android/build.sh "$DST"android/deps/get_deps.sh "$DST"android/gradlew "$DST"xxd-include.sh 2>/dev/null || true
echo "sincronizado"
