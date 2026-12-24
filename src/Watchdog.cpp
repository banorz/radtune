// RadTuneWatch - the watchdog: keeps the GPU tuning applied.
//
// The AMD driver puts the tuning back to factory settings on its own: after a
// crash or a driver timeout, after a driver update, on some systems after a
// resume. A logon task that applies the tuning once cannot help with that. This
// program is what "RadTune -schedule watchdog ..." schedules instead:
//
//   RadTuneWatch.exe [max=N] [interval=seconds] -set ... | -load ...
//
//   1. at start it runs the command once, like the logon task does (GPU tuning,
//      fan, displays - whatever the command holds);
//   2. it stays in the notification area and every `interval` seconds asks
//      RadTune.exe whether a GPU the command tunes is back at factory settings
//      ("onreset=check");
//   3. when one is, it waits a little, then has RadTune.exe put the GPU part of
//      the command back ("onreset=apply") - at most `max` times.
//
// What keeps this from making things worse:
//   - It only acts on a card at FACTORY settings. Values changed by hand in
//     Adrenalin or in the RadTune GUI are not factory settings, so it never
//     fights with them.
//   - A reset is often the driver reacting to a crash caused by the tuning
//     itself. So the re-applies are counted (also across restarts within the
//     hour), and after `max` of them the card is left alone until the user says
//     otherwise.
//   - After a session that did not end cleanly (a crash, a hard reset, a power
//     cut) it asks before applying anything, instead of walking a machine that
//     crashes at logon straight into the next crash.
//   - Display settings are applied at start only: the driver does not reset
//     them, and a signal change nobody is there to confirm can blank a screen.
//
// Like the GUI it knows nothing about ADLX: it runs RadTune.exe (found next to
// itself) and reads its output. Windowless; no console is ever shown.

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

#include <windows.h>
#include <shellapi.h>
#include <atomic>
#include <ctime>
#include <deque>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

constexpr wchar_t kWndClass[]  = L"RadTuneWatchWnd";
constexpr wchar_t kMutexName[] = L"Local\\RadTuneWatch";
constexpr wchar_t kRegKey[]    = L"Software\\RadTune";
constexpr wchar_t kTitle[]     = L"RadTune watchdog";

constexpr UINT WM_APP_TRAY = WM_APP + 1;   // notification-area icon: lParam = mouse message
constexpr UINT WM_APP_DONE = WM_APP + 2;   // a RadTune.exe run ended: its Result is in g_results

constexpr UINT_PTR TIMER_POLL = 1, TIMER_CONFIRM = 2, TIMER_TRAY = 3, TIMER_RETRY = 4, TIMER_RESUME = 5;

constexpr int CONFIRM_DELAY_S = 10;     // a reset is looked at twice, this far apart, before acting
constexpr int COOLDOWN_S      = 60;     // least time between two re-applies
constexpr int CARRY_WINDOW_S  = 3600;   // re-applies this recent still count after a restart
constexpr int START_RETRIES   = 6;      // the driver may not answer yet right after logon
constexpr DWORD RUN_TIMEOUT_MS = 120000;

enum : UINT { IDM_PAUSE = 100, IDM_RESTART, IDM_LOG, IDM_QUIT };

enum Job { JOB_START, JOB_VERIFY, JOB_CHECK, JOB_REAPPLY };
enum State { ST_START, ST_WATCH, ST_PENDING, ST_PAUSED };

struct Config {
    int maxReapply = 3;
    int intervalSec = 30;
    std::wstring command;   // "-set ..." or "-load ...", given to RadTune.exe as written
};

struct Result {
    Job job = JOB_START;
    int code = -1;
    std::string output;
};

Config g_cfg;
HWND g_wnd = nullptr;
HINSTANCE g_inst = nullptr;
std::wstring g_radtune;       // RadTune.exe next to us
std::wstring g_logPath;
NOTIFYICONDATAW g_nid{};
bool g_trayOk = false;
UINT g_taskbarCreated = 0;

