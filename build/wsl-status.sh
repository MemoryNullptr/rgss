#!/bin/bash
# Em que ponto esta a compilacao em andamento (ou como terminou a ultima).
WORK=/root/src/zrpgm-rgss-android
L=$(ls -t $WORK/logs/*.log 2>/dev/null | head -1)
echo "log: $L ($(wc -l < "$L") linhas)"
grep -n -E "^Building ABI|Cross-compiling|Configuring Meson|Building libmkxp|done ->|error:|Error [0-9]|Stop\.|ninja: build stopped|FAILED" "$L" | tail -15
echo "--- fim do log"
tail -4 "$L" | cut -c1-220
for ABI in x86_64 arm64-v8a; do
  echo "--- $ABI: $(ls $WORK/mkxp-z/android/deps/build-$ABI/lib 2>/dev/null | grep -c '\.so$') bibliotecas | motor: $(ls -la $WORK/mkxp-z/android/build-$ABI/libmkxp-z.so 2>/dev/null | awk '{print $5}')"
done
pgrep -f "build.sh|ninja|make" >/dev/null && echo "compilando: sim" || echo "compilando: nao"
