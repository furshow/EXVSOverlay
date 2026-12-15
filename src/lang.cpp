// Menu languages (see lang.h).
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "menu.h"
#include "lang.h"
#include "lang_table.h"

namespace {
const int kRows = sizeof(kLang) / sizeof(kLang[0]);
const int kSlots = 2048;
static_assert(kRows * 2 < kSlots, "make kSlots bigger");
short g_slot[kSlots];   // row + 1, 0 = empty
int g_lang = -1;

uint32_t hash(const char *s, size_t n) { uint32_t h = 2166136261u; for (size_t i = 0; i < n; i++) h = (h ^ (uint8_t)s[i]) * 16777619u; return h; }

const char *find(const char *s, size_t n) {
    for (uint32_t i = hash(s, n) % kSlots; g_slot[i]; i = (i + 1) % kSlots) {
        const LangRow &r = kLang[g_slot[i] - 1];
        if (strncmp(r.en, s, n) == 0 && !r.en[n]) return r.t[g_lang - 1];
    }
    return nullptr;
}

int pick(const char *code) {
    return !_strnicmp(code, "es", 2) ? 1 : !_strnicmp(code, "zh", 2) ? 2 : !_strnicmp(code, "ja", 2) ? 3 : 0;
}
}  // namespace

int lang_id(void) {
    if (g_lang >= 0) return g_lang;
    char ini[MAX_PATH], v[16] = "";
    snprintf(ini, sizeof(ini), "%sEXVSLauncher.ini", ov_dir());
    const char *from = "the launcher";
    if (GetEnvironmentVariableA("EXVSOVERLAY_TEST_LANG", v, sizeof(v))) from = "the test";
    else GetPrivateProfileStringA("Launcher", "Language", "", v, sizeof(v), ini);
    int l = pick(v);
    if (!v[0]) {   // the launcher follows Windows then
        from = "Windows";
        const WORD id = PRIMARYLANGID(GetUserDefaultUILanguage());
        l = id == LANG_SPANISH ? 1 : id == LANG_CHINESE ? 2 : id == LANG_JAPANESE ? 3 : 0;
    }
    for (int i = 0; i < kRows; i++) {
        uint32_t h = hash(kLang[i].en, strlen(kLang[i].en)) % kSlots;
        while (g_slot[h]) h = (h + 1) % kSlots;
        g_slot[h] = (short)(i + 1);
    }
    g_lang = l;
    static const char *names[] = { "English", "Spanish", "Chinese", "Japanese" };
    ov_log("menu language: %s (from %s)", names[l], from);
    return g_lang;
}

void lang_use_english(void) { g_lang = 0; }

const char *tr(const char *en) {
    if (!en || lang_id() <= 0) return en;
    const char *t = find(en, strlen(en));
    return t ? t : en;
}

const char *tr_label(const char *en) {
    if (!en || lang_id() <= 0) return en;
    const char *id = strstr(en, "##");
    const char *t = find(en, id ? (size_t)(id - en) : strlen(en));
    if (!t) return en;
    static char buf[8][512]; static int at;
    char *b = buf[at = (at + 1) & 7];
    snprintf(b, sizeof(buf[0]), "%s###%s", t, en);
    return b;
}

int lang_rows(void) { return lang_id() > 0 ? kRows : 0; }
const char *lang_row(int i) { return kLang[i].t[lang_id() - 1]; }
