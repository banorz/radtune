// RadTune GUI - a thin native Win32 frontend over the RadTune CLI.
//
// It never talks to ADLX itself: it only builds command lines (-set / -load /
// -get / -getdisplay / -schedule), runs RadTune.exe (found next to this exe), and shows its
// output. The app requests elevation via its manifest, so the child RadTune.exe
// inherits admin rights (required for tuning and for scheduling).

#ifndef UNICODE
#define UNICODE
#endif

#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <string>
#include <vector>
#include <algorithm>
#include <cstdlib>
#include <utility>
#include <initializer_list>

#define IDI_APPICON 101

namespace {
// ---------------------------------------------------------------------------
// Layout constants and control IDs
// ---------------------------------------------------------------------------
constexpr int M = 16;          // outer margin
constexpr int HEADER = 58;     // header strip height
constexpr int TABH = 28;       // tab strip height (Tuning | Fan | Live)
constexpr int LBLX = 32, FLDX = 196, FLDW = 150, EDH = 24;
// Content area below the tab strip: the settings pages (Tuning / Fan), then the
// shared action bar. The window is sized FROM these with AdjustWindowRect, so the
// layout can't silently overflow or leave a gap after a change.
constexpr int CONTENT_TOP = HEADER + 4 + TABH;
constexpr int SETTINGS_H  = 352;
constexpr int ACTIONS_H   = 196;
constexpr int CLIENT_W    = 584;
constexpr int CLIENT_H    = CONTENT_TOP + SETTINGS_H + ACTIONS_H;

enum : int {
    IDC_SOURCE = 1001, IDC_GPU, IDC_READ, IDC_CORE, IDC_COREMIN, IDC_VOLT,
    IDC_VRAM, IDC_MEMTIMING, IDC_POWER, IDC_ZERORPM, IDC_PROFILE, IDC_BROWSE, IDC_APPLY,
    IDC_TRIGGER, IDC_TIME, IDC_SCHEDULE, IDC_STATUS, IDC_REMOVE, IDC_OUTPUT,
    IDC_TABS, IDC_REFRESH, IDC_LIVE,
    IDC_FANMIN, IDC_FANTARGET, IDC_ACOUSTIC,
    IDC_DISPLAY, IDC_DISP_READ, IDC_DISP_APPLY, IDC_DISP_DEPTH, IDC_DISP_FORMAT,
    IDC_KEEP, IDC_REVERT, IDC_SKIPFAN,
    IDC_DISP_BAR,                        // display sliders: IDC_DISP_BAR + i
    IDC_SCHED_DISP = IDC_DISP_BAR + 8,   // Schedule tab display boxes: IDC_SCHED_DISP + i
    IDC_SCHED_GPU = IDC_SCHED_DISP + 8,  // Schedule tab GPU boxes: IDC_SCHED_GPU + i
    IDC_CURVE = IDC_SCHED_GPU + 8        // fan curve edits: IDC_CURVE + i (temperature), IDC_CURVE + 5 + i (speed)
};

constexpr int CURVE_POINTS = 5;   // ADLX manual fan curve: 5 (temperature, speed) points

HFONT g_font = nullptr, g_mono = nullptr, g_title = nullptr, g_sub = nullptr;
HWND g_source, g_gpu, g_core, g_coremin, g_volt, g_vram, g_memtiming, g_power, g_zerorpm,
     g_profile, g_browse, g_skipFan, g_trigger, g_time, g_status;
// Tab strip and its two pages. Each page is a container child window holding
// that tab's controls; exactly one is visible at a time. Overlapping sibling
// windows (the first attempt) repaint over each other, so the Live page showed
// through the tuning form - containers avoid the problem entirely.
HWND g_main = nullptr;   // main window; owner of the result dialogs
// Pages: Tuning and Fan hold settings and share the bar below them ("Apply
// now" + status), so Apply always covers BOTH. Scheduling lives on its own
// Schedule page: there is ONE task, and that page lists everything it
// re-applies - tuning + fan, and each display.
HWND g_tabs, g_pageTuning, g_pageFan, g_actions, g_pageLive, g_live;
HWND g_fanmin, g_fantarget, g_acoustic, g_curveT[CURVE_POINTS], g_curveS[CURVE_POINTS];
// Core max and voltage are offsets on RDNA4 but absolute values on RDNA2/3, so
// their labels are set from -get's coremode= / voltmode= rather than fixed.
HWND g_coreLabel, g_voltLabel;

// Settings the card may not have. -get prints a key only when the GPU supports
// it; a missing key clears and disables the field (an RX 9060/9070 XT has no
// core min, and RDNA4 exposes only the fan curve - issue #10).
bool g_hasCoreMin = true, g_hasFanMin = true, g_hasFanTarget = true,
     g_hasAcoustic = true, g_hasCurve = true;

// ---- Display tab. Color settings belong to a DISPLAY, not to a GPU, so the tab
// has its own selector and its own Apply; it is not part of the shared action
// bar. Everything shown comes from "RadTune -getdisplay": ranges, steps and the
// color depths / pixel formats the driver lists for that display.
constexpr int DISP_CTLS = 5;
struct DispCtl {
    const char* key;          // -set key, also the -getdisplay key
    const wchar_t* label;
    const wchar_t* unit;
    HWND bar = nullptr, val = nullptr;
    int min = 0, max = 0, step = 1;
    int cur = 0;              // value last read from the display
    bool ok = false;          // supported and loaded
};
DispCtl g_disp[DISP_CTLS] = {
    { "colortemp",  L"Color temperature", L" K" },
    { "brightness", L"Brightness",        L""   },
    { "contrast",   L"Contrast",          L""   },
    { "saturation", L"Saturation",        L""   },
    { "hue",        L"Hue",               L""   },
};
HWND g_pageDisplay, g_display, g_dispDepth, g_dispFormat, g_dispStatus;
// Combo index -> RadTune token, and the value last read from the display.
std::vector<std::wstring> g_depthTokens, g_formatTokens;
std::wstring g_depthCur, g_formatCur;
bool g_dispLoaded = false;    // the controls show the selected display's real values
bool g_dispPending = false;   // a read was asked for while another command was running
// Set by Apply when it sends a color depth / pixel format: the read that follows
// compares against these to decide whether the signal really changed.
bool g_dispVerify = false;
std::wstring g_prevDepth, g_prevFormat, g_dispSentIndex;
std::string g_dispDeferred;   // failed Apply output, shown once the signal is settled
DWORD g_dispDeferredCode = 0;
// ---- Schedule tab: what the scheduled task re-applies.
// One box per GPU and one per display. Displays are remembered by NAME (an
// index changes when a monitor is unplugged, a name doesn't); GPUs by index
// (twin cards share a name). Both are kept in the registry.
constexpr int SCHED_ROWS = 6;        // display boxes
constexpr int SCHED_GPU_ROWS = 4;    // GPU boxes
constexpr int SCHED_GROUP_BASE = 258;   // height the page is laid out with before the rows are counted
HWND g_pageAuto, g_schedGroup, g_schedGpuBox[SCHED_GPU_ROWS], g_schedDispLabel,
     g_schedDispBox[SCHED_ROWS], g_autoStatus;
int g_schedTop = 0, g_schedW = 0;        // top and width of the "re-applies" box
struct MovedCtl { HWND h; int x, y; };
std::vector<MovedCtl> g_whenCtls;        // everything under that box; slides with its height
std::vector<std::wstring> g_gpuNames;    // GPUs, as -gpus listed them
std::vector<int> g_schedGpuRows;         // GPU index shown on each visible GPU row
std::vector<int> g_schedGpus;            // ticked GPUs
std::vector<std::wstring> g_schedRows;   // display name shown on each visible display row
std::vector<std::wstring> g_dispNames;   // connected displays, as last read
bool g_dispNamesKnown = false;
std::vector<std::wstring> g_dispSched;   // ticked displays
// Create schedule builds its command in steps: the selected GPU's part comes
// from the form, but every other ticked GPU and every ticked display has to be
// asked what it holds right now. The command waits here meanwhile (OnRunResult).
std::wstring g_schedPending;
std::vector<int> g_schedGpuQueue;        // other ticked GPUs still to be read
bool g_schedHasGpu = false;              // the pending command holds GPU settings

// memtiming combo index -> RadTune token. Index 0 is always "Leave unchanged"
// (empty token). The rest is filled from the card's OWN supported list, which
// `-get` reports as memtimingsupported=: the ADLX enum is a superset across
// architectures, so a hardcoded list would offer presets the GPU refuses.
std::vector<std::wstring> g_memtimingTokens = { L"" };

const wchar_t* REG_KEY = L"Software\\RadTune";

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------
std::wstring Trim(std::wstring s) {
    const size_t a = s.find_first_not_of(L" \t\r\n");
    if (a == std::wstring::npos) return L"";
    const size_t b = s.find_last_not_of(L" \t\r\n");
    return s.substr(a, b - a + 1);
}

std::wstring GetText(HWND h) {
    const int n = GetWindowTextLengthW(h);
    if (n <= 0) return L"";
    std::wstring s(n, L'\0');
    GetWindowTextW(h, &s[0], n + 1);
    return s;
}

std::wstring Quote(const std::wstring& s) { return L"\"" + s + L"\""; }

int ComboSel(HWND h) { return (int)SendMessageW(h, CB_GETCURSEL, 0, 0); }
void SetCombo(HWND h, int i) { SendMessageW(h, CB_SETCURSEL, i, 0); }
int ComboCount(HWND h) { return (int)SendMessageW(h, CB_GETCOUNT, 0, 0); }
void ComboClear(HWND h) { SendMessageW(h, CB_RESETCONTENT, 0, 0); }
void ComboAdd(HWND h, const std::wstring& s) { SendMessageW(h, CB_ADDSTRING, 0, (LPARAM)s.c_str()); }

std::string WideToAcp(const std::wstring& w) {
    if (w.empty()) return "";
    const int n = WideCharToMultiByte(CP_ACP, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_ACP, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

std::wstring AcpToWide(const std::string& s) {
    if (s.empty()) return L"";
    const int n = MultiByteToWideChar(CP_ACP, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_ACP, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}

std::wstring RadTunePath() {
    wchar_t buf[MAX_PATH] = { 0 };
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::wstring p(buf);
    const size_t slash = p.find_last_of(L"\\/");
    return (slash == std::wstring::npos ? L"" : p.substr(0, slash + 1)) + L"RadTune.exe";
}

// Strip ANSI/VT escapes and normalise newlines for a Win32 edit box.
std::string CleanOutput(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '\x1b' && i + 1 < in.size() && in[i + 1] == '[') {
            i += 2;
            while (i < in.size() && !(in[i] >= '@' && in[i] <= '~')) ++i;
            continue;
        }
        if (in[i] == '\r') continue;
        if (in[i] == '\n') { out += "\r\n"; continue; }
        out += in[i];
    }
    return out;
}

int PtToPx(int pt) {
    HDC hdc = GetDC(nullptr);
    const int px = -MulDiv(pt, GetDeviceCaps(hdc, LOGPIXELSY), 72);
    ReleaseDC(nullptr, hdc);
    return px;
}

HFONT MakeFont(int pt, int weight, const wchar_t* face) {
    return CreateFontW(PtToPx(pt), 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET,
                       OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                       DEFAULT_PITCH | FF_DONTCARE, face);
}

// ---------------------------------------------------------------------------
// Registry persistence
// ---------------------------------------------------------------------------
void RegWrite(const wchar_t* name, const std::wstring& val) {
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, REG_KEY, 0, nullptr, 0, KEY_WRITE, nullptr, &k, nullptr) == ERROR_SUCCESS) {
        RegSetValueExW(k, name, 0, REG_SZ, (const BYTE*)val.c_str(), (DWORD)((val.size() + 1) * sizeof(wchar_t)));
        RegCloseKey(k);
    }
}

