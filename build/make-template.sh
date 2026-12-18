#!/bin/bash
# Monta, sem Gradle, as pecas fixas do APK ("molde"): recursos compilados, tabela de IDs, classes.dex e as
# bibliotecas nativas. E' o mesmo caminho que o gerador do produto usa depois (aapt2 + javac + d8).
# Git Bash do Windows. Saida em .local/template. Pode rodar de novo.
#   bash build/make-template.sh            -> molde
#   bash build/make-template.sh apk        -> molde + um APK de teste (sem jogo dentro), assinado com chave de teste
set -euo pipefail

# caminhos no formato do Windows (D:/...): vao para javac/aapt2/d8, que nao entendem /d/...
REPO="D:/repos/ZRPGM-Rgss-Android"
SRC="$REPO/mkxp-z/android/app/src/main"
LOCAL="$REPO/.local"
OUT="$LOCAL/template"
BT="/d/Android/Sdk/build-tools/34.0.0"
JAR="D:/Android/Sdk/platforms/android-34/android.jar"
export JAVA_HOME="C:\\Program Files\\Java\\jdk-21"
JBIN="/c/Program Files/Java/jdk-21/bin"
PKG="com.mkxpz"

mkdir -p "$OUT" "$LOCAL/sdp"

# 1) medidas "sdp" usadas pelo desenho do controle na tela (biblioteca so' de recursos, licenca MIT)
if [ ! -d "$LOCAL/sdp/res/values" ]; then
  [ -f "$LOCAL/sdp/sdp.aar" ] || curl -sS -L -o "$LOCAL/sdp/sdp.aar" "https://repo1.maven.org/maven2/com/intuit/sdp/sdp-android/1.1.0/sdp-android-1.1.0.aar"
  # so' as medidas (res/values*); as telas de exemplo da biblioteca ficam de fora
  (cd "$LOCAL/sdp" && python -I -c "
import zipfile
z = zipfile.ZipFile('sdp.aar')
for name in z.namelist():
    if name.startswith('res/values') and not name.endswith('/'):
        z.extract(name, '.')
")
fi
rm -rf "$LOCAL/sdp/res/layout"

# 2) bibliotecas nativas compiladas no WSL
rm -rf "$OUT/lib" && mkdir -p "$OUT/lib"
MSYS_NO_PATHCONV=1 wsl.exe -d Ubuntu -u root -- bash -c "cp -r /root/src/zrpgm-rgss-android/mkxp-z/android/app/src/main/jniLibs/. /mnt/d/repos/ZRPGM-Rgss-Android/.local/template/lib/"
for abi in "$OUT"/lib/*/; do echo "lib $(basename "$abi"): $(ls "$abi" | wc -l) arquivos"; done

# 3) manifesto com pacote e nomes de classe completos (o do Gradle deixa isso implicito)
sed -e 's|<manifest xmlns:android="http://schemas.android.com/apk/res/android"|<manifest xmlns:android="http://schemas.android.com/apk/res/android" package="'$PKG'"|' \
    -e 's|android:name="\.MainActivity"|android:name="'$PKG'.MainActivity"|' \
    -e 's|android:name="MainDebugActivity"|android:name="'$PKG'.MainDebugActivity"|' \
    -e 's|android:targetActivity="\.MainActivity"|android:targetActivity="'$PKG'.MainActivity"|' \
    "$SRC/AndroidManifest.xml" > "$OUT/AndroidManifest.xml"

# 4) recursos
rm -rf "$OUT/gen" "$OUT/classes" "$OUT/dex" && mkdir -p "$OUT/gen" "$OUT/classes" "$OUT/dex"
"$BT/aapt2.exe" compile --dir "$SRC/res" -o "$OUT/res-app.zip"
"$BT/aapt2.exe" compile --dir "$LOCAL/sdp/res" -o "$OUT/res-sdp.zip"
"$BT/aapt2.exe" link -o "$OUT/base.apk" -I "$JAR" --manifest "$OUT/AndroidManifest.xml" \
  "$OUT/res-app.zip" "$OUT/res-sdp.zip" --java "$OUT/gen" --emit-ids "$OUT/ids.txt" \
  --min-sdk-version 21 --target-sdk-version 29 --version-code 1 --version-name 0.1.0 --auto-add-overlay

# 5) Java -> dex
find "$SRC/java" "$OUT/gen" -name "*.java" > "$OUT/sources.txt"
# o javac tem que PARAR a montagem quando falha: um molde com o app pela metade vira APK que nao abre
if ! "$JBIN/javac.exe" -source 8 -target 8 -Xlint:-options -nowarn -encoding UTF-8 -classpath "$JAR" -d "$OUT/classes" @"$OUT/sources.txt" > "$OUT/javac.log" 2>&1; then
  grep -v "^Note:" "$OUT/javac.log" | head -40
  echo "ERRO: o app Android nao compilou; molde NAO atualizado."
  exit 1
fi
"$JBIN/jar.exe" cf "$OUT/classes.jar" -C "$OUT/classes" .
# o d8 do build-tools 34 quebra aqui com erro interno (NullPointerException); o do 36 nao
"/d/Android/Sdk/build-tools/36.0.0/d8.bat" --min-api 21 --lib "$JAR" --output "$OUT/dex" "$OUT/classes.jar"
cp "$OUT/dex/classes.dex" "$OUT/classes.dex"
echo "classes.dex: $(stat -c %s "$OUT/classes.dex") bytes | ids: $(wc -l < "$OUT/ids.txt") | classes: $(find "$OUT/classes" -name '*.class' | wc -l)"

if [ "${1:-}" = "apk" ]; then
  KS="$LOCAL/test.keystore"
  [ -f "$KS" ] || "$JBIN/keytool.exe" -genkeypair -keystore "$KS" -storepass android -keypass android -alias test \
      -keyalg RSA -keysize 2048 -validity 10000 -dname "CN=ZRPGM Test" 2>/dev/null
  python -I "$REPO/build/assemble_apk.py" "$OUT/base.apk" "$OUT/classes.dex" "$OUT/lib" "$OUT/unsigned.apk"
  "$BT/zipalign.exe" -p -f 4 "$OUT/unsigned.apk" "$OUT/aligned.apk"
  "$BT/apksigner.bat" sign --ks "$KS" --ks-pass pass:android --key-pass pass:android --ks-key-alias test \
      --out "$OUT/mkxpz-test.apk" "$OUT/aligned.apk"
  rm -f "$OUT/unsigned.apk" "$OUT/aligned.apk"
  echo "APK de teste: $OUT/mkxpz-test.apk ($(stat -c %s "$OUT/mkxpz-test.apk") bytes)"
fi
