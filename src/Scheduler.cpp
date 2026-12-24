#include "Scheduler.h"

#include <Windows.h>
#include <iostream>
#include <fstream>
#include <sstream>
#include <cstdlib>
#include <cstdio>
#include <cstring>

namespace {

// True if this process holds an elevated token. Used to keep the failure
// message honest: schtasks returns a generic code 1 for very different causes
// (malformed XML, access denied, ...), so we must not blame elevation blindly.
bool IsElevated() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
        return false;
    TOKEN_ELEVATION elevation{};
    DWORD size = sizeof(elevation);
    const bool ok = GetTokenInformation(token, TokenElevation, &elevation,
                                        sizeof(elevation), &size) != 0;
    CloseHandle(token);
    return ok && elevation.TokenIsElevated != 0;
}

std::string XmlEscape(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (char c : in) {
        switch (c) {
            case '&':  out += "&amp;";  break;
            case '<':  out += "&lt;";   break;
            case '>':  out += "&gt;";   break;
            case '"':  out += "&quot;"; break;
            case '\'': out += "&apos;"; break;
            default:   out += c;        break;
        }
    }
    return out;
}

// Re-serialize the payload into a command line. Arguments containing spaces are
// quoted so they survive as a single token when the task fires (e.g. -load paths).
std::string JoinPayload(const std::vector<std::string>& payload) {
    std::string joined;
    for (size_t i = 0; i < payload.size(); ++i) {
        if (i) joined += ' ';
        const std::string& a = payload[i];
        if (a.find(' ') != std::string::npos)
            joined += "\"" + a + "\"";
        else
            joined += a;
    }
    return joined;
}

std::string GetExePath() {
    char buf[MAX_PATH] = { 0 };
    GetModuleFileNameA(nullptr, buf, MAX_PATH);
    return std::string(buf);
}

// What the task should run. RadTune.exe is a console program, so started
// directly by Task Scheduler it flashes a console window at every run (issue
// #5). When RadTuneTask.exe - a windowless launcher that runs RadTune.exe hidden
// and returns its exit code - sits next to us, the task runs that instead.
std::string TaskCommandPath(bool& windowless) {
    const std::string exe = GetExePath();
    const size_t slash = exe.find_last_of("\\/");
    const std::string launcher =
        (slash == std::string::npos ? std::string() : exe.substr(0, slash + 1)) + "RadTuneTask.exe";
    windowless = GetFileAttributesA(launcher.c_str()) != INVALID_FILE_ATTRIBUTES;
    return windowless ? launcher : exe;
}

// RadTuneWatch.exe next to us, or empty when it is not there.
std::string WatchdogPath() {
    const std::string exe = GetExePath();
    const size_t slash = exe.find_last_of("\\/");
    const std::string path =
        (slash == std::string::npos ? std::string() : exe.substr(0, slash + 1)) + "RadTuneWatch.exe";
    return GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES ? path : std::string();
}

std::string TempXmlPath() {
    char tmp[MAX_PATH] = { 0 };
    GetTempPathA(MAX_PATH, tmp);
    return std::string(tmp) + "radtune_task.xml";
}

bool BuildTriggerXml(const std::string& trigger, std::string& triggerXml, std::string& error) {
    if (trigger == "logon") {
        triggerXml = "    <LogonTrigger>\n      <Enabled>true</Enabled>\n    </LogonTrigger>\n";
        return true;
    }
    if (trigger == "startup") {
        triggerXml = "    <BootTrigger>\n      <Enabled>true</Enabled>\n    </BootTrigger>\n";
        return true;
    }
    if (trigger.rfind("daily=", 0) == 0) {
        const std::string hhmm = trigger.substr(6);   // expect HH:MM
        if (hhmm.size() != 5 || hhmm[2] != ':') {
            error = "Invalid time for daily, expected daily=HH:MM (e.g. daily=09:00)";
            return false;
        }
        // The date part of StartBoundary only needs to be in the past for a daily
        // schedule to be active; a fixed past date keeps the trigger deterministic.
        triggerXml =
            "    <CalendarTrigger>\n"
            "      <StartBoundary>2020-01-01T" + hhmm + ":00</StartBoundary>\n"
            "      <Enabled>true</Enabled>\n"
            "      <ScheduleByDay>\n"
            "        <DaysInterval>1</DaysInterval>\n"
            "      </ScheduleByDay>\n"
            "    </CalendarTrigger>\n";
        return true;
    }
    error = "Unknown trigger '" + trigger + "' (use: logon | startup | daily=HH:MM)";
    return false;
}