std::wstring RegRead(const wchar_t* name) {
    HKEY k;
    std::wstring out;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, REG_KEY, 0, KEY_READ, &k) == ERROR_SUCCESS) {
        wchar_t buf[512];
        DWORD sz = sizeof(buf), type = 0;
        if (RegQueryValueExW(k, name, nullptr, &type, (BYTE*)buf, &sz) == ERROR_SUCCESS && type == REG_SZ)
            out = buf;
        RegCloseKey(k);
    }
    return out;
}

void SaveSettings() {
    auto e = [](HWND h, const wchar_t* n) { RegWrite(n, GetText(h)); };
    auto c = [](HWND h, const wchar_t* n) { RegWrite(n, std::to_wstring(ComboSel(h))); };
    c(g_source, L"source"); c(g_gpu, L"gpu"); e(g_core, L"core"); e(g_coremin, L"coremin");
    e(g_volt, L"volt"); e(g_vram, L"vram"); c(g_memtiming, L"memtiming"); e(g_power, L"power");
    c(g_zerorpm, L"zerorpm");
    e(g_profile, L"profile"); c(g_trigger, L"trigger"); e(g_time, L"time");
    std::wstring sched;
    for (const std::wstring& n : g_dispSched) sched += (sched.empty() ? L"" : L"|") + n;
    RegWrite(L"dispsched", sched);
    RegWrite(L"skipfan", SendMessageW(g_skipFan, BM_GETCHECK, 0, 0) == BST_CHECKED ? L"1" : L"0");
    std::wstring gs;
    for (int i : g_schedGpus) gs += (gs.empty() ? L"" : L"|") + std::to_wstring(i);
    RegWrite(L"schedgpus", gs.empty() ? L"none" : gs);   // "none" = deliberately no GPU, not "never chosen"
}

void LoadSettings() {
    auto e = [](HWND h, const wchar_t* n) { std::wstring v = RegRead(n); if (!v.empty()) SetWindowTextW(h, v.c_str()); };
    auto c = [](HWND h, const wchar_t* n) { std::wstring v = RegRead(n); if (!v.empty()) SetCombo(h, _wtoi(v.c_str())); };
    c(g_source, L"source"); e(g_core, L"core"); e(g_coremin, L"coremin");
    e(g_volt, L"volt"); e(g_vram, L"vram"); c(g_memtiming, L"memtiming"); e(g_power, L"power");
    c(g_zerorpm, L"zerorpm");
    e(g_profile, L"profile"); c(g_trigger, L"trigger"); e(g_time, L"time");
    g_dispSched.clear();
    const std::wstring sched = RegRead(L"dispsched");
    for (size_t p = 0; !sched.empty() && p <= sched.size();) {
        const size_t bar = sched.find(L'|', p);
        const std::wstring n = sched.substr(p, bar == std::wstring::npos ? std::wstring::npos : bar - p);
        if (!n.empty()) g_dispSched.push_back(n);
        if (bar == std::wstring::npos) break;
        p = bar + 1;
    }
    SendMessageW(g_skipFan, BM_SETCHECK, RegRead(L"skipfan") == L"1" ? BST_CHECKED : BST_UNCHECKED, 0);
    g_schedGpus.clear();
    const std::wstring gs = RegRead(L"schedgpus");
    if (gs.empty()) {
        // Never chosen: the card the form is about, as before there was a choice.
        g_schedGpus.push_back(_wtoi(RegRead(L"gpu").c_str()));
    } else if (gs != L"none") {
        for (size_t p = 0; p <= gs.size();) {
            const size_t bar = gs.find(L'|', p);
            const std::wstring n = gs.substr(p, bar == std::wstring::npos ? std::wstring::npos : bar - p);
            if (!n.empty()) g_schedGpus.push_back(_wtoi(n.c_str()));
            if (bar == std::wstring::npos) break;
            p = bar + 1;
        }
    }
}

// ---------------------------------------------------------------------------
// Control factory helpers
// ---------------------------------------------------------------------------
HWND Mk(const wchar_t* cls, const wchar_t* txt, DWORD style, DWORD ex,
        int x, int y, int w, int h, HWND parent, int id, HFONT font) {
    HWND c = CreateWindowExW(ex, cls, txt, WS_CHILD | WS_VISIBLE | style,
                             x, y, w, h, parent, (HMENU)(INT_PTR)id, nullptr, nullptr);
    SendMessageW(c, WM_SETFONT, (WPARAM)font, TRUE);
    return c;
}

HWND MkLabel(HWND p, const wchar_t* t, int x, int y, int w) {
    return Mk(L"STATIC", t, SS_LEFT, 0, x, y, w, 20, p, -1, g_font);
}
HWND MkGroup(HWND p, const wchar_t* t, int x, int y, int w, int h) {
    return Mk(L"BUTTON", t, BS_GROUPBOX, 0, x, y, w, h, p, -1, g_font);
}
HWND MkEdit(HWND p, int id, int x, int y, int w, DWORD extra = 0) {
    return Mk(L"EDIT", L"", WS_TABSTOP | extra, WS_EX_CLIENTEDGE, x, y, w, EDH, p, id, g_font);
}
HWND MkButton(HWND p, int id, const wchar_t* t, int x, int y, int w, int h = 28) {
    // Owner-drawn so text contrast never depends on the system button theme
    // (Win11 dark mode can render stock buttons grey-on-grey). See DrawButton().
    return Mk(L"BUTTON", t, WS_TABSTOP | BS_OWNERDRAW, 0, x, y, w, h, p, id, g_font);
}
HWND MkCombo(HWND p, int id, int x, int y, int w, std::initializer_list<const wchar_t*> items) {
    HWND c = Mk(L"COMBOBOX", L"", WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL, 0, x, y, w, 240, p, id, g_font);
    for (auto it : items) SendMessageW(c, CB_ADDSTRING, 0, (LPARAM)it);
    SetCombo(c, 0);
    return c;
}
HWND LabeledEdit(HWND p, const wchar_t* label, int id, int y, int w = FLDW) {
    MkLabel(p, label, LBLX, y + 4, FLDX - LBLX - 8);
    return MkEdit(p, id, FLDX, y, w);
}

// ---------------------------------------------------------------------------
// Command building + execution
// ---------------------------------------------------------------------------
void UpdateSourceState() {
    const bool profile = ComboSel(g_source) == 1;
    const bool manual = !profile;   // -load ignores the manual fields entirely
    for (HWND h : { g_core, g_volt, g_vram, g_memtiming, g_power, g_zerorpm })
        EnableWindow(h, manual);
    EnableWindow(g_coremin,   manual && g_hasCoreMin);
    EnableWindow(g_fanmin,    manual && g_hasFanMin);
    EnableWindow(g_fantarget, manual && g_hasFanTarget);
    EnableWindow(g_acoustic,  manual && g_hasAcoustic);
    for (int i = 0; i < CURVE_POINTS; ++i) {
        EnableWindow(g_curveT[i], manual && g_hasCurve);
        EnableWindow(g_curveS[i], manual && g_hasCurve);
    }
    EnableWindow(g_profile, profile);
    EnableWindow(g_browse, profile);
    EnableWindow(g_skipFan, profile);
}

// The GPU dropdown lists device names; the CLI wants the index.
std::wstring SelectedGpu() {
    const int i = ComboSel(g_gpu);
    return std::to_wstring(i < 0 ? 0 : i);
}

std::wstring BuildPayload(std::wstring& err) {
    const std::wstring gpu = SelectedGpu();
    if (ComboSel(g_source) == 1) {  // Profile (-load)
        const std::wstring path = Trim(GetText(g_profile));
        if (path.empty()) { err = L"Select a profile .xml file first."; return L""; }
        std::wstring s = L"-load " + Quote(path);
        if (!gpu.empty()) s += L" gpu=" + gpu;
        // Adrenalin writes a fan curve into every export, wanted or not.
        if (SendMessageW(g_skipFan, BM_GETCHECK, 0, 0) == BST_CHECKED) s += L" fancurve=skip";
        return s;
    }
    std::wstring tail;
    auto add = [&](HWND h, const wchar_t* key) {
        const std::wstring v = Trim(GetText(h));
        if (!v.empty()) tail += L" " + std::wstring(key) + L"=" + v;
    };
    add(g_core, L"core"); add(g_coremin, L"coremin"); add(g_volt, L"volt");
    add(g_vram, L"vram"); add(g_power, L"power");
    const int mt = ComboSel(g_memtiming);  // 0 = leave unchanged, else preset
    if (mt > 0 && mt < (int)g_memtimingTokens.size())
        tail += L" memtiming=" + g_memtimingTokens[mt];
    const int zr = ComboSel(g_zerorpm);   // 0 leave, 1 enable, 2 disable
    if (zr == 1) tail += L" zerorpm=1";
    else if (zr == 2) tail += L" zerorpm=0";
    add(g_fanmin, L"fanmin"); add(g_fantarget, L"fantarget"); add(g_acoustic, L"acoustic");

    // Fan curve: all points or none. A half-filled curve has no sensible meaning.
    std::wstring curve;
    int filled = 0;
    for (int i = 0; i < CURVE_POINTS; ++i) {
        const std::wstring t = Trim(GetText(g_curveT[i])), s = Trim(GetText(g_curveS[i]));
        filled += !t.empty() + !s.empty();
        curve += (i ? L"," : L"") + t + L":" + s;
    }
    if (filled == 2 * CURVE_POINTS) {
        tail += L" fancurve=" + curve;
    } else if (filled > 0) {
        err = L"Fill in every fan curve point (temperature and speed), or clear them all to leave the curve unchanged.";
        return L"";
    }
    if (tail.empty()) { err = L"Enter at least one tuning value."; return L""; }
    std::wstring s = L"-set";
    if (!gpu.empty()) s += L" gpu=" + gpu;
    return s + tail;
}

std::string RunAndCapture(const std::wstring& cmdLine, DWORD* exitCode = nullptr) {
    if (exitCode) *exitCode = 1;   // assume failure until the child says otherwise
    SECURITY_ATTRIBUTES sa{ sizeof(sa), nullptr, TRUE };
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return "[GUI] CreatePipe failed.";
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{}; si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr; si.hStdError = wr;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);

    PROCESS_INFORMATION pi{};
    std::wstring cmd = cmdLine;
    const BOOL ok = CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, TRUE,
                                   CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(wr);
    if (!ok) {
        CloseHandle(rd);
        return "[GUI] Could not launch RadTune.exe.\r\nExpected next to RadTuneGUI.exe:\r\n" + WideToAcp(RadTunePath());
    }
    std::string out;
    char buf[4096];
    DWORD n = 0;
    while (ReadFile(rd, buf, sizeof(buf), &n, nullptr) && n > 0) out.append(buf, n);
    CloseHandle(rd);
    WaitForSingleObject(pi.hProcess, INFINITE);
    if (exitCode) GetExitCodeProcess(pi.hProcess, exitCode);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return out;
}

// One-line progress/state text under the form. Operation results are reported
// in a dialog instead: a modal box cannot be missed the way a side panel can,
// and the CLI's exit code tells us whether it should be an error or a success.
void SetStatus(const std::wstring& s) {
    // Every page that can start a command shows the same line.
    for (HWND h : { g_status, g_dispStatus, g_autoStatus })
        if (h) SetWindowTextW(h, s.c_str());
}

