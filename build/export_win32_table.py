"""Tira do codigo da camada (binding/zrpgm-win32.cpp + zrpgm_prelude.rb) a lista do que ela atende e grava
win32-table.json no molde. O gerador de APK usa essa lista para dizer, ANTES de montar o APK, quais chamadas
do jogo tem implementacao, quais caem no "devolve 0" e quais sao de DLL que veio com o jogo e ninguem conhece.

  python export_win32_table.py [saida.json]
"""
import json, os, re, sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
cpp = open(os.path.join(REPO, "mkxp-z", "binding", "zrpgm-win32.cpp"), encoding="utf-8").read()
rb = open(os.path.join(REPO, "mkxp-z", "binding", "zrpgm_prelude.rb"), encoding="utf-8").read()

table = cpp[cpp.index("static const Entry entries[] = {"):]
table = table[:table.index("};")]
entries = re.findall(r'\{"([^"]+)",\s*"([^"]+)",\s*(\w+)\}', table)
# o que so' devolve um valor fixo existe para o jogo nao quebrar, mas nao FAZ nada: marcado 'a parte
FIXED = {"u32_true", "u32_false", "any_zero", "k32_pseudoHandle", "adv_regNotFound", "adv_regDenied", "adv_RegCloseKey"}
functions = {}
for dll, name, fn in entries:
    functions.setdefault(dll, {})[name] = "fixo" if fn in FIXED else "feito"

system = cpp[cpp.index("static const char *const systemDlls[] = {"):]
system = re.findall(r'"([^"]+)"', system[:system.index("};")])
prefixes = ["xinput", "msvcr", "msvcp", "api-ms-", "ucrtbase", "d3d", "rgss"]

rgss = re.findall(r'"(RGSS\w+)"\s*=>\s*lambda', rb)

out = {
    "versao": 1,
    "funcoes": functions,              # dll -> { funcao: "feito" | "fixo" }
    "dlls_do_windows": sorted(system),
    "prefixos_do_windows": prefixes,
    "rgss": sorted(rgss),              # funcoes da DLL do RGSS atendidas em Ruby
}
dest = sys.argv[1] if len(sys.argv) > 1 else os.path.join(REPO, ".local", "template", "win32-table.json")
json.dump(out, open(dest, "w", encoding="utf-8"), ensure_ascii=False, indent=1, sort_keys=True)
done = sum(1 for d in functions.values() for v in d.values() if v == "feito")
fixed = sum(1 for d in functions.values() for v in d.values() if v == "fixo")
print("%s: %d funcoes em %d DLLs (%d com implementacao, %d de valor fixo) + %d da DLL do RGSS" % (
    dest, done + fixed, len(functions), done, fixed, len(rgss)))
