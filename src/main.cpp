// ZeroZip: a native Win32 window drawn with Direct2D in the Windows 11 style,
// driving the engine on a worker thread.
#define NOMINMAX
#include <windows.h>
#include <appmodel.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>
#include <windowsx.h>

#include <algorithm>
#include <cstring>
#include <atomic>
#include <cmath>
#include <deque>
#include <exception>
#include <memory>
#include <new>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "engine.h"
#include "gfx.h"
#include "resource.h"
#include "update.h"

#pragma comment(lib, "comctl32.lib")   // TaskDialogIndirect; the manifest asks for version 6

namespace {

constexpr UINT WM_APP_ANALYSIS = WM_APP + 1;   // lParam: AnalysisResult*
constexpr UINT WM_APP_DONE = WM_APP + 2;       // lParam: RunResult*
constexpr UINT WM_APP_FIT = WM_APP + 3;        // wParam: client height wanted, in pixels
constexpr UINT WM_APP_MENU = WM_APP + 4;       // wParam: how switching the right-click menu went
constexpr UINT WM_APP_TRAY = WM_APP + 5;       // the notification's icon
constexpr UINT_PTR kTick = 1;                  // frames while extracting
constexpr UINT_PTR kAnim = 2;                  // busy bar while a zip is read
constexpr UINT_PTR kCaret = 3;                 // the password field's caret blinking
constexpr size_t kMaxPassword = 256;
constexpr double GiB = 1024.0 * 1024 * 1024;
constexpr wchar_t kRunningMutex[] = L"ZeroZip.Running.{25DF0DBC-E33E-4208-B769-5F26377CC0CC}";   // the installer's AppMutex

// Segoe Fluent Icons / Segoe MDL2 Assets
constexpr wchar_t kGlyphFolder[] = L"\xE8B7", kGlyphDrive[] = L"\xEDA2",
                  kGlyphCheck[] = L"\xE73E", kGlyphError[] = L"\xEB90", kGlyphWarning[] = L"\xE7BA",
                  kGlyphPause[] = L"\xE769", kGlyphPlay[] = L"\xE768",
                  kGlyphClose[] = L"\xE711", kGlyphStop[] = L"\xE71A", kGlyphLock[] = L"\xE72E", kGlyphEye[] = L"\xE7B3", kGlyphEyeOff[] = L"\xED1A";

enum class Screen { Home, Reading, Ready, Running, End };
enum class EndKind { Done, Stopped, Problem, CantOpen };
enum Id { kNone, kBrowse, kChange, kCancel, kExtract, kPause, kStop, kOpen, kAnother, kResume, kRetry, kMenu, kPassword, kReveal, kUpdates, kUpdate, kKeepOld, kUnfinished0, kUnfinished1, kUnfinished2 };
enum class Kind { Primary, Ghost, Icon };
enum class Tone { Good, Warn, Bad };

struct Hit { int id; D2D1_RECT_F r; bool enabled; };
struct AnalysisResult { unsigned seq; bool ok; Analysis a; std::wstring err; };
struct RunResult {
    bool ok, stopped;
    std::wstring err;
    size_t lost = 0;             // files the run skipped as lost, their total size and the first one's name
    uint64_t lostBytes = 0;
    std::wstring lostName;
};

HWND g_hwnd;
Gfx g_gfx;
Microsoft::WRL::ComPtr<ITaskbarList3> g_taskbar;

Screen g_screen = Screen::Home;
EndKind g_end = EndKind::Done;
std::wstring g_endText, g_endTitle, g_zip, g_zipName, g_zipDest;   // the zip being read, what to call it, and the folder asked for
Analysis g_a;
bool g_extractAfterUnlock = false;          // Extract was pressed on a password: carry on to extracting if it works
bool g_namesHidden = false;                 // a RAR whose file names are encrypted: nothing is known until it's unlocked
std::wstring g_password;                    // for the archive on screen only; wiped when it's left, never saved
bool g_keepOld = false;                     // rename the folder's own files instead of replacing them; for the archive on screen
size_t g_lostCount = 0;                     // what the last run reported as lost, for the end screen
uint64_t g_lostBytes = 0;
std::wstring g_lostName;
bool g_resumeNow = false;                   // Resume was pressed: extract once it's read, if nothing new needs a say
Analysis g_accepted;                        // ... and what had been agreed to when the run started
std::wstring g_otherDrive;                  // when it doesn't fit: the line naming a drive it would fit on
bool g_tray = false;                        // the notification's icon is in the tray
bool g_showPw = false, g_caretOn = false, g_caretTimer = false, g_active = true;
std::atomic<int> g_reading{0};
unsigned g_readSeq = 0;                     // only the latest read's result is used
ULONGLONG g_animStart = 0;

Extractor g_ex;
std::thread g_worker;
bool g_running = false, g_paused = false, g_closing = false;
std::mutex g_mu;
Progress g_shared;                 // written by the worker
Progress g_prog;                   // the window's copy
// The speed graph is drawn against the job's progress, like Windows' copy dialog: the left edge is 0%, the
// right edge 100%, and the curve ends where the job is. Samples are taken on a clock that stops while paused.
struct Sample { double t, rate; uint64_t bytes; };
std::deque<Sample> g_samples;                      // one every quarter second of run time, the last few
struct TracePoint { double frac, rate; };
std::vector<TracePoint> g_trace;                   // the whole run: progress 0..1 and a smoothed speed
double g_clock = 0;                                // seconds extracting, not counting pauses
ULONGLONG g_clockAt = 0;
double g_rate = 0;                                 // a slower average, for the time remaining
double g_shownRate = 0;                            // the speed in the graph's corner
double g_top = 0;                                  // top of the graph, easing towards the visible peak
constexpr double kStep = .25;
std::wstring g_titleLabel;                          // what the title bar shows now, so it's only set when it changes

std::vector<Hit> g_hits;
int g_hover = kNone, g_press = kNone, g_focus = kNone;
bool g_keyboard = false;           // show the focus ring only after Tab
int g_fitAsked = 0;                // last height asked for, so a clamped window isn't asked again
struct Drive { std::wstring name; uint64_t free, total; };
bool g_menu = false;               // "Extract with ZeroZip" is on the right-click menu
bool g_menuBusy = false;           // waiting on Windows to add or remove it
std::wstring g_menuNote;           // why it couldn't be turned on
std::vector<Drive> g_drives;       // fixed drives, shown on the home screen
struct Job { std::wstring path, name; };
std::vector<Job> g_unfinished;     // stopped runs, shown on the home screen

// ---- text ------------------------------------------------------------------------

std::wstring Fmt(double b, int decimals = -1) {
    bool neg = b < 0;
    b = std::fabs(b);
    struct Unit { const wchar_t* name; double size; } units[] = {{L"GB", GiB}, {L"MB", 1024.0 * 1024}, {L"KB", 1024.0}};
    wchar_t s[32];
    for (auto& u : units) {
        if (b < u.size * 0.95) continue;
        double v = b / u.size;
        swprintf_s(s, L"%s%.*f %s", neg ? L"−" : L"", decimals >= 0 ? decimals : (v >= 100 ? 0 : 1), v, u.name);
        return s;
    }
    swprintf_s(s, L"%s%.0f bytes", neg ? L"−" : L"", b);
    return s;
}

std::wstring Num(uint64_t n) {
    std::wstring s = std::to_wstring(n);
    for (int i = int(s.size()) - 3; i > 0; i -= 3) s.insert(size_t(i), 1, L',');
    return s;
}

std::wstring Words(uint64_t ms) {
    uint64_t s = (ms + 500) / 1000, m = s / 60, h = m / 60;
    wchar_t b[32];
    if (s < 60) swprintf_s(b, L"%llus", s);
    else if (!h) swprintf_s(b, L"%llum %llus", m, s % 60);
    else swprintf_s(b, L"%lluh %llum", h, m % 60);
    return b;
}

std::wstring Leaf(const std::wstring& name) {
    std::wstring n = name;
    while (!n.empty() && (n.back() == L'/' || n.back() == L'\\')) n.pop_back();
    size_t k = n.find_last_of(L"/\\");
    return k == std::wstring::npos ? n : n.substr(k + 1);
}

std::wstring Plural(size_t n, const wchar_t* one, const wchar_t* many) {
    return (n == 1 ? std::wstring(L"1 ") + one : Num(n) + L" " + many);
}

// A path cut down in the middle to fit about `width` DIPs of caption text.
std::wstring Compact(const std::wstring& path, float width) {
    wchar_t out[MAX_PATH];
    UINT chars = UINT(std::clamp(width / 6.6f, 12.f, float(MAX_PATH - 1)));
    if (path.size() < chars || !PathCompactPathExW(out, path.c_str(), chars, 0)) return path;
    return out;
}

// A drive as "C:".
std::wstring DriveName(const std::wstring& vol) {
    if (vol.size() >= 2 && vol[1] == L':') return std::wstring(1, wchar_t(towupper(vol[0]))) + L":";
    return vol.empty() ? L"the drive" : vol;
}

std::wstring VolumeName() { return DriveName(g_a.volume); }

// The folder a file is in.
std::wstring FolderOf(const std::wstring& path) {
    size_t k = path.find_last_of(L'\\');
    if (k == std::wstring::npos) return path;
    std::wstring f = path.substr(0, k);
    if (f.size() == 2 && f[1] == L':') f += L'\\';
    return f;
}

// ---- drawing pieces ----------------------------------------------------------------

constexpr float kWidth = 520;   // the window's fixed width; its height follows what's on screen
constexpr float kPad = 24;
constexpr float kButtonH = 36;

D2D1_RECT_F R(float x, float y, float w, float h) { return D2D1::RectF(x, y, x + w, y + h); }

D2D1_RECT_F Card(const D2D1_RECT_F& r) {
    g_gfx.Fill(r, g_gfx.theme.card, 12);
    g_gfx.Stroke(r, g_gfx.theme.cardLine, 12);
    return r;
}

float ButtonWidth(const std::wstring& label, Kind kind) {
    if (kind == Kind::Icon) return kButtonH;
    float text = g_gfx.TextWidth(label, Font::BodyStrong);
    return 20 + text + 20;
}

// Pill buttons: a mint primary one, ghost ones for the rest, and square-ish icon ones.
void Button(int id, float x, float y, const std::wstring& label, Kind kind, bool enabled = true,
            const wchar_t* glyph = nullptr) {
    const Theme& t = g_gfx.theme;
    D2D1_RECT_F r = R(x, y, ButtonWidth(label, kind), kButtonH);
    g_hits.push_back({id, r, enabled});
    bool hover = enabled && g_hover == id, press = hover && g_press == id;
    float radius = kButtonH / 2;
    if (press) r = D2D1::RectF(r.left + 1, r.top + 1, r.right - 1, r.bottom - 1);   // a slight press-in
    D2D1_COLOR_F ink = t.text1;
    bool solid = kind == Kind::Primary;
    if (solid) {
        D2D1_COLOR_F bg = hover ? t.accentHover : t.accent;
        if (!enabled) bg.a = .3f;
        g_gfx.Fill(r, bg, radius);
        ink = t.accentInk;
    } else {
        g_gfx.Fill(r, hover ? t.ghostHover : t.ghost, radius);
        g_gfx.Stroke(r, t.ghostLine, radius);
        if (!enabled) ink = t.textDisabled;
    }
    float h = r.bottom - r.top;
    if (kind == Kind::Icon) {
        g_gfx.Text(glyph, Font::Icon16, R(r.left, r.top + (h - 16) / 2, r.right - r.left, 18), ink, Align::Center);
    } else {
        g_gfx.Text(label, Font::BodyStrong, R(r.left, r.top + (h - 20) / 2, r.right - r.left, 20), ink, Align::Center);
    }
    if (g_keyboard && g_focus == id)
        g_gfx.Stroke(D2D1::RectF(r.left - 3, r.top - 3, r.right + 3, r.bottom + 3), t.accentLine, radius + 3, 2);
}

// A row of buttons ending at `right`, the last one primary.
void Buttons(float right, float y, const std::vector<std::pair<int, std::wstring>>& buttons, Kind last, bool lastEnabled = true) {
    auto kind = [&](size_t i) { return i + 1 == buttons.size() ? last : Kind::Ghost; };
    float x = right + 8;
    for (size_t i = 0; i < buttons.size(); i++) x -= ButtonWidth(buttons[i].second, kind(i)) + 8;
    for (size_t i = 0; i < buttons.size(); i++) {   // left to right, so Tab goes the way they read
        Button(buttons[i].first, x, y, buttons[i].second, kind(i), i + 1 == buttons.size() ? lastEnabled : true);
        x += ButtonWidth(buttons[i].second, kind(i)) + 8;
    }
}

void Switch(int id, float x, float y, bool on) {
    const Theme& t = g_gfx.theme;
    D2D1_RECT_F r = R(x, y, 40, 22);
    if (on) g_gfx.Fill(r, g_hover == id ? t.accentHover : t.accent, 11);
    else {
        g_gfx.Fill(r, g_hover == id ? t.ghostHover : t.ghost, 11);
        g_gfx.Stroke(r, t.ghostLine, 11);
    }
    g_gfx.Circle({on ? r.right - 11 : r.left + 11, y + 11}, 7, on ? t.accentInk : t.text2);
    if (g_keyboard && g_focus == id) g_gfx.Stroke(D2D1::RectF(r.left - 3, r.top - 3, r.right + 3, r.bottom + 3), t.accentLine, 14, 2);
}

// A coloured pill with a glyph, for the verdict and notices. Returns its height.
float Badge(float x, float y, Tone tone, const std::wstring& text) {
    const Theme& t = g_gfx.theme;
    D2D1_COLOR_F fg = t.accent, tint = t.accentTint, line = t.accentLine;
    const wchar_t* glyph = kGlyphCheck;
    if (tone == Tone::Warn) { fg = t.warn; tint = t.warnTint; line = t.warnLine; glyph = kGlyphWarning; }
    if (tone == Tone::Bad) { fg = t.danger; tint = t.dangerTint; line = t.dangerLine; glyph = kGlyphError; }
    D2D1_RECT_F r = R(x, y, g_gfx.TextWidth(text, Font::BodyStrong) + 28 + 12, 26);
    g_gfx.Fill(r, tint, 13);
    g_gfx.Stroke(r, line, 13);
    g_gfx.Text(glyph, Font::Icon16, R(x + 9, y + 5, 18, 18), fg);
    g_gfx.Text(text, Font::BodyStrong, R(x + 28, y + 3, r.right - x - 28, 20), fg);
    return 26;
}

// A notice: a badge, and if there's more to say, a line of text under it.
float Notice(float x, float y, float w, Tone tone, const std::wstring& title, const std::wstring& text) {
    float h = Badge(x, y, tone, title);
    if (!text.empty()) h += 6 + g_gfx.Text(text, Font::Body, R(x + 2, y + h + 6, w - 2, 200), g_gfx.theme.text2, Align::Left, true);
    return h;
}

// Text in a few colours on one line, cut off with an ellipsis where it runs out of room.
void Pieces(float x, float y, float w, const std::vector<std::pair<std::wstring, D2D1_COLOR_F>>& pieces) {
    float right = x + w;
    for (auto& [text, color] : pieces) {
        float tw = g_gfx.TextWidth(text, Font::Body);
        g_gfx.Text(text, Font::Body, R(x, y, std::min(tw + 1, right - x), 20), color);
        x += tw;
        if (x >= right) break;
    }
}

void Detail(float x, float y, float w, const std::wstring& label, const std::wstring& value) {
    g_gfx.Text(label, Font::Body, R(x, y, 130, 20), g_gfx.theme.text3);
    g_gfx.Text(value, Font::Body, R(x + 130, y, w - 130, 20), g_gfx.theme.text1);
}

// The size line under an archive's name: "7 files · 2.9 MB, extracts to 7.3 MB".
std::wstring SizeLine(const Analysis& a) {
    if (a.problemCount && !a.files) return Fmt(double(a.zipBytes));   // nothing in it can be listed
    std::wstring s = Plural(a.files, L"file", L"files");
    if (a.parts > 1) s += L" · " + Plural(a.parts, L"part", L"parts");
    return s + L" · " + Fmt(double(a.zipBytes)) + L", extracts to " + Fmt(double(a.unpacked));
}

// A path cut down in the middle to fit `maxW` DIPs in font `f`.
std::wstring FitPath(const std::wstring& path, Font f, float maxW) {
    if (g_gfx.TextWidth(path, f) <= maxW) return path;
    wchar_t out[MAX_PATH];
    for (UINT chars = UINT(std::min<size_t>(path.size(), MAX_PATH - 1)); chars >= 8; chars--)
        if (PathCompactPathExW(out, path.c_str(), chars, 0) && g_gfx.TextWidth(out, f) <= maxW) return out;
    return path;
}

// ---- screens ---------------------------------------------------------------------------

bool CanExtract() {
    return g_a.problemCount == 0 && g_a.minFree >= int64_t(g_a.margin) && g_reading == 0 && (!g_a.encrypted || g_a.passwordOk);
}

// A password is asked for, and the field has the keyboard.
bool Locked() { return g_screen == Screen::Ready && g_a.encrypted && !g_a.passwordOk; }

// Extract is for a password to test while one is asked for (it goes on by itself if the password works), else for the plan.
bool ExtractEnabled() { return Locked() ? !g_password.empty() && g_reading == 0 : CanExtract(); }
bool Editing() { return Locked() && g_focus == kPassword; }

void Wipe(std::wstring& s) {
    if (!s.empty()) SecureZeroMemory(s.data(), s.size() * sizeof(wchar_t));
    s.clear();
}

void WipePassword() { Wipe(g_password); }

// The password field, drawn by hand like the rest. Returns its height.
constexpr float kFieldH = 44;

float DrawLock(float x, float y, float w) {
    const Theme& t = g_gfx.theme;
    D2D1_RECT_F f = Card(R(x, y, w, kFieldH));
    g_hits.push_back({kPassword, f, true});
    bool focus = g_focus == kPassword;
    if (focus) g_gfx.Stroke(f, t.accent, 12, 1.5f);
    if (focus && g_keyboard) g_gfx.Stroke(D2D1::RectF(f.left - 3, f.top - 3, f.right + 3, f.bottom + 3), t.accentLine, 15, 2);
    g_gfx.Text(kGlyphLock, Font::Icon16, R(x + 16, y + 13, 18, 18), t.text2);

    D2D1_RECT_F eye = R(f.right - 8 - 32, y + 6, 32, 32);   // show or hide the characters
    g_hits.push_back({kReveal, eye, true});
    if (g_hover == kReveal) g_gfx.Fill(eye, t.ghostHover, 8);
    g_gfx.Text(g_showPw ? kGlyphEyeOff : kGlyphEye, Font::Icon16, R(eye.left, eye.top + 7, 32, 18),
               g_hover == kReveal || g_showPw ? t.text1 : t.text2, Align::Center);
    if (g_keyboard && g_focus == kReveal)
        g_gfx.Stroke(D2D1::RectF(eye.left - 3, eye.top - 3, eye.right + 3, eye.bottom + 3), t.accentLine, 11, 2);

    float left = x + 46, right = eye.left - 4, avail = right - left;
    std::wstring shown = g_showPw ? g_password : std::wstring(g_password.size(), L'•');
    float tw = shown.empty() ? 0 : g_gfx.TextWidth(shown, Font::Body);
    float shift = std::max(0.f, tw - avail + 3);   // a long one slides left, so the caret stays in view
    g_gfx.PushClip(R(left, y + 2, avail + 2, kFieldH - 4));
    if (shown.empty()) g_gfx.Text(L"Password", Font::Body, R(left, y + 12, avail, 20), t.text3);
    else g_gfx.Text(shown, Font::Body, R(left - shift, y + 12, tw + 8, 20), t.text1);
    if (focus && g_active && g_caretOn) g_gfx.Line({left + tw - shift + 1, y + 12}, {left + tw - shift + 1, y + 32}, t.text1, 1.5f);
    g_gfx.PopClip();
    Wipe(shown);
    return kFieldH;
}

float DrawHome(float W) {
    const Theme& t = g_gfx.theme;
    float w = W - 2 * kPad;
    // The dashed area is the drop zone itself.
    constexpr float zoneH = 176;
    g_gfx.Stroke(R(kPad, kPad, w, zoneH), t.dashed, 14, 1.5f, true);
    float cx = kPad + w / 2, y = kPad + 36;
    g_gfx.Text(L"Drop a zip or RAR here", Font::Subtitle, R(kPad, y, w, 28), t.text1, Align::Center);
    g_gfx.Text(L"It's deleted as it extracts, so its files fit on a nearly full drive.", Font::Body, R(kPad + 12, y + 34, w - 24, 20), t.text2,
               Align::Center);
    std::wstring choose = L"Choose file";
    Button(kBrowse, cx - ButtonWidth(choose, Kind::Primary) / 2, y + 72, choose, Kind::Primary);
    y = kPad + zoneH + 16;

    if (!g_unfinished.empty()) {   // stopped runs, to carry on with
        constexpr float jobH = 56;
        size_t n = g_unfinished.size();
        float jobsH = float(n) * jobH + float(n - 1);
        Card(R(kPad, y, w, jobsH));
        std::wstring resume = L"Resume";
        float bx = kPad + w - 18 - ButtonWidth(resume, Kind::Ghost), textW = bx - 12 - (kPad + 18);
        for (size_t i = 0; i < n; i++) {
            if (i) {
                g_gfx.Line({kPad + 1, y}, {kPad + w - 1, y}, t.cardLine);
                y += 1;
            }
            g_gfx.Text(g_unfinished[i].name, Font::BodyStrong, R(kPad + 18, y + 9, textW, 20), t.text1);
            g_gfx.Text(FitPath(FolderOf(g_unfinished[i].path), Font::Caption, textW), Font::Caption, R(kPad + 18, y + 31, textW, 16),
                       t.text2);
            Button(kUnfinished0 + int(i), bx, y + (jobH - kButtonH) / 2, resume, Kind::Ghost);
            y += jobH;
        }
        y += 12;
    }

    // Right-click menu and Updates share one card; each row toggles its own switch.
    constexpr float rowH = 64;
    Card(R(kPad, y, w, 2 * rowH + 1));
    float switchX = kPad + w - 18 - 40;
    D2D1_RECT_F menu = R(kPad, y, w, rowH);   // the whole row toggles it
    g_hits.push_back({kMenu, menu, !g_menuBusy});
    g_gfx.Text(L"Right-click menu", Font::BodyStrong, R(kPad + 18, y + 13, w - 100, 20), t.text1);
    if (g_menuBusy) g_gfx.Text(L"Waiting for Windows…", Font::Caption, R(kPad + 18, y + 34, w - 100, 16), t.text2);
    else if (!g_menuNote.empty()) g_gfx.Text(g_menuNote, Font::Caption, R(kPad + 18, y + 34, w - 100, 16), t.warn);
    else g_gfx.Text(L"\"Extract with ZeroZip\" on zips and RARs", Font::Caption, R(kPad + 18, y + 34, w - 100, 16), t.text2);
    Switch(kMenu, switchX, y + (rowH - 22) / 2, g_menu);
    y += rowH;
    g_gfx.Line({kPad + 1, y}, {kPad + w - 1, y}, t.cardLine);
    y += 1;
    D2D1_RECT_F updates = R(kPad, y, w, rowH);   // the whole row toggles the daily check
    g_hits.push_back({kUpdates, updates, !upd::Installing()});
    g_gfx.Text(L"Updates", Font::BodyStrong, R(kPad + 18, y + 13, w - 100, 20), t.text1);
    g_gfx.Text(upd::Caption(), Font::Caption, R(kPad + 18, y + 34, w - 100, 16), upd::Ready() ? t.accent : t.text2);
    if (upd::Downloading()) {   // a thin mint bar under the caption
        const float bw = w - 100;
        g_gfx.Fill(R(kPad + 18, y + 54, bw, 3), t.cardLine, 1.5f);
        if (upd::Percent() > 0) g_gfx.Fill(R(kPad + 18, y + 54, std::max(3.f, bw * float(upd::Percent()) / 100.f), 3), t.accent, 1.5f);
    }
    Switch(kUpdates, switchX, y + (rowH - 22) / 2, upd::On());
    if (upd::Ready())
        Button(kUpdate, switchX - 14 - ButtonWidth(L"Update", Kind::Primary), y + (rowH - kButtonH) / 2, L"Update", Kind::Primary,
               !upd::Installing());
    y += rowH;
    if (g_drives.empty()) return y;

    // The drives: quiet bars, amber only when one is nearly full.
    y += 12;
    constexpr float driveH = 62;
    float h = float(g_drives.size()) * driveH + float(g_drives.size() - 1);
    Card(R(kPad, y, w, h));
    float ry = y, bx = kPad + 18, bw = w - 36;
    for (size_t i = 0; i < g_drives.size(); i++) {
        const Drive& d = g_drives[i];
        if (i) {
            g_gfx.Line({kPad + 1, ry}, {kPad + w - 1, ry}, t.cardLine);
            ry += 1;
        }
        float used = 1 - float(double(d.free) / double(d.total));
        bool low = double(d.free) < double(d.total) * .1;
        g_gfx.Text(d.name, Font::Body, R(bx, ry + 12, 140, 20), t.text1);
        g_gfx.Text(Fmt(double(d.free)) + L" free of " + Fmt(double(d.total)), Font::Caption, R(bx, ry + 14, bw, 16), t.text2, Align::Right);
        g_gfx.Fill(R(bx, ry + 40, bw, 6), D2D1::ColorF(1, 1, 1, .06f), 3);
        g_gfx.Fill(R(bx, ry + 40, std::max(6.f, bw * used), 6), low ? t.warn : D2D1::ColorF(1, 1, 1, .22f), 3);
        ry += driveH;
    }
    return y + h;
}

void BusyBar(float x, float y, float w) {
    const Theme& t = g_gfx.theme;
    g_gfx.Fill(R(x, y, w, 6), t.track, 3);
    float phase = float((GetTickCount64() - g_animStart) % 1600) / 1600.f;
    float seg = w * .32f, pos = -seg + phase * (w + seg);
    float a = std::max(x, x + pos), b = std::min(x + w, x + pos + seg);
    if (b > a) g_gfx.Fill(D2D1::RectF(a, y, b, y + 6), t.accent, 3);
}

float DrawReading(float W) {
    float w = W - 2 * kPad;
    g_gfx.Text(g_zipName, Font::Subtitle, R(kPad, kPad, w, 28), g_gfx.theme.text1);
    g_gfx.Text(L"Reading its list of files\u2026", Font::Body, R(kPad, kPad + 32, w, 20), g_gfx.theme.text2);
    BusyBar(kPad, kPad + 66, w);
    Buttons(W - kPad, kPad + 92, {{kCancel, L"Cancel"}}, Kind::Ghost);
    return kPad + 92 + kButtonH;
}

float DrawReady(float W) {
    const Theme& t = g_gfx.theme;
    const Analysis& a = g_a;
    float x = kPad, w = W - 2 * kPad, y = kPad;
    bool locked = a.encrypted && !a.passwordOk, unlocked = a.encrypted && a.passwordOk;
    float badgeW = unlocked ? g_gfx.TextWidth(L"Unlocked", Font::BodyStrong) + 40 : 0;   // as Badge sizes itself
    g_gfx.Text(a.name, Font::Subtitle, R(x, y, w - (unlocked ? badgeW + 12 : 0), 28), t.text1);
    if (unlocked) Badge(x + w - badgeW, y + 1, Tone::Good, L"Unlocked");
    if (g_namesHidden)
        g_gfx.Text(L"Its file names are hidden until you enter the password", Font::Body, R(x, y + 32, w, 20), t.text2);
    else
        g_gfx.Text(SizeLine(a), Font::Body, R(x, y + 32, w, 20), t.text2);
    y += 52 + 16;

    if (locked) {   // a password is asked for; Extract tests it, and carries on if it works
        y += DrawLock(x, y, w);
        if (a.badPassword) {
            g_gfx.Text(L"That password didn't work. Nothing was changed.", Font::Caption, R(x, y + 8, w, 16), t.danger);
            y += 8 + 16;
        }
        y += 16;
        if (g_namesHidden) {   // no list, no plan: nothing more until it's unlocked
            Buttons(W - kPad, y, {{kCancel, L"Cancel"}, {kExtract, L"Extract"}}, Kind::Primary, ExtractEnabled());
            return y + kButtonH;
        }
    }

    std::wstring vol = VolumeName();
    if (a.problemCount) {
        std::wstring msg;
        for (size_t i = 0; i < std::min<size_t>(a.problems.size(), 3); i++)
            msg += (i ? L"\n" : L"") + Leaf(a.problems[i].name) + L": " + a.problems[i].reason;
        y += Notice(x, y, w, Tone::Bad, a.rar ? L"Can't extract this RAR" : L"Can't extract this zip", msg) + 10;
    } else {
        // The space row: whether it fits and what it needs.
        bool fits = a.minFree >= int64_t(a.margin);
        D2D1_COLOR_F tone = fits ? t.accent : t.warn;
        uint64_t need = a.freeBytes > uint64_t(std::max<int64_t>(a.minFree, 0)) ? a.freeBytes - uint64_t(std::max<int64_t>(a.minFree, 0)) : 0;
        g_gfx.Text(fits ? kGlyphCheck : kGlyphWarning, Font::Icon12, R(x, y + 4, 14, 14), tone);
        g_gfx.Text(fits ? L"Fits on " + vol : L"Not enough space", Font::Body, R(x + 20, y, w - 20, 20), fits ? t.text1 : t.warn);
        g_gfx.Text(fits ? L"uses " + Fmt(double(need)) + L" of " + Fmt(double(a.freeBytes)) + L" free"
                        : L"Free up " + Fmt(double(int64_t(a.margin) - a.minFree)) + L" more on " + vol,
                   Font::Caption, R(x, y + 2, w, 16), fits ? t.text2 : t.warn, Align::Right);
        y += 20;
        if (!fits && !g_otherDrive.empty()) {
            g_gfx.Text(g_otherDrive, Font::Caption, R(x + 20, y + 4, w - 20, 16), t.text2);
            y += 4 + 16;
        }
        y += 12;
    }
    if (a.lostCount)
        y += Notice(x, y, w, Tone::Warn, a.lostCount == 1 ? Leaf(a.lost) + L" was lost last time and will be skipped"
                                                          : Num(a.lostCount) + L" files were lost earlier and will be skipped",
                    L"") + 10;
    else if (a.resuming)
        y += Notice(x, y, w, Tone::Good, L"Resuming where it stopped", L"") + 10;
    if (!a.sameVolume)
        y += Notice(x, y, w, Tone::Warn, a.rar ? L"The RAR and the folder are on different drives" : L"The zip and the folder are on different drives",
                    L"Deleting it won't free space on the folder's drive, so that drive needs room for every file.") + 10;
    if (a.solidRisk)
        y += Notice(x, y, w, Tone::Warn, L"Solid RAR: let it finish",
                    L"It can only be read from the start. Once its first part is deleted, you can pause it, but not stop and resume it.") + 10;
    if (a.punchFiles) {
        std::wstring names;
        for (auto& n : a.punchNames) names += (names.empty() ? L"" : L", ") + Leaf(n);
        if (a.punchFiles > a.punchNames.size()) names += L"…";
        y += Notice(x, y, w, Tone::Warn, Plural(a.punchFiles, L"file is", L"files are") + L" bigger than the free space",
                    names + L". Each is removed from the zip as it extracts, so a power cut during one loses that file.") + 10;
    }
    if (!a.problemCount && (a.replaced || a.sameSize)) {   // what happens to the folder's own files, and the choice
        if (g_keepOld) {
            y += Notice(x, y, w, Tone::Good, L"Old files are kept",
                        L"Any that differ from the archive's are renamed, like \"config (old).ini\".") + 10;
        } else if (a.replaced) {
            std::wstring text;
            for (auto& n : a.replaceNames) text += (text.empty() ? L"" : L", ") + Leaf(n);
            if (a.replaced > a.replaceNames.size()) text += L"…";
            else if (a.sameSize) text += L".";
            if (a.sameSize)
                text += L" " + Num(a.sameSize) + L" more with the same name and size " +
                        (a.sameSize == 1 ? L"is checked, and replaced if it differs." : L"are checked, and replaced if they differ.");
            y += Notice(x, y, w, Tone::Warn, Plural(a.replaced, L"file", L"files") + L" in the folder will be replaced", text) + 10;
        } else {
            y += Notice(x, y, w, Tone::Good, Plural(a.sameSize, L"file is", L"files are") + L" already in the folder",
                        a.sameSize == 1 ? L"It's checked, and replaced if it differs." : L"They're checked, and any that differ are replaced.") + 10;
        }
        D2D1_RECT_F keep = Card(R(x, y, w, 44));   // the whole row toggles it
        g_hits.push_back({kKeepOld, keep, true});
        g_gfx.Text(L"Keep the old files", Font::Body, R(x + 18, y + 12, w - 100, 20), t.text1);
        Switch(kKeepOld, x + w - 18 - 40, y + 11, g_keepOld);
        y += 44 + 10;
    }
    y += 8;

    std::wstring change = L"Change";
    float cw = ButtonWidth(change, Kind::Ghost);
    D2D1_RECT_F in = Card(R(x, y, w, 72));
    float pathW = in.right - in.left - 52 - cw - 24;
    g_gfx.Text(kGlyphFolder, Font::Icon20, R(in.left + 16, in.top + 20, 24, 24), t.text2);
    g_gfx.Text(L"Extract to", Font::Caption, R(in.left + 50, in.top + 12, pathW, 16), t.text3);
    g_gfx.Text(FitPath(a.dest, Font::Mono, pathW), Font::Mono, R(in.left + 50, in.top + 32, pathW, 18), t.text1);
    Button(kChange, in.right - 14 - cw, in.top + (in.bottom - in.top - kButtonH) / 2, change, Kind::Ghost);
    y += 72 + 18;

    g_gfx.Text(a.parts > 1 ? L"Its parts are deleted as it extracts."
               : a.rar     ? L"The RAR is deleted once it's extracted."
                           : L"The zip is deleted as it extracts.",
               Font::Caption,
               R(x, y + 10, w - 200, 16), t.text2);
    Buttons(W - kPad, y, {{kCancel, L"Cancel"}, {kExtract, L"Extract"}}, Kind::Primary, ExtractEnabled());
    return y + kButtonH;
}

// Speed against progress: the area grows left to right and ends at the current percent, level with the progress bar.
void SpeedGraph(const D2D1_RECT_F& box) {
    const Theme& t = g_gfx.theme;
    D2D1_RECT_F in = Card(box);
    D2D1_RECT_F r = D2D1::RectF(in.left + 12, in.top + 10, in.right - 12, in.bottom - 10);
    D2D1_RECT_F plot = D2D1::RectF(r.left, r.top + 26, r.right, r.bottom);   // room for the label above the curve
    for (int i = 1; i < 3; i++) {
        float gy = plot.top + (plot.bottom - plot.top) * float(i) / 3;
        g_gfx.Line({r.left, gy}, {r.right, gy}, D2D1::ColorF(1, 1, 1, .035f));
    }
    std::wstring speed = L"Speed";
    g_gfx.Text(speed, Font::Caption, R(r.left, r.top, 60, 16), t.text2);
    float lx = r.left + g_gfx.TextWidth(speed, Font::Caption) + 8;
    if (g_trace.size() < 3 || g_top == 0) {
        if (!g_paused) g_gfx.Text(L"Measuring\u2026", Font::Caption, R(lx, r.top, r.right - lx, 16), t.text3);
        else g_gfx.Text(L"Paused", Font::Caption, R(lx, r.top, r.right - lx, 16), t.warn);
        return;
    }
    double curF = g_prog.bytesTotal ? std::clamp(double(g_prog.bytesDone) / double(g_prog.bytesTotal), 0.0, 1.0) : 0;
    float width = r.right - r.left;
    auto at = [&](double f, double v) {
        return D2D1::Point2F(r.left + float(f) * width, plot.bottom - float(std::min(v / g_top, 1.0)) * (plot.bottom - plot.top));
    };
    std::vector<D2D1_POINT_2F> pts;
    for (auto& tp : g_trace)
        if (tp.frac < curF) pts.push_back(at(tp.frac, tp.rate));
    D2D1_POINT_2F end = at(curF, g_trace.back().rate);   // the tip is always at the current percent
    if (pts.empty() || end.x > pts.back().x + .5f) pts.push_back(end);
    else end = pts.back();
    D2D1_COLOR_F line = g_paused ? t.warn : t.accent;
    if (pts.size() >= 2) {
        g_gfx.PushClip(D2D1::RectF(r.left, r.top, r.right + 6, r.bottom));
        g_gfx.Area(plot, pts, line, D2D1::ColorF(line.r, line.g, line.b, .16f));
        g_gfx.PopClip();
        g_gfx.Circle(end, 4.5f, t.card);
        g_gfx.Circle(end, 3, line);
    }
    if (g_paused) g_gfx.Text(L"Paused", Font::Caption, R(lx, r.top, r.right - lx, 16), t.warn);
    else g_gfx.Text(Fmt(g_shownRate) + L"/s", Font::Caption, R(lx, r.top, r.right - lx, 16), t.text1);
}

// The percent in the title and in the heading, so they never disagree: whole numbers, one decimal below 10%,
// rounded down, and 100% only once everything is done.
std::wstring PctText(const Progress& p) {
    double v = p.bytesTotal ? std::clamp(double(p.bytesDone) / double(p.bytesTotal), 0.0, 1.0) * 100 : 0;
    bool finished = p.total && p.done >= p.total;
    wchar_t s[16];
    if (finished) v = 100;
    else v = std::min(v, 99.9);
    if (v < 10) swprintf_s(s, L"%.1f%%", std::floor(v * 10) / 10);
    else swprintf_s(s, L"%.0f%%", std::floor(v));
    return s;
}

float DrawRunning(float W) {
    const Theme& t = g_gfx.theme;
    const Progress& p = g_prog;
    float x = kPad, w = W - 2 * kPad, y = kPad;
    std::wstring dest = Leaf(g_a.dest);
    Pieces(x, y, w, {{L"Extracting " + Plural(g_a.files, L"file", L"files") + L" from ", t.text2}, {g_a.name, t.accent},
                     {L" to ", t.text2}, {dest.empty() ? g_a.dest : dest, t.accent}});
    y += 30;

    bool stopping = g_ex.Stopped();
    if (stopping) {
        g_gfx.Text(L"Stopping after this file", Font::Title, R(x, y, w - 100, 40), t.text1);
    } else {
        std::wstring pct = PctText(p);
        float pw = g_gfx.TextWidth(pct, Font::Title);
        g_gfx.Text(pct, Font::Title, R(x, y, w - 100, 40), t.text1);
        g_gfx.Text(L"complete", Font::Title, R(x + pw + 10, y, std::max(w - 100 - pw - 10, 1.f), 40), t.text2);
    }
    Button(kPause, W - kPad - 2 * kButtonH - 8, y + 2, L"", Kind::Icon, !stopping, g_paused ? kGlyphPlay : kGlyphPause);
    Button(kStop, W - kPad - kButtonH, y + 2, L"", Kind::Icon, !stopping && !p.unstoppable, kGlyphClose);
    y += 50;

    // One progress bar, and what is extracted, how big the zip is now and what is free.
    double total = double(std::max<uint64_t>(p.bytesTotal, 1));
    float doneF = float(std::clamp(double(p.bytesDone) / total, 0.0, 1.0));
    g_gfx.Fill(R(x, y, w, 8), t.track, 4);
    if (doneF > 0) g_gfx.Fill(R(x, y, std::max(8.f, w * doneF), 8), t.accent, 4);
    y += 8 + 10;
    g_gfx.Text(Fmt(double(p.bytesDone)) + L" extracted \u00b7 " + (g_a.rar ? L"RAR now " : L"zip now ") + Fmt(double(p.zipBytes)) +
                   L" \u00b7 " + Fmt(double(p.freeBytes)) + L" free on " + VolumeName(),
               Font::Caption, R(x, y, w, 16), t.text2);
    y += 16 + 14;

    SpeedGraph(R(x, y, w, 120));
    y += 120 + 14;

    std::wstring left = g_paused ? L"Paused" : L"Calculating…";
    if (!g_paused && g_rate > 0 && g_samples.size() > 3)
        left = Words(uint64_t(double(p.bytesTotal - std::min(p.bytesTotal, p.bytesDone)) / g_rate * 1000));
    std::wstring state = p.verifying ? L"  (checking)" : p.punching ? L"  (removing from the zip)" : L"";
    Detail(x, y, w, L"Now", (p.current.empty() ? L"Starting…" : Leaf(p.current)) + state);
    Detail(x, y + 24, w, L"Time left", left);
    Detail(x, y + 48, w, L"Files left", Num(g_a.files - std::min(g_a.files, p.done)) + L" (" +
                                             Fmt(double(p.bytesTotal - std::min(p.bytesTotal, p.bytesDone))) + L")");
    return y + 48 + 20;
}

// The words the end screen shares with the notification. Lost files aren't in the count.
std::wstring Extracted() {
    return L"Extracted " + Plural(g_a.files - std::min(g_a.files, g_lostCount), L"file", L"files") + L" (" +
           Fmt(double(g_a.unpacked - std::min(g_a.unpacked, g_lostBytes))) + L")";
}

std::wstring LostTitle() { return L"Done, but " + Plural(g_lostCount, L"file was", L"files were") + L" lost"; }

std::wstring ProblemTitle() { return g_endTitle.empty() ? L"Couldn't finish extracting" : g_endTitle; }

// "Extracted 50 files (2.4 GB) and deleted the zip." with the folder in the mono font on a line of its own,
// and under it any files that were lost.
float DoneText(float x, float y, float w) {
    const Theme& t = g_gfx.theme;
    const Analysis& a = g_a;
    std::wstring head = Extracted() + L" and deleted " +
                        (a.parts > 1 ? L"its parts." : a.rar ? L"the RAR." : L"the zip.");
    g_gfx.Text(head, Font::Body, R(x, y, w, 20), t.text2);
    g_gfx.Text(FitPath(a.dest, Font::Mono, w), Font::Mono, R(x, y + 23, w, 18), t.text1);
    if (!g_lostCount) return 42;
    std::wstring name = L"\"" + Leaf(g_lostName) + L"\"";
    std::wstring lost = g_lostCount == 1
        ? name + L" was damaged or cut off partway, so it couldn't be extracted. Get it from a fresh copy of the zip."
        : name + L" and " + Num(g_lostCount - 1) +
              L" more were damaged or cut off partway, so they couldn't be extracted. Get them from a fresh copy of the zip.";
    return 50 + g_gfx.Text(lost, Font::Body, R(x, y + 50, w, 200), t.text2, Align::Left, true);
}

float DrawEnd(float W) {
    const Theme& t = g_gfx.theme;
    float x = kPad, w = W - 2 * kPad, y = kPad;
    D2D1_COLOR_F fg = t.accent, tint = t.accentTint;
    const wchar_t* glyph = kGlyphCheck;
    std::wstring title;
    std::vector<std::pair<int, std::wstring>> buttons;
    switch (g_end) {
        case EndKind::Done:
            title = L"Done";
            if (g_lostCount) {
                fg = t.warn; tint = t.warnTint; glyph = kGlyphWarning;
                title = LostTitle();
            }
            buttons = {{kAnother, L"Extract another"}, {kOpen, L"Open folder"}};
            break;
        case EndKind::Stopped:
            fg = t.warn; tint = t.warnTint; glyph = kGlyphStop;
            title = L"Stopped";
            buttons = {{kAnother, L"Close"}, {kResume, L"Resume"}};
            break;
        case EndKind::Problem:
            fg = t.danger; tint = t.dangerTint; glyph = kGlyphWarning;
            title = ProblemTitle();
            buttons = {{kAnother, L"Close"}, {kResume, L"Try again"}};
            break;
        case EndKind::CantOpen:
            fg = t.danger; tint = t.dangerTint; glyph = kGlyphClose;
            title = L"Can't open " + Leaf(g_zipName);
            buttons = {{kAnother, L"Choose another"}, {kRetry, L"Try again"}};
            break;
    }
    D2D1_POINT_2F c = {x + 22, y + 22};
    g_gfx.Circle(c, 22, tint);
    g_gfx.Text(glyph, Font::Icon20, R(c.x - 12, c.y - 11, 24, 24), fg, Align::Center);
    g_gfx.Text(title, Font::Subtitle, R(x + 60, y, w - 60, 28), t.text1);
    float th = g_end == EndKind::Done ? DoneText(x + 60, y + 30, w - 60) : g_gfx.Text(g_endText, Font::Body, R(x + 60, y + 30, w - 60, 200), t.text2, Align::Left, true);
    y = std::max(y + 44, y + 30 + th) + 22;
    Buttons(W - kPad, y, buttons, Kind::Primary);
    return y + kButtonH;
}

void Paint() {
    if (!g_gfx.Begin()) return;
    g_hits.clear();
    D2D1_SIZE_F size = g_gfx.Size();
    float W = size.width;
    float bottom = 0;
    switch (g_screen) {
        case Screen::Home: bottom = DrawHome(W); break;
        case Screen::Reading: bottom = DrawReading(W); break;
        case Screen::Ready: bottom = DrawReady(W); break;
        case Screen::Running: bottom = DrawRunning(W); break;
        case Screen::End: bottom = DrawEnd(W); break;
    }
    g_gfx.End();
    // The window is as tall as its content, like a copy dialog.
    int want = int(std::ceil((bottom + kPad) * g_gfx.Scale()));
    RECT rc;
    GetClientRect(g_hwnd, &rc);
    if (want != rc.bottom && want != g_fitAsked) {
        g_fitAsked = want;
        PostMessageW(g_hwnd, WM_APP_FIT, WPARAM(want), 0);
    }
}

// ---- window chrome -------------------------------------------------------------------

// ZeroZip always looks the same, so the title bar is coloured to match the page.
void StyleTitleBar() {
    BOOL dark = TRUE;
    if (FAILED(DwmSetWindowAttribute(g_hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof dark)))
        DwmSetWindowAttribute(g_hwnd, 19, &dark, sizeof dark);   // the same switch on Windows 10 before 20H1
    COLORREF caption = RGB(7, 8, 10), text = RGB(200, 203, 209), border = RGB(28, 30, 34);
    DwmSetWindowAttribute(g_hwnd, DWMWA_CAPTION_COLOR, &caption, sizeof caption);   // Windows 11 only
    DwmSetWindowAttribute(g_hwnd, DWMWA_TEXT_COLOR, &text, sizeof text);
    DwmSetWindowAttribute(g_hwnd, DWMWA_BORDER_COLOR, &border, sizeof border);
}

// ---- navigation ------------------------------------------------------------------------

void SetTaskbar(TBPFLAG state, uint64_t done = 0, uint64_t total = 0) {
    if (!g_taskbar) return;
    g_taskbar->SetProgressState(g_hwnd, state);
    if (total && state != TBPF_NOPROGRESS) g_taskbar->SetProgressValue(g_hwnd, done, total);
}

void LoadDrives() {
    g_drives.clear();
    DWORD mask = GetLogicalDrives();
    for (int i = 0; i < 26 && g_drives.size() < 4; i++) {
        if (!(mask & (1u << i))) continue;
        wchar_t root[] = {wchar_t(L'A' + i), L':', L'\\', 0};
        ULARGE_INTEGER avail{}, total{};
        if (GetDriveTypeW(root) == DRIVE_FIXED && GetDiskFreeSpaceExW(root, &avail, &total, nullptr) && total.QuadPart)
            g_drives.push_back({DriveName(std::wstring(root, 2)), avail.QuadPart, total.QuadPart});
    }
}

// ---- unfinished jobs ---------------------------------------------------------------------
// Archives whose run started and didn't complete, so it can be resumed from the first screen:
// value name = the archive's path, data = when the run started. Never the password.

constexpr wchar_t kUnfinishedKey[] = L"Software\\ZeroZip\\Unfinished";
constexpr size_t kMaxRecorded = 20, kMaxShown = kUnfinished2 - kUnfinished0 + 1;

// The drive a path is on, as "C:\", or "" for a network path, which is never recorded or
// touched: it could hang the window.
std::wstring LocalRoot(std::wstring p) {
    if (p.rfind(L"\\\\?\\", 0) == 0) p.erase(0, 4);   // a UNC one is left as "UNC\...", with no drive letter
    if (p.size() < 3 || p[1] != L':') return L"";
    std::wstring root = p.substr(0, 3);
    return GetDriveTypeW(root.c_str()) == DRIVE_REMOTE ? L"" : root;
}

struct Recorded { uint64_t when; std::wstring path; };

std::vector<Recorded> ReadRecorded() {   // newest first
    std::vector<Recorded> out;
    HKEY key;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kUnfinishedKey, 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS) return out;
    std::vector<wchar_t> name(16384);   // the longest a value name can be
    for (DWORD i = 0;; i++) {
        DWORD n = DWORD(name.size()), type = 0, size = sizeof(uint64_t);
        uint64_t when = 0;
        LSTATUS r = RegEnumValueW(key, i, name.data(), &n, nullptr, &type, reinterpret_cast<BYTE*>(&when), &size);
        if (r == ERROR_MORE_DATA) continue;   // not one of ours
        if (r != ERROR_SUCCESS) break;
        if (type == REG_QWORD) out.push_back({when, std::wstring(name.data(), n)});
    }
    RegCloseKey(key);
    std::sort(out.begin(), out.end(), [](const Recorded& a, const Recorded& b) { return a.when > b.when; });
    return out;
}