void ShowResultDialog(const std::string& acp, DWORD exitCode) {
    std::wstring body = Trim(AcpToWide(CleanOutput(acp)));
    if (body.empty()) body = (exitCode == 0) ? L"Done." : L"The command failed but produced no output.";
    MessageBoxW(g_main, body.c_str(), exitCode == 0 ? L"RadTune" : L"RadTune - failed",
                MB_OK | (exitCode == 0 ? MB_ICONINFORMATION : MB_ICONERROR));
}

// --- Async command execution -------------------------------------------------
// RadTune.exe (ADLX init) can take ~1s; running it on the UI thread froze the
// window. Run it on a worker thread and post the captured output back so the UI
// stays responsive.
enum { RUN_SHOW = 1, RUN_READ = 2, RUN_GPUS = 3, RUN_DISP_READ = 4, RUN_DISP_APPLY = 5, RUN_DISP_REVERT = 6,
       RUN_SCHED_DISP = 7, RUN_SCHED_GPU = 8 };
constexpr UINT WM_APP_RESULT = WM_APP + 1;

bool g_busy = false;

struct RunCtx { int kind; std::wstring cmd; };
struct RunOut { int kind; std::string text; DWORD exitCode; };

DWORD WINAPI RunWorker(LPVOID p) {
    RunCtx* c = static_cast<RunCtx*>(p);
    DWORD rc = 1;
    std::string out = RunAndCapture(c->cmd, &rc);
    PostMessageW(g_main, WM_APP_RESULT, 0,
                 reinterpret_cast<LPARAM>(new RunOut{ c->kind, std::move(out), rc }));
    delete c;
    return 0;
}

void SetActionsEnabled(bool on) {
    EnableWindow(GetDlgItem(g_pageTuning, IDC_READ), on);
    EnableWindow(GetDlgItem(g_actions, IDC_APPLY), on);
    for (int id : { IDC_SCHEDULE, IDC_STATUS, IDC_REMOVE })
        EnableWindow(GetDlgItem(g_pageAuto, id), on);
    for (int id : { IDC_DISP_READ, IDC_DISP_APPLY })
        EnableWindow(GetDlgItem(g_pageDisplay, id), on);
}

// Launches "RadTune.exe <args>" on a worker thread; the result comes back via
// WM_APP_RESULT and is handled by OnRunResult on the UI thread.
void StartRun(int kind, const std::wstring& args) {
    if (g_busy) return;
    const std::wstring cmd = Quote(RadTunePath()) + L" " + args;
    SetStatus(L"Running...");
    g_busy = true;
    SetActionsEnabled(false);
    RunCtx* c = new RunCtx{ kind, cmd };
    HANDLE h = CreateThread(nullptr, 0, RunWorker, c, 0, nullptr);
    if (h) {
        CloseHandle(h);
    } else {
        delete c;
        g_busy = false;
        SetActionsEnabled(true);
        SetStatus(L"Could not start worker thread.");
    }
}

// Fills the manual fields from RadTune -get output. Returns true if any matched.
bool ParseGetOutput(const std::string& raw) {
    const std::string clean = CleanOutput(raw);
    SetCombo(g_source, 0);  // switch to Manual so fields are visible/editable
    UpdateSourceState();
    bool got = false;
    // memtiming needs both lines before we can act: the supported list defines
    // the dropdown, the current value picks the entry. They arrive in order but
    // we collect and apply them after the loop rather than rely on it.
    std::wstring mtCurrent, mtSupported, curve;
    bool seenCoreMin = false, seenFanMin = false, seenFanTarget = false, seenAcoustic = false;
    size_t pos = 0;
    while (pos < clean.size()) {
        size_t nl = clean.find("\r\n", pos);
        std::string line = clean.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        pos = (nl == std::string::npos) ? clean.size() : nl + 2;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = line.substr(0, eq);
        const std::wstring v = Trim(AcpToWide(line.substr(eq + 1)));
        bool known = true;
        if (key == "core") SetWindowTextW(g_core, v.c_str());
        else if (key == "coremin")   { SetWindowTextW(g_coremin, v.c_str());   seenCoreMin = true; }
        else if (key == "volt") SetWindowTextW(g_volt, v.c_str());
        else if (key == "vram") SetWindowTextW(g_vram, v.c_str());
        else if (key == "power") SetWindowTextW(g_power, v.c_str());
        else if (key == "memtiming") mtCurrent = v;
        else if (key == "memtimingsupported") mtSupported = v;
        else if (key == "zerorpm") SetCombo(g_zerorpm, v == L"1" ? 1 : 2);
        else if (key == "fanmin")    { SetWindowTextW(g_fanmin, v.c_str());    seenFanMin = true; }
        else if (key == "fantarget") { SetWindowTextW(g_fantarget, v.c_str()); seenFanTarget = true; }
        else if (key == "acoustic")  { SetWindowTextW(g_acoustic, v.c_str());  seenAcoustic = true; }
        else if (key == "fancurve")  curve = v;
        else if (key == "coremode")
            SetWindowTextW(g_coreLabel, v == L"offset" ? L"Core max offset (MHz)" : L"Core max (MHz)");
        else if (key == "voltmode")
            SetWindowTextW(g_voltLabel, v == L"offset" ? L"Voltage offset (mV)" : L"Voltage (mV)");
        else known = false;
        if (known) got = true;
    }

    // The fan curve editor has CURVE_POINTS columns; a curve of any other shape
    // can't be shown faithfully, so it counts as unsupported here.
    std::vector<std::pair<std::wstring, std::wstring>> points;
    for (size_t p = 0; !curve.empty() && p <= curve.size();) {
        const size_t c = curve.find(L',', p);
        const std::wstring pt = curve.substr(p, c == std::wstring::npos ? std::wstring::npos : c - p);
        const size_t colon = pt.find(L':');
        if (colon != std::wstring::npos) points.emplace_back(pt.substr(0, colon), pt.substr(colon + 1));
        if (c == std::wstring::npos) break;
        p = c + 1;
    }
    const bool curveOk = points.size() == CURVE_POINTS;
    for (int i = 0; i < CURVE_POINTS; ++i) {
        SetWindowTextW(g_curveT[i], curveOk ? points[i].first.c_str()  : L"");
        SetWindowTextW(g_curveS[i], curveOk ? points[i].second.c_str() : L"");
    }

    // A key the card didn't report means the setting doesn't exist there: clear
    // the field so a stale value can't be sent, and let UpdateSourceState
    // disable it.
    if (got) {
        g_hasCoreMin = seenCoreMin;   g_hasFanMin = seenFanMin;  g_hasFanTarget = seenFanTarget;
        g_hasAcoustic = seenAcoustic; g_hasCurve = curveOk;
        if (!seenCoreMin)   SetWindowTextW(g_coremin, L"");
        if (!seenFanMin)    SetWindowTextW(g_fanmin, L"");
        if (!seenFanTarget) SetWindowTextW(g_fantarget, L"");
        if (!seenAcoustic)  SetWindowTextW(g_acoustic, L"");
        UpdateSourceState();
    }

    if (!mtSupported.empty()) {
        // Rebuild the dropdown to exactly what this card accepts.
        g_memtimingTokens.assign(1, L"");
        ComboClear(g_memtiming);
        ComboAdd(g_memtiming, L"Leave unchanged");
        size_t p = 0;
        while (p <= mtSupported.size()) {
            const size_t c = mtSupported.find(L',', p);
            std::wstring tok = Trim(mtSupported.substr(p, c == std::wstring::npos ? std::wstring::npos : c - p));
            if (!tok.empty()) { g_memtimingTokens.push_back(tok); ComboAdd(g_memtiming, tok); }
            if (c == std::wstring::npos) break;
            p = c + 1;
        }
    }
    if (!mtCurrent.empty()) {
        int idx = 0;   // 0 = "Leave unchanged" when the value isn't in the list
        for (size_t i = 1; i < g_memtimingTokens.size(); ++i)
            if (g_memtimingTokens[i] == mtCurrent) { idx = (int)i; break; }
        SetCombo(g_memtiming, idx);
    }
    return got;
}

// Turns "-get" output into the settings part of a -set command: what that GPU
// holds right now, written the way the form would send it. Empty when the card
// reported nothing that can be set.
std::wstring GpuValuesFromGet(const std::string& raw) {
    const std::string clean = CleanOutput(raw);
    std::vector<std::pair<std::string, std::wstring>> kv;
    std::wstring mtSupported;
    size_t pos = 0;
    while (pos < clean.size()) {
        size_t nl = clean.find("\r\n", pos);
        std::string line = clean.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        pos = (nl == std::string::npos) ? clean.size() : nl + 2;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = line.substr(0, eq);
        const std::wstring v = Trim(AcpToWide(line.substr(eq + 1)));
        if (key == "memtimingsupported") mtSupported = L"," + v + L",";
        else kv.emplace_back(key, v);
    }
    std::wstring out;
    for (const auto& [key, v] : kv) {
        if (v.empty() || v.find(L' ') != std::wstring::npos) continue;
        bool take = false;
        for (const char* k : { "core", "coremin", "volt", "vram", "power", "zerorpm",
                               "fanmin", "fantarget", "acoustic", "fancurve" })
            if (key == k) take = true;
        // A timing preset the card does not list would only be refused later.
        if (key == "memtiming") take = mtSupported.find(L"," + v + L",") != std::wstring::npos;
        if (take) out += L" " + AcpToWide(key) + L"=" + v;
    }
    return out;
}

void RefreshSchedList();   // defined below

// Fills the GPU dropdown from "-gpus" output (gpu0=NAME lines). Returns the
// number of GPUs found.
int ParseGpusOutput(const std::string& raw) {
    const std::string clean = CleanOutput(raw);
    std::vector<std::wstring> names;
    size_t pos = 0;
    while (pos < clean.size()) {
        size_t nl = clean.find("\r\n", pos);
        std::string line = clean.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        pos = (nl == std::string::npos) ? clean.size() : nl + 2;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        if (line.compare(0, 3, "gpu") != 0) continue;
        names.push_back(Trim(AcpToWide(line.substr(eq + 1))));
    }
    if (names.empty()) return 0;
    ComboClear(g_gpu);
    for (size_t i = 0; i < names.size(); ++i)
        ComboAdd(g_gpu, std::to_wstring(i) + L": " + names[i]);
    // Restore the remembered selection now that the list exists.
    const std::wstring saved = RegRead(L"gpu");
    int sel = saved.empty() ? 0 : _wtoi(saved.c_str());
    if (sel < 0 || sel >= (int)names.size()) sel = 0;
    SetCombo(g_gpu, sel);
    g_gpuNames = names;
    RefreshSchedList();
    return (int)names.size();
}

// Turns "-monitor" key=value output into a human-readable readout for the Live
// tab. Only lines present in the output are shown (unsupported metrics skipped).
std::string FormatMonitor(const std::string& raw) {
    const std::string clean = CleanOutput(raw);
    // key -> value
    std::string keys[16]; std::string vals[16]; int n = 0;
    size_t pos = 0;
    while (pos < clean.size() && n < 16) {
        size_t nl = clean.find("\r\n", pos);
        std::string line = clean.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        pos = (nl == std::string::npos) ? clean.size() : nl + 2;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        keys[n] = line.substr(0, eq);
        vals[n] = line.substr(eq + 1);
        ++n;
    }
    auto val = [&](const char* k) -> std::string {
        for (int i = 0; i < n; ++i) if (keys[i] == k) return vals[i];
        return "";
    };
    struct Row { const char* key; const char* label; const char* unit; };
    static const Row rows[] = {
        {"gpuclock",  "GPU clock",   "MHz"}, {"vramclock", "VRAM clock",  "MHz"},
        {"temp",      "Temperature", "C"},   {"hotspot",   "Hotspot",     "C"},
        {"fan",       "Fan speed",   "RPM"}, {"power",     "GPU power",   "W"},
        {"boardpower","Board power", "W"},   {"voltage",   "Voltage",     "mV"},
        {"usage",     "GPU usage",   "%"},   {"vramused",  "VRAM used",   "MB"},
    };
    std::string out;
    for (const auto& r : rows) {
        const std::string v = val(r.key);
        if (v.empty()) continue;
        std::string label = r.label; label.resize(14, ' ');
        out += label + v + " " + r.unit + "\r\n";
    }
    if (out.empty()) out = "[GUI] No telemetry was returned by the GPU.";
    return out;
}