State g_state = ST_START;
bool g_busy = false;          // a RadTune.exe run is in flight
bool g_asking = false;        // the "apply after an unclean shutdown?" box is up
bool g_unclean = false;       // the previous run did not end cleanly
bool g_factoryHome = false;   // factory settings right after applying: a reset cannot be told apart
int g_targets = -1;           // GPUs the last check reported on (-1 = not checked yet)
int g_used = 0;               // re-applies counted against the limit
int g_startTries = 0;
time_t g_lastApply = 0;
std::vector<time_t> g_history;
std::wstring g_pauseWhy, g_last;

// Finished runs, handed from the worker thread to the window: the worker adds
// one and posts WM_APP_DONE, the window takes it out.
std::mutex g_resultsLock;
std::deque<Result> g_results;
std::atomic<bool> g_workerActive{ false };   // so that Quit can let a run in flight finish

// ---- small helpers -------------------------------------------------------------

std::string ToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

std::wstring RegRead(const wchar_t* name) {
    wchar_t buf[512] = { 0 };
    DWORD size = sizeof(buf) - sizeof(wchar_t);
    if (RegGetValueW(HKEY_CURRENT_USER, kRegKey, name, RRF_RT_REG_SZ, nullptr, buf, &size) != ERROR_SUCCESS)
        return {};
    return buf;
}

void RegWrite(const wchar_t* name, const std::wstring& value) {
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRegKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS)
        return;
    RegSetValueExW(key, name, 0, REG_SZ, (const BYTE*)value.c_str(), (DWORD)((value.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(key);
}

// "watchrunning" is 1 while we run and 0 once we ended on purpose (Quit, -quit,
// logoff, shutdown). Still 1 at start = the last run was cut short: the system
// crashed or lost power, or someone killed the process.
void MarkClean() { RegWrite(L"watchrunning", L"0"); }

void SaveHistory() {
    std::wstring s;
    for (time_t t : g_history) s += (s.empty() ? L"" : L"|") + std::to_wstring((long long)t);
    RegWrite(L"watchhistory", s);
}

// The re-applies of the last hour: they still count after a restart, so a
// machine that keeps rebooting does not get a fresh allowance every time.
void LoadHistory() {
    g_history.clear();
    const std::wstring s = RegRead(L"watchhistory");
    const time_t now = time(nullptr);
    size_t pos = 0;
    while (pos < s.size()) {
        const size_t bar = s.find(L'|', pos);
        const long long t = _wtoi64(s.substr(pos, bar == std::wstring::npos ? std::wstring::npos : bar - pos).c_str());
        if (t > 0 && t <= now && now - t < CARRY_WINDOW_S) g_history.push_back((time_t)t);
        if (bar == std::wstring::npos) break;
        pos = bar + 1;
    }
}

// RadTune.exe colours its output with ANSI sequences; they are noise in a log.
std::string CleanOutput(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '\x1b' && i + 1 < in.size() && in[i + 1] == '[') {
            i += 2;
            while (i < in.size() && !((in[i] >= 'A' && in[i] <= 'Z') || (in[i] >= 'a' && in[i] <= 'z'))) ++i;
            continue;
        }
        if (in[i] != '\r') out += in[i];
    }
    return out;
}

void InitLog() {
    wchar_t base[MAX_PATH] = { 0 };
    if (!GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH)) GetTempPathW(MAX_PATH, base);
    std::wstring dir = base;
    while (!dir.empty() && (dir.back() == L'\\' || dir.back() == L'/')) dir.pop_back();
    dir += L"\\RadTune";
    CreateDirectoryW(dir.c_str(), nullptr);
    g_logPath = dir + L"\\watchdog.log";

    // One generation is kept: the log only grows by a few lines per event.
    WIN32_FILE_ATTRIBUTE_DATA info{};
    if (GetFileAttributesExW(g_logPath.c_str(), GetFileExInfoStandard, &info) && info.nFileSizeLow > 256 * 1024)
        MoveFileExW(g_logPath.c_str(), (g_logPath + L".old").c_str(), MOVEFILE_REPLACE_EXISTING);
}