void Forget(const std::wstring& path) { RegDeleteKeyValueW(HKEY_CURRENT_USER, kUnfinishedKey, path.c_str()); }

void Remember() {
    if (LocalRoot(g_a.zip).empty()) return;
    // A resumed RAR goes by its first volume left, so the set's earlier entry goes.
    if (g_a.rar)
        for (auto& r : ReadRecorded())
            if (lstrcmpiW(FolderOf(r.path).c_str(), FolderOf(g_a.zip).c_str()) == 0 &&
                lstrcmpiW(ArchiveName(r.path).c_str(), g_a.name.c_str()) == 0)
                Forget(r.path);
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    uint64_t when = uint64_t(now.dwHighDateTime) << 32 | now.dwLowDateTime;
    RegSetKeyValueW(HKEY_CURRENT_USER, kUnfinishedKey, g_a.zip.c_str(), REG_QWORD, &when, sizeof when);
    std::vector<Recorded> all = ReadRecorded();
    for (size_t i = kMaxRecorded; i < all.size(); i++) Forget(all[i].path);
}

void LoadUnfinished() {
    g_unfinished.clear();
    for (auto& r : ReadRecorded()) {
        if (g_unfinished.size() >= kMaxShown) break;
        std::wstring root = LocalRoot(r.path);
        ULARGE_INTEGER avail{};
        // A drive that isn't here may come back, so its entry is kept.
        if (root.empty() || GetDriveTypeW(root.c_str()) == DRIVE_NO_ROOT_DIR ||
            !GetDiskFreeSpaceExW(root.c_str(), &avail, nullptr, nullptr))
            continue;
        HANDLE h = CreateFileW(r.path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                               OPEN_EXISTING, 0, nullptr);
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        else if (GetLastError() == ERROR_SHARING_VIOLATION) continue;   // another ZeroZip is extracting it
        FILETIME now;
        GetSystemTimeAsFileTime(&now);
        constexpr uint64_t hour = 3600ull * 10000000;
        if (HasResumeData(r.path)) g_unfinished.push_back({r.path, ArchiveName(r.path)});
        else if ((uint64_t(now.dwHighDateTime) << 32 | now.dwLowDateTime) - r.when > hour) Forget(r.path);   // one just starting in another window has none yet
    }
}

