// Menu languages. Every text is English in the code; tr() looks its translation up by that English text (lang_table.h).
// The language is the one chosen in EXVS Launcher (EXVSLauncher.ini [Launcher] Language: en, es, zh, ja; empty or no
// launcher = the Windows language, like the launcher does). Read once, at game start.
#pragma once

enum { LANG_EN, LANG_ES, LANG_ZH, LANG_JA };
int lang_id(void);
void lang_use_english(void);          // no font for the chosen language on this PC
const char *tr(const char *en);       // the translation, or the same pointer when there is none
const char *tr_label(const char *en); // for widgets: "translation###original", so ids never depend on the language
int lang_rows(void);
const char *lang_row(int i);          // row i in the current language (to know which glyphs the font needs)