// One line with the time, then (indented) what RadTune.exe printed, if given.
void Log(const std::wstring& text, const std::string& detail = {}) {
    SYSTEMTIME st;
    GetLocalTime(&st);
    char stamp[32];
    wsprintfA(stamp, "%04d-%02d-%02d %02d:%02d:%02d  ", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    std::string out = stamp + ToUtf8(text) + "\r\n";
    size_t pos = 0;
    while (pos < detail.size()) {
        const size_t nl = detail.find('\n', pos);
        const std::string line = detail.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        pos = (nl == std::string::npos) ? detail.size() : nl + 1;
        if (line.find_first_not_of(" \t") != std::string::npos) out += "    " + line + "\r\n";
    }
    const HANDLE f = CreateFileW(g_logPath.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                 OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    WriteFile(f, out.data(), (DWORD)out.size(), &written, nullptr);
    CloseHandle(f);
}

// ---- running RadTune.exe ---------------------------------------------------------

// Runs RadTune.exe hidden with the given arguments and collects what it prints.
// Returns its exit code, or -1 when it could not be started or did not end.
int RunRadTune(const std::wstring& args, std::string& output) {
    SECURITY_ATTRIBUTES sa{ sizeof(sa), nullptr, TRUE };
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return -1;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    const HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nul;
    si.hStdOutput = wr;
    si.hStdError = wr;
    PROCESS_INFORMATION pi{};
    std::wstring cmd = L"\"" + g_radtune + L"\" " + args;
    const BOOL started = CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                                        nullptr, nullptr, &si, &pi);
    CloseHandle(wr);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!started) { CloseHandle(rd); return -1; }

    // Drain the pipe while waiting, so a talkative run cannot block on a full
    // pipe; give up on one that never ends.
    const DWORD deadline = GetTickCount() + RUN_TIMEOUT_MS;
    bool timedOut = false;
    for (;;) {
        char buf[4096];
        DWORD avail = 0, got = 0;
        if (!PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr)) break;   // every writer is gone
        if (avail > 0) {
            if (ReadFile(rd, buf, sizeof(buf), &got, nullptr) && got > 0) output.append(buf, got);
            continue;
        }
        if ((LONG)(deadline - GetTickCount()) <= 0) { timedOut = true; break; }
        Sleep(30);
    }
    CloseHandle(rd);

    DWORD code = (DWORD)-1;
    if (timedOut) {
        TerminateProcess(pi.hProcess, 1);
    } else {
        WaitForSingleObject(pi.hProcess, 5000);
        GetExitCodeProcess(pi.hProcess, &code);
        if (code == STILL_ACTIVE) code = (DWORD)-1;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return (int)code;
}

// One run at a time (g_busy), on its own thread so the icon's menu stays alive
// while RadTune.exe works.
void StartJob(Job job) {
    std::wstring args = g_cfg.command;
    if (job == JOB_VERIFY || job == JOB_CHECK) args += L" onreset=check";
    else if (job == JOB_REAPPLY) args += L" onreset=apply";
    g_busy = true;
    g_workerActive = true;
    try {
        std::thread([job, args] {
            Result res;
            res.job = job;
            res.code = RunRadTune(args, res.output);
            {
                const std::lock_guard<std::mutex> lock(g_resultsLock);
                g_results.push_back(std::move(res));
            }
            PostMessageW(g_wnd, WM_APP_DONE, 0, 0);
            g_workerActive = false;
        }).detach();
    } catch (const std::system_error&) {
        g_workerActive = false;
        g_busy = false;   // no thread: the next poll tries again
    }
}

// What an onreset= run reports: "gpuN.factory=1|0|unknown", one line per GPU the
// command tunes.
struct Factory {
    int targets = 0;
    int reset = 0;
};

