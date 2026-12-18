"""Junta as pecas de um APK: o que o aapt2 gerou (manifesto + recursos), o classes.dex, as bibliotecas nativas
e, se dado, uma pasta que vai para assets/. Falta depois alinhar (zipalign) e assinar (apksigner).
uso: assemble_apk.py <base.apk> <classes.dex> <pasta lib com uma subpasta por ABI> <saida.apk> [pasta de assets] [abis]"""
import os, sys, zipfile

base, dex, libs, out = sys.argv[1:5]
assets = sys.argv[5] if len(sys.argv) > 5 and sys.argv[5] else None
abis = sys.argv[6].split(",") if len(sys.argv) > 6 else None

# o que ja vem comprimido nao ganha nada sendo comprimido de novo
STORED = {".png", ".jpg", ".jpeg", ".gif", ".webp", ".ogg", ".mp3", ".m4a", ".ogv", ".webm", ".mp4",
          ".rgssad", ".rgss2a", ".rgss3a", ".zip", ".ttf", ".otf"}

with zipfile.ZipFile(out, "w", allowZip64=False) as z:
    with zipfile.ZipFile(base) as b:
        for info in b.infolist():
            # o que o aapt2 deixou sem comprimir (resources.arsc) tem que continuar assim
            z.writestr(zipfile.ZipInfo(info.filename), b.read(info), info.compress_type)
    z.write(dex, "classes.dex", zipfile.ZIP_DEFLATED)
    for abi in sorted(os.listdir(libs)):
        if abis and abi not in abis:
            continue
        for name in sorted(os.listdir(os.path.join(libs, abi))):
            if name.endswith(".so"):
                z.write(os.path.join(libs, abi, name), "lib/%s/%s" % (abi, name), zipfile.ZIP_DEFLATED)
    if assets:
        for root, _, files in os.walk(assets):
            for name in sorted(files):
                full = os.path.join(root, name)
                rel = os.path.relpath(full, assets).replace("\\", "/")
                kind = zipfile.ZIP_STORED if os.path.splitext(name)[1].lower() in STORED else zipfile.ZIP_DEFLATED
                z.write(full, "assets/" + rel, kind)
print("montado:", out, os.path.getsize(out), "bytes")