// Windows 11 only puts an app's entry at the top of the right-click menu if it comes from an
// app package. ZeroZip installs a small unsigned one (ZeroZip.msix) whose external location is the
// folder ZeroZip.exe is in, where ZeroZipShell.dll sits too. An unsigned package takes admin to
// register, so the installer does it, and turning the menu on from the app asks once; turning it
// off doesn't. Windows 10 gets a plain registry entry.
// Both are for this user only, and go on zips whichever app owns them.
const wchar_t* const kMenuTypes[] = {L".zip", L".z01", L".001", L".rar"};   // zips, the first part of a split one, and RARs

std::wstring MenuKey(const wchar_t* type) {
    return std::wstring(L"Software\\Classes\\SystemFileAssociations\\") + type + L"\\shell\\ZeroZip";
}
constexpr wchar_t kPublisher[] = L"CN=ZeroZip, OID.2.25.311729368913984317654407730594956997722=1";   // as in the package manifest
bool g_modernMenu = false;         // Windows 11's menu

bool Windows11() {
    auto get = reinterpret_cast<LONG(WINAPI*)(OSVERSIONINFOW*)>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion"));
    OSVERSIONINFOW v{sizeof v};
    return get && get(&v) == 0 && v.dwBuildNumber >= 22000;
}