Factory ParseFactory(const std::string& out) {
    Factory f;
    size_t pos = 0;
    while ((pos = out.find(".factory=", pos)) != std::string::npos) {
        const size_t nl = out.rfind('\n', pos);
        const size_t start = (nl == std::string::npos) ? 0 : nl + 1;
        if (out.compare(start, 3, "gpu") == 0) {
            ++f.targets;
            if (pos + 9 < out.size() && out[pos + 9] == '1') ++f.reset;
        }
        pos += 9;
    }
    return f;
}

// ---- notification area -------------------------------------------------------------

std::wstring CountText() {
    return std::to_wstring(g_used) + L" of " + std::to_wstring(g_cfg.maxReapply);
}

std::wstring StatusText() {
    switch (g_state) {
    case ST_START:   return L"Applying the tuning...";
    case ST_PENDING: return L"Reset seen - re-applying shortly";
    case ST_PAUSED:  return L"Paused: " + g_pauseWhy;
    default: break;
    }
    if (g_factoryHome) return L"Not watching: the tuning reads as factory settings";
    if (g_targets == 0) return L"Nothing to watch: no GPU settings in the command";
    return L"Watching - " + CountText() + L" re-applies used";
}

void UpdateTip() {
    const std::wstring tip = std::wstring(kTitle) + L"\n" + StatusText();
    lstrcpynW(g_nid.szTip, tip.c_str(), ARRAYSIZE(g_nid.szTip));
    if (!g_trayOk) return;
    g_nid.uFlags = NIF_TIP;
    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
}

// Right after logon the notification area may not exist yet: keep trying.
void AddTray() {
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_trayOk = Shell_NotifyIconW(NIM_ADD, &g_nid) != FALSE;
    if (g_trayOk) KillTimer(g_wnd, TIMER_TRAY);
    else SetTimer(g_wnd, TIMER_TRAY, 2000, nullptr);
}

void Notify(const wchar_t* title, const std::wstring& text, bool warning) {
    if (!g_trayOk) return;
    g_nid.uFlags = NIF_INFO;
    lstrcpynW(g_nid.szInfoTitle, title, ARRAYSIZE(g_nid.szInfoTitle));
    lstrcpynW(g_nid.szInfo, text.c_str(), ARRAYSIZE(g_nid.szInfo));
    g_nid.dwInfoFlags = warning ? NIIF_WARNING : NIIF_INFO;
    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
}

void SetLast(const std::wstring& what) {
    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t t[16];
    wsprintfW(t, L"%02d:%02d ", st.wHour, st.wMinute);
    g_last = t + what;
}

// ---- the watchdog itself -----------------------------------------------------------

void Pause(const std::wstring& why) {
    g_state = ST_PAUSED;
    g_pauseWhy = why;
    KillTimer(g_wnd, TIMER_CONFIRM);
    UpdateTip();
}

// Applies the command and starts watching. `automatic` is the start of the
// program itself, as opposed to Restart in the menu: only then is an unclean
// end of the previous run a reason to ask first.
void Begin(bool automatic) {
    g_state = ST_START;
    g_factoryHome = false;
    g_targets = -1;
    g_startTries = 0;
    KillTimer(g_wnd, TIMER_POLL);
    KillTimer(g_wnd, TIMER_CONFIRM);
    KillTimer(g_wnd, TIMER_RETRY);
    UpdateTip();

    if (automatic && g_unclean) {
        Log(L"The previous run did not end cleanly: asking before anything is applied.");
        g_asking = true;
        const int answer = MessageBoxW(nullptr,
            L"Windows did not shut down normally last time, or the RadTune watchdog was stopped abruptly.\n\n"
            L"If the system crashed because of the GPU tuning, applying it again may crash it again.\n\n"
            L"Apply the tuning now?\n\n"
            L"Yes - apply it and keep watching.\n"
            L"No - leave the card as it is. The watchdog stays paused: choose Restart in the menu of its "
            L"icon in the notification area when you want the tuning back.",
            kTitle, MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2 | MB_TOPMOST | MB_SETFOREGROUND);
        g_asking = false;
        if (!IsWindow(g_wnd)) return;   // Quit was chosen while the question was up
        if (answer != IDYES) {
            Log(L"Answer: no. Nothing applied; paused.");
            Pause(L"nothing was applied after an unclean shutdown");
            return;
        }
        Log(L"Answer: yes.");
    }
    g_unclean = false;
    StartJob(JOB_START);
}