// --- Display tab -------------------------------------------------------------
void DrawButton(LPDRAWITEMSTRUCT dis);   // defined below

std::wstring SelectedDisplay() {
    const int i = ComboSel(g_display);
    return std::to_wstring(i < 0 ? 0 : i);
}

// A slider works in steps: position 0 is the range minimum, each position one
// step up. That keeps every reachable value on the display's step (color
// temperature moves by 100), so the CLI never has to refuse one.
int DispValue(const DispCtl& c) {
    return c.min + (int)SendMessageW(c.bar, TBM_GETPOS, 0, 0) * c.step;
}
void UpdateDispLabel(const DispCtl& c) {
    SetWindowTextW(c.val, c.ok ? (std::to_wstring(DispValue(c)) + c.unit).c_str() : L"n/a");
}

std::wstring DepthLabel(const std::wstring& tok) { return tok + L" bpc"; }
std::wstring FormatLabel(const std::wstring& tok) {
    if (tok == L"rgb")         return L"RGB 4:4:4 Full";
    if (tok == L"rgb-limited") return L"RGB 4:4:4 Limited";
    if (tok == L"ycbcr444")    return L"YCbCr 4:4:4";
    if (tok == L"ycbcr422")    return L"YCbCr 4:2:2";
    if (tok == L"ycbcr420")    return L"YCbCr 4:2:0";
    return tok;
}

// Rebuilds a signal dropdown to exactly what the driver lists for this display
// and selects the current value. No list = not supported = disabled.
void FillSignalCombo(HWND combo, std::vector<std::wstring>& tokens, const std::wstring& csv,
                     const std::wstring& cur, std::wstring (*label)(const std::wstring&)) {
    tokens.clear();
    ComboClear(combo);
    for (size_t p = 0; !csv.empty() && p <= csv.size();) {
        const size_t c = csv.find(L',', p);
        const std::wstring tok = Trim(csv.substr(p, c == std::wstring::npos ? std::wstring::npos : c - p));
        if (!tok.empty()) { tokens.push_back(tok); ComboAdd(combo, label(tok)); }
        if (c == std::wstring::npos) break;
        p = c + 1;
    }
    int sel = -1;
    for (size_t i = 0; i < tokens.size(); ++i)
        if (tokens[i] == cur) sel = (int)i;
    SetCombo(combo, sel);
    EnableWindow(combo, sel >= 0);
}