std::wstring ExePath() {
    std::wstring s(MAX_PATH, L'\0');
    for (;;) {
        DWORD n = GetModuleFileNameW(nullptr, s.data(), DWORD(s.size()));
        if (n < s.size()) return s.substr(0, n);
        s.resize(s.size() * 2);
    }
}

// The folder ZeroZip is installed in: ZeroZipShell.dll and ZeroZip.msix are next to the exe.
std::wstring InstallDir() {
    std::wstring s = ExePath();
    size_t slash = s.find_last_of(L'\\');
    return slash == std::wstring::npos ? s : s.substr(0, slash);
}

std::wstring MenuCommand() { return L"\"" + ExePath() + L"\" \"%1\""; }

bool SetMenu(bool on) {
    bool ok;
    if (on) {
        auto set = [](const std::wstring& key, const wchar_t* name, const std::wstring& v) {
            return RegSetKeyValueW(HKEY_CURRENT_USER, key.c_str(), name, REG_SZ, v.c_str(), DWORD((v.size() + 1) * sizeof(wchar_t))) ==
                   ERROR_SUCCESS;
        };
        ok = true;
        for (const wchar_t* type : kMenuTypes) {
            std::wstring key = MenuKey(type);
            ok = ok && set(key, nullptr, L"Extract with ZeroZip") && set(key, L"Icon", ExePath() + L",0") &&
                 set(key, L"MultiSelectModel", L"Single") && set(key + L"\\command", nullptr, MenuCommand());
        }
    } else {
        ok = true;
        for (const wchar_t* type : kMenuTypes) {
            LSTATUS r = RegDeleteTreeW(HKEY_CURRENT_USER, MenuKey(type).c_str());
            ok = ok && (r == ERROR_SUCCESS || r == ERROR_FILE_NOT_FOUND);
        }
    }
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    return ok;
}