void OnDone() {
    Result res;
    {
        const std::lock_guard<std::mutex> lock(g_resultsLock);
        if (g_results.empty()) return;
        res = std::move(g_results.front());
        g_results.pop_front();
    }
    g_busy = false;
    const Job job = res.job;
    const int code = res.code;
    const std::string out = CleanOutput(res.output);

    const Factory f = ParseFactory(out);
    const bool driverDown = out.find("ADLX Initialization failed") != std::string::npos;

    switch (job) {
    case JOB_START:
        if (g_state != ST_START) break;   // paused meanwhile
        if (driverDown && g_startTries < START_RETRIES) {
            ++g_startTries;
            Log(L"The AMD driver is not answering yet - trying again in 10 s.");
            SetTimer(g_wnd, TIMER_RETRY, 10000, nullptr);
            return;
        }
        if (code == 0) {
            Log(L"Applied at start: " + g_cfg.command, out);
            SetLast(L"applied at start");
        } else {
            Log(L"Applied at start with errors (exit code " + std::to_wstring(code) + L"): " + g_cfg.command, out);
            SetLast(L"applied at start, with errors");
            Notify(L"RadTune: not everything was applied",
                   L"Some settings could not be applied at start. Open the log from this icon's menu.", true);
        }
        StartJob(JOB_VERIFY);
        return;

    case JOB_VERIFY:
        if (!driverDown) g_targets = f.targets;
        if (f.reset > 0) {
            // The settings equal the defaults, or could not be applied: from
            // here a reset looks exactly like the state we are already in.
            g_factoryHome = true;
            Log(L"Right after applying, the tuning still reads as factory settings, so a reset could not be "
                L"told apart from it: not watching. Restart from the menu to try again.", out);
        } else if (g_targets == 0) {
            Log(L"The command holds no GPU settings: nothing to watch.");
        } else {
            Log(L"Watching " + std::to_wstring(f.targets) + L" GPU(s): a check every " +
                std::to_wstring(g_cfg.intervalSec) + L" s, at most " + std::to_wstring(g_cfg.maxReapply) +
                L" re-applies (" + std::to_wstring(g_used) + L" already used).");
        }
        if (g_state == ST_START) g_state = ST_WATCH;
        SetTimer(g_wnd, TIMER_POLL, (UINT)g_cfg.intervalSec * 1000, nullptr);
        break;

    case JOB_CHECK:
        if (!driverDown) g_targets = f.targets;
        if (g_state == ST_WATCH && f.reset > 0) {
            g_state = ST_PENDING;
            Log(L"The tuning is back at factory settings. Looking again in " + std::to_wstring(CONFIRM_DELAY_S) +
                L" s before re-applying.", out);
            SetTimer(g_wnd, TIMER_CONFIRM, CONFIRM_DELAY_S * 1000, nullptr);
        }
        break;

    case JOB_REAPPLY:
        if (f.reset == 0) {
            Log(L"No longer at factory settings: left alone.", out);
        } else {
            ++g_used;
            g_lastApply = time(nullptr);
            g_history.push_back(g_lastApply);
            SaveHistory();
            if (code == 0) {
                Log(L"Re-applied after a reset (" + CountText() + L").", out);
                SetLast(L"re-applied after a reset (" + CountText() + L")");
                Notify(L"RadTune: tuning re-applied",
                       L"The driver had reset the GPU tuning; it has been applied again (" + CountText() +
                       L" re-applies used).", false);
            } else {
                Log(L"Re-apply after a reset ended with errors (exit code " + std::to_wstring(code) + L", " +
                    CountText() + L").", out);
                SetLast(L"re-apply after a reset failed (" + CountText() + L")");
                Notify(L"RadTune: re-apply failed",
                       L"The driver reset the GPU tuning and not everything could be applied again. "
                       L"Open the log from this icon's menu.", true);
            }
        }
        if (g_state == ST_PENDING) g_state = ST_WATCH;
        break;
    }
    UpdateTip();
}