// Do not declare a byte encoding here. schtasks reads the task file into a
// Unicode string before passing it to the XML parser; declaring UTF-8 at that
// point makes MSXML try (and fail) to switch encodings. Microsoft's schtasks
// XML examples likewise use a declaration without an encoding attribute.
std::string BuildTaskXml(const std::string& triggerXml, const std::string& exePath, const std::string& args,
                         bool watchdog) {
    std::ostringstream xml;
    xml << "<?xml version=\"1.0\"?>\n"
        << "<Task version=\"1.2\" xmlns=\"http://schemas.microsoft.com/windows/2004/02/mit/task\">\n"
        << "  <RegistrationInfo>\n"
        << "    <Description>" << (watchdog
               ? "Applies AMD GPU tuning at logon and re-applies it when the driver resets it (RadTune watchdog)"
               : "Re-applies AMD GPU tuning automatically (RadTune)") << "</Description>\n"
        << "  </RegistrationInfo>\n"
        << "  <Triggers>\n" << triggerXml << "  </Triggers>\n"
        << "  <Principals>\n"
        << "    <Principal id=\"Author\">\n"
        << "      <LogonType>InteractiveToken</LogonType>\n"
        << "      <RunLevel>HighestAvailable</RunLevel>\n"
        << "    </Principal>\n"
        << "  </Principals>\n"
        << "  <Settings>\n"
        << "    <MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>\n"
        << "    <DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>\n"
        << "    <StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>\n"
        << "    <StartWhenAvailable>true</StartWhenAvailable>\n"
        << "    <ExecutionTimeLimit>PT0S</ExecutionTimeLimit>\n"
        << "    <Enabled>true</Enabled>\n"
        << "  </Settings>\n"
        << "  <Actions Context=\"Author\">\n"
        << "    <Exec>\n"
        << "      <Command>" << XmlEscape(exePath) << "</Command>\n"
        << "      <Arguments>" << XmlEscape(args) << "</Arguments>\n"
        << "    </Exec>\n"
        << "  </Actions>\n"
        << "</Task>\n";
    return xml.str();
}

// Runs a command (schtasks, or RadTuneWatch.exe -quit) and returns its exit
// code. We use CreateProcess with
// STARTF_USESTDHANDLES (inheriting our own std handles) rather than std::system:
// when RadTune runs under the GUI (no console, stdout redirected to a pipe),
// std::system's child does NOT reliably inherit that pipe, so schtasks output
// was lost - that's why "Show status" appeared to do nothing. Passing our std
// handles explicitly makes schtasks write to wherever RadTune's stdout points
// (the GUI pipe, or the console when run directly). CreateProcess only parses
// the first token for the executable, so quoted paths in the args are preserved.
int RunCommand(const std::string& cmdline) {
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput  = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError  = GetStdHandle(STD_ERROR_HANDLE);

    PROCESS_INFORMATION pi{};
    std::string cmd = cmdline;  // CreateProcess may modify the buffer
    if (!CreateProcessA(nullptr, &cmd[0], nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi))
        return -1;

    CloseHandle(pi.hThread);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    return (int)code;
}

// Asks a running watchdog to quit (it waits for it). The task that started it
// is gone or replaced by then, so nothing brings it back until the next logon.
void StopWatchdog() {
    const std::string watch = WatchdogPath();
    if (!watch.empty()) RunCommand("\"" + watch + "\" -quit");
}

// max=N and interval=S, the watchdog's own options. RadTuneWatch.exe checks
// them again; refusing them here puts the error where the user is looking.
bool CheckWatchdogOption(const std::string& opt, std::string& error) {
    struct Opt { const char* key; int lo, hi; };
    static const Opt kOpts[] = { { "max=", 1, 99 }, { "interval=", 5, 3600 } };
    for (const Opt& o : kOpts) {
        if (opt.rfind(o.key, 0) != 0) continue;
        const std::string v = opt.substr(std::strlen(o.key));
        int n = -1;
        try {
            size_t used = 0;
            n = std::stoi(v, &used);
            if (used != v.size()) n = -1;
        } catch (...) {}
        if (n >= o.lo && n <= o.hi) return true;
        error = "Invalid watchdog option '" + opt + "' (" + o.key + std::to_string(o.lo) + ".." +
                std::to_string(o.hi) + ").";
        return false;
    }
    error = "Unknown watchdog option '" + opt + "' (use max=N and interval=seconds before -set or -load).";
    return false;
}

} // namespace