// The full name of ZeroZip's package, if it's installed.
std::wstring MenuPackage() {
    PACKAGE_ID id{};
    id.name = const_cast<PWSTR>(L"ZeroZip");
    id.publisher = const_cast<PWSTR>(kPublisher);
    wchar_t family[PACKAGE_FAMILY_NAME_MAX_LENGTH + 1];
    UINT32 n = ARRAYSIZE(family), count = 0, length = 0;
    if (PackageFamilyNameFromId(&id, &n, family) != ERROR_SUCCESS ||
        GetPackagesByPackageFamily(family, &count, nullptr, &length, nullptr) != ERROR_INSUFFICIENT_BUFFER || !count)
        return {};
    std::vector<PWSTR> names(count);
    std::vector<wchar_t> buffer(length);
    if (GetPackagesByPackageFamily(family, &count, names.data(), &length, buffer.data()) != ERROR_SUCCESS || !count) return {};
    return names[0];
}

std::wstring Quoted(const std::wstring& s) {   // for PowerShell
    std::wstring out = L"'";
    // PowerShell also takes U+2018 to U+201B as single quotes, so they are doubled too.
    for (wchar_t c : s) out += c == L'\'' || (c >= 0x2018 && c <= 0x201B) ? std::wstring(2, c) : std::wstring(1, c);
    return out + L"'";
}

DWORD PowerShell(const std::wstring& script) {
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    std::wstring cmd = L"\"" + std::wstring(sys) + L"\\WindowsPowerShell\\v1.0\\powershell.exe\" -NoProfile -NonInteractive -Command \"try { " +
                       script + L" -ErrorAction Stop } catch { exit 1 }\"";
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) return 1;
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return code;
}

// The admin half of turning it on, run as `ZeroZip.exe --add-menu <folder> <package>`. The
// installer runs the same command, already elevated. On Windows 10 there is no package, and the
// same switch just writes the registry entries (the arguments are ignored).
int AddMenuPackage(std::wstring dir, std::wstring package) {
    if (!Windows11()) return SetMenu(true) ? 0 : 1;
    if (dir.empty()) dir = InstallDir();
    if (package.empty()) package = dir + L"\\ZeroZip.msix";
    return int(PowerShell(L"Add-AppxPackage -Path " + Quoted(package) + L" -ExternalLocation " + Quoted(dir) + L" -AllowUnsigned"));
}

enum MenuResult { kMenuFailed, kMenuDone, kMenuCancelled };

// Runs on a worker thread, since it waits on the admin prompt and the install.
MenuResult SwitchModernMenu(bool on) {
    if (!on) {
        std::wstring name = MenuPackage();
        return name.empty() || PowerShell(L"Remove-AppxPackage -Package " + Quoted(name)) == 0 ? kMenuDone : kMenuFailed;
    }
    std::wstring dir = InstallDir(), package = dir + L"\\ZeroZip.msix", exe = ExePath();
    if (GetFileAttributesW(package.c_str()) == INVALID_FILE_ATTRIBUTES ||
        GetFileAttributesW((dir + L"\\ZeroZipShell.dll").c_str()) == INVALID_FILE_ATTRIBUTES)
        return kMenuFailed;   // not the installed copy
    std::wstring args = L"--add-menu \"" + dir + L"\" \"" + package + L"\"";
    SHELLEXECUTEINFOW run{sizeof run};
    run.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    run.hwnd = g_hwnd;
    run.lpVerb = L"runas";
    run.lpFile = exe.c_str();
    run.lpParameters = args.c_str();
    run.nShow = SW_HIDE;
    BOOL started = ShellExecuteExW(&run);
    DWORD error = GetLastError(), code = 1;
    if (started && run.hProcess) {
        WaitForSingleObject(run.hProcess, INFINITE);
        GetExitCodeProcess(run.hProcess, &code);
        CloseHandle(run.hProcess);
    }
    if (!started) return error == ERROR_CANCELLED ? kMenuCancelled : kMenuFailed;
    return code == 0 ? kMenuDone : kMenuFailed;
}

void OnMenuSwitched(MenuResult r) {
    g_menuBusy = false;
    g_menu = !MenuPackage().empty();
    g_menuNote = r == kMenuFailed ? (g_menu ? L"Windows couldn't remove it. Try again." : L"Windows couldn't add it. Try again.") : L"";
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    InvalidateRect(g_hwnd, nullptr, FALSE);
}