// A reset seen twice, CONFIRM_DELAY_S apart: act on it, within the limits.
void OnConfirm() {
    KillTimer(g_wnd, TIMER_CONFIRM);
    if (g_state != ST_PENDING) return;
    if (g_busy) { SetTimer(g_wnd, TIMER_CONFIRM, 1000, nullptr); return; }

    if (g_used >= g_cfg.maxReapply) {
        const std::wstring n = std::to_wstring(g_cfg.maxReapply);
        Log(L"The tuning was reset again after " + n + L" re-applies: paused, the card stays at factory settings.");
        SetLast(L"paused after " + n + L" re-applies");
        Pause(L"reset again after " + n + L" re-applies");
        Notify(L"RadTune: watchdog paused",
               L"The driver reset the GPU tuning again after " + n + L" re-applies, so the card was left at "
               L"factory settings. Choose Restart in this icon's menu to apply the tuning again.", true);
        return;
    }
    const time_t wait = g_lastApply + COOLDOWN_S - time(nullptr);
    if (wait > 0) { SetTimer(g_wnd, TIMER_CONFIRM, (UINT)wait * 1000, nullptr); return; }
    StartJob(JOB_REAPPLY);
}

void ForgetCount() {
    g_used = 0;
    g_history.clear();
    SaveHistory();
}

void OnPauseResume() {
    if (g_busy || g_asking) return;
    if (g_state != ST_PAUSED) {
        Log(L"Paused from the menu.");
        Pause(L"from the menu");
        return;
    }
    // Resuming is the user saying "carry on": the count starts over.
    Log(L"Resumed from the menu; the count starts over.");
    ForgetCount();
    g_state = ST_WATCH;
    SetTimer(g_wnd, TIMER_POLL, (UINT)g_cfg.intervalSec * 1000, nullptr);
    UpdateTip();
    if (!g_factoryHome) StartJob(JOB_CHECK);
}

void OnRestart() {
    if (g_busy || g_asking) return;
    Log(L"Restart from the menu: applying again; the count starts over.");
    ForgetCount();
    Begin(false);
}

void Quit() {
    Log(L"Quit.");
    MarkClean();
    DestroyWindow(g_wnd);
}

void ShowMenu() {
    const UINT lock = (g_busy || g_asking) ? MF_GRAYED : 0;
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, StatusText().c_str());
    if (!g_last.empty()) AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, (L"Last: " + g_last).c_str());
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | lock, IDM_PAUSE, g_state == ST_PAUSED ? L"Resume watching" : L"Pause watching");
    AppendMenuW(menu, MF_STRING | lock, IDM_RESTART, L"Restart  (apply again, count from zero)");
    AppendMenuW(menu, MF_STRING, IDM_LOG, L"Open log");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_QUIT, L"Quit");

    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(g_wnd);   // or the menu stays up when the user clicks elsewhere
    TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, g_wnd, nullptr);
    PostMessageW(g_wnd, WM_NULL, 0, 0);
    DestroyMenu(menu);
}

