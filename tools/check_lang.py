"""Checks src/lang_table.h against src/menu.cpp: texts without a row, rows whose % formats differ, broken labels.
Usage: py tools/check_lang.py      (exit code 1 when something is wrong)"""
import os, re, sys
sys.stdout.reconfigure(encoding="utf-8")
root = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "src")
src = open(os.path.join(root, "menu.cpp"), encoding="utf-8").read()
src = src[src.index("static const char *pad_button_name"):]
TOK = re.compile(r'//[^\n]*|/\*.*?\*/|"(?:[^"\\\n]|\\.)*"|\'(?:[^\'\\]|\\.)*\'|\s+|.', re.S)
SKIP = re.compile(r"(ov_log|GetEnvironmentVariableA|ProfileStringA|ProfileIntA|_stricmp|strstr|Begin|BeginTable|BeginChild|BeginTabBar|"
                  r"log_window|strcmp|strcat)\((?:[^()]*|[^()]*\([^()]*\)[^()]*)$")
# names, keys and technical texts that stay the same in every language
SAME = set("""Start|LB|RB|LT|RT|LS|RS|BACK|START|Enter|Return|Space|Tab|Backspace|UpArr|DownArr|LeftArr|RightArr|Insert|Delete|Home|End|PgUp|
PgDown|Pause|%sconfig.ini|controller|%.0f FPS|%.1f ms|%4.0f ms|Player 8|IPv6|IPv6:|FPS: %.1f|GPU: %s|lmnfig.ini|config.ini|%sSnowLauncher.ini|
Back / View|LB / RB / LT / RT|%.1f / %.1f MB|ms|EXVS Overlay |EXVS Overlay  %s""".replace("\n", "").split("|"))
SAME_START = ("Window ", "Dear ImGui - ", "Hide battle HUD based", "Upscaling: AMD Fidelity")   # "Window 1280 x 720": only its first word is a row
texts, cur, ctx, at = [], None, "", ""
for m in TOK.finditer(src):
    t = m.group()
    if t.startswith('"'):
        if cur is None: cur, at = [], ctx[-60:]
        cur.append(t[1:-1])
    elif t.isspace() or t.startswith("//") or t.startswith("/*"): continue
    else:
        if cur is not None: texts.append(("".join(cur), at)); cur = None
        ctx += t
SPEC = re.compile(r"%(?:%|[-+.\d]*(?:d|u|s|f|X))")
rows = [re.findall(r'"((?:[^"\\]|\\.)*)"', l) for l in open(os.path.join(root, "lang_table.h"), encoding="utf-8") if l.startswith("    {")]
table, bad, missing = {}, 0, []
for r in rows:
    if len(r) != 4: print("not 4 texts:", r); bad += 1; continue
    if r[0] in table: print("twice:", r[0]); bad += 1
    table[r[0]] = r[1:]
    for code, t in zip(("es", "zh", "ja"), r[1:]):
        if SPEC.findall(t) != SPEC.findall(r[0]): print(f"{code}: formats differ: {r[0][:70]} -> {t[:70]}"); bad += 1
        if "##" in t or not t.strip(): print(f"{code}: empty or with ##: {r[0][:70]}"); bad += 1
for s, at in texts:
    k = s.split("##")[0]
    if SKIP.search(at) or k.endswith((".ttc", ".ttf")) or not re.search(r"[A-Za-z]{2}", SPEC.sub("", k)) or k in SAME or k.startswith(SAME_START) and k != "Window": continue
    if k not in table and k not in missing: missing.append(k)
for k in missing: print("no translation:", k[:110])
print(f"{len(table)} rows, {len(missing)} missing, {bad} wrong")
sys.exit(1 if bad or missing else 0)