// If the menu is on, it's pointed at this install. The installer registers a newer package
// when it updates ZeroZip; if that was skipped, the switch can bring it up to date.
void LoadMenu() {
    g_modernMenu = Windows11();
    if (g_modernMenu) {
        std::wstring package = MenuPackage();
        g_menu = !package.empty();
        if (g_menu && package.rfind(L"ZeroZip_" ZEROZIP_PACKAGE_VERSION L"_", 0) != 0) g_menuNote = L"Out of date. Turn it off and on to update.";
        for (const wchar_t* type : kMenuTypes) RegDeleteTreeW(HKEY_CURRENT_USER, MenuKey(type).c_str());   // would show up twice
        return;
    }
    wchar_t v[2048];
    DWORD size = sizeof v;
    g_menu = RegGetValueW(HKEY_CURRENT_USER, (MenuKey(kMenuTypes[0]) + L"\\command").c_str(), nullptr, RRF_RT_REG_SZ, nullptr, v,
                          &size) == ERROR_SUCCESS;
    if (g_menu && MenuCommand() != v) SetMenu(true);
}

// The caret blinks only while the field has the keyboard.
void SyncCaret() {
    bool want = Editing();
    if (want && !g_caretTimer) {
        SetTimer(g_hwnd, kCaret, 530, nullptr);
        g_caretTimer = g_caretOn = true;
    } else if (!want && g_caretTimer) {
        KillTimer(g_hwnd, kCaret);
        g_caretTimer = g_caretOn = false;
    }
}

void Go(Screen s) {
    if (s == Screen::Home) {
        LoadDrives();
        LoadUnfinished();
        g_resumeNow = false;
        g_readSeq++;   // a read still going is no longer wanted
        g_extractAfterUnlock = false;
        WipePassword();
        g_showPw = false;
        g_keepOld = false;
        KillTimer(g_hwnd, kAnim);
        if (!g_running) SetTaskbar(TBPF_NOPROGRESS);
    }
    g_screen = s;
    g_focus = kNone;
    g_hover = g_press = kNone;
    if (Locked()) {   // the password field is where the keyboard goes
        g_focus = kPassword;
        g_keyboard = false;
    }
    SyncCaret();
    InvalidateRect(g_hwnd, nullptr, FALSE);
}

// "42% · Game.zip" while extracting, like a download manager; just "ZeroZip" otherwise.
void SetTitle(const std::wstring& prefix) {
    std::wstring t = prefix.empty() ? L"ZeroZip" : prefix + L" · " + g_a.name;
    SetWindowTextW(g_hwnd, t.c_str());
}

void ShowEnd(EndKind kind, std::wstring text, std::wstring title = L"") {
    g_end = kind;
    g_endText = std::move(text);
    g_endTitle = std::move(title);
    SetTitle(L"");
    Go(Screen::End);
}

// `same`: reading the archive that's already open again (a new folder, a resume, an unlock), so its password stays.
void Read(std::wstring zip, std::wstring dest, bool same = false) {
    if (g_running) return;
    g_resumeNow = false;   // a Resume sets it again after this
    if (!same) {
        g_extractAfterUnlock = false;
        WipePassword();
        g_showPw = false;
        g_keepOld = false;
    }
    g_zip = zip;
    g_zipName = ArchiveName(zip);
    g_zipDest = dest;
    unsigned seq = ++g_readSeq;
    SetTaskbar(TBPF_NOPROGRESS);
    g_animStart = GetTickCount64();
    SetTimer(g_hwnd, kAnim, 33, nullptr);
    Go(Screen::Reading);
    g_reading++;
    // The thread's copy of the password lives on the heap from the start, so no copy is left on this
    // thread's stack (a short one would sit inline in a std::wstring), and it is wiped when done.
    std::thread([zip, dest, seq, keepOld = g_keepOld, pw = std::make_shared<std::wstring>(g_password)]() {
        auto* r = new AnalysisResult{seq, false, {}, {}};
        try {
            r->ok = Analyze(zip, dest, r->a, r->err, *pw, keepOld);
        } catch (const std::bad_alloc&) {
            r->err = L"ZeroZip ran out of memory reading its file list. Close other apps, then try again.";
        } catch (const std::exception&) {
            r->err = L"ZeroZip hit an unexpected error reading its file list. Try again.";
        }
        Wipe(*pw);
        g_reading--;   // before the result is posted, so the window can start extracting as soon as it gets it
        if (!PostMessageW(g_hwnd, WM_APP_ANALYSIS, 0, (LPARAM)r)) delete r;
    }).detach();
}

void StartRun();

// The engine's words for a file that failed its check before anything was removed for it:
// "name": It failed its check, so the zip may be damaged. Nothing was removed for this file.
// Built from the engine's own phrases, so the two can't drift apart.
bool DamagedFile(const std::wstring& err, std::wstring& name) {
    static const std::wstring tail = [] {
        std::wstring why = kCheckFailedWhy;
        why[0] = wchar_t(towupper(why[0]));
        return L"\": " + why + L". " + kNothingRemoved;
    }();
    if (err.size() <= tail.size() + 1 || err[0] != L'"' || err.compare(err.size() - tail.size(), tail.size(), tail) != 0) return false;
    name = err.substr(1, err.size() - tail.size() - 1);
    return true;
}

// The engine can't tell a file that isn't a zip from one whose end is missing: both come back as one message.
std::wstring CantOpenText(const std::wstring& err) {
    if (err.find(L"doesn't look like a zip file, or its end is missing") != std::wstring::npos)
        return L"It isn't a zip, or its end is missing. If it's still downloading, wait for it to finish and try again.";
    return err;
}

// Whether a plan is the stopped run carrying on, with no risk that wasn't agreed to already.
bool AsAccepted(const Analysis& a, const Analysis& was) {
    return a.resuming && a.punchFiles <= was.punchFiles && a.replaced <= was.replaced && a.sameSize <= was.sameSize &&
           a.lostCount <= was.lostCount && (!a.solidRisk || was.solidRisk) && (a.sameVolume || !was.sameVolume);
}

// When it doesn't fit, the fixed drive with the most room that it would fit on.
void SuggestDrive() {
    if (g_a.problemCount || g_a.resuming || g_a.minFree >= int64_t(g_a.margin)) return;   // a resumed one's files are already in place
    LoadDrives();
    const Drive* best = nullptr;
    for (auto& d : g_drives)
        if (d.name != VolumeName() && d.free >= g_a.unpacked + g_a.margin && (!best || d.free > best->free)) best = &d;
    if (best) g_otherDrive = best->name + L" has room for it (" + Fmt(double(best->free)) + L" free)";
}

void OnAnalysis(AnalysisResult* r) {
    // Only the latest request counts, and never while a run is going.
    if (!g_running && r->seq == g_readSeq && g_screen == Screen::Reading) {
        KillTimer(g_hwnd, kAnim);
        bool carryOn = g_extractAfterUnlock;   // Extract was pressed on the password: if it works, extract now
        g_extractAfterUnlock = false;
        bool resumeNow = g_resumeNow;
        g_resumeNow = false;
        g_otherDrive.clear();
        if (r->ok) {
            g_a = std::move(r->a);
            g_namesHidden = false;
            if (g_a.badPassword) WipePassword();   // start the next try empty
            SuggestDrive();
            Go(Screen::Ready);
            if (carryOn && g_a.encrypted && g_a.passwordOk && CanExtract()) StartRun();
            else if (resumeNow && CanExtract() && AsAccepted(g_a, g_accepted)) StartRun();
        } else if (r->a.namesHidden) {   // a RAR with hidden file names: all there is to show is the password prompt
            g_a = std::move(r->a);
            if (g_a.name.empty()) g_a.name = g_zipName;
            g_a.zip = g_zip;
            g_a.dest = g_zipDest;
            g_namesHidden = true;
            if (g_a.badPassword) WipePassword();
            Go(Screen::Ready);
        } else {
            ShowEnd(EndKind::CantOpen, CantOpenText(r->err));
        }
    }
    delete r;
    InvalidateRect(g_hwnd, nullptr, FALSE);   // a finished read may enable Extract
}

void Pull() {
    {
        std::lock_guard<std::mutex> l(g_mu);
        g_prog = g_shared;
    }
    ULONGLONG now = GetTickCount64();
    double dt = g_clockAt ? std::min(.25, double(now - g_clockAt) / 1000.0) : 0;
    g_clockAt = now;
    if (!g_paused && g_prog.bytesTotal) {
        if (g_samples.empty()) g_samples.push_back({0, 0, g_prog.bytesDone});
        g_clock += dt;
        if (g_clock >= g_samples.back().t + kStep) {
            // Speed over the last second, eased a little: progress comes in 4 MB steps,
            // so anything shorter jumps around.
            const Sample& from = g_samples[g_samples.size() - std::min<size_t>(4, g_samples.size())];
            Sample next{g_samples.back().t + kStep, 0, g_prog.bytesDone};
            double avg = double(next.bytes - std::min(next.bytes, from.bytes)) / (next.t - from.t);
            double prev = g_samples.back().rate;
            next.rate = g_samples.size() == 1 ? avg : prev + (avg - prev) * (1 - std::exp(-kStep / .25));
            if (g_samples.size() == 1) g_samples[0].rate = avg;   // start level, not with a climb from nothing
            g_rate = g_rate == 0 ? avg : g_rate + (avg - g_rate) * (1 - std::exp(-kStep / 3));
            g_samples.push_back(next);
            while (g_samples.size() > 8) g_samples.pop_front();
            // The graph's own speed is smoothed a little more, so a single spike doesn't dominate it.
            double frac = double(next.bytes) / double(g_prog.bytesTotal);
            if (g_trace.empty()) g_trace.push_back({0, avg});
            double last = g_trace.back().rate;
            g_shownRate = g_trace.size() == 1 ? avg : last + (avg - last) * (1 - std::exp(-kStep / 1.5));
            if (frac > g_trace.back().frac) g_trace.push_back({frac, g_shownRate});
            else g_trace.back().rate = g_shownRate;
            if (g_trace.size() > 600) {   // a long job: keep every other point
                std::vector<TracePoint> thin;
                for (size_t i = 0; i < g_trace.size(); i += 2) thin.push_back(g_trace[i]);
                if ((g_trace.size() - 1) % 2) thin.push_back(g_trace.back());
                g_trace.swap(thin);
            }
        }
    }
    if (g_prog.bytesTotal) {
        std::wstring label = g_paused ? L"Paused" : PctText(g_prog);   // the same text as the heading
        if (label != g_titleLabel) {   // only when it changes; this runs every frame
            g_titleLabel = label;
            SetTaskbar(g_paused ? TBPF_PAUSED : TBPF_NORMAL, g_prog.bytesDone, g_prog.bytesTotal);
            SetTitle(label);   // e.g. "42% · Game.zip"
        }
    }
}

// The graph's height follows the highest speed so far: it makes room quickly and settles back slowly.
void Animate() {
    if (g_trace.size() < 3) return;
    double peak = 0;
    for (auto& p : g_trace) peak = std::max(peak, p.rate);
    double want = std::max(peak * 1.25, 1048576.0);
    if (g_top == 0) g_top = want;
    else g_top += (want - g_top) * (want > g_top ? .1 : .015);
}

// ---- the notification --------------------------------------------------------------------

// The tray icon is only there to carry the notification. Both stay until the window is looked at again:
// taking the icon away would also take the notification out of Windows' list.
void RemoveTray() {
    if (!g_tray) return;
    NOTIFYICONDATAW n{sizeof n};
    n.hWnd = g_hwnd;
    n.uID = 1;
    Shell_NotifyIconW(NIM_DELETE, &n);
    g_tray = false;
}