LRESULT CALLBACK WndProc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    if (g_taskbarCreated && msg == g_taskbarCreated) {   // Explorer restarted: the icon is gone
        AddTray();
        return 0;
    }
    switch (msg) {
    case WM_APP_TRAY:
        if (lp == WM_RBUTTONUP || lp == WM_LBUTTONUP || lp == WM_CONTEXTMENU) ShowMenu();
        return 0;
    case WM_APP_DONE:
        OnDone();
        return 0;
    case WM_TIMER:
        switch (wp) {
        case TIMER_POLL:
            if (g_state == ST_WATCH && !g_busy && !g_factoryHome) StartJob(JOB_CHECK);
            break;
        case TIMER_RESUME:
            KillTimer(w, TIMER_RESUME);
            if (g_state == ST_WATCH && !g_busy && !g_factoryHome) StartJob(JOB_CHECK);
            break;
        case TIMER_CONFIRM: OnConfirm(); break;
        case TIMER_TRAY:    AddTray(); UpdateTip(); break;
        case TIMER_RETRY:
            KillTimer(w, TIMER_RETRY);
            if (g_state == ST_START && !g_busy) StartJob(JOB_START);
            break;
        }
        return 0;
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDM_PAUSE:   OnPauseResume(); break;
        case IDM_RESTART: OnRestart(); break;
        case IDM_LOG:     ShellExecuteW(nullptr, L"open", g_logPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL); break;
        case IDM_QUIT:    Quit(); break;
        }
        return 0;
    case WM_POWERBROADCAST:
        // Some systems lose the tuning across a sleep: do not wait for the next poll.
        if (wp == PBT_APMRESUMEAUTOMATIC) SetTimer(w, TIMER_RESUME, 15000, nullptr);
        return TRUE;
    case WM_QUERYENDSESSION:
        return TRUE;
    case WM_ENDSESSION:
        if (wp) { Log(L"Session ending."); MarkClean(); }
        return 0;
    case WM_CLOSE:   // "RadTuneWatch.exe -quit", or taskkill without /f
        Quit();
        return 0;
    case WM_DESTROY:
        if (g_trayOk) Shell_NotifyIconW(NIM_DELETE, &g_nid);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(w, msg, wp, lp);
}

// ---- command line --------------------------------------------------------------------

bool ParseOption(const std::wstring& tok, std::wstring_view key, int lo, int hi, int& dst, bool& bad) {
    const size_t n = key.size();
    if (tok.compare(0, n, key) != 0) return false;
    wchar_t* end = nullptr;
    const long v = wcstol(tok.c_str() + n, &end, 10);
    if (end == tok.c_str() + n || *end != 0 || v < lo || v > hi) bad = true;
    else dst = (int)v;
    return true;
}

// Our options come first; from the first "-" on, the text is RadTune.exe's
// command and is handed over exactly as written (quotes included).
bool ParseCommandLine(Config& cfg, bool& quit, std::wstring& error) {
    const wchar_t* p = GetCommandLineW();
    if (*p == L'"') { ++p; while (*p && *p != L'"') ++p; if (*p) ++p; }
    else            { while (*p && *p != L' ' && *p != L'\t') ++p; }

    for (;;) {
        while (*p == L' ' || *p == L'\t') ++p;
        if (!*p || *p == L'-') break;
        const wchar_t* start = p;
        while (*p && *p != L' ' && *p != L'\t') ++p;
        const std::wstring tok(start, p);
        bool bad = false;
        if (!ParseOption(tok, L"max=", 1, 99, cfg.maxReapply, bad) &&
            !ParseOption(tok, L"interval=", 5, 3600, cfg.intervalSec, bad)) {
            error = L"Unknown option: " + tok;
            return false;
        }
        if (bad) {
            error = L"Invalid value in " + tok + L" (max=1..99, interval=5..3600 seconds).";
            return false;
        }
    }
    cfg.command = p;
    while (!cfg.command.empty() && (cfg.command.back() == L' ' || cfg.command.back() == L'\t')) cfg.command.pop_back();
    if (cfg.command == L"-quit") { quit = true; return true; }
    if (cfg.command.compare(0, 5, L"-set ") != 0 && cfg.command.compare(0, 6, L"-load ") != 0) {
        error = L"The command has to start with -set or -load.";
        return false;
    }
    return true;
}