namespace Scheduler {

bool Install(const std::string& trigger, const std::vector<std::string>& fullPayload, std::string& error) {
    const bool watchdog = (trigger == "watchdog");

    // The watchdog's own options come before the command.
    std::vector<std::string> payload = fullPayload;
    size_t options = 0;
    if (watchdog) {
        while (options < payload.size() && !payload[options].empty() && payload[options][0] != '-') {
            if (!CheckWatchdogOption(payload[options], error)) return false;
            ++options;
        }
    }
    if (payload.size() <= options) {
        error = "Nothing to schedule: provide a -set or -load command after the trigger.";
        return false;
    }
    const std::string& verb = payload[options];
    if (verb != "-set" && verb != "-load") {
        error = "Scheduled command must start with -set or -load (got '" + verb + "').";
        return false;
    }

    // A watchdog lives in the notification area, so it starts when someone logs on.
    std::string triggerXml;
    if (!BuildTriggerXml(watchdog ? "logon" : trigger, triggerXml, error))
        return false;

    bool windowless = false;
    std::string command = TaskCommandPath(windowless);
    if (watchdog) {
        command = WatchdogPath();
        if (command.empty()) {
            error = "RadTuneWatch.exe not found next to RadTune.exe - the watchdog needs it. "
                    "Keep the files from the release zip together.";
            return false;
        }
    } else if (!windowless) {
        std::cout << "[i] RadTuneTask.exe not found next to RadTune.exe - the task will flash a "
                     "console window each time it runs. Keep the files from the release zip together."
                  << std::endl;
    }
    const std::string xml = BuildTaskXml(triggerXml, command, JoinPayload(payload), watchdog);
    const std::string xmlPath = TempXmlPath();
    {
        std::ofstream f(xmlPath, std::ios::binary | std::ios::trunc);
        if (!f) {
            error = "Could not write temporary task file: " + xmlPath;
            return false;
        }
        f << xml;
    }

    const std::string cmd =
        "schtasks /create /tn \"" + std::string(TASK_NAME) + "\" /xml \"" + xmlPath + "\" /f";
    const int rc = RunCommand(cmd);
    std::remove(xmlPath.c_str());

    if (rc != 0) {
        // schtasks prints the real reason (bad XML, access denied, ...) to our
        // stdout/stderr; point at it instead of guessing. Only mention elevation
        // when we actually lack it - blaming it unconditionally sent users
        // chasing an Administrator console while the true cause was elsewhere.
        error = "schtasks failed (code " + std::to_string(rc) + "). See the schtasks error above.";
        if (!IsElevated())
            error += " Note: creating a task with highest privileges requires running RadTune "
                     "from an elevated (Administrator) console.";
        return false;
    }

    // The task was replaced: a watchdog still running holds the previous command.
    StopWatchdog();
    if (watchdog && RunCommand("schtasks /run /tn \"" + std::string(TASK_NAME) + "\"") != 0) {
        error = "The task was created, but the watchdog could not be started now. It starts at the next logon.";
        return false;
    }
    return true;
}

bool Remove(std::string& error) {
    const std::string cmd = "schtasks /delete /tn \"" + std::string(TASK_NAME) + "\" /f";
    if (RunCommand(cmd) != 0) {
        error = "Could not delete the task. It may not exist, or admin rights are required.";
        return false;
    }
    StopWatchdog();
    return true;
}

void Status() {
    const std::string cmd = "schtasks /query /tn \"" + std::string(TASK_NAME) + "\" /v /fo LIST";
    if (RunCommand(cmd) != 0) {
        std::cout << "\n[i] No scheduled task named \"" << TASK_NAME
                  << "\" exists yet. Use \"Create schedule\" to add one." << std::endl;
    }
}

} // namespace Scheduler