// Says a run has ended, if the window isn't the one being looked at.
void Notify(const std::wstring& text) {
    if (GetForegroundWindow() == g_hwnd && !IsIconic(g_hwnd)) return;   // a minimised window can still count as the foreground one
    FLASHWINFO flash{sizeof flash, g_hwnd, FLASHW_ALL | FLASHW_TIMERNOFG, 0, 0};
    FlashWindowEx(&flash);
    RemoveTray();
    NOTIFYICONDATAW n{sizeof n};
    n.hWnd = g_hwnd;
    n.uID = 1;
    n.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP | NIF_SHOWTIP | NIF_INFO;
    n.uCallbackMessage = WM_APP_TRAY;
    n.hIcon = n.hBalloonIcon = static_cast<HICON>(LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDI_APP), IMAGE_ICON,
                                                             GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED));
    n.dwInfoFlags = NIIF_USER | NIIF_RESPECT_QUIET_TIME;
    wcsncpy_s(n.szTip, L"ZeroZip", _TRUNCATE);
    wcsncpy_s(n.szInfoTitle, g_a.name.c_str(), _TRUNCATE);
    wcsncpy_s(n.szInfo, text.c_str(), _TRUNCATE);
    if (!Shell_NotifyIconW(NIM_ADD, &n)) return;   // the flash still says it
    g_tray = true;
    n.uVersion = NOTIFYICON_VERSION_4;
    Shell_NotifyIconW(NIM_SETVERSION, &n);
}

void StartRun() {
    if (g_running || g_reading > 0 || upd::Installing()) return;
    g_running = true;
    RemoveTray();
    Remember();
    upd::SetExtracting(true);
    g_paused = false;
    g_prog = Progress();
    g_samples.clear();
    g_trace.clear();
    g_clock = g_rate = g_shownRate = g_top = 0;
    g_clockAt = 0;
    g_titleLabel.clear();
    g_lostCount = 0;
    g_lostBytes = 0;
    g_lostName.clear();
    {
        std::lock_guard<std::mutex> l(g_mu);
        g_shared = Progress();
    }
    g_ex.Reset();
    SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED);   // don't let the PC sleep mid-run
    ShutdownBlockReasonCreate(g_hwnd, L"ZeroZip is extracting files");
    SetTimer(g_hwnd, kTick, 33, nullptr);   // 30 fps while extracting
    Go(Screen::Running);
    std::wstring zip = g_a.zip, dest = g_a.dest;
    g_worker = std::thread([zip, dest, keepOld = g_keepOld, pw = std::make_shared<std::wstring>(g_password)]() {   // heap copy, wiped below: see Read
        auto* r = new RunResult{false, false, {}};
        try {
            r->ok = g_ex.Run(
                zip, dest,
                [](const Progress& p) {
                    std::lock_guard<std::mutex> l(g_mu);
                    g_shared = p;
                },
                [r](const std::wstring& name, uint64_t size, FileResult result) {
                    if (result != FileResult::Lost) return;
                    if (!r->lost++) r->lostName = name;
                    r->lostBytes += size;
                },
                r->err, *pw, keepOld);
        } catch (const std::bad_alloc&) {
            r->err = L"ZeroZip ran out of memory. Everything extracted so far is kept. Close other apps, then try again.";
        } catch (const std::exception&) {
            r->err = L"ZeroZip hit an unexpected error. Everything extracted so far is kept, so you can try again.";
        }
        Wipe(*pw);
        r->stopped = !r->ok && r->err.empty();
        if (!PostMessageW(g_hwnd, WM_APP_DONE, 0, (LPARAM)r)) delete r;
    });
}

void OnDone(RunResult* r) {
    if (g_worker.joinable()) g_worker.join();
    KillTimer(g_hwnd, kTick);
    SetThreadExecutionState(ES_CONTINUOUS);
    ShutdownBlockReasonDestroy(g_hwnd);
    Pull();
    g_running = false;
    upd::SetExtracting(false);
    g_paused = false;
    SetTaskbar(r->ok || r->stopped ? TBPF_NOPROGRESS : TBPF_ERROR, 1, 1);
    g_lostCount = r->lost;
    g_lostBytes = r->lostBytes;
    g_lostName = r->lostName;
    if (r->ok) {
        Forget(g_a.zip);
        WipePassword();
        ShowEnd(EndKind::Done, L"");
    } else if (r->stopped) {
        std::wstring left = g_a.parts > 1 ? L"its parts" : g_a.rar ? L"the RAR" : L"the zip";
        size_t total = g_a.files, past = std::min(g_prog.done, total);   // the engine's count has the folders in it too
        size_t out = past - std::min(past, r->lost);                      // and the lost files, which weren't extracted
        std::wstring lost;
        if (r->lost)
            lost = L" \"" + Leaf(r->lostName) + L"\"" +
                   (r->lost == 1 ? L" was lost and isn't in it." : L" and " + Num(r->lost - 1) + L" more were lost and aren't in it.");
        ShowEnd(EndKind::Stopped, L"Extracted " + Num(out) + L" of " + Plural(total, L"file", L"files") + L". The rest " +
                                      (total - past == 1 ? L"is" : L"are") + L" still in " + left +
                                      L": resume now, or open it again later." + lost);
    } else {
        std::wstring name;
        if (DamagedFile(r->err, name))
            ShowEnd(EndKind::Problem,
                    L"\"" + name + L"\" failed its check, so the zip may be damaged. That file is still in the zip, and nothing else was lost. "
                    L"If it fails again, get a fresh copy of the zip.",
                    L"Damaged file");
        else if (r->err.rfind(kEmptyZipKept, 0) == 0)
            ShowEnd(EndKind::Problem, r->err, L"Extracted, but the zip is still there");
        else
            ShowEnd(EndKind::Problem, r->err);
    }
    if (!r->stopped && !g_closing)
        Notify(!r->ok ? ProblemTitle() : (g_lostCount ? LostTitle() : Extracted()) + L".");
    delete r;
    if (g_closing) DestroyWindow(g_hwnd);
}

// ---- dialogs ---------------------------------------------------------------------------

// The close prompt: a task dialog whose buttons name what they do. "Keep extracting" is the default and
// closes the prompt; `stop` is the other button (none: just "Keep extracting"). True if it was chosen.
bool AskClose(HWND owner, const wchar_t* text, const wchar_t* stop) {
    enum { kStopId = 1001, kKeepId = 1002 };
    const TASKDIALOG_BUTTON buttons[] = {{kStopId, stop ? stop : L""}, {kKeepId, L"Keep extracting"}};
    TASKDIALOGCONFIG cfg = {};
    cfg.cbSize = sizeof(cfg);
    cfg.hwndParent = owner;
    cfg.dwFlags = TDF_POSITION_RELATIVE_TO_WINDOW;
    cfg.dwCommonButtons = 0;
    cfg.pszWindowTitle = L"ZeroZip";
    cfg.pszMainIcon = TD_WARNING_ICON;
    cfg.pszContent = text;
    cfg.pButtons = stop ? buttons : buttons + 1;
    cfg.cButtons = stop ? 2 : 1;
    cfg.nDefaultButton = kKeepId;
    int pressed = kKeepId;
    if (FAILED(TaskDialogIndirect(&cfg, &pressed, nullptr, nullptr))) return false;
    return pressed == kStopId;
}

std::wstring Pick(bool folder, const std::wstring& start) {
    Microsoft::WRL::ComPtr<IFileOpenDialog> d;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&d)))) return {};
    if (folder) {
        DWORD opts = 0;
        d->GetOptions(&opts);
        d->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
        d->SetTitle(L"Extract to");
        std::wstring dir = start;
        while (!dir.empty() && GetFileAttributesW(dir.c_str()) == INVALID_FILE_ATTRIBUTES) {
            size_t k = dir.find_last_of(L'\\');
            dir = k == std::wstring::npos ? L"" : dir.substr(0, k);
        }
        Microsoft::WRL::ComPtr<IShellItem> at;
        if (!dir.empty() && SUCCEEDED(SHCreateItemFromParsingName(dir.c_str(), nullptr, IID_PPV_ARGS(&at)))) d->SetFolder(at.Get());
    } else {
        COMDLG_FILTERSPEC spec[] = {{L"Zips and RARs", L"*.zip;*.z01;*.001;*.rar"}, {L"All files", L"*.*"}};
        d->SetFileTypes(2, spec);
        d->SetTitle(L"Choose a zip or RAR to extract");
    }
    Microsoft::WRL::ComPtr<IShellItem> item;
    PWSTR path = nullptr;
    if (FAILED(d->Show(g_hwnd)) || FAILED(d->GetResult(&item)) || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)))
        return {};
    std::wstring s = path;
    CoTaskMemFree(path);
    return s;
}

// ---- input -----------------------------------------------------------------------------

void Click(int id) {
    switch (id) {
        case kBrowse: {
            std::wstring z = Pick(false, L"");
            if (!z.empty()) Read(z, L"");
            break;
        }
        case kCancel:
        case kAnother: Go(Screen::Home); break;   // also abandons a read in progress
        case kChange: {
            std::wstring d = Pick(true, g_a.dest);
            if (!d.empty()) Read(g_a.zip, d, true);
            break;
        }
        case kExtract:
            if (Locked()) {   // test the password; if it works and the plan was in view, go straight on to extracting
                if (ExtractEnabled()) {
                    g_extractAfterUnlock = !g_namesHidden;
                    Read(g_a.zip, g_a.dest, true);
                }
            } else if (CanExtract()) {
                StartRun();
            }
            break;
        case kPause:
            g_paused = !g_paused;
            g_ex.Pause(g_paused);
            g_titleLabel.clear();
            Pull();
            break;
        case kStop:   // nothing is lost by stopping, so it doesn't ask
            g_paused = false;
            g_ex.Stop();
            break;
        case kOpen: ShellExecuteW(g_hwnd, L"open", g_a.dest.c_str(), nullptr, nullptr, SW_SHOWNORMAL); break;
        case kResume:   // Resume carries on by itself; Try again, after a problem, stops at the plan
            Read(g_a.zip, g_a.dest, true);
            if (g_end == EndKind::Stopped) {
                g_resumeNow = true;
                g_accepted = g_a;
                g_accepted.sameSize += g_prog.done;   // a RAR's extracted files are still in it, and are ours
            }
            break;
        case kUnfinished0:
        case kUnfinished1:
        case kUnfinished2: {
            size_t i = size_t(id - kUnfinished0);
            if (i >= g_unfinished.size()) break;
            Read(std::wstring(g_unfinished[i].path), L"");
            g_resumeNow = true;
            g_accepted = Analysis();   // nothing risky agreed to
            g_accepted.sameVolume = true;
            break;
        }
        case kKeepOld:
            g_keepOld = !g_keepOld;
            Read(g_a.zip, g_a.dest, true);   // the plan's space figures depend on it
            break;
        case kRetry: Read(g_zip, g_zipDest, true); break;
        case kPassword:
            g_focus = kPassword;
            g_keyboard = false;
            break;
        case kReveal:
            g_showPw = !g_showPw;
            if (!g_keyboard) g_focus = kPassword;   // a click on it leaves you typing
            break;
        case kUpdates: upd::SetOn(!upd::On()); break;
        case kUpdate:
            if (!g_running) upd::StartInstall();
            break;
        case kMenu:
            g_menuNote.clear();
            if (!g_modernMenu) {
                if (SetMenu(!g_menu)) g_menu = !g_menu;
            } else if (!g_menuBusy) {
                g_menuBusy = true;
                std::thread([on = !g_menu] { PostMessageW(g_hwnd, WM_APP_MENU, WPARAM(SwitchModernMenu(on)), 0); }).detach();
            }
            break;
    }
    SyncCaret();
    InvalidateRect(g_hwnd, nullptr, FALSE);
}

int HitAt(LPARAM lp) {
    float s = g_gfx.Scale(), x = float(GET_X_LPARAM(lp)) / s, y = float(GET_Y_LPARAM(lp)) / s;
    for (auto it = g_hits.rbegin(); it != g_hits.rend(); ++it)
        if (x >= it->r.left && x < it->r.right && y >= it->r.top && y < it->r.bottom) return it->enabled ? it->id : kNone;
    return kNone;
}