// Rebuilds the boxes of the Schedule tab.
// GPUs: one per card; with a single card it is the plain "GPU tuning and fan"
// box. The card selected on the Tuning tab is scheduled with the values in the
// form, any other with what it holds when the schedule is created.
// Displays: one per connected display name. Something ticked that is not there
// right now stays listed, so it can still be seen and unticked.
void RefreshSchedList() {
    const int sel = _wtoi(SelectedGpu().c_str());
    g_schedGpuRows.clear();
    if (g_gpuNames.empty()) g_schedGpuRows.push_back(sel);   // list not read yet
    for (int i = 0; i < (int)g_gpuNames.size(); ++i) g_schedGpuRows.push_back(i);
    if (!g_gpuNames.empty())
        for (int i : g_schedGpus)
            if (i >= (int)g_gpuNames.size()) g_schedGpuRows.push_back(i);
    if (g_schedGpuRows.size() > SCHED_GPU_ROWS) g_schedGpuRows.resize(SCHED_GPU_ROWS);
    const bool several = g_schedGpuRows.size() > 1;

    int y = g_schedTop + 26;
    for (int i = 0; i < SCHED_GPU_ROWS; ++i) {
        HWND b = g_schedGpuBox[i];
        if (i >= (int)g_schedGpuRows.size()) { ShowWindow(b, SW_HIDE); continue; }
        const int g = g_schedGpuRows[i];
        std::wstring label = L"GPU tuning and fan  (the values on the Tuning and Fan tabs)";
        if (several) {
            label = L"GPU " + std::to_wstring(g);
            if (g >= (int)g_gpuNames.size()) label += L"  (not found)";
            else label += L": " + g_gpuNames[g] + (g == sel ? L"  -  the values on the Tuning and Fan tabs"
                                                            : L"  -  what it is set to now");
        }
        SetWindowTextW(b, label.c_str());
        const bool on = std::find(g_schedGpus.begin(), g_schedGpus.end(), g) != g_schedGpus.end();
        SendMessageW(b, BM_SETCHECK, on ? BST_CHECKED : BST_UNCHECKED, 0);
        SetWindowPos(b, nullptr, LBLX, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
        ShowWindow(b, SW_SHOW);
        y += 26;
    }
    y += 8;
    SetWindowPos(g_schedDispLabel, nullptr, LBLX, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
    y += 26;

    g_schedRows.clear();
    std::vector<std::wstring> labels;
    for (const std::wstring& n : g_dispNames) {
        if (std::find(g_schedRows.begin(), g_schedRows.end(), n) != g_schedRows.end()) continue;
        const auto same = std::count(g_dispNames.begin(), g_dispNames.end(), n);
        g_schedRows.push_back(n);
        labels.push_back(same > 1 ? n + L"  (x" + std::to_wstring(same) + L")" : n);
    }
    for (const std::wstring& n : g_dispSched) {
        if (std::find(g_schedRows.begin(), g_schedRows.end(), n) != g_schedRows.end()) continue;
        g_schedRows.push_back(n);
        labels.push_back(n + L"  (not connected)");
    }
    if (g_schedRows.size() > SCHED_ROWS) { g_schedRows.resize(SCHED_ROWS); labels.resize(SCHED_ROWS); }
    for (int i = 0; i < SCHED_ROWS; ++i) {
        HWND b = g_schedDispBox[i];
        if (i < (int)g_schedRows.size()) {
            SetWindowTextW(b, labels[i].c_str());
            const bool on = std::find(g_dispSched.begin(), g_dispSched.end(), g_schedRows[i]) != g_dispSched.end();
            SendMessageW(b, BM_SETCHECK, on ? BST_CHECKED : BST_UNCHECKED, 0);
            EnableWindow(b, TRUE);
        } else if (i == 0) {
            // Nothing to list: say why instead of leaving a hole.
            SetWindowTextW(b, g_dispNamesKnown ? L"No display found." : L"Reading the displays...");
            SendMessageW(b, BM_SETCHECK, BST_UNCHECKED, 0);
            EnableWindow(b, FALSE);
        } else {
            ShowWindow(b, SW_HIDE);
            continue;
        }
        SetWindowPos(b, nullptr, LBLX + 16, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
        ShowWindow(b, SW_SHOW);
        y += 26;
    }

    // The box ends where its rows do, and the "When" group follows it.
    const int groupH = y - g_schedTop + 6;
    SetWindowPos(g_schedGroup, nullptr, 0, 0, g_schedW, groupH, SWP_NOMOVE | SWP_NOZORDER);
    for (const MovedCtl& c : g_whenCtls)
        SetWindowPos(c.h, nullptr, c.x, c.y + groupH - SCHED_GROUP_BASE, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
    InvalidateRect(g_pageAuto, nullptr, TRUE);
}

// Fills the Display tab from "RadTune -getdisplay" output: displayN=NAME lines
// (the dropdown), display=N (the one the values belong to), then key=value and
// keyrange=min,max,step per slider. Returns true when values were loaded.
bool ParseDisplayOutput(const std::string& raw) {
    const std::string clean = CleanOutput(raw);
    std::vector<std::wstring> names;
    int index = -1;
    struct Seen { bool val = false, range = false; int v = 0, mn = 0, mx = 0, st = 1; } seen[DISP_CTLS];
    std::wstring depth, depthSup, format, formatSup;
    size_t pos = 0;
    while (pos < clean.size()) {
        size_t nl = clean.find("\r\n", pos);
        std::string line = clean.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        pos = (nl == std::string::npos) ? clean.size() : nl + 2;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = line.substr(0, eq);
        const std::string val = line.substr(eq + 1);
        const std::wstring wval = Trim(AcpToWide(val));
        if (key.size() > 7 && key.compare(0, 7, "display") == 0 &&
            key.find_first_not_of("0123456789", 7) == std::string::npos) names.push_back(wval);
        else if (key == "display")              index = atoi(val.c_str());
        else if (key == "colordepth")           depth = wval;
        else if (key == "colordepthsupported")  depthSup = wval;
        else if (key == "pixelformat")          format = wval;
        else if (key == "pixelformatsupported") formatSup = wval;
        else {
            for (int i = 0; i < DISP_CTLS; ++i) {
                const std::string k = g_disp[i].key;
                if (key == k) { seen[i].v = atoi(val.c_str()); seen[i].val = true; }
                else if (key == k + "range") {
                    const size_t c1 = val.find(','), c2 = val.find(',', c1 == std::string::npos ? 0 : c1 + 1);
                    if (c1 == std::string::npos || c2 == std::string::npos) continue;
                    seen[i].mn = atoi(val.substr(0, c1).c_str());
                    seen[i].mx = atoi(val.substr(c1 + 1, c2 - c1 - 1).c_str());
                    seen[i].st = atoi(val.substr(c2 + 1).c_str());
                    seen[i].range = true;
                }
            }
        }
    }
    if (names.empty()) return false;

    const bool valid = index >= 0 && index < (int)names.size();
    ComboClear(g_display);
    for (size_t i = 0; i < names.size(); ++i)
        ComboAdd(g_display, std::to_wstring(i) + L": " + names[i]);
    SetCombo(g_display, valid ? index : 0);
    g_dispNames = names;
    g_dispNamesKnown = true;
    RefreshSchedList();

    for (int i = 0; i < DISP_CTLS; ++i) {
        DispCtl& c = g_disp[i];
        const Seen& s = seen[i];
        c.ok = valid && s.val && s.range && s.st > 0 && s.mx > s.mn && s.v >= s.mn && s.v <= s.mx;
        if (c.ok) {
            c.min = s.mn; c.max = s.mx; c.step = s.st; c.cur = s.v;
            const int steps = (c.max - c.min) / c.step;
            SendMessageW(c.bar, TBM_SETRANGEMIN, FALSE, 0);
            SendMessageW(c.bar, TBM_SETRANGEMAX, FALSE, steps);
            SendMessageW(c.bar, TBM_SETPAGESIZE, 0, steps >= 20 ? steps / 10 : 1);
            SendMessageW(c.bar, TBM_SETPOS, TRUE, (c.cur - c.min) / c.step);
        }
        EnableWindow(c.bar, c.ok);
        UpdateDispLabel(c);
    }
    g_depthCur  = valid ? depth : L"";
    g_formatCur = valid ? format : L"";
    FillSignalCombo(g_dispDepth,  g_depthTokens,  valid ? depthSup : L"",  g_depthCur,  DepthLabel);
    FillSignalCombo(g_dispFormat, g_formatTokens, valid ? formatSup : L"", g_formatCur, FormatLabel);
    return valid;
}

// A GPU box on the Schedule tab was clicked.
void OnToggleSchedGpu(int row) {
    if (row < 0 || row >= (int)g_schedGpuRows.size()) return;
    const int g = g_schedGpuRows[row];
    const bool on = SendMessageW(g_schedGpuBox[row], BM_GETCHECK, 0, 0) == BST_CHECKED;
    const auto it = std::find(g_schedGpus.begin(), g_schedGpus.end(), g);
    if (on && it == g_schedGpus.end()) g_schedGpus.push_back(g);
    if (!on && it != g_schedGpus.end()) g_schedGpus.erase(it);
    SaveSettings();
}

// A display box on the Schedule tab was clicked.
void OnToggleSchedDisplay(int row) {
    if (row < 0 || row >= (int)g_schedRows.size()) return;
    const std::wstring name = g_schedRows[row];
    const bool on = SendMessageW(g_schedDispBox[row], BM_GETCHECK, 0, 0) == BST_CHECKED;
    const auto it = std::find(g_dispSched.begin(), g_dispSched.end(), name);
    if (on && it == g_dispSched.end()) g_dispSched.push_back(name);
    if (!on && it != g_dispSched.end()) g_dispSched.erase(it);
    SaveSettings();
}

// Builds the display part of a scheduled command from "-getdisplay display=all":
// one " display=TARGET key=value ..." group per ticked display that is connected,
// holding what that display is set to right now. Ticked displays that are not
// connected are listed in `missing` - there is nothing to read their values from.
bool BuildDisplayGroups(const std::string& raw, std::wstring& groups, std::wstring& missing) {
    const std::string clean = CleanOutput(raw);
    std::vector<std::wstring> names;
    std::vector<std::pair<int, std::wstring>> sections;   // display index, its " key=value" list
    size_t pos = 0;
    while (pos < clean.size()) {
        size_t nl = clean.find("\r\n", pos);
        std::string line = clean.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        pos = (nl == std::string::npos) ? clean.size() : nl + 2;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = line.substr(0, eq);
        const std::wstring val = Trim(AcpToWide(line.substr(eq + 1)));
        if (key.size() > 7 && key.compare(0, 7, "display") == 0 &&
            key.find_first_not_of("0123456789", 7) == std::string::npos) { names.push_back(val); continue; }
        if (key == "display") { sections.emplace_back(atoi(line.substr(eq + 1).c_str()), L""); continue; }
        if (sections.empty() || val.empty()) continue;
        bool setting = key == "colordepth" || key == "pixelformat";
        for (const DispCtl& c : g_disp) setting = setting || key == c.key;
        if (setting) sections.back().second += L" " + AcpToWide(key) + L"=" + val;
    }
    if (names.empty()) return false;

    for (const std::wstring& n : g_dispSched)
        if (std::find(names.begin(), names.end(), n) == names.end()) missing += L"  " + n + L"\r\n";
    for (const auto& sec : sections) {
        if (sec.first < 0 || sec.first >= (int)names.size() || sec.second.empty()) continue;
        const std::wstring& name = names[sec.first];
        if (std::find(g_dispSched.begin(), g_dispSched.end(), name) == g_dispSched.end()) continue;
        // By name when the name can't be mistaken for an index or another
        // monitor; two identical monitors can only be told apart by index.
        const bool byName = std::count(names.begin(), names.end(), name) == 1 && !name.empty() &&
                            name != L"all" && name.find(L'"') == std::wstring::npos &&
                            name.find_first_not_of(L"0123456789") != std::wstring::npos;
        std::wstring token = L"display=" + (byName ? name : std::to_wstring(sec.first));
        if (token.find(L' ') != std::wstring::npos) token = Quote(token);
        groups += L" " + token + sec.second;
    }
    return true;
}

void OnReadDisplay() {
    // Asked while another command runs (e.g. the startup GPU read): remember it,
    // OnRunResult starts it as soon as the worker is free.
    if (g_busy) { g_dispPending = true; return; }
    g_dispPending = false;
    StartRun(RUN_DISP_READ, L"-getdisplay display=" + SelectedDisplay());
}

// Sends only what the user changed since the last read: writing a slider back
// unchanged is still a driver write, and there is no reason to make one.
void OnApplyDisplay() {
    if (g_busy) return;
    if (!g_dispLoaded) { OnReadDisplay(); return; }
    std::wstring tail;
    for (const DispCtl& c : g_disp) {
        if (!c.ok) continue;
        const int v = DispValue(c);
        if (v != c.cur) tail += L" " + AcpToWide(c.key) + L"=" + std::to_wstring(v);
    }
    bool signal = false;
    const int d = ComboSel(g_dispDepth);
    if (d >= 0 && d < (int)g_depthTokens.size() && g_depthTokens[d] != g_depthCur) {
        tail += L" colordepth=" + g_depthTokens[d];
        signal = true;
    }
    const int f = ComboSel(g_dispFormat);
    if (f >= 0 && f < (int)g_formatTokens.size() && g_formatTokens[f] != g_formatCur) {
        tail += L" pixelformat=" + g_formatTokens[f];
        signal = true;
    }
    if (tail.empty()) { SetStatus(L"Nothing to apply - change a value first."); return; }
    g_dispVerify = signal;
    g_prevDepth = g_depthCur;
    g_prevFormat = g_formatCur;
    g_dispSentIndex = SelectedDisplay();
    g_dispDeferred.clear();
    // confirm=0: the CLI's own keep/restore prompt needs a console. Here the GUI
    // asks instead (ConfirmKeepSignal), once it has read back what really changed.
    StartRun(RUN_DISP_APPLY, L"-set display=" + g_dispSentIndex + tail + (signal ? L" confirm=0" : L""));
}

// Puts back the color depth / pixel format that were in effect before Apply.
void RevertSignal() {
    std::wstring tail;
    if (!g_prevDepth.empty())  tail += L" colordepth=" + g_prevDepth;
    if (!g_prevFormat.empty()) tail += L" pixelformat=" + g_prevFormat;
    if (tail.empty()) return;
    StartRun(RUN_DISP_REVERT, L"-set display=" + g_dispSentIndex + tail + L" confirm=0");
    SetStatus(L"Restoring the previous display signal...");
}

void ShowDeferredDisplayError() {
    if (g_dispDeferred.empty()) return;
    const std::string text = std::move(g_dispDeferred);
    g_dispDeferred.clear();
    ShowResultDialog(text, g_dispDeferredCode);
}

// "Keep these display settings?" with a countdown, like Windows' own. A signal
// the monitor can't show leaves the user blind, so doing nothing must revert:
// only an explicit click on Keep returns true. Enter does nothing on purpose.
struct ConfirmState { int left; bool done; bool keep; HWND text; };
ConfirmState* g_confirm = nullptr;

void SetConfirmText(const ConfirmState& st) {
    const std::wstring t = L"The display signal was changed.\r\n\r\nKeep it? Otherwise the previous "
                           L"setting comes back in " + std::to_wstring(st.left) + L" seconds.";
    SetWindowTextW(st.text, t.c_str());
}

LRESULT CALLBACK ConfirmProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_TIMER:
        if (g_confirm) {
            if (--g_confirm->left <= 0) g_confirm->done = true;
            else SetConfirmText(*g_confirm);
        }
        return 0;
    case WM_COMMAND:
        if (!g_confirm) return 0;
        if (LOWORD(wp) == IDC_KEEP) { g_confirm->keep = true; g_confirm->done = true; }
        else if (LOWORD(wp) == IDC_REVERT || LOWORD(wp) == IDCANCEL) g_confirm->done = true;
        return 0;
    case WM_DRAWITEM: {
        auto* dis = (LPDRAWITEMSTRUCT)lp;
        if (dis->CtlType == ODT_BUTTON) { DrawButton(dis); return TRUE; }
        break;
    }
    case WM_CLOSE:
        if (g_confirm) g_confirm->done = true;
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

bool ConfirmKeepSignal(int seconds) {
    ConfirmState st{ seconds, false, false, nullptr };
    const DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU;
    RECT fr = { 0, 0, 420, 152 };
    AdjustWindowRect(&fr, style, FALSE);
    const int w = fr.right - fr.left, h = fr.bottom - fr.top;
    RECT o; GetWindowRect(g_main, &o);
    HWND dlg = CreateWindowExW(WS_EX_DLGMODALFRAME | WS_EX_TOPMOST, L"RadTuneConfirm",
                               L"RadTune - keep display settings?", style,
                               o.left + ((o.right - o.left) - w) / 2, o.top + ((o.bottom - o.top) - h) / 2,
                               w, h, g_main, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!dlg) return false;   // can't ask -> revert
    st.text = Mk(L"STATIC", L"", SS_LEFT, 0, 20, 18, 380, 64, dlg, -1, g_font);
    MkButton(dlg, IDC_KEEP, L"Keep changes", 20, 100, 184, 32);
    HWND revert = MkButton(dlg, IDC_REVERT, L"Revert", 216, 100, 184, 32);
    SetConfirmText(st);
    g_confirm = &st;

    EnableWindow(g_main, FALSE);
    ShowWindow(dlg, SW_SHOW);
    SetForegroundWindow(dlg);
    SetFocus(revert);
    SetTimer(dlg, 1, 1000, nullptr);
    MSG msg;
    while (!st.done) {
        const BOOL got = GetMessageW(&msg, nullptr, 0, 0);
        if (got <= 0) { if (got == 0) PostQuitMessage((int)msg.wParam); break; }
        if (!IsDialogMessageW(dlg, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    KillTimer(dlg, 1);
    g_confirm = nullptr;
    EnableWindow(g_main, TRUE);
    DestroyWindow(dlg);
    SetForegroundWindow(g_main);
    return st.keep;
}

void OnReadGpu();   // defined below; the -gpus result chains straight into it
void ContinueSchedule();

// Runs on the UI thread when a worker finishes (WM_APP_RESULT).
void OnRunResult(int kind, const std::string& raw, DWORD exitCode) {
    bool chainRead = false;
    // What the Display tab does once this command is out of the way.
    enum { AFTER_NONE, AFTER_READ_DISPLAY, AFTER_CONFIRM, AFTER_REVERT, AFTER_SCHEDULE, AFTER_SCHEDULE_NEXT } after = AFTER_NONE;
    // Reads are routine and their result is visible in the fields, so they only
    // interrupt with a dialog when they actually fail. Actions the user asked
    // for (apply / schedule) always report back.
    if (kind == RUN_READ) {
        const bool got = ParseGetOutput(raw);
        SetStatus(got ? L"Values read from the GPU." : L"No tuning values were read.");
        if (!got || exitCode != 0) ShowResultDialog(raw, exitCode);
    } else if (kind == RUN_GPUS) {
        // Startup: the device list arrived. If we found a GPU there's no reason
        // to make the user press a button to see its current tuning - read it.
        const int n = ParseGpusOutput(raw);
        if (n > 0) { chainRead = true; SetStatus(L""); }
        else {
            SetStatus(L"No AMD GPU found.");
            ShowResultDialog(raw, exitCode);
        }
    } else if (kind == RUN_DISP_READ) {
        const bool got = ParseDisplayOutput(raw);
        const bool verify = g_dispVerify;   // this read follows a signal change
        g_dispVerify = false;
        g_dispLoaded = got;
        if (!got || exitCode != 0) {
            SetStatus(L"The display could not be read.");
            // After a signal change, not knowing what it did is reason enough
            // to put the old signal back - and no dialog may stand in the way.
            if (verify) after = AFTER_REVERT;
            else ShowResultDialog(raw, exitCode);
        } else {
            SetStatus(L"Values read from the display.");
            if (verify && (g_depthCur != g_prevDepth || g_formatCur != g_prevFormat))
                after = AFTER_CONFIRM;
        }
    } else if (kind == RUN_DISP_APPLY) {
        SetStatus(exitCode == 0 ? L"Applied to the display." : L"Failed.");
        if (exitCode != 0) {
            // With a signal change in flight a modal error box would stop the
            // keep/revert countdown from ever starting: show it afterwards.
            if (g_dispVerify) { g_dispDeferred = raw; g_dispDeferredCode = exitCode; }
            else ShowResultDialog(raw, exitCode);
        }
        after = AFTER_READ_DISPLAY;   // show what the driver really holds now
    } else if (kind == RUN_SCHED_GPU) {
        // Another ticked GPU answered: its current values become its group.
        const int g = g_schedGpuQueue.empty() ? 0 : g_schedGpuQueue.front();
        const std::wstring values = exitCode == 0 ? GpuValuesFromGet(raw) : L"";
        if (values.empty()) {
            g_schedGpuQueue.clear();
            SetStatus(L"Failed.");
            if (exitCode != 0) ShowResultDialog(raw, exitCode);
            else MessageBoxW(g_main, (L"GPU " + std::to_wstring(g) + L" reported no tuning values, so there is nothing "
                                      L"to schedule for it. Untick it on the Schedule tab.").c_str(),
                             L"RadTune", MB_OK | MB_ICONWARNING);
        } else {
            g_schedPending += L" gpu=" + std::to_wstring(g) + values;
            g_schedHasGpu = true;
            g_schedGpuQueue.erase(g_schedGpuQueue.begin());
            after = AFTER_SCHEDULE_NEXT;
        }
    } else if (kind == RUN_SCHED_DISP) {
        // The displays answered: finish the schedule that was waiting for them.
        std::wstring groups, missing;
        if (exitCode != 0 || !BuildDisplayGroups(raw, groups, missing)) {
            SetStatus(L"Failed.");
            ShowResultDialog(raw, exitCode != 0 ? exitCode : 1);
        } else if (groups.empty() && !g_schedHasGpu) {
            SetStatus(L"");
            MessageBoxW(g_main, L"Nothing to schedule: none of the ticked displays is connected.",
                        L"RadTune", MB_OK | MB_ICONWARNING);
        } else {
            if (!missing.empty())
                MessageBoxW(g_main, (L"Not connected right now, so left out of the schedule:\r\n\r\n" + missing).c_str(),
                            L"RadTune", MB_OK | MB_ICONWARNING);
            g_schedPending += groups;
            after = AFTER_SCHEDULE;
        }
    } else if (kind == RUN_DISP_REVERT) {
        if (exitCode != 0) ShowResultDialog(raw, exitCode);
        after = AFTER_READ_DISPLAY;
    } else {
        SetStatus(exitCode == 0 ? L"Done." : L"Failed.");
        ShowResultDialog(raw, exitCode);
    }
    SaveSettings();
    g_busy = false;
    SetActionsEnabled(true);
    if (chainRead) OnReadGpu();
    else if (after == AFTER_READ_DISPLAY) OnReadDisplay();
    else if (after == AFTER_REVERT) RevertSignal();
    else if (after == AFTER_SCHEDULE) StartRun(RUN_SHOW, g_schedPending);
    else if (after == AFTER_SCHEDULE_NEXT) ContinueSchedule();
    else if (after == AFTER_CONFIRM && !ConfirmKeepSignal(15)) RevertSignal();
    else {
        if (after == AFTER_CONFIRM) SetStatus(L"Display signal kept.");
        if (kind == RUN_DISP_READ) ShowDeferredDisplayError();
        if (!g_busy && g_dispPending) OnReadDisplay();
    }
}

void OnApply() {
    std::wstring err;
    const std::wstring payload = BuildPayload(err);
    if (payload.empty()) { MessageBoxW(g_main, err.c_str(), L"RadTune", MB_OK | MB_ICONWARNING); return; }
    StartRun(RUN_SHOW, payload);
}

// One task holds everything ticked on the Schedule tab, as ONE command:
//   -set gpu=0 <the form> gpu=1 <what GPU 1 holds> display=NAME <what it holds> ...
// (or -load <profile> gpu=0 ... when the form's source is a profile).
void OnSchedule() {
    if (g_busy) return;
    const int sel = _wtoi(SelectedGpu().c_str());
    bool selTicked = false;
    std::vector<int> others;
    std::wstring gone;
    for (int g : g_schedGpus) {
        if (g == sel) selTicked = true;
        else if (g >= 0 && g < (int)g_gpuNames.size()) others.push_back(g);
        else gone += (gone.empty() ? L"GPU " : L", GPU ") + std::to_wstring(g);
    }
    const bool withDisplays = !g_dispSched.empty();
    if (!selTicked && others.empty() && !withDisplays) {
        MessageBoxW(g_main, L"Nothing to schedule: tick a GPU or at least one display.",
                    L"RadTune", MB_OK | MB_ICONWARNING);
        return;
    }
    std::wstring payload = L"-set";   // no values from the form
    if (selTicked) {
        std::wstring err;
        payload = BuildPayload(err);
        if (payload.empty()) {
            if (withDisplays || !others.empty())
                err += L"\r\n\r\nTo leave this GPU out of the schedule, untick it on the Schedule tab.";
            MessageBoxW(g_main, err.c_str(), L"RadTune", MB_OK | MB_ICONWARNING);
            return;
        }
    }
    std::wstring trigger = Trim(GetText(g_trigger));  // logon | startup | daily
    if (trigger == L"daily") {
        const std::wstring t = Trim(GetText(g_time));
        if (t.size() != 5 || t[2] != L':') {
            MessageBoxW(g_main, L"For a daily schedule, enter the time as HH:MM (e.g. 09:00).", L"RadTune", MB_OK | MB_ICONWARNING);
            return;
        }
        trigger += L"=" + t;
    }
    if (!gone.empty())
        MessageBoxW(g_main, (L"Not found right now, so left out of the schedule:\r\n\r\n" + gone).c_str(),
                    L"RadTune", MB_OK | MB_ICONWARNING);
    g_schedPending = L"-schedule " + trigger + L" " + payload;
    g_schedHasGpu = selTicked;
    g_schedGpuQueue = others;
    ContinueSchedule();
}

// Next question to the CLI, or the schedule itself once nothing is left to ask.
// OnRunResult appends each answer to g_schedPending.
void ContinueSchedule() {
    if (!g_schedGpuQueue.empty())
        StartRun(RUN_SCHED_GPU, L"-get gpu=" + std::to_wstring(g_schedGpuQueue.front()));
    else if (!g_dispSched.empty())
        StartRun(RUN_SCHED_DISP, L"-getdisplay display=all");
    else
        StartRun(RUN_SHOW, g_schedPending);
}

void OnReadGpu() {
    StartRun(RUN_READ, L"-get gpu=" + SelectedGpu());
}

// --- Live telemetry stream --------------------------------------------------
// The Live tab keeps ONE "RadTune -monitor watch=..." process running and reads
// its samples as they arrive. Re-launching per sample would pay ~600 ms of ADLX
// init every time, so the reading would always be that stale and the machine
// would churn through processes. Started when the tab is shown, killed when it
// is hidden or the window closes.
constexpr UINT WM_APP_LIVE = WM_APP + 2;
constexpr int LIVE_INTERVAL_MS = 1000;

HANDLE g_liveProc = nullptr;   // child process (terminated to stop it)
HANDLE g_liveRead = nullptr;   // our end of its stdout pipe
volatile bool g_liveStop = false;

DWORD WINAPI LiveWorker(LPVOID) {
    std::string acc;
    char buf[2048];
    DWORD n = 0;
    while (!g_liveStop && ReadFile(g_liveRead, buf, sizeof(buf), &n, nullptr) && n > 0) {
        // Drop CR while accumulating: the child's CRT writes text mode, so the
        // blank line separating samples arrives as "\r\n\r\n". Searching the raw
        // bytes for "\n\n" never matched and no sample was ever emitted.
        for (DWORD i = 0; i < n; ++i)
            if (buf[i] != '\r') acc += buf[i];
        // Each sample is terminated by a blank line, so a "\n\n" marks one
        // complete record (the startup banner rides along with the first one
        // and is ignored by FormatMonitor, which only reads key=value lines).
        size_t cut;
        while ((cut = acc.find("\n\n")) != std::string::npos) {
            auto* s = new std::string(acc.substr(0, cut));
            acc.erase(0, cut + 2);
            if (!PostMessageW(g_main, WM_APP_LIVE, 0, reinterpret_cast<LPARAM>(s))) delete s;
        }
    }
    return 0;
}

void StopLive() {
    g_liveStop = true;
    if (g_liveProc) { TerminateProcess(g_liveProc, 0); CloseHandle(g_liveProc); g_liveProc = nullptr; }
    if (g_liveRead) { CloseHandle(g_liveRead); g_liveRead = nullptr; }
}

void StartLive() {
    if (g_liveProc) return;   // already streaming
    SetWindowTextW(g_live, L"Starting telemetry...");

    SECURITY_ATTRIBUTES sa{ sizeof(sa), nullptr, TRUE };
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{}; si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr; si.hStdError = wr;

    std::wstring cmd = Quote(RadTunePath()) + L" -monitor gpu=" + SelectedGpu() +
                       L" watch=" + std::to_wstring(LIVE_INTERVAL_MS);
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, TRUE,
                                   CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(wr);
    if (!ok) {
        CloseHandle(rd);
        SetWindowTextW(g_live, L"[GUI] Could not start RadTune.exe for live telemetry.");
        return;
    }
    CloseHandle(pi.hThread);
    g_liveProc = pi.hProcess;
    g_liveRead = rd;
    g_liveStop = false;
    HANDLE h = CreateThread(nullptr, 0, LiveWorker, nullptr, 0, nullptr);
    if (h) CloseHandle(h);
    else   StopLive();
}

void OnBrowse() {
    wchar_t file[MAX_PATH] = { 0 };
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = GetParent(g_profile);
    ofn.lpstrFilter = L"Adrenalin profile (*.xml)\0*.xml\0All files (*.*)\0*.*\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (GetOpenFileNameW(&ofn)) SetWindowTextW(g_profile, file);
}

// ---------------------------------------------------------------------------
// UI construction
// ---------------------------------------------------------------------------
void BuildUi(HWND w) {
    RECT rc; GetClientRect(w, &rc);
    const int GW = rc.right - 2 * M;   // group width

    // ---- Tab strip: Tuning | Fan | Display | Schedule | Live ----
    g_tabs = Mk(L"SysTabControl32", L"", 0, 0, M, HEADER + 4, GW, TABH - 2, w, IDC_TABS, g_font);
    TCITEMW ti{}; ti.mask = TCIF_TEXT;
    ti.pszText = (LPWSTR)L"Tuning"; SendMessageW(g_tabs, TCM_INSERTITEMW, 0, (LPARAM)&ti);
    ti.pszText = (LPWSTR)L"Fan";    SendMessageW(g_tabs, TCM_INSERTITEMW, 1, (LPARAM)&ti);
    ti.pszText = (LPWSTR)L"Display"; SendMessageW(g_tabs, TCM_INSERTITEMW, 2, (LPARAM)&ti);
    ti.pszText = (LPWSTR)L"Schedule"; SendMessageW(g_tabs, TCM_INSERTITEMW, 3, (LPARAM)&ti);
    ti.pszText = (LPWSTR)L"Live";   SendMessageW(g_tabs, TCM_INSERTITEMW, 4, (LPARAM)&ti);

    // ---- Containers. Tuning/Fan share the settings rect and sit above the
    // shared Apply bar; Display, Schedule and Live span both. ----
    HINSTANCE hInst = GetModuleHandleW(nullptr);
    auto page = [&](int top, int height, bool visible) {
        return CreateWindowExW(0, L"RadTunePage", L"", WS_CHILD | WS_CLIPSIBLINGS | (visible ? WS_VISIBLE : 0),
                               0, top, rc.right, height, w, nullptr, hInst, nullptr);
    };
    g_pageTuning = page(CONTENT_TOP, SETTINGS_H, true);
    g_pageFan    = page(CONTENT_TOP, SETTINGS_H, false);
    g_actions    = page(CONTENT_TOP + SETTINGS_H, ACTIONS_H, true);
    g_pageLive   = page(CONTENT_TOP, SETTINGS_H + ACTIONS_H, false);
    g_pageDisplay = page(CONTENT_TOP, SETTINGS_H + ACTIONS_H, false);   // own Apply
    g_pageAuto    = page(CONTENT_TOP, SETTINGS_H + ACTIONS_H, false);

    // Everything below is positioned relative to its container, not the window.
    HWND p = g_pageTuning;

    // ---- Tuning page ----
    int gy = 6;
    MkGroup(p, L" GPU tuning ", M, gy, GW, 338);
    int y = gy + 24;
    MkLabel(p, L"Source", LBLX, y + 4, FLDX - LBLX - 8);
    g_source = MkCombo(p, IDC_SOURCE, FLDX, y, 300, { L"Manual tuning  (-set)", L"Load profile  (-load)" });
    y += 32;

    // Right under Source: it is the input for the "Load profile" source.
    MkLabel(p, L"Profile .xml", LBLX, y + 4, FLDX - LBLX - 8);
    g_profile = MkEdit(p, IDC_PROFILE, FLDX, y, GW - (FLDX - M) - 120);
    g_browse = MkButton(p, IDC_BROWSE, L"Browse...", M + GW - 104, y - 1, 88, 26);
    y += 28;
    g_skipFan = Mk(L"BUTTON", L"Leave the fan curve as it is  (do not load it from the profile)",
                   WS_TABSTOP | BS_AUTOCHECKBOX, 0, FLDX, y, GW - (FLDX - M) - 16, 22, p, IDC_SKIPFAN, g_font);
    y += 30;

    // Device list is filled at startup from "-gpus"; the CLI takes the index.
    MkLabel(p, L"GPU", LBLX, y + 4, FLDX - LBLX - 8);
    g_gpu = MkCombo(p, IDC_GPU, FLDX, y, 230, { });
    MkButton(p, IDC_READ, L"Read from GPU", FLDX + 238, y - 1, 120, 26);
    y += 32;

    // Neutral until -get says whether this card uses offsets (RDNA4) or absolutes.
    g_coreLabel = MkLabel(p, L"Core max (MHz)", LBLX, y + 4, FLDX - LBLX - 8);
    g_core      = MkEdit(p, IDC_CORE, FLDX, y, FLDW);                    y += 30;
    g_coremin   = LabeledEdit(p, L"Core min (MHz)", IDC_COREMIN, y);    y += 30;
    g_voltLabel = MkLabel(p, L"Voltage (mV)", LBLX, y + 4, FLDX - LBLX - 8);
    g_volt      = MkEdit(p, IDC_VOLT, FLDX, y, FLDW);                    y += 30;
    g_vram    = LabeledEdit(p, L"VRAM max (MHz)",        IDC_VRAM,    y); y += 30;

    MkLabel(p, L"VRAM mem timing", LBLX, y + 4, FLDX - LBLX - 8);
    // Only "Leave unchanged" up front - the real presets are added once we know
    // which ones this card supports (from -get's memtimingsupported=).
    g_memtiming = MkCombo(p, IDC_MEMTIMING, FLDX, y, 200, { L"Leave unchanged" });
    y += 32;

    g_power   = LabeledEdit(p, L"Power limit (%)", IDC_POWER, y);

    // ---- Fan page. Every field but Zero RPM is enabled only if -get reported
    // it: RDNA4 exposes just the curve; the SDK does not say which cards have the rest. ----
    HWND f = g_pageFan;
    MkGroup(f, L" Fan ", M, gy, GW, 256);
    y = gy + 24;
    MkLabel(f, L"Zero RPM", LBLX, y + 4, FLDX - LBLX - 8);
    g_zerorpm = MkCombo(f, IDC_ZERORPM, FLDX, y, 200, { L"Leave unchanged", L"Enable", L"Disable" });
    y += 32;
    g_fanmin    = LabeledEdit(f, L"Min fan speed (RPM)",    IDC_FANMIN,    y); y += 30;
    g_fantarget = LabeledEdit(f, L"Target fan speed (RPM)", IDC_FANTARGET, y); y += 30;
    g_acoustic  = LabeledEdit(f, L"Acoustic limit (MHz)",   IDC_ACOUSTIC,  y); y += 36;

    MkLabel(f, L"Curve temp (°C)", LBLX, y + 4, FLDX - LBLX - 8);
    for (int i = 0; i < CURVE_POINTS; ++i)
        g_curveT[i] = MkEdit(f, IDC_CURVE + i, FLDX + i * 60, y, 52);
    y += 30;
    MkLabel(f, L"Curve speed (%)", LBLX, y + 4, FLDX - LBLX - 8);
    for (int i = 0; i < CURVE_POINTS; ++i)
        g_curveS[i] = MkEdit(f, IDC_CURVE + CURVE_POINTS + i, FLDX + i * 60, y, 52);
    y += 32;
    Mk(L"STATIC", L"Five points, each a temperature and the fan speed to run at it. "
                  L"Clear all ten boxes to leave the curve as it is.",
       SS_LEFT, 0, LBLX, y, GW - 32, 32, f, -1, g_font);

    // ---- Shared bar under Tuning and Fan: Apply covers BOTH pages ----
    HWND a = g_actions;
    MkButton(a, IDC_APPLY, L"Apply now", M, 0, 200, 32);
    // Status line (results are reported in a dialog, not a panel).
    g_status = Mk(L"STATIC", L"", SS_LEFT | SS_ENDELLIPSIS, 0, M + 216, 7, GW - 216, 20, a, IDC_OUTPUT, g_font);
    Mk(L"STATIC", L"Applies the Tuning and Fan values together. They are lost at reboot: "
                  L"to re-apply them at logon, see the Schedule tab.",
       SS_LEFT, 0, M, 44, GW, 36, a, -1, g_font);

    // ---- Schedule page: the ONE scheduled task and everything it re-applies ----
    HWND au = g_pageAuto;
    // Rows are placed, and the box sized, by RefreshSchedList once the GPUs and
    // displays are known; this is only the starting layout.
    g_schedTop = gy;
    g_schedW = GW;
    g_schedGroup = MkGroup(au, L" What the schedule re-applies ", M, gy, GW, SCHED_GROUP_BASE);
    y = gy + 26;
    for (int i = 0; i < SCHED_GPU_ROWS; ++i)
        g_schedGpuBox[i] = Mk(L"BUTTON", L"", WS_TABSTOP | BS_AUTOCHECKBOX, 0,
                              LBLX, y, GW - 32, 22, au, IDC_SCHED_GPU + i, g_font);
    y += 34;
    g_schedDispLabel = Mk(L"STATIC", L"Displays - a ticked one gets back what it is set to when you press Create schedule:",
                          SS_LEFT, 0, LBLX, y, GW - 32, 20, au, -1, g_font);
    y += 26;
    for (int i = 0; i < SCHED_ROWS; ++i) {
        g_schedDispBox[i] = Mk(L"BUTTON", L"", WS_TABSTOP | BS_AUTOCHECKBOX, 0,
                               LBLX + 16, y, GW - 64, 22, au, IDC_SCHED_DISP + i, g_font);
        y += 26;
    }

    // Everything below the box is remembered with its position, so that it can
    // slide when the box grows or shrinks.
    auto when = [&](HWND h) {
        RECT r;
        GetWindowRect(h, &r);
        MapWindowPoints(nullptr, au, (POINT*)&r, 2);
        g_whenCtls.push_back({ h, (int)r.left, (int)r.top });
        return h;
    };
    const int wy = gy + SCHED_GROUP_BASE + 10;
    when(MkGroup(au, L" When (Task Scheduler) ", M, wy, GW, 104));
    int ty = wy + 26;
    when(MkLabel(au, L"Trigger", LBLX, ty + 4, 55));
    g_trigger = when(MkCombo(au, IDC_TRIGGER, 92, ty, 110, { L"logon", L"startup", L"daily" }));
    when(MkLabel(au, L"Time (daily)", 224, ty + 4, 80));
    g_time = when(MkEdit(au, IDC_TIME, 312, ty, 70));
    SetWindowTextW(g_time, L"09:00");
    ty += 36;
    when(MkButton(au, IDC_SCHEDULE, L"Create schedule", LBLX,       ty, 170, 28));
    when(MkButton(au, IDC_STATUS,   L"Show status",     LBLX + 182, ty, 140, 28));
    when(MkButton(au, IDC_REMOVE,   L"Remove schedule", LBLX + 330, ty, 170, 28));
    g_autoStatus = when(Mk(L"STATIC", L"", SS_LEFT | SS_ENDELLIPSIS, 0, M, wy + 104 + 12, GW, 20, au, -1, g_font));
    when(Mk(L"STATIC", L"There is one RadTune task. Creating the schedule again replaces it with what is "
                       L"ticked here. A GPU or display that is not there when the task runs is skipped.",
            SS_LEFT, 0, M, wy + 104 + 40, GW, 36, au, -1, g_font));

    // ---- Display page. Empty and disabled until -getdisplay answers (first
    // time the tab is opened): ranges and supported values are per display. ----
    HWND d = g_pageDisplay;
    MkGroup(d, L" Display color ", M, gy, GW, 252);
    y = gy + 24;
    MkLabel(d, L"Display", LBLX, y + 4, FLDX - LBLX - 8);
    g_display = MkCombo(d, IDC_DISPLAY, FLDX, y, 230, { });
    MkButton(d, IDC_DISP_READ, L"Read display", FLDX + 238, y - 1, 120, 26);
    y += 36;
    for (int i = 0; i < DISP_CTLS; ++i) {
        DispCtl& c = g_disp[i];
        MkLabel(d, c.label, LBLX, y + 4, FLDX - LBLX - 8);
        c.bar = Mk(TRACKBAR_CLASSW, L"", WS_TABSTOP | TBS_HORZ | TBS_NOTICKS, 0,
                   FLDX - 8, y - 2, 270, 28, d, IDC_DISP_BAR + i, g_font);
        c.val = MkLabel(d, L"", FLDX + 270, y + 4, 90);
        EnableWindow(c.bar, FALSE);
        y += 34;
    }

    const int sy = gy + 252 + 10;
    MkGroup(d, L" Signal ", M, sy, GW, 150);
    y = sy + 24;
    MkLabel(d, L"Color depth", LBLX, y + 4, FLDX - LBLX - 8);
    g_dispDepth = MkCombo(d, IDC_DISP_DEPTH, FLDX, y, 150, { });
    y += 32;
    MkLabel(d, L"Pixel format", LBLX, y + 4, FLDX - LBLX - 8);
    g_dispFormat = MkCombo(d, IDC_DISP_FORMAT, FLDX, y, 200, { });
    y += 34;
    EnableWindow(g_dispDepth, FALSE);
    EnableWindow(g_dispFormat, FALSE);
    Mk(L"STATIC", L"A signal the cable or monitor cannot carry can blank the screen. After a change "
                  L"you are asked to keep it; with no answer the previous setting returns in 15 seconds.",
       SS_LEFT, 0, LBLX, y, GW - 32, 36, d, -1, g_font);

    const int by = sy + 150 + 12;
    MkButton(d, IDC_DISP_APPLY, L"Apply to display", M, by, 200, 32);
    g_dispStatus = Mk(L"STATIC", L"", SS_LEFT | SS_ENDELLIPSIS, 0, M + 216, by + 7, GW - 216, 20, d, -1, g_font);
    Mk(L"STATIC", L"Applied straight away, to the selected display only. To get these settings back "
                  L"at logon, tick this display on the Schedule tab.",
       SS_LEFT, 0, M, by + 44, GW, 36, d, -1, g_font);

    // ---- Live page: streams while the tab is open, no button ----
    const int liveH = SETTINGS_H + ACTIONS_H;
    MkGroup(g_pageLive, L" Live readings ", M, gy, GW, liveH - gy - M);
    g_live = Mk(L"EDIT", L"", WS_VSCROLL | ES_MULTILINE | ES_READONLY,
                WS_EX_CLIENTEDGE, LBLX, gy + 26, GW - 32, liveH - gy - M - 36,
                g_pageLive, IDC_LIVE, g_mono);

    LoadSettings();
    UpdateSourceState();
    RefreshSchedList();
}

void PaintHeader(HWND w, HDC hdc) {
    RECT rc; GetClientRect(w, &rc);
    RECT hd = { 0, 0, rc.right, HEADER - 2 };
    HBRUSH b = CreateSolidBrush(RGB(24, 25, 28));
    FillRect(hdc, &hd, b); DeleteObject(b);
    RECT accent = { 0, HEADER - 2, rc.right, HEADER };
    HBRUSH ab = CreateSolidBrush(RGB(237, 28, 36));
    FillRect(hdc, &accent, ab); DeleteObject(ab);

    HICON ic = (HICON)LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDI_APPICON),
                                 IMAGE_ICON, 38, 38, 0);
    if (ic) { DrawIconEx(hdc, 14, 9, ic, 38, 38, 0, nullptr, DI_NORMAL); DestroyIcon(ic); }

    SetBkMode(hdc, TRANSPARENT);
    HFONT old = (HFONT)SelectObject(hdc, g_title);
    SetTextColor(hdc, RGB(255, 255, 255));
    TextOutW(hdc, 62, 8, L"RadTune", 7);
    SelectObject(hdc, g_sub);
    SetTextColor(hdc, RGB(168, 170, 176));
    const wchar_t* sub = L"GPU tuning, made persistent";
    TextOutW(hdc, 64, 34, sub, (int)wcslen(sub));
    SelectObject(hdc, old);
}

// Owner-draw for push buttons: explicit colours so the label is always legible.
void DrawButton(LPDRAWITEMSTRUCT dis) {
    const bool pressed  = (dis->itemState & ODS_SELECTED) != 0;
    const bool disabled = (dis->itemState & ODS_DISABLED) != 0;
    const bool primary  = (int)dis->CtlID == IDC_APPLY || (int)dis->CtlID == IDC_DISP_APPLY;
    RECT r = dis->rcItem;

    COLORREF bg, fg, bd;
    if (primary) {
        bg = pressed ? RGB(196, 20, 28) : RGB(224, 32, 40);
        fg = disabled ? RGB(240, 200, 200) : RGB(255, 255, 255);
        bd = RGB(168, 18, 24);
    } else {
        bg = pressed ? RGB(224, 226, 230) : RGB(250, 250, 250);
        fg = disabled ? RGB(150, 152, 156) : RGB(28, 28, 30);
        bd = RGB(150, 154, 160);
    }

    HBRUSH fill = CreateSolidBrush(bg);
    FillRect(dis->hDC, &r, fill);
    DeleteObject(fill);

    HPEN pen = CreatePen(PS_SOLID, 1, bd);
    HGDIOBJ oldPen = SelectObject(dis->hDC, pen);
    HGDIOBJ oldBr = SelectObject(dis->hDC, GetStockObject(NULL_BRUSH));
    Rectangle(dis->hDC, r.left, r.top, r.right, r.bottom);
    SelectObject(dis->hDC, oldPen);
    SelectObject(dis->hDC, oldBr);
    DeleteObject(pen);

    wchar_t txt[64] = { 0 };
    GetWindowTextW(dis->hwndItem, txt, 64);
    SetBkMode(dis->hDC, TRANSPARENT);
    SetTextColor(dis->hDC, fg);
    HGDIOBJ oldFont = SelectObject(dis->hDC, g_font);
    DrawTextW(dis->hDC, txt, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SelectObject(dis->hDC, oldFont);

    if (dis->itemState & ODS_FOCUS) {
        RECT fr = r; InflateRect(&fr, -3, -3);
        DrawFocusRect(dis->hDC, &fr);
    }
}

// Window procedure for the two tab pages. Controls now live on a page, so their
// notifications arrive here instead of at the main window - forward them up so
// the single handler in WndProc keeps owning all the behaviour.
LRESULT CALLBACK PageProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_COMMAND:
    case WM_DRAWITEM:
    case WM_HSCROLL:    // the Display tab's sliders
        return SendMessageW(GetParent(h), msg, wp, lp);
    }
    return DefWindowProcW(h, msg, wp, lp);
}

LRESULT CALLBACK WndProc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE:
        g_main  = w;
        g_font  = MakeFont(9,  FW_NORMAL,   L"Segoe UI");
        g_mono  = MakeFont(9,  FW_NORMAL,   L"Consolas");
        g_title = MakeFont(15, FW_SEMIBOLD, L"Segoe UI");
        g_sub   = MakeFont(9,  FW_NORMAL,   L"Segoe UI");
        BuildUi(w);
        // Enumerate the GPUs straight away; the result chains into a -get so the
        // form shows the card's real values without the user pressing anything.
        StartRun(RUN_GPUS, L"-gpus");
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(w, &ps);
        PaintHeader(w, hdc);
        EndPaint(w, &ps);
        return 0;
    }
    case WM_DRAWITEM: {
        auto* dis = (LPDRAWITEMSTRUCT)lp;
        if (dis->CtlType == ODT_BUTTON) { DrawButton(dis); return TRUE; }
        return DefWindowProcW(w, msg, wp, lp);
    }
    case WM_APP_RESULT: {
        auto* res = reinterpret_cast<RunOut*>(lp);
        OnRunResult(res->kind, res->text, res->exitCode);
        delete res;
        return 0;
    }
    case WM_APP_LIVE: {
        auto* s = reinterpret_cast<std::string*>(lp);
        SetWindowTextW(g_live, AcpToWide(FormatMonitor(*s)).c_str());
        delete s;
        return 0;
    }
    case WM_NOTIFY: {
        auto* nm = (LPNMHDR)lp;
        if (nm->idFrom == IDC_TABS && nm->code == TCN_SELCHANGE) {
            // 0 Tuning, 1 Fan, 2 Display, 3 Schedule, 4 Live
            const int sel = (int)SendMessageW(g_tabs, TCM_GETCURSEL, 0, 0);
            ShowWindow(g_pageTuning,  sel == 0 ? SW_SHOW : SW_HIDE);
            ShowWindow(g_pageFan,     sel == 1 ? SW_SHOW : SW_HIDE);
            ShowWindow(g_actions,     sel <= 1 ? SW_SHOW : SW_HIDE);
            ShowWindow(g_pageDisplay, sel == 2 ? SW_SHOW : SW_HIDE);
            ShowWindow(g_pageAuto,    sel == 3 ? SW_SHOW : SW_HIDE);
            ShowWindow(g_pageLive,    sel == 4 ? SW_SHOW : SW_HIDE);
            // Only stream while the Live tab is actually on screen.
            if (sel == 4) StartLive(); else StopLive();
            // First visit: load the displays. Later visits keep what is shown,
            // including sliders moved but not applied yet. The Schedule tab
            // needs the same read for its list of displays.
            if ((sel == 2 && !g_dispLoaded) || (sel == 3 && !g_dispNamesKnown)) OnReadDisplay();
            return 0;
        }
        break;
    }
    case WM_HSCROLL:
        for (const DispCtl& c : g_disp)
            if ((HWND)lp == c.bar) { UpdateDispLabel(c); break; }
        return 0;
    case WM_COMMAND:
        if (LOWORD(wp) >= IDC_SCHED_DISP && LOWORD(wp) < IDC_SCHED_DISP + SCHED_ROWS) {
            OnToggleSchedDisplay(LOWORD(wp) - IDC_SCHED_DISP);
            return 0;
        }
        if (LOWORD(wp) >= IDC_SCHED_GPU && LOWORD(wp) < IDC_SCHED_GPU + SCHED_GPU_ROWS) {
            OnToggleSchedGpu(LOWORD(wp) - IDC_SCHED_GPU);
            return 0;
        }
        switch (LOWORD(wp)) {
        case IDC_DISPLAY:
            // Another display: its ranges and supported values differ, re-read.
            if (HIWORD(wp) == CBN_SELCHANGE) { g_dispLoaded = false; OnReadDisplay(); }
            return 0;
        case IDC_DISP_READ:  OnReadDisplay();  return 0;
        case IDC_DISP_APPLY: OnApplyDisplay(); return 0;
        case IDC_SOURCE: if (HIWORD(wp) == CBN_SELCHANGE) UpdateSourceState(); return 0;
        case IDC_GPU:
            // Switching card: re-read its tuning, and re-point a running stream.
            if (HIWORD(wp) == CBN_SELCHANGE) {
                if (g_liveProc) { StopLive(); StartLive(); }
                RefreshSchedList();   // the Schedule tab says which card the form is about
                OnReadGpu();
            }
            return 0;
        case IDC_READ:     OnReadGpu();  return 0;
        case IDC_APPLY:    OnApply();    return 0;
        case IDC_SCHEDULE: OnSchedule(); return 0;
        case IDC_STATUS:   StartRun(RUN_SHOW, L"-schedule status"); return 0;
        case IDC_REMOVE:   StartRun(RUN_SHOW, L"-schedule remove"); return 0;
        case IDC_BROWSE:   OnBrowse();   return 0;
        }
        return 0;
    case WM_DESTROY:
        StopLive();
        SaveSettings();
        DeleteObject(g_font); DeleteObject(g_mono); DeleteObject(g_title); DeleteObject(g_sub);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(w, msg, wp, lp);
}
} // namespace

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int nCmd) {
    const INITCOMMONCONTROLSEX icc{ sizeof(icc), ICC_STANDARD_CLASSES | ICC_TAB_CLASSES | ICC_BAR_CLASSES };
    InitCommonControlsEx(&icc);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = L"RadTuneGuiWnd";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.hIcon = LoadIconW(hInst, MAKEINTRESOURCEW(IDI_APPICON));
    wc.hIconSm = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(IDI_APPICON), IMAGE_ICON, 16, 16, 0);
    RegisterClassExW(&wc);

    // Opaque host class for the Live overlay page.
    WNDCLASSEXW pc{};
    pc.cbSize = sizeof(pc);
    pc.lpfnWndProc = PageProc;
    pc.hInstance = hInst;
    pc.lpszClassName = L"RadTunePage";
    pc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    pc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    RegisterClassExW(&pc);

    // The "keep display settings?" countdown window.
    WNDCLASSEXW cc = pc;
    cc.lpfnWndProc = ConfirmProc;
    cc.lpszClassName = L"RadTuneConfirm";
    RegisterClassExW(&cc);

    // Size the frame from the client area the layout needs, not the other way
    // round: guessing the frame height is how the form used to overflow/gap.
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
    RECT frame = { 0, 0, CLIENT_W, CLIENT_H };
    AdjustWindowRect(&frame, style, FALSE);
    HWND hwnd = CreateWindowW(wc.lpszClassName, L"RadTune GUI", style,
        CW_USEDEFAULT, CW_USEDEFAULT, frame.right - frame.left, frame.bottom - frame.top,
        nullptr, nullptr, hInst, nullptr);
    if (!hwnd) return 1;

    ShowWindow(hwnd, nCmd);
    UpdateWindow(hwnd);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        if (!IsDialogMessageW(hwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    return 0;
}