// Asks a running watchdog to end and waits for it. 0 = none is left running.
int QuitRunning() {
    const HWND w = FindWindowW(kWndClass, nullptr);
    if (!w) return 0;
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    const HANDLE proc = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!PostMessageW(w, WM_CLOSE, 0, 0)) {   // an elevated watchdog does not take this from a plain process
        if (proc) CloseHandle(proc);
        return 1;
    }
    bool gone = false;
    if (proc) {
        gone = WaitForSingleObject(proc, 5000) == WAIT_OBJECT_0;
        CloseHandle(proc);
    } else {
        for (int i = 0; i < 100 && !gone; ++i) { Sleep(50); gone = FindWindowW(kWndClass, nullptr) == nullptr; }
    }
    return gone ? 0 : 1;
}

} // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
    SetProcessDPIAware();
    g_inst = inst;

    bool quit = false;
    std::wstring error;
    if (!ParseCommandLine(g_cfg, quit, error)) {
        MessageBoxW(nullptr,
            (error + L"\n\nUsage:\n  RadTuneWatch.exe [max=N] [interval=seconds] -set ... | -load ...\n"
                     L"  RadTuneWatch.exe -quit\n\n"
                     L"It is normally started by the task that \"RadTune -schedule watchdog ...\" creates.").c_str(),
            kTitle, MB_OK | MB_ICONWARNING);
        return 2;
    }
    if (quit) return QuitRunning();

    wchar_t self[MAX_PATH] = { 0 };
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring dir(self);
    const size_t slash = dir.find_last_of(L"\\/");
    dir = (slash == std::wstring::npos) ? L"" : dir.substr(0, slash + 1);
    g_radtune = dir + L"RadTune.exe";
    if (GetFileAttributesW(g_radtune.c_str()) == INVALID_FILE_ATTRIBUTES) {
        MessageBoxW(nullptr, (L"RadTune.exe was not found next to the watchdog:\n" + g_radtune +
                              L"\n\nKeep the files from the release zip together.").c_str(),
                    kTitle, MB_OK | MB_ICONERROR);
        return 2;
    }

    // One watchdog per session. One that is just ending (a schedule being
    // replaced) still holds the name for a moment: give it time.
    HANDLE mutex = nullptr;
    for (int i = 0; i < 25; ++i) {
        mutex = CreateMutexW(nullptr, FALSE, kMutexName);
        if (mutex && GetLastError() != ERROR_ALREADY_EXISTS) break;
        if (mutex) CloseHandle(mutex);
        mutex = nullptr;
        Sleep(200);
    }
    if (!mutex) return 0;   // another one is running

    InitLog();
    g_unclean = RegRead(L"watchrunning") == L"1";
    RegWrite(L"watchrunning", L"1");
    LoadHistory();
    g_used = (int)g_history.size();

    WNDCLASSW wc{};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.lpszClassName = kWndClass;
    RegisterClassW(&wc);
    // A real top-level window, never shown: a message-only one would not be told
    // about logoff and shutdown.
    g_wnd = CreateWindowExW(0, kWndClass, kTitle, WS_OVERLAPPED, 0, 0, 0, 0, nullptr, nullptr, inst, nullptr);
    if (!g_wnd) return 3;
    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

    g_nid.cbSize = sizeof(g_nid);
    g_nid.hWnd = g_wnd;
    g_nid.uID = 1;
    g_nid.uCallbackMessage = WM_APP_TRAY;
    g_nid.hIcon = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(101), IMAGE_ICON,
                                    GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
    if (!g_nid.hIcon) g_nid.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    lstrcpynW(g_nid.szTip, kTitle, ARRAYSIZE(g_nid.szTip));
    AddTray();

    Log(L"Started: at most " + std::to_wstring(g_cfg.maxReapply) + L" re-applies, a check every " +
        std::to_wstring(g_cfg.intervalSec) + L" s" +
        (g_used ? L" (" + std::to_wstring(g_used) + L" re-applies in the last hour still count)" : L"") + L".");
    Begin(true);

    MSG msg;
    while (IsWindow(g_wnd) && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    // A run still in flight (Quit during an apply) gets a moment to end, rather
    // than being cut off halfway through writing settings.
    for (int i = 0; i < 200 && g_workerActive; ++i) Sleep(50);
    CloseHandle(mutex);
    return 0;
}