// Enter presses the screen's obvious next step, but never Extract: that deletes the zip,
// so it takes a click or an explicit Tab to it. (Resume only carries on with what was already agreed to.)
int DefaultButton() {
    for (auto& h : g_hits)
        if (h.enabled && (h.id == kBrowse || h.id == kOpen || h.id == kResume || h.id == kRetry)) return h.id;
    return kNone;
}

void PastePassword() {   // the first line of the clipboard's text
    if (!OpenClipboard(g_hwnd)) return;
    if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
        if (auto* p = static_cast<const wchar_t*>(GlobalLock(h))) {
            size_t n = GlobalSize(h) / sizeof(wchar_t);
            for (size_t i = 0; i < n && p[i] && p[i] != L'\r' && p[i] != L'\n' && g_password.size() < kMaxPassword; i++)
                if (p[i] >= 32 && p[i] != 127) g_password.push_back(p[i]);
            GlobalUnlock(h);
        }
    }
    CloseClipboard();
}

void EraseLast() {
    size_t n = g_password.size();
    if (!n) return;
    size_t cut = n >= 2 && (g_password[n - 1] & 0xFC00) == 0xDC00 && (g_password[n - 2] & 0xFC00) == 0xD800 ? 2 : 1;   // a surrogate pair goes together
    SecureZeroMemory(&g_password[n - cut], cut * sizeof(wchar_t));
    g_password.resize(n - cut);
}

void MoveFocus(bool back) {
    std::vector<int> ids;
    for (auto& h : g_hits)
        if (h.enabled) ids.push_back(h.id);
    if (ids.empty()) return;
    auto at = std::find(ids.begin(), ids.end(), g_focus);
    size_t i = at == ids.end() ? (back ? ids.size() - 1 : 0)
                               : (size_t(at - ids.begin()) + (back ? ids.size() - 1 : 1)) % ids.size();
    g_focus = ids[i];
    g_keyboard = true;
    SyncCaret();
    InvalidateRect(g_hwnd, nullptr, FALSE);
}

// ---- window ----------------------------------------------------------------------------

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == upd::BusyMessage()) return g_running || g_reading > 0;   // another ZeroZip's updater asks before it closes this one
    switch (msg) {
        case WM_PAINT: {
            PAINTSTRUCT ps;
            BeginPaint(hwnd, &ps);
            Paint();
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_SIZE:
            g_gfx.Resize();
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_APP_FIT: {
            if (IsIconic(hwnd)) {   // it has no size to change now; ask again once it's back
                g_fitAsked = 0;
                return 0;
            }
            UINT dpi = GetDpiForWindow(hwnd);
            RECT r{0, 0, MulDiv(int(kWidth), int(dpi), 96), int(wp)};
            AdjustWindowRectExForDpi(&r, DWORD(GetWindowLongW(hwnd, GWL_STYLE)), FALSE, DWORD(GetWindowLongW(hwnd, GWL_EXSTYLE)), dpi);
            RECT cur;
            GetWindowRect(hwnd, &cur);
            MONITORINFO mi{sizeof mi};
            GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi);
            int h = std::min<int>(r.bottom - r.top, mi.rcWork.bottom - mi.rcWork.top);
            int top = std::max<int>(mi.rcWork.top, std::min<int>(cur.top, mi.rcWork.bottom - h));   // keep it on screen
            SetWindowPos(hwnd, nullptr, cur.left, top, r.right - r.left, h, SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }
        case WM_DPICHANGED: {
            g_gfx.SetDpi(HIWORD(wp));
            auto* r = reinterpret_cast<RECT*>(lp);
            SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }
        case WM_MOUSEMOVE: {
            int id = HitAt(lp);
            if (id != g_hover) {
                g_hover = id;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            TRACKMOUSEEVENT tme{sizeof tme, TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&tme);
            return 0;
        }
        case WM_MOUSELEAVE:
            g_hover = kNone;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_LBUTTONDOWN:
            g_keyboard = false;
            g_press = HitAt(lp);
            if (g_press) SetCapture(hwnd);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_LBUTTONUP: {
            int id = HitAt(lp), pressed = g_press;
            g_press = kNone;
            ReleaseCapture();
            InvalidateRect(hwnd, nullptr, FALSE);
            if (id && id == pressed) Click(id);
            return 0;
        }
        case WM_CAPTURECHANGED:
            g_press = kNone;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_KEYDOWN:
            if (Editing()) {   // typing goes to the field; Enter there is Unlock, and Space is a character
                bool repeat = (lp & 0x40000000) != 0;
                bool ctrl = GetKeyState(VK_CONTROL) < 0;
                bool edited = false;
                if (wp == VK_BACK) {
                    if (ctrl) WipePassword();
                    else EraseLast();
                    edited = true;
                } else if (wp == 'V' && ctrl) {
                    if (!repeat) PastePassword();
                    edited = true;
                } else if (wp == VK_RETURN) {
                    if (!repeat) Click(kExtract);
                    return 0;
                } else if (wp == VK_SPACE) {
                    return 0;
                }
                if (edited) {
                    g_caretOn = true;
                    SetTimer(hwnd, kCaret, 530, nullptr);
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
            }
            if (lp & 0x40000000) return 0;   // a held key repeats; never let that press a button
            if (wp == VK_TAB) {
                MoveFocus(GetKeyState(VK_SHIFT) < 0);
            } else if (wp == VK_SPACE && g_screen == Screen::Running && !(g_keyboard && g_focus)) {
                if (!g_ex.Stopped()) Click(kPause);
            } else if (wp == VK_RETURN || wp == VK_SPACE) {
                int id = g_keyboard && g_focus ? g_focus : wp == VK_RETURN ? DefaultButton() : int(kNone);
                if (id) Click(id);
            } else if (wp == VK_ESCAPE) {
                if (g_screen == Screen::Ready || g_screen == Screen::End || g_screen == Screen::Reading) Go(Screen::Home);
            } else if (wp == 'O' && GetKeyState(VK_CONTROL) < 0 && !g_running) {
                Click(kBrowse);
            }
            return 0;
        case WM_CHAR:
            if (Editing() && wp >= 32 && wp != 127 && g_password.size() < kMaxPassword) {
                g_password.push_back(wchar_t(wp));
                g_caretOn = true;
                SetTimer(hwnd, kCaret, 530, nullptr);   // restarts the blink, so the caret shows while typing
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_SETCURSOR:
            if (LOWORD(lp) == HTCLIENT && g_hover == kPassword) {
                SetCursor(LoadCursorW(nullptr, IDC_IBEAM));
                return TRUE;
            }
            break;
        case WM_ACTIVATE:
            g_active = LOWORD(wp) != WA_INACTIVE;
            if (g_active && !HIWORD(wp)) RemoveTray();   // the high word: active, but minimised
            InvalidateRect(hwnd, nullptr, FALSE);
            break;
        case WM_DROPFILES: {
            UINT n = DragQueryFileW(HDROP(wp), 0, nullptr, 0);
            std::wstring path(n, L'\0');
            if (!g_running && n && DragQueryFileW(HDROP(wp), 0, path.data(), n + 1)) {
                SetForegroundWindow(hwnd);
                Read(path, L"");
            }
            DragFinish(HDROP(wp));
            return 0;
        }
        case WM_TIMER:
            if (wp == kCaret) g_caretOn = !g_caretOn;
            if (wp == upd::kTimer) {
                upd::OnTimer();
                return 0;
            }
            if (wp == kTick && g_running) {
                Pull();
                Animate();
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_APP_ANALYSIS:
            OnAnalysis(reinterpret_cast<AnalysisResult*>(lp));
            return 0;
        case WM_APP_DONE:
            OnDone(reinterpret_cast<RunResult*>(lp));
            return 0;
        case WM_APP_TRAY:
            switch (LOWORD(lp)) {
                case NIN_BALLOONUSERCLICK:
                case NIN_SELECT:
                case NIN_KEYSELECT:
                    if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
                    SetForegroundWindow(hwnd);
                    RemoveTray();
                    break;
            }
            return 0;
        case WM_APP_MENU:
            OnMenuSwitched(MenuResult(wp));
            return 0;
        case upd::kMsgResult:
            upd::OnResult(lp);
            return 0;
        case upd::kMsgProgress:
            upd::OnProgress();
            return 0;
        case upd::kMsgInstall:
            if (upd::OnInstall(wp)) PostMessageW(hwnd, WM_CLOSE, 0, 0);   // the setup is running: step aside for it
            return 0;
        case WM_CLOSE:
            if (g_running) {
                if (g_closing) return 0;
                if (g_prog.unstoppable) {
                    AskClose(hwnd,
                             L"This solid RAR can't be stopped now. Its first part is deleted, and the rest can only be read after it. "
                             L"Let it finish, or pause it.",
                             nullptr);
                    return 0;
                }
                if (!AskClose(hwnd,
                              L"ZeroZip is still extracting.\n\nEverything extracted so far is kept. Open it again to resume.",
                              L"Stop and close"))
                    return 0;
                // The window closes once the run has stopped; a file being freed as it
                // goes is finished first, which can take a while.
                g_closing = true;
                g_ex.Stop();
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            DestroyWindow(hwnd);
            return 0;
        case WM_QUERYENDSESSION:
            if (!g_running) return TRUE;
            g_ex.Stop();   // Windows shows the block reason; stop so the shutdown can go ahead soon
            return FALSE;
        case WM_ENDSESSION:
            if (wp && g_running) {
                g_ex.Stop();
                if (g_worker.joinable()) g_worker.join();
            }
            return 0;
        case WM_DESTROY:
            RemoveTray();
            WipePassword();
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    // Run by the installer and by the menu switch, and with no window. Not counted as ZeroZip running.
    if (argv && argc >= 2 && lstrcmpW(argv[1], L"--add-menu") == 0) return AddMenuPackage(argc == 4 ? argv[2] : L"", argc == 4 ? argv[3] : L"");
    // The installer waits for this to go away before it replaces ZeroZip.exe; it's released when the process ends.
    CreateMutexW(nullptr, FALSE, kRunningMutex);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    WNDCLASSEXW wc{sizeof wc};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(IDI_APP));
    wc.hIconSm = static_cast<HICON>(LoadImageW(inst, MAKEINTRESOURCEW(IDI_APP), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                               GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"ZeroZipWindow";
    RegisterClassExW(&wc);

    UINT dpi = GetDpiForSystem();
    constexpr DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;   // a fixed-size dialog-like window
    RECT size{0, 0, MulDiv(int(kWidth), int(dpi), 96), MulDiv(244, int(dpi), 96)};
    AdjustWindowRectExForDpi(&size, style, FALSE, WS_EX_ACCEPTFILES, dpi);
    int w = size.right - size.left, h = size.bottom - size.top;
    RECT work;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    g_hwnd = CreateWindowExW(WS_EX_ACCEPTFILES, wc.lpszClassName, L"ZeroZip", style,
                             work.left + (work.right - work.left - w) / 2, work.top + (work.bottom - work.top - h) / 2, w,
                             h, nullptr, nullptr, inst, nullptr);
    if (!g_hwnd || !g_gfx.Init(g_hwnd, inst, IDR_FONT_SANS, IDR_FONT_MONO)) return 1;
    g_gfx.SetDpi(GetDpiForWindow(g_hwnd));
    g_password.reserve(kMaxPassword + 1);   // it never reallocates, so no stray copies of it are left behind
    StyleTitleBar();

    CoCreateInstance(CLSID_TaskbarList, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&g_taskbar));
    if (g_taskbar && FAILED(g_taskbar->HrInit())) g_taskbar.Reset();

    if (argv && argc > 1) Read(argv[1], L"");
    LocalFree(argv);

    LoadDrives();
    LoadUnfinished();
    LoadMenu();
    upd::Init(g_hwnd);
    ShowWindow(g_hwnd, show);
    UpdateWindow(g_hwnd);
    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0)) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    g_taskbar.Reset();
    CoUninitialize();
    return 0;
}
