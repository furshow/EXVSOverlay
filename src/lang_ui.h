// Included by menu.cpp after the other headers: from here on "ImGui::" in that file is ImGuiTr, the same namespace
// with the functions that take a visible text replaced by ones that translate it first. New options only need a row
// in lang_table.h (tools/check_lang.py lists the missing ones).
#pragma once
#include <stdarg.h>
#include <string.h>
#include "imgui.h"
#include "imgui_internal.h"
#include "lang.h"

// Chinese and Japanese have no spaces to wrap at: line breaks between any two characters, except before the marks
// that can't start a line. width in pixels at the current font size. Returns the same pointer when not needed.
inline const char *lang_wrap(const char *s, float width) {
    if (lang_id() < LANG_ZH || width <= 0) return s;
    static char out[8192];
    ImFont *f = ImGui::GetFont(); const float k = ImGui::GetFontSize() / f->FontSize;
    size_t o = 0, line = 0, brk = 0; float x = 0, x_brk = 0; bool prev_cjk = false;
    while (*s && o + 8 < sizeof(out)) {
        unsigned c; const int n = ImTextCharFromUtf8(&c, s, nullptr); if (n <= 0) break;
        if (c == '\n') { out[o++] = '\n'; s += n; line = brk = o; x = x_brk = 0; prev_cjk = false; continue; }
        const bool cjk = c >= 0x2E80;
        static const char *no_start = "，。、！？；：）」』”％ーっゃゅょッャュョァィゥェォ.,:;!?)%";
        char one[8] = ""; memcpy(one, s, n < 7 ? n : 7);
        if (o > line && (cjk || prev_cjk || (o && out[o - 1] == ' ')) && c != ' ' && !strstr(no_start, one) &&
            !(o >= 3 && (!memcmp(out + o - 3, "（", 3) || !memcmp(out + o - 3, "「", 3) || !memcmp(out + o - 3, "“", 3)))) { brk = o; x_brk = x; }
        const float w = f->GetCharAdvance((ImWchar)c) * k;
        if (x + w > width && brk > line && c != ' ') {
            memmove(out + brk + 1, out + brk, o - brk); out[brk] = '\n'; o++;
            line = brk = brk + 1; x -= x_brk; x_brk = 0;
        }
        memcpy(out + o, s, n); o += n; s += n; x += w; prev_cjk = cjk;
    }
    out[o] = 0;
    return out;
}

namespace ImGuiTr {
using namespace ImGui;
inline bool Checkbox(const char *l, bool *v) { return ImGui::Checkbox(tr_label(l), v); }
inline bool Button(const char *l, const ImVec2 &s = ImVec2(0, 0)) { return ImGui::Button(tr_label(l), s); }
inline bool SliderFloat(const char *l, float *v, float a, float b, const char *f = "%.3f", ImGuiSliderFlags fl = 0) { return ImGui::SliderFloat(tr_label(l), v, a, b, f, fl); }
inline bool SliderInt(const char *l, int *v, int a, int b, const char *f = "%d", ImGuiSliderFlags fl = 0) { return ImGui::SliderInt(tr_label(l), v, a, b, f, fl); }
inline bool Combo(const char *l, int *v, const char *const items[], int n) {
    const char *t[16]; if (n > 16) n = 16;
    for (int i = 0; i < n; i++) t[i] = tr(items[i]);
    return ImGui::Combo(tr_label(l), v, t, n);
}
inline bool BeginCombo(const char *l, const char *preview, ImGuiComboFlags f = 0) { return ImGui::BeginCombo(tr_label(l), tr(preview), f); }
inline bool Selectable(const char *l, bool on) { return ImGui::Selectable(tr_label(l), on); }
inline bool BeginTabItem(const char *l, bool *open = nullptr, ImGuiTabItemFlags f = 0) { return ImGui::BeginTabItem(tr_label(l), open, f); }
inline void OpenPopup(const char *l) { ImGui::OpenPopup(tr_label(l)); }
inline bool BeginPopupModal(const char *l, bool *open, ImGuiWindowFlags f) { return ImGui::BeginPopupModal(tr_label(l), open, f); }
inline void TextUnformatted(const char *t) { ImGui::TextUnformatted(tr(t)); }
inline void TextUnformatted(const char *t, const char *end) { ImGui::TextUnformatted(t, end); }   // as is

// formatted texts: the format is translated; with a plain "%s" the text it shows is (status lines)
#define LANG_FMT(show) va_list a; va_start(a, fmt); const char *t; char b[1024]; \
    if (fmt[0] == '%' && fmt[1] == 's' && !fmt[2]) t = tr(va_arg(a, const char *)); \
    else { vsnprintf(b, sizeof(b), tr(fmt), a); t = b; } \
    va_end(a); show
inline void Text(const char *fmt, ...) { LANG_FMT(ImGui::TextUnformatted(t)); }
inline void TextDisabled(const char *fmt, ...) { LANG_FMT(ImGui::TextDisabled("%s", t)); }
inline void TextColored(const ImVec4 &c, const char *fmt, ...) { LANG_FMT(ImGui::TextColored(c, "%s", t)); }
inline void TextWrapped(const char *fmt, ...) { LANG_FMT(ImGui::TextWrapped("%s", lang_wrap(t, ImGui::GetContentRegionAvail().x))); }
#undef LANG_FMT
}  // namespace ImGuiTr
#define ImGui ImGuiTr
