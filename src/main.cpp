#include "ADLXHelper.h"
#include "IGPUManualGFXTuning.h"
#include "IGPUManualVRAMTuning.h"
#include "IGPUManualFanTuning.h"
#include "IGPUManualPowerTuning.h"
#include "IGPUTuning.h"
#include "IPerformanceMonitoring.h"
#include "IDisplays.h"
#include "IDisplaySettings.h"
#include <iostream>
#include <vector>
#include <string>
#include <iomanip>
#include <optional>
#include <thread>
#include <chrono>
#include <functional>
#include <io.h>
#include <algorithm>
#include <cstring>
#include <fstream>
#include <cstdio>
#include <conio.h>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

// Single source of truth is CMakeLists (project VERSION -> compile definition).
// The fallback keeps non-CMake builds compiling.
#ifndef RADTUNE_VERSION
#define RADTUNE_VERSION "dev"
#endif

using namespace adlx;

// Helper to print results
void PrintResult(const std::string& msg, ADLX_RESULT res) {
    std::cout << msg << ": " << (res == ADLX_OK ? "OK" : "Failed (Code: " + std::to_string(res) + ")") << std::endl;
}

// VRAM memory timing preset <-> name mapping (ADLX_MEMORYTIMING_DESCRIPTION).
// This is the "Memory Timing Control" preset in AMD Adrenalin, not manual
// sub-timings: a fixed set of presets the driver exposes per GPU.
const char* MemTimingName(ADLX_MEMORYTIMING_DESCRIPTION d) {
    switch (d) {
        case MEMORYTIMING_DEFAULT:              return "default";
        case MEMORYTIMING_FAST_TIMING:          return "fast";
        case MEMORYTIMING_FAST_TIMING_LEVEL_2:  return "fast2";
        case MEMORYTIMING_AUTOMATIC:            return "auto";
        case MEMORYTIMING_MEMORYTIMING_LEVEL_1: return "level1";
        case MEMORYTIMING_MEMORYTIMING_LEVEL_2: return "level2";
        default:                                return "unknown";
    }
}

// Parses a memtiming= value (name or 0-5) into the enum. Returns -1 (the "unset"
// sentinel used by the -set path) when the token is not a known preset.
int ParseMemTiming(const std::string& v) {
    if (v == "default" || v == "0") return MEMORYTIMING_DEFAULT;
    if (v == "fast"    || v == "1") return MEMORYTIMING_FAST_TIMING;
    if (v == "fast2"   || v == "2") return MEMORYTIMING_FAST_TIMING_LEVEL_2;
    if (v == "auto"    || v == "3") return MEMORYTIMING_AUTOMATIC;
    if (v == "level1"  || v == "4") return MEMORYTIMING_MEMORYTIMING_LEVEL_1;
    if (v == "level2"  || v == "5") return MEMORYTIMING_MEMORYTIMING_LEVEL_2;
    return -1;
}

// Fills `out` with the memory-timing presets this GPU actually supports. The
// ADLX enum lists every preset across all Radeon architectures; a given card
// exposes only a subset (e.g. Adrenalin's "Standard"/"Accelerated"). Returns
// false if the list could not be queried (caller should not hard-block then).
bool GetSupportedMemTimings(IADLXManualVRAMTuning2Ptr vram2, IADLXManualVRAMTuning1Ptr vram1,
                            std::vector<ADLX_MEMORYTIMING_DESCRIPTION>& out) {
    IADLXMemoryTimingDescriptionListPtr list;
    ADLX_RESULT res = ADLX_FAIL;
    if (vram2)      res = vram2->GetSupportedMemoryTimingDescriptionList(&list);
    else if (vram1) res = vram1->GetSupportedMemoryTimingDescriptionList(&list);
    if (ADLX_FAILED(res) || !list) return false;
    for (adlx_uint i = 0; i < list->Size(); ++i) {
        IADLXMemoryTimingDescriptionPtr item;
        if (ADLX_SUCCEEDED(list->At(i, &item)) && item) {
            ADLX_MEMORYTIMING_DESCRIPTION d;
            if (ADLX_SUCCEEDED(item->GetDescription(&d))) out.push_back(d);
        }
    }
    return true;
}

// Joins preset names. Default separator reads well for humans ("default, fast");
// machine-readable output passes "," so the consumer doesn't have to trim.
std::string JoinMemTimingNames(const std::vector<ADLX_MEMORYTIMING_DESCRIPTION>& v,
                               const char* sep = ", ") {
    std::string s;
    for (size_t i = 0; i < v.size(); ++i) {
        if (i) s += sep;
        s += MemTimingName(v[i]);
    }
    return s;
}

// Outcome of an apply pass. `failed` drives the process exit code: RadTune's
// whole point is unattended re-application from a scheduled task, and a run that
// silently reports success while applying nothing is worse than a loud failure.
struct ApplyResult {
    int applied = 0;
    int failed  = 0;
};

// Reports a setting rejected before we even called ADLX (unsupported feature or
// preset). Counts as a failure so the exit code reflects it.
void ReportRejected(ApplyResult& r, const std::string& message) {
    std::cerr << " [!] " << message << std::endl;
    ++r.failed;
}

// Formats an ADLX_IntRange for the -list output, e.g. "[-200 .. 200]".
std::string RangeText(const ADLX_IntRange& r) {
    return "[" + std::to_string(r.minValue) + " .. " + std::to_string(r.maxValue) + "]";
}

// Checks a requested value against the card's advertised range BEFORE calling
// ADLX. This is not belt-and-braces: ADLX silently ignores an out-of-range
// value and still returns ADLX_OK, so without this check "core=99999" would be
// reported as applied (and exit 0) while the GPU kept its old setting.
// If the range itself can't be read, we let ADLX decide rather than block.
bool InRange(ApplyResult& r, ADLX_RESULT rangeRes, const ADLX_IntRange& range,
             int value, const std::string& what, const std::string& unit) {
    if (ADLX_FAILED(rangeRes)) return true;
    if (value >= range.minValue && value <= range.maxValue) return true;
    ReportRejected(r, what + " " + std::to_string(value) + unit + " is out of range "
                      + RangeText(range) + " for this GPU.");
    return false;
}

using Fmt      = std::function<std::string(int)>;
using ReadBack = std::function<ADLX_RESULT(adlx_int*)>;

Fmt WithUnit(const std::string& unit, bool showSign = false) {
    return [unit, showSign](int v) {
        return std::string(showSign && v >= 0 ? "+" : "") + std::to_string(v) + unit;
    };
}

// Reports a Set* outcome, trusting the value read back over the return code.
// ADLX can answer OK and still apply something else: on an RX 9060 XT a -500 MHz
// core offset - inside the range the card itself advertises - lands as -400
// (issue #11). So after a successful write the setting is read back, and a
// mismatch is reported (and counted as a failure) instead of claiming success.
// If the read-back itself fails we fall back to trusting the write.
void ReportVerified(ApplyResult& r, const std::string& what, int requested, const Fmt& fmt,
                    ADLX_RESULT setRes, const ReadBack& readBack) {
    if (ADLX_FAILED(setRes)) {
        std::cerr << " [!] Failed to set " << what << ": " << fmt(requested)
                  << " (Error: " << setRes << ")" << std::endl;
        ++r.failed;
        return;
    }
    adlx_int actual = 0;
    if (readBack && ADLX_SUCCEEDED(readBack(&actual)) && actual != requested) {
        std::cerr << " [!] " << what << ": requested " << fmt(requested)
                  << ", but the driver applied " << fmt(actual) << "." << std::endl;
        ++r.failed;
        return;
    }
    std::cout << " -> " << what << ": " << fmt(requested) << std::endl;
    ++r.applied;
}

// Core min has no IsSupported gate in ADLX. Cards that expose no minimum clock
// (RX 9060 XT and 9070 XT; Adrenalin shows none there either) answer with an
// unreadable range, so that is what "not supported" means here (issue #10).
bool CoreMinSupported(IADLXManualGraphicsTuning2Ptr gfx2) {
    ADLX_IntRange rg{};
    return gfx2 && ADLX_SUCCEEDED(gfx2->GetGPUMinFrequencyRange(&rg));
}

// From Navi4 (RDNA4) on, the max clock and the voltage are OFFSETS from the
// card's base values; on RDNA2/3 they are absolute MHz / mV (ADLX: "Start from
// Navi4+, the maximum frequency is an offset"). ADLX has no flag for it, so we
// read it off the range: an offset range always contains 0 (= stock), while an
// absolute clock or voltage range never does.
bool IsOffsetRange(const ADLX_IntRange& r) { return r.minValue <= 0 && r.maxValue >= 0; }

// Labels for the two settings whose meaning depends on the generation. Unknown
// (range unreadable) gets the neutral name.
std::string CoreMaxLabel(bool known, const ADLX_IntRange& r) {
    return known && IsOffsetRange(r) ? "Core max offset" : "Core max";
}
std::string VoltageLabel(bool known, const ADLX_IntRange& r) {
    return known && IsOffsetRange(r) ? "Voltage offset" : "Voltage";
}

// --- Fan tuning -------------------------------------------------------------
using FanCurve = std::vector<std::pair<int, int>>;   // (temperature C, speed %)

// Reads the card's current fan curve. False if the curve can't be read.
bool ReadFanCurve(IADLXManualFanTuningPtr fan, FanCurve& out) {
    out.clear();
    IADLXManualFanTuningStateListPtr states;
    if (!fan || ADLX_FAILED(fan->GetFanTuningStates(&states)) || !states) return false;
    for (adlx_uint i = 0; i < states->Size(); ++i) {
        IADLXManualFanTuningStatePtr s;
        adlx_int t = 0, sp = 0;
        if (ADLX_FAILED(states->At(i, &s)) || !s ||
            ADLX_FAILED(s->GetTemperature(&t)) || ADLX_FAILED(s->GetFanSpeed(&sp)))
            return false;
        out.emplace_back(t, sp);
    }
    return !out.empty();
}

// "40:20,55:35,..." - the format fancurve= takes and -get prints.
std::string FanCurveText(const FanCurve& c) {
    std::string s;
    for (size_t i = 0; i < c.size(); ++i) {
        if (i) s += ",";
        s += std::to_string(c[i].first) + ":" + std::to_string(c[i].second);
    }
    return s;
}

bool ParseFanCurve(const std::string& text, FanCurve& out) {
    out.clear();
    size_t p = 0;
    while (true) {
        const size_t comma = text.find(',', p);
        const std::string pt = text.substr(p, comma == std::string::npos ? std::string::npos : comma - p);
        const size_t colon = pt.find(':');
        if (colon == std::string::npos) return false;
        try {
            size_t used = 0;
            const std::string ts = pt.substr(0, colon), ss = pt.substr(colon + 1);
            const int t = std::stoi(ts, &used);
            if (used != ts.size()) return false;
            const int sp = std::stoi(ss, &used);
            if (used != ss.size()) return false;
            out.emplace_back(t, sp);
        } catch (...) {
            return false;
        }
        if (comma == std::string::npos) break;
        p = comma + 1;
    }
    return !out.empty();
}

// What this card's manual fan tuning supports. Each feature has its own gate in
// ADLX and RDNA generations differ, so nothing is assumed - the CLI rejects, and
// the GUI disables, whatever isn't here.
struct FanCaps {
    bool minSpeed = false, target = false, acoustic = false, curve = false;
    ADLX_IntRange minSpeedRange{}, targetRange{}, acousticRange{}, curveSpeed{}, curveTemp{};
    size_t curvePoints = 0;
};

FanCaps ProbeFan(IADLXManualFanTuningPtr fan) {
    FanCaps c;
    if (!fan) return c;
    adlx_bool s = false;
    c.minSpeed = ADLX_SUCCEEDED(fan->IsSupportedMinFanSpeed(&s)) && s &&
                 ADLX_SUCCEEDED(fan->GetMinFanSpeedRange(&c.minSpeedRange));
    s = false;
    c.target   = ADLX_SUCCEEDED(fan->IsSupportedTargetFanSpeed(&s)) && s &&
                 ADLX_SUCCEEDED(fan->GetTargetFanSpeedRange(&c.targetRange));
    s = false;
    c.acoustic = ADLX_SUCCEEDED(fan->IsSupportedMinAcousticLimit(&s)) && s &&
                 ADLX_SUCCEEDED(fan->GetMinAcousticLimitRange(&c.acousticRange));
    // The curve has no IsSupported gate: it is usable when both its ranges and
    // its current points can be read.
    FanCurve cur;
    c.curve = ADLX_SUCCEEDED(fan->GetFanTuningRanges(&c.curveSpeed, &c.curveTemp)) &&
              ReadFanCurve(fan, cur);
    c.curvePoints = cur.size();
    return c;
}

// Everything one -set / -load run may ask for. An empty optional means "leave it
// alone", a present one "apply exactly this value" - so every number is legal,
// including negative offsets and 0, and partial requests are the normal case.
struct TuningRequest {
    std::optional<int> coreMax, coreMin, voltage, vramMax, memTiming, powerLimit, zeroRPM;
    std::optional<int> fanMin, fanTarget, acoustic;
    std::optional<FanCurve> fanCurve;

    bool Any() const {
        return coreMax || coreMin || voltage || vramMax || memTiming || powerLimit || zeroRPM ||
               fanMin || fanTarget || acoustic || fanCurve;
    }
};

#include "ProfileParser.h"
#include "Scheduler.h"

// Handles the "-schedule" verb. Returns true if the verb was consumed (caller
// should exit with *exitCode). Registering a task does not need ADLX, so this
// runs before the SDK is initialized.
bool HandleScheduleVerb(int argc, char* argv[], int& exitCode) {
    if (argc < 2 || std::string(argv[1]) != "-schedule")
        return false;

    auto usage = []() {
        std::cout << "Usage:\n"
                  << "  RadTune -schedule <trigger> <command>\n"
                  << "  Triggers : logon | startup | daily=HH:MM\n"
                  << "  Watchdog : RadTune -schedule watchdog [max=N] [interval=seconds] <command>\n"
                  << "             (at logon, then stays in the notification area and re-applies the GPU\n"
                  << "              tuning when the driver resets it - at most N times, default 3)\n"
                  << "  Manage   : RadTune -schedule status | remove\n\n"
                  << "Examples:\n"
                  << "  RadTune -schedule logon -set gpu=0 core=2500 volt=1050\n"
                  << "  RadTune -schedule daily=09:00 -load \"C:\\profile.xml\"\n"
                  << "  RadTune -schedule watchdog max=3 -set gpu=0 volt=-50 power=10\n"
                  << "  RadTune -schedule remove\n";
    };

    if (argc < 3) { usage(); exitCode = 1; return true; }

    std::string sub = argv[2];
    std::string error;

    if (sub == "remove") {
        exitCode = Scheduler::Remove(error) ? 0 : 1;
        if (exitCode == 0) std::cout << "\033[1;32m[+] Scheduled task removed.\033[0m" << std::endl;
        else               std::cerr << "\033[1;31m[!] " << error << "\033[0m" << std::endl;
        return true;
    }
    if (sub == "status") {
        Scheduler::Status();
        exitCode = 0;
        return true;
    }

    // Otherwise `sub` is the trigger and the remaining args are the payload command.
    std::vector<std::string> payload;
    for (int i = 3; i < argc; ++i) payload.push_back(argv[i]);

    if (Scheduler::Install(sub, payload, error)) {
        std::cout << "\033[1;32m[+] Scheduled task '" << Scheduler::TASK_NAME
                  << "' created (trigger: " << sub << ").\033[0m" << std::endl;
        if (sub == "watchdog")
            std::cout << "    The watchdog has been started: look for the RadTune icon in the notification area." << std::endl;
        std::cout << "    Runs with highest privileges. Verify with: RadTune -schedule status" << std::endl;
        exitCode = 0;
    } else {
        std::cerr << "\033[1;31m[!] " << error << "\033[0m" << std::endl;
        exitCode = 1;
    }
    return true;
}

void ShowGPUSettings(IADLXGPUPtr gpu, IADLXGPUTuningServicesPtr tuningServices) {
    const char* name;
    gpu->Name(&name);
    const char* vramType;
    gpu->VRAMType(&vramType);
    adlx_uint vramMB;
    gpu->TotalVRAM(&vramMB);
    const char* devId;
    gpu->DeviceId(&devId);

    std::cout << "\n\033[1;36m[#] GPU Information: " << name << "\033[0m" << std::endl;
    std::cout << "--------------------------------------------------------" << std::endl;
    std::cout << " [System]    ID: " << devId << "  VRAM: " << vramMB << " MB " << vramType << std::endl;

    // 1. Manual Graphics Tuning
    adlx_bool supported = false;
    tuningServices->IsSupportedManualGFXTuning(gpu, &supported);
    if (supported) {
        IADLXInterfacePtr manualGFXIfc;
        tuningServices->GetManualGFXTuning(gpu, &manualGFXIfc);
        IADLXManualGraphicsTuning2Ptr gfx2(manualGFXIfc);
        if (gfx2) {
            // Ranges first: they say whether core max / voltage are offsets
            // (RDNA4) or absolute values (RDNA2/3), which picks the labels.
            ADLX_IntRange rMin{}, rMax{}, rVolt{};
            const bool okMin  = ADLX_SUCCEEDED(gfx2->GetGPUMinFrequencyRange(&rMin));
            const bool okMax  = ADLX_SUCCEEDED(gfx2->GetGPUMaxFrequencyRange(&rMax));
            const bool okVolt = ADLX_SUCCEEDED(gfx2->GetGPUVoltageRange(&rVolt));

            adlx_int minFreq = 0, maxFreq = 0, voltage = 0;
            const bool hasMin = okMin && ADLX_SUCCEEDED(gfx2->GetGPUMinFrequency(&minFreq));
            gfx2->GetGPUMaxFrequency(&maxFreq);
            gfx2->GetGPUVoltage(&voltage);
            std::cout << std::left << std::setw(15) << " [GFX]"
                      << "Core min: " << std::setw(10) << (hasMin ? std::to_string(minFreq) + " MHz" : "n/a")
                      << CoreMaxLabel(okMax, rMax) << ": " << std::setw(10) << (std::to_string(maxFreq) + " MHz")
                      << VoltageLabel(okVolt, rVolt) << ": " << (std::to_string(voltage) + " mV") << std::endl;

            // Allowed ranges, so the user doesn't have to discover the card's
            // limits by trial and error - especially when core max is an offset
            // and its span is not guessable.
            if (okMin || okMax || okVolt) {
                std::cout << std::left << std::setw(15) << " [GFX range]";
                if (okMin)  std::cout << "coremin=" << std::setw(15) << RangeText(rMin);
                if (okMax)  std::cout << "core=" << std::setw(15) << RangeText(rMax);
                if (okVolt) std::cout << "volt=" << RangeText(rVolt);
                std::cout << std::endl;
            }
        } else {
            IADLXManualGraphicsTuning1Ptr gfx1(manualGFXIfc);
            if (gfx1) {
                IADLXManualTuningStateListPtr states;
                gfx1->GetGPUTuningStates(&states);
                std::cout << " [GFX] Status: " << states->Size() << " discrete states configured." << std::endl;
            }
        }
    } else {
        std::cout << " [GFX] Status: Manual Tuning NOT supported." << std::endl;
    }

    // 2. VRAM Tuning
    tuningServices->IsSupportedManualVRAMTuning(gpu, &supported);
    if (supported) {
        IADLXInterfacePtr vramIfc;
        tuningServices->GetManualVRAMTuning(gpu, &vramIfc);
        IADLXManualVRAMTuning2Ptr vram2(vramIfc);
        IADLXManualVRAMTuning1Ptr vram1(vramIfc);
        if (vram2) {
            adlx_int maxFreq;
            vram2->GetMaxVRAMFrequency(&maxFreq);
            std::cout << std::left << std::setw(15) << " [VRAM]"
                      << "Max Frequency: " << std::setw(12) << (std::to_string(maxFreq) + " MHz");
            ADLX_IntRange rVram{};
            if (ADLX_SUCCEEDED(vram2->GetMaxVRAMFrequencyRange(&rVram)))
                std::cout << "vram=" << RangeText(rVram);
            std::cout << std::endl;
        } else {
             std::cout << " [VRAM] Status: Manual VRAM Tuning 1 supported." << std::endl;
        }

        // Memory timing preset (VRAM latency control). Guarded by its own
        // IsSupportedMemoryTiming: many cards do manual VRAM freq but not this.
        adlx_bool mtSupported = false;
        ADLX_MEMORYTIMING_DESCRIPTION mt;
        ADLX_RESULT mtRes = ADLX_FAIL;
        if (vram2) {
            vram2->IsSupportedMemoryTiming(&mtSupported);
            if (mtSupported) mtRes = vram2->GetMemoryTimingDescription(&mt);
        } else if (vram1) {
            vram1->IsSupportedMemoryTiming(&mtSupported);
            if (mtSupported) mtRes = vram1->GetMemoryTimingDescription(&mt);
        }
        if (mtSupported && ADLX_SUCCEEDED(mtRes)) {
            std::vector<ADLX_MEMORYTIMING_DESCRIPTION> presets;
            GetSupportedMemTimings(vram2, vram1, presets);
            std::cout << std::left << std::setw(15) << " [VRAM Timing]"
                      << "Preset: " << std::setw(10) << MemTimingName(mt);
            if (!presets.empty())
                std::cout << "Supported: " << JoinMemTimingNames(presets);
            std::cout << std::endl;
        }
    }

    // 3. Fan Tuning
    tuningServices->IsSupportedManualFanTuning(gpu, &supported);
    if (supported) {
        IADLXInterfacePtr fanIfc;
        tuningServices->GetManualFanTuning(gpu, &fanIfc);
        IADLXManualFanTuningPtr fan(fanIfc);
        if (fan) {
            const FanCaps fc = ProbeFan(fan);
            adlx_bool zeroRPM = false;
            fan->GetZeroRPMState(&zeroRPM);
            std::cout << std::left << std::setw(15) << " [Fan]"
                      << "Zero RPM: " << (zeroRPM ? "\033[1;32mON\033[0m" : "\033[1;31mOFF\033[0m") << std::endl;

            // One line per supported feature: label, current value, key=range.
            auto row = [](const char* label, const std::string& value, const char* key,
                          const ADLX_IntRange& rg) {
                std::cout << std::left << std::setw(15) << "" << std::setw(16) << label
                          << std::setw(12) << value << key << "=" << RangeText(rg) << std::endl;
            };
            adlx_int v = 0;
            if (fc.minSpeed && ADLX_SUCCEEDED(fan->GetMinFanSpeed(&v)))
                row("Min speed:", std::to_string(v) + " RPM", "fanmin", fc.minSpeedRange);
            if (fc.target && ADLX_SUCCEEDED(fan->GetTargetFanSpeed(&v)))
                row("Target speed:", std::to_string(v) + " RPM", "fantarget", fc.targetRange);
            if (fc.acoustic && ADLX_SUCCEEDED(fan->GetMinAcousticLimit(&v)))
                row("Acoustic limit:", std::to_string(v) + " MHz", "acoustic", fc.acousticRange);

            FanCurve cur;
            if (fc.curve && ReadFanCurve(fan, cur))
                std::cout << std::left << std::setw(15) << " [Fan curve]"
                          << "fancurve=" << FanCurveText(cur) << "   (C:%, " << fc.curvePoints
                          << " points, temp " << RangeText(fc.curveTemp)
                          << " C, speed " << RangeText(fc.curveSpeed) << " %)" << std::endl;
        }
    }

    // 4. Power Tuning
    tuningServices->IsSupportedManualPowerTuning(gpu, &supported);
    if (supported) {
        IADLXInterfacePtr powerIfc;
        tuningServices->GetManualPowerTuning(gpu, &powerIfc);
        IADLXManualPowerTuningPtr power(powerIfc);
        adlx_int powerLimit;
        power->GetPowerLimit(&powerLimit);
        std::cout << std::left << std::setw(15) << " [Power]"
                  << "Power Limit: " << std::setw(12)
                  << ((powerLimit >= 0 ? "+" : "") + std::to_string(powerLimit) + "%");
        ADLX_IntRange rPower{};
        if (ADLX_SUCCEEDED(power->GetPowerLimitRange(&rPower)))
            std::cout << "power=" << RangeText(rPower);
        std::cout << std::endl;
    }
    std::cout << "--------------------------------------------------------" << std::endl;
}


// Fan curve: the card has a fixed number of points (temperature C -> speed %).
// We fill the driver's own empty state list rather than invent a shape, let ADLX
// judge it, then read the curve back like every other setting. Note that
// IsValidFanTuningStates returns ADLX_OK even for an invalid curve - the verdict
// is in errorIndex (-1 = valid).
void ApplyFanCurve(ApplyResult& r, IADLXManualFanTuningPtr fan, const FanCaps& fc, const FanCurve& want) {
    if (!fc.curve) {
        ReportRejected(r, "Fan curve control is not supported on this GPU.");
        return;
    }
    if (want.size() != fc.curvePoints) {
        ReportRejected(r, "This GPU's fan curve has " + std::to_string(fc.curvePoints) +
                          " points, but " + std::to_string(want.size()) + " were given.");
        return;
    }
    for (size_t i = 0; i < want.size(); ++i) {
        const bool tOk = want[i].first  >= fc.curveTemp.minValue  && want[i].first  <= fc.curveTemp.maxValue;
        const bool sOk = want[i].second >= fc.curveSpeed.minValue && want[i].second <= fc.curveSpeed.maxValue;
        if (!tOk || !sOk) {
            ReportRejected(r, "Fan curve point " + std::to_string(i + 1) + " (" +
                              std::to_string(want[i].first) + ":" + std::to_string(want[i].second) +
                              ") is outside temp " + RangeText(fc.curveTemp) + " C / speed " +
                              RangeText(fc.curveSpeed) + " %.");
            return;
        }
    }
    IADLXManualFanTuningStateListPtr states;
    if (ADLX_FAILED(fan->GetEmptyFanTuningStates(&states)) || !states || states->Size() != want.size()) {
        ReportRejected(r, "Could not prepare the fan curve for this GPU.");
        return;
    }
    for (adlx_uint i = 0; i < states->Size(); ++i) {
        IADLXManualFanTuningStatePtr s;
        if (ADLX_SUCCEEDED(states->At(i, &s)) && s) {
            s->SetTemperature(want[i].first);
            s->SetFanSpeed(want[i].second);
        }
    }
    adlx_int bad = -1;
    if (ADLX_FAILED(fan->IsValidFanTuningStates(states, &bad)) || bad >= 0) {
        ReportRejected(r, "The driver rejected the fan curve" +
                          (bad >= 0 ? " at point " + std::to_string(bad + 1) : std::string()) + ".");
        return;
    }
    const ADLX_RESULT res = fan->SetFanTuningStates(states);
    if (ADLX_FAILED(res)) {
        std::cerr << " [!] Failed to set Fan curve: " << FanCurveText(want)
                  << " (Error: " << res << ")" << std::endl;
        ++r.failed;
        return;
    }
    FanCurve got;
    if (ReadFanCurve(fan, got) && got != want) {
        std::cerr << " [!] Fan curve: requested " << FanCurveText(want)
                  << ", but the driver applied " << FanCurveText(got) << "." << std::endl;
        ++r.failed;
        return;
    }
    std::cout << " -> Fan curve: " << FanCurveText(want) << std::endl;
    ++r.applied;
}

ApplyResult ApplySettings(IADLXGPUPtr gpu, IADLXGPUTuningServicesPtr tuningServices,
                          const TuningRequest& q) {
    ApplyResult r;
    IADLXInterfacePtr ifc;
    std::cout << "\n\033[1;33m[*] Applying Settings...\033[0m" << std::endl;

    tuningServices->GetManualGFXTuning(gpu, &ifc);
    IADLXManualGraphicsTuning2Ptr gfx2(ifc);
    if (gfx2) {
        ADLX_IntRange rg{};
        if (q.coreMax) {
            const ADLX_RESULT rr = gfx2->GetGPUMaxFrequencyRange(&rg);
            const std::string what = CoreMaxLabel(ADLX_SUCCEEDED(rr), rg);
            if (InRange(r, rr, rg, *q.coreMax, what, " MHz"))
                ReportVerified(r, what, *q.coreMax, WithUnit(" MHz"),
                               gfx2->SetGPUMaxFrequency(*q.coreMax),
                               [&](adlx_int* v) { return gfx2->GetGPUMaxFrequency(v); });
        }
        if (q.coreMin) {
            if (!CoreMinSupported(gfx2))
                ReportRejected(r, "Core min is not supported on this GPU (it exposes no "
                                  "minimum core clock) - remove coremin= from the command.");
            else if (InRange(r, gfx2->GetGPUMinFrequencyRange(&rg), rg, *q.coreMin, "Core min", " MHz"))
                ReportVerified(r, "Core min", *q.coreMin, WithUnit(" MHz"),
                               gfx2->SetGPUMinFrequency(*q.coreMin),
                               [&](adlx_int* v) { return gfx2->GetGPUMinFrequency(v); });
        }
        if (q.voltage) {
            const ADLX_RESULT rr = gfx2->GetGPUVoltageRange(&rg);
            const std::string what = VoltageLabel(ADLX_SUCCEEDED(rr), rg);
            if (InRange(r, rr, rg, *q.voltage, what, " mV"))
                ReportVerified(r, what, *q.voltage, WithUnit(" mV"),
                               gfx2->SetGPUVoltage(*q.voltage),
                               [&](adlx_int* v) { return gfx2->GetGPUVoltage(v); });
        }
    } else if (q.coreMax || q.coreMin || q.voltage) {
        ReportRejected(r, "Manual graphics tuning is not available on this GPU.");
    }

    if (q.vramMax || q.memTiming) {
        tuningServices->GetManualVRAMTuning(gpu, &ifc);
        IADLXManualVRAMTuning2Ptr vram2(ifc);
        IADLXManualVRAMTuning1Ptr vram1(ifc);
        if (q.vramMax) {
            if (!vram2) {
                ReportRejected(r, "Manual VRAM frequency tuning is not available on this GPU.");
            } else {
                ADLX_IntRange rv{};
                if (InRange(r, vram2->GetMaxVRAMFrequencyRange(&rv), rv,
                            *q.vramMax, "VRAM max frequency", " MHz"))
                    ReportVerified(r, "VRAM max frequency", *q.vramMax, WithUnit(" MHz"),
                                   vram2->SetMaxVRAMFrequency(*q.vramMax),
                                   [&](adlx_int* v) { return vram2->GetMaxVRAMFrequency(v); });
            }
        }
        if (q.memTiming) {
            const ADLX_MEMORYTIMING_DESCRIPTION mt = (ADLX_MEMORYTIMING_DESCRIPTION)*q.memTiming;
            adlx_bool mtSupported = false;
            if (vram2)      vram2->IsSupportedMemoryTiming(&mtSupported);
            else if (vram1) vram1->IsSupportedMemoryTiming(&mtSupported);

            if (!mtSupported) {
                ReportRejected(r, "Memory timing control not supported on this GPU.");
            } else {
                // The ADLX enum is a superset across architectures; reject a
                // preset this card doesn't expose with a clear, listed message
                // rather than a raw ADLX error.
                std::vector<ADLX_MEMORYTIMING_DESCRIPTION> presets;
                const bool haveList = GetSupportedMemTimings(vram2, vram1, presets);
                bool allowed = !haveList;  // list unavailable -> let ADLX decide
                for (auto d : presets) if (d == mt) allowed = true;

                if (!allowed)
                    ReportRejected(r, "Memory timing '" + std::string(MemTimingName(mt)) +
                                      "' not supported on this GPU. Supported: " +
                                      JoinMemTimingNames(presets));
                else
                    ReportVerified(r, "VRAM memory timing", *q.memTiming,
                                   [](int v) { return std::string(MemTimingName((ADLX_MEMORYTIMING_DESCRIPTION)v)); },
                                   vram2 ? vram2->SetMemoryTimingDescription(mt)
                                         : vram1->SetMemoryTimingDescription(mt),
                                   [&](adlx_int* v) {
                                       ADLX_MEMORYTIMING_DESCRIPTION d = MEMORYTIMING_DEFAULT;
                                       const ADLX_RESULT x = vram2 ? vram2->GetMemoryTimingDescription(&d)
                                                                   : vram1->GetMemoryTimingDescription(&d);
                                       *v = (adlx_int)d;
                                       return x;
                                   });
            }
        }
    }

    if (q.powerLimit) {
        tuningServices->GetManualPowerTuning(gpu, &ifc);
        IADLXManualPowerTuningPtr power(ifc);
        if (!power) {
            ReportRejected(r, "Manual power tuning is not available on this GPU.");
        } else {
            ADLX_IntRange rp{};
            if (InRange(r, power->GetPowerLimitRange(&rp), rp, *q.powerLimit, "Power limit", "%"))
                ReportVerified(r, "Power limit", *q.powerLimit, WithUnit("%", true),
                               power->SetPowerLimit(*q.powerLimit),
                               [&](adlx_int* v) { return power->GetPowerLimit(v); });
        }
    }

    if (q.zeroRPM || q.fanMin || q.fanTarget || q.acoustic || q.fanCurve) {
        tuningServices->GetManualFanTuning(gpu, &ifc);
        IADLXManualFanTuningPtr fan(ifc);
        if (!fan) {
            ReportRejected(r, "Manual fan tuning is not available on this GPU.");
        } else {
            const FanCaps fc = ProbeFan(fan);
            if (q.zeroRPM) {
                const int want = (*q.zeroRPM == 1) ? 1 : 0;
                ReportVerified(r, "Zero RPM", want, [](int v) { return std::string(v ? "ON" : "OFF"); },
                               fan->SetZeroRPMState(want == 1),
                               [&](adlx_int* v) {
                                   adlx_bool b = false;
                                   const ADLX_RESULT x = fan->GetZeroRPMState(&b);
                                   *v = b ? 1 : 0;
                                   return x;
                               });
            }
            if (q.fanMin) {
                if (!fc.minSpeed)
                    ReportRejected(r, "Minimum fan speed is not supported on this GPU.");
                else if (InRange(r, ADLX_OK, fc.minSpeedRange, *q.fanMin, "Min fan speed", " RPM"))
                    ReportVerified(r, "Min fan speed", *q.fanMin, WithUnit(" RPM"),
                                   fan->SetMinFanSpeed(*q.fanMin),
                                   [&](adlx_int* v) { return fan->GetMinFanSpeed(v); });
            }
            if (q.fanTarget) {
                if (!fc.target)
                    ReportRejected(r, "Target fan speed is not supported on this GPU.");
                else if (InRange(r, ADLX_OK, fc.targetRange, *q.fanTarget, "Target fan speed", " RPM"))
                    ReportVerified(r, "Target fan speed", *q.fanTarget, WithUnit(" RPM"),
                                   fan->SetTargetFanSpeed(*q.fanTarget),
                                   [&](adlx_int* v) { return fan->GetTargetFanSpeed(v); });
            }
            if (q.acoustic) {
                if (!fc.acoustic)
                    ReportRejected(r, "Acoustic limit is not supported on this GPU.");
                else if (InRange(r, ADLX_OK, fc.acousticRange, *q.acoustic, "Acoustic limit", " MHz"))
                    ReportVerified(r, "Acoustic limit", *q.acoustic, WithUnit(" MHz"),
                                   fan->SetMinAcousticLimit(*q.acoustic),
                                   [&](adlx_int* v) { return fan->GetMinAcousticLimit(v); });
            }
            if (q.fanCurve) ApplyFanCurve(r, fan, fc, *q.fanCurve);
        }
    }

    // Say what actually happened. The old code printed "Successfully applied!"
    // unconditionally, even when every requested setting had been rejected.
    if (r.failed > 0)
        std::cerr << "\033[1;31m[!] " << r.failed << " setting(s) failed, "
                  << r.applied << " applied.\033[0m" << std::endl;
    else if (r.applied > 0)
        std::cout << "\033[1;32m[+] Successfully applied " << r.applied
                  << " setting(s).\033[0m" << std::endl;
    else
        std::cout << "\033[1;33m[i] Nothing to apply (no tuning values given).\033[0m" << std::endl;
    return r;
}

// What an Adrenalin XML profile asks for, as a request - nothing is applied
// here. verbose narrates what was found (-load); -readprofile wants it silent.
bool ProfileToRequest(const std::string& path, bool loadFan, TuningRequest& q, bool verbose) {
    std::ostream quiet(nullptr);   // no buffer: discards everything
    std::ostream& out = verbose ? std::cout : quiet;

    GPUProfile profile;
    if (!ProfileParser::Parse(path, profile)) {
        std::cerr << "[!] Error parsing XML profile: " << path << std::endl;
        return false;
    }

    out << "\033[1;33m[*] Loading Clean Profile (Custom Mapping): \033[0m" << path << std::endl;

    if ((q.voltage = profile.StateValue(ProfileFeature::Voltage, 0)))
        out << " -> Found ID 12 (Undervolt): " << *q.voltage << std::endl;

    if ((q.powerLimit = profile.StateValue(ProfileFeature::PowerLimit, 0)))
        out << " -> Found ID 3 (Power Limit): " << *q.powerLimit << std::endl;

    // Core clocks (FEATURE 26) and VRAM max (FEATURE 5), reported missing in #13
    // once the fan curve loaded. Both go through ApplySettings like -set, so the
    // card's own range and the read-back decide. A 0 clock means "never set" and
    // is left alone; so is the VRAM value of a profile with VRAM tuning off.
    if ((q.coreMax = profile.CoreClock(ProfileFeature::CoreMaxState)))
        out << " -> Found ID 26 (Core max): " << *q.coreMax << std::endl;
    if ((q.coreMin = profile.CoreClock(ProfileFeature::CoreMinState)))
        out << " -> Found ID 26 (Core min): " << *q.coreMin << std::endl;
    if ((q.vramMax = profile.VramMax()))
        out << " -> Found ID 5 (VRAM max): " << *q.vramMax << std::endl;
    else if (const auto stock = profile.StateValue(ProfileFeature::VramMax, 0))
        out << " [i] ID 5 (VRAM max): " << *stock
            << " left alone - VRAM tuning is off in this profile." << std::endl;

    // Issue #13: the curve used to be silently dropped. Every export seen carries
    // FEATURE 22 - even a stock one, and no flag tells whether manual fan control
    // was on - so the curve is applied unless the user opts out with
    // fancurve=skip (e.g. another program manages the fans). Verified by
    // ApplyFanCurve exactly like -set fancurve=.
    const FanCurve curve = profile.FanCurvePoints();
    if (!curve.empty()) {
        out << " -> Found ID 22 (Fan curve): " << FanCurveText(curve)
            << (loadFan ? "" : "   (skipped: fancurve=skip)") << std::endl;
        if (loadFan) q.fanCurve = curve;
    }

    // Say what the profile holds that -load does not apply, instead of letting
    // the user assume the whole file took effect.
    std::string ignored;
    for (const auto& [id, feat] : profile.features) {
        if (id == ProfileFeature::Voltage || id == ProfileFeature::PowerLimit ||
            id == ProfileFeature::CoreClock || id == ProfileFeature::VramMax ||
            (id == ProfileFeature::FanCurve && !curve.empty()))
            continue;
        ignored += (ignored.empty() ? "" : ", ") + std::to_string(id);
    }
    if (!ignored.empty())
        out << " [i] Not applied by -load (unmapped profile feature IDs): " << ignored << std::endl;
    return true;
}

ApplyResult LoadProfileOnGpu(IADLXGPUPtr gpu, IADLXGPUTuningServicesPtr tuningServices,
                             const std::string& path, bool loadFan) {
    TuningRequest q;
    if (!ProfileToRequest(path, loadFan, q, true)) {
        ApplyResult r;
        r.failed = 1;   // a profile we cannot read is a failed run, not a no-op
        return r;
    }
    return ApplySettings(gpu, tuningServices, q);
}


// --- Display color -----------------------------------------------------------
// Per-DISPLAY settings (ADLX IADLXDisplayCustomColor), not per-GPU: Adrenalin's
// "Custom Color" sliders. Requested in issue #1. Color depth and pixel format
// (colordepth= / pixelformat=) change the video SIGNAL instead: a value the cable
// or monitor can't carry may blank the screen, so they are limited to what the
// driver lists for that display and are confirmed with an auto-restore (below).
struct ColorRequest {
    std::optional<int> temperature, brightness, contrast, saturation, hue;
    std::optional<int> colorDepth;    // ADLX_COLOR_DEPTH
    std::optional<int> pixelFormat;   // ADLX_PIXEL_FORMAT
    bool Any() const {
        return temperature || brightness || contrast || saturation || hue || colorDepth || pixelFormat;
    }
};

// colordepth= takes the bits per color: 6, 8, 10, 12, 14, 16.
const ADLX_COLOR_DEPTH kColorDepths[] = { BPC_6, BPC_8, BPC_10, BPC_12, BPC_14, BPC_16 };
const char* ColorDepthName(ADLX_COLOR_DEPTH d) {
    switch (d) {
        case BPC_6:  return "6";
        case BPC_8:  return "8";
        case BPC_10: return "10";
        case BPC_12: return "12";
        case BPC_14: return "14";
        case BPC_16: return "16";
        default:     return "unknown";
    }
}

// pixelformat= names, in the order Adrenalin lists them.
const ADLX_PIXEL_FORMAT kPixelFormats[] = { RGB_444_FULL, RGB_444_LIMITED, YCBCR_444, YCBCR_422, YCBCR_420 };
const char* PixelFormatName(ADLX_PIXEL_FORMAT f) {
    switch (f) {
        case RGB_444_FULL:    return "rgb";
        case RGB_444_LIMITED: return "rgb-limited";
        case YCBCR_444:       return "ycbcr444";
        case YCBCR_422:       return "ycbcr422";
        case YCBCR_420:       return "ycbcr420";
        default:              return "unknown";
    }
}

// Name -> enum value, or -1 when the token is not one of the names above.
int ParseColorDepth(const std::string& v) {
    for (ADLX_COLOR_DEPTH d : kColorDepths) if (v == ColorDepthName(d)) return d;
    return -1;
}
int ParsePixelFormat(const std::string& v) {
    for (ADLX_PIXEL_FORMAT f : kPixelFormats) if (v == PixelFormatName(f)) return f;
    return -1;
}

// What the driver lists for one display, e.g. "6, 8, 10". This is the same list
// Adrenalin offers in its dropdown, and the only values RadTune will write.
std::string SupportedColorDepths(IADLXDisplayColorDepthPtr depth) {
    std::string s;
    for (ADLX_COLOR_DEPTH d : kColorDepths) {
        adlx_bool ok = false;
        if (ADLX_SUCCEEDED(depth->IsSupportedColorDepth(d, &ok)) && ok)
            s += (s.empty() ? "" : ", ") + std::string(ColorDepthName(d));
    }
    return s.empty() ? "none" : s;
}
std::string SupportedPixelFormats(IADLXDisplayPixelFormatPtr format) {
    std::string s;
    for (ADLX_PIXEL_FORMAT f : kPixelFormats) {
        adlx_bool ok = false;
        if (ADLX_SUCCEEDED(format->IsSupportedPixelFormat(f, &ok)) && ok)
            s += (s.empty() ? "" : ", ") + std::string(PixelFormatName(f));
    }
    return s.empty() ? "none" : s;
}

// How to put back a signal setting that was just changed. Holds the ADLX
// interface, so the list must be destroyed before g_ADLX.Terminate().
struct SignalUndo {
    std::string what;                       // e.g. "Color depth on [1] Name -> 8 bpc"
    std::function<ADLX_RESULT()> restore;
    bool countedApplied = false;            // the change was reported as applied
};

// True when someone can answer a prompt: stdin is a real console. A scheduled
// task (RadTuneTask, no window) and the GUI (pipes) are not.
bool ConsoleIsInteractive() {
    DWORD mode = 0;
    return GetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), &mode) != 0;
}

// Windows-style "keep these display settings?": Y keeps, any other key or the
// timeout restores. If the new signal blanked the screen the user can't read
// this - which is exactly why doing nothing must mean "restore".
bool ConfirmKeepSignal(int seconds) {
    while (_kbhit()) _getch();   // drop keys typed before the change
    std::cout << "\n\033[1;33m[?] The display signal changed. Press Y within " << seconds
              << " s to keep it - otherwise the previous setting is restored.\033[0m" << std::endl;
    for (int tenths = seconds * 10; tenths > 0; --tenths) {
        if (_kbhit()) {
            const int ch = _getch();
            return ch == 'y' || ch == 'Y';
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return false;
}

// One row per slider. The macro wires the four ADLX calls of the SAME setting
// together, so a getter can never be paired with another setting's setter.
struct ColorControl {
    const char* key;     // -set key, also what -displays prints
    const char* label;
    const char* unit;
    std::optional<int> ColorRequest::*value;
    ADLX_RESULT (ADLX_STD_CALL IADLXDisplayCustomColor::*isSupported)(adlx_bool*);
    ADLX_RESULT (ADLX_STD_CALL IADLXDisplayCustomColor::*getRange)(ADLX_IntRange*);
    ADLX_RESULT (ADLX_STD_CALL IADLXDisplayCustomColor::*get)(adlx_int*);
    ADLX_RESULT (ADLX_STD_CALL IADLXDisplayCustomColor::*set)(adlx_int);
};
#define RADTUNE_COLOR(KEY, LABEL, UNIT, FIELD, NAME)                                        \
    { KEY, LABEL, UNIT, &ColorRequest::FIELD,                                               \
      &IADLXDisplayCustomColor::Is##NAME##Supported, &IADLXDisplayCustomColor::Get##NAME##Range, \
      &IADLXDisplayCustomColor::Get##NAME, &IADLXDisplayCustomColor::Set##NAME }
const ColorControl kColorControls[] = {
    RADTUNE_COLOR("colortemp",  "Color temperature", " K", temperature, Temperature),
    RADTUNE_COLOR("brightness", "Brightness",        "",   brightness,  Brightness),
    RADTUNE_COLOR("contrast",   "Contrast",          "",   contrast,    Contrast),
    RADTUNE_COLOR("saturation", "Saturation",        "",   saturation,  Saturation),
    RADTUNE_COLOR("hue",        "Hue",               "",   hue,         Hue),
};
#undef RADTUNE_COLOR

// The connected displays. False when the driver exposes no display services.
bool GetDisplays(IADLXSystem* systemServices, IADLXDisplayServicesPtr& services,
                 IADLXDisplayListPtr& displays) {
    return systemServices && ADLX_SUCCEEDED(systemServices->GetDisplaysServices(&services)) &&
           services && ADLX_SUCCEEDED(services->GetDisplays(&displays)) && displays;
}

std::string DisplayTitle(IADLXDisplayPtr display, adlx_uint index) {
    const char* name = nullptr;
    display->Name(&name);
    return "[" + std::to_string(index) + "] " + (name ? name : "Unknown display");
}

// The colordepth= / pixelformat= rows of -displays: current value and what the
// driver lists as supported for this display.
void ShowDisplaySignal(IADLXDisplayServicesPtr services, IADLXDisplayPtr display) {
    auto row = [](const std::string& key, const std::string& value, const std::string& supported) {
        std::cout << "     " << std::left << std::setw(22) << (key + "=" + value)
                  << "supported: " << supported << std::endl;
    };
    IADLXDisplayColorDepthPtr depth;
    adlx_bool ok = false;
    ADLX_COLOR_DEPTH d = BPC_UNKNOWN;
    if (ADLX_SUCCEEDED(services->GetColorDepth(display, &depth)) && depth &&
        ADLX_SUCCEEDED(depth->IsSupported(&ok)) && ok && ADLX_SUCCEEDED(depth->GetValue(&d)))
        row("colordepth", ColorDepthName(d), SupportedColorDepths(depth));
    else
        row("colordepth", "n/a", "none");

    IADLXDisplayPixelFormatPtr format;
    ADLX_PIXEL_FORMAT f = FORMAT_UNKNOWN;
    ok = false;
    if (ADLX_SUCCEEDED(services->GetPixelFormat(display, &format)) && format &&
        ADLX_SUCCEEDED(format->IsSupported(&ok)) && ok && ADLX_SUCCEEDED(format->GetValue(&f)))
        row("pixelformat", PixelFormatName(f), SupportedPixelFormats(format));
    else
        row("pixelformat", "n/a", "none");
}

// -displays: every display with its current color values and ranges. Read-only.
// Each value is printed as key=value, i.e. exactly what -set takes.
void ShowDisplays(IADLXDisplayServicesPtr services, IADLXDisplayListPtr displays) {
    std::cout << "\n\033[1;36m[#] Displays\033[0m" << std::endl;
    std::cout << "--------------------------------------------------------" << std::endl;
    if (displays->Size() == 0) std::cout << " No display found." << std::endl;
    for (adlx_uint i = 0; i < displays->Size(); ++i) {
        IADLXDisplayPtr display;
        if (ADLX_FAILED(displays->At(i, &display)) || !display) continue;
        adlx_int w = 0, h = 0;
        adlx_double hz = 0;
        display->NativeResolution(&w, &h);
        display->RefreshRate(&hz);
        std::cout << " " << DisplayTitle(display, i) << "   " << w << "x" << h << " @ "
                  << (int)(hz + 0.5) << " Hz" << std::endl;

        IADLXDisplayCustomColorPtr color;
        if (ADLX_FAILED(services->GetCustomColor(display, &color)) || !color) {
            std::cout << "     Color control is not available on this display." << std::endl;
            ShowDisplaySignal(services, display);
            continue;
        }
        for (const ColorControl& c : kColorControls) {
            adlx_bool supported = false;
            adlx_int value = 0;
            ADLX_IntRange range{};
            if (ADLX_FAILED((color->*c.isSupported)(&supported)) || !supported ||
                ADLX_FAILED((color->*c.get)(&value)) || ADLX_FAILED((color->*c.getRange)(&range))) {
                std::cout << "     " << std::left << std::setw(22) << (std::string(c.key) + "=n/a")
                          << "(not supported)" << std::endl;
                continue;
            }
            std::cout << "     " << std::left << std::setw(22)
                      << (std::string(c.key) + "=" + std::to_string(value) + c.unit)
                      << RangeText(range);
            if (range.step > 1) std::cout << " step " << range.step;
            std::cout << std::endl;
        }
        ShowDisplaySignal(services, display);
    }
    std::cout << "--------------------------------------------------------" << std::endl;
    std::cout << " Set with: RadTune -set display=N colortemp=6500 brightness=0 ..." << std::endl;
}

// -getdisplay: machine-readable twin of -displays, for the GUI's Display tab.
// Prints every display as displayN=NAME (the dropdown), then the settings of the
// selected one as key=value. A key is printed only when the display supports it,
// like -get does for the GPU. Ranges are min,max,step.
void PrintDisplaySection(IADLXDisplayServicesPtr services, IADLXDisplayPtr display, int index);

// index -1 = every display, one "display=N" section after the other (what the
// GUI reads to build a schedule that restores each monitor's own settings).
bool PrintDisplayValues(IADLXDisplayServicesPtr services, IADLXDisplayListPtr displays, int index) {
    for (adlx_uint i = 0; i < displays->Size(); ++i) {
        IADLXDisplayPtr d;
        const char* name = nullptr;
        if (ADLX_SUCCEEDED(displays->At(i, &d)) && d) d->Name(&name);
        std::cout << "display" << i << "=" << (name ? name : "Unknown display") << std::endl;
    }
    if (index >= (int)displays->Size()) {
        std::cerr << "[!] Display index " << index << " out of range." << std::endl;
        return false;
    }
    bool ok = true;
    for (int i = (index < 0 ? 0 : index); i < (index < 0 ? (int)displays->Size() : index + 1); ++i) {
        IADLXDisplayPtr display;
        if (ADLX_FAILED(displays->At((adlx_uint)i, &display)) || !display) { ok = false; continue; }
        PrintDisplaySection(services, display, i);
    }
    return ok;
}

void PrintDisplaySection(IADLXDisplayServicesPtr services, IADLXDisplayPtr display, int index) {
    std::cout << "display=" << index << std::endl;

    IADLXDisplayCustomColorPtr color;
    if (ADLX_SUCCEEDED(services->GetCustomColor(display, &color)) && color) {
        for (const ColorControl& c : kColorControls) {
            adlx_bool supported = false;
            adlx_int value = 0;
            ADLX_IntRange range{};
            if (ADLX_FAILED((color->*c.isSupported)(&supported)) || !supported ||
                ADLX_FAILED((color->*c.get)(&value)) || ADLX_FAILED((color->*c.getRange)(&range)))
                continue;
            std::cout << c.key << "=" << value << std::endl;
            std::cout << c.key << "range=" << range.minValue << "," << range.maxValue << ","
                      << (range.step > 0 ? range.step : 1) << std::endl;
        }
    }

    auto csv = [](std::string s) {   // "6, 8, 10" -> "6,8,10"
        s.erase(std::remove(s.begin(), s.end(), ' '), s.end());
        return s;
    };
    IADLXDisplayColorDepthPtr depth;
    adlx_bool ok = false;
    ADLX_COLOR_DEPTH d = BPC_UNKNOWN;
    if (ADLX_SUCCEEDED(services->GetColorDepth(display, &depth)) && depth &&
        ADLX_SUCCEEDED(depth->IsSupported(&ok)) && ok && ADLX_SUCCEEDED(depth->GetValue(&d))) {
        std::cout << "colordepth=" << ColorDepthName(d) << std::endl;
        std::cout << "colordepthsupported=" << csv(SupportedColorDepths(depth)) << std::endl;
    }
    IADLXDisplayPixelFormatPtr format;
    ADLX_PIXEL_FORMAT f = FORMAT_UNKNOWN;
    ok = false;
    if (ADLX_SUCCEEDED(services->GetPixelFormat(display, &format)) && format &&
        ADLX_SUCCEEDED(format->IsSupported(&ok)) && ok && ADLX_SUCCEEDED(format->GetValue(&f))) {
        std::cout << "pixelformat=" << PixelFormatName(f) << std::endl;
        std::cout << "pixelformatsupported=" << csv(SupportedPixelFormats(format)) << std::endl;
    }
}

// Applies the requested color values to one display. Same contract as
// ApplySettings: support flag and range are checked first (an off-step value is
// rejected too, the driver would round it silently), every write is read back.
//
// Color depth and pixel format are written only when the driver lists the value
// for this display and it differs from the current one; each successful change
// leaves an entry in `undos` so the caller can restore it.
ApplyResult ApplyDisplayColor(IADLXDisplayServicesPtr services, IADLXDisplayPtr display,
                              adlx_uint index, const ColorRequest& q,
                              std::vector<SignalUndo>& undos) {
    ApplyResult r;
    const std::string title = DisplayTitle(display, index);
    std::cout << "\n\033[1;33m[*] Applying display settings to " << title
              << "...\033[0m" << std::endl;

    if (q.colorDepth) {
        const ADLX_COLOR_DEPTH want = (ADLX_COLOR_DEPTH)*q.colorDepth;
        const Fmt fmt = [](int v) { return std::string(ColorDepthName((ADLX_COLOR_DEPTH)v)) + " bpc"; };
        IADLXDisplayColorDepthPtr depth;
        adlx_bool ok = false, can = false;
        ADLX_COLOR_DEPTH before = BPC_UNKNOWN;
        if (ADLX_FAILED(services->GetColorDepth(display, &depth)) || !depth ||
            ADLX_FAILED(depth->IsSupported(&ok)) || !ok) {
            ReportRejected(r, "Color depth control is not supported on this display.");
        } else if (ADLX_FAILED(depth->IsSupportedColorDepth(want, &can)) || !can) {
            ReportRejected(r, "Color depth " + fmt(want) + " is not supported on this display "
                              "(supported: " + SupportedColorDepths(depth) + ").");
        } else if (ADLX_FAILED(depth->GetValue(&before))) {
            ReportRejected(r, "The current color depth could not be read, so it could not be "
                              "restored - left unchanged.");
        } else if (before == want) {
            std::cout << " -> Color depth: " << fmt(want) << " (already set)" << std::endl;
            ++r.applied;
        } else {
            const ADLX_RESULT res = depth->SetValue(want);
            if (ADLX_SUCCEEDED(res))
                undos.push_back({ "Color depth on " + title + " -> " + fmt(before),
                                  [depth, before]() { return depth->SetValue(before); } });
            const int appliedBefore = r.applied;
            ReportVerified(r, "Color depth", want, fmt, res, [&](adlx_int* v) {
                ADLX_COLOR_DEPTH now = BPC_UNKNOWN;
                const ADLX_RESULT x = depth->GetValue(&now);
                *v = now;
                return x;
            });
            if (ADLX_SUCCEEDED(res)) {
                // The driver can accept a depth and leave the signal as it was
                // (seen on RDNA4: 10 bpc listed, 8 bpc kept). Nothing changed
                // then, so there is nothing to confirm or restore.
                ADLX_COLOR_DEPTH now = BPC_UNKNOWN;
                if (ADLX_SUCCEEDED(depth->GetValue(&now)) && now == before)
                    undos.pop_back();
                else
                    undos.back().countedApplied = r.applied > appliedBefore;
            }
        }
    }

    if (q.pixelFormat) {
        const ADLX_PIXEL_FORMAT want = (ADLX_PIXEL_FORMAT)*q.pixelFormat;
        const Fmt fmt = [](int v) { return std::string(PixelFormatName((ADLX_PIXEL_FORMAT)v)); };
        IADLXDisplayPixelFormatPtr format;
        adlx_bool ok = false, can = false;
        ADLX_PIXEL_FORMAT before = FORMAT_UNKNOWN;
        if (ADLX_FAILED(services->GetPixelFormat(display, &format)) || !format ||
            ADLX_FAILED(format->IsSupported(&ok)) || !ok) {
            ReportRejected(r, "Pixel format control is not supported on this display.");
        } else if (ADLX_FAILED(format->IsSupportedPixelFormat(want, &can)) || !can) {
            ReportRejected(r, "Pixel format " + fmt(want) + " is not supported on this display "
                              "(supported: " + SupportedPixelFormats(format) + ").");
        } else if (ADLX_FAILED(format->GetValue(&before))) {
            ReportRejected(r, "The current pixel format could not be read, so it could not be "
                              "restored - left unchanged.");
        } else if (before == want) {
            std::cout << " -> Pixel format: " << fmt(want) << " (already set)" << std::endl;
            ++r.applied;
        } else {
            const ADLX_RESULT res = format->SetValue(want);
            if (ADLX_SUCCEEDED(res))
                undos.push_back({ "Pixel format on " + title + " -> " + fmt(before),
                                  [format, before]() { return format->SetValue(before); } });
            const int appliedBefore = r.applied;
            ReportVerified(r, "Pixel format", want, fmt, res, [&](adlx_int* v) {
                ADLX_PIXEL_FORMAT now = FORMAT_UNKNOWN;
                const ADLX_RESULT x = format->GetValue(&now);
                *v = now;
                return x;
            });
            if (ADLX_SUCCEEDED(res)) {
                ADLX_PIXEL_FORMAT now = FORMAT_UNKNOWN;
                if (ADLX_SUCCEEDED(format->GetValue(&now)) && now == before)
                    undos.pop_back();   // accepted but not applied: nothing to restore
                else
                    undos.back().countedApplied = r.applied > appliedBefore;
            }
        }
    }

    if (!(q.temperature || q.brightness || q.contrast || q.saturation || q.hue)) return r;

    IADLXDisplayCustomColorPtr color;
    if (ADLX_FAILED(services->GetCustomColor(display, &color)) || !color) {
        ReportRejected(r, "Color control is not available on this display.");
        return r;
    }
    for (const ColorControl& c : kColorControls) {
        const std::optional<int>& want = q.*c.value;
        if (!want) continue;
        adlx_bool supported = false;
        if (ADLX_FAILED((color->*c.isSupported)(&supported)) || !supported) {
            ReportRejected(r, std::string(c.label) + " is not supported on this display.");
            continue;
        }
        ADLX_IntRange range{};
        if (ADLX_SUCCEEDED((color->*c.getRange)(&range))) {
            if (*want < range.minValue || *want > range.maxValue) {
                ReportRejected(r, std::string(c.label) + " " + std::to_string(*want) + c.unit +
                                  " is out of range " + RangeText(range) + " for this display.");
                continue;
            }
            if (range.step > 1 && (*want - range.minValue) % range.step != 0) {
                ReportRejected(r, std::string(c.label) + " " + std::to_string(*want) + c.unit +
                                  " is not a multiple of the display's step (" +
                                  std::to_string(range.step) + ").");
                continue;
            }
        }
        ReportVerified(r, c.label, *want, WithUnit(c.unit), (color->*c.set)(*want),
                       [&](adlx_int* v) { return (color->*c.get)(v); });
    }
    return r;
}

// --- Display arguments shared by -set and -load ------------------------------
// One command line can carry several GPUs, each with its own values:
//   -set gpu=0 volt=-50 power=10 gpu=1 volt=-30
// "gpu=" opens a group; the tuning keys after it belong to that GPU. This is what
// lets ONE scheduled command cover every card. Keys written before the first
// gpu= attach to it ("core=2500 gpu=1" keeps working), and with no gpu= at all
// everything goes to GPU 0, as it always did.
struct GpuGroup {
    std::optional<int> index;            // unset = no gpu= written: GPU 0
    TuningRequest q;
};

struct GpuArgs {
    std::vector<GpuGroup> groups;
    bool Any() const {
        for (const GpuGroup& g : groups) if (g.q.Any()) return true;
        return false;
    }

    // Takes arg if it is a GPU key and returns true; false = not ours.
    // A bad value is reported and clears ok.
    bool Consume(const std::string& arg, bool& ok) {
        auto starts = [&](const char* p) { return arg.rfind(p, 0) == 0; };
        auto current = [&]() -> TuningRequest& {
            if (groups.empty()) groups.emplace_back();
            return groups.back().q;
        };
        // A value that isn't a whole number is a bad argument (std::stoi on
        // "abc" used to throw and kill the run with no message).
        auto parseInt = [&](size_t keyLen, std::optional<int>& dst) {
            const std::string v = arg.substr(keyLen);
            try {
                size_t used = 0;
                const int n = std::stoi(v, &used);
                if (used == v.size()) { dst = n; return; }
            } catch (...) {}
            std::cerr << " [!] Invalid value in '" << arg << "' (expected a whole number)." << std::endl;
            ok = false;
        };

        if (starts("gpu=")) {
            std::optional<int> n;
            parseInt(4, n);
            if (!(groups.size() == 1 && !groups[0].index)) groups.emplace_back();
            groups.back().index = n.value_or(-1);
            return true;
        }
        struct IntKey { const char* key; std::optional<int> TuningRequest::* dst; };
        static const IntKey kInts[] = {
            { "core=",      &TuningRequest::coreMax },   { "coremin=",   &TuningRequest::coreMin },
            { "volt=",      &TuningRequest::voltage },   { "vram=",      &TuningRequest::vramMax },
            { "power=",     &TuningRequest::powerLimit },{ "zerorpm=",   &TuningRequest::zeroRPM },
            { "fanmin=",    &TuningRequest::fanMin },    { "fantarget=", &TuningRequest::fanTarget },
            { "acoustic=",  &TuningRequest::acoustic },
        };
        for (const IntKey& k : kInts) {
            if (!starts(k.key)) continue;
            parseInt(std::strlen(k.key), current().*k.dst);
            return true;
        }
        if (starts("memtiming=")) {
            const int mt = ParseMemTiming(arg.substr(10));
            if (mt >= 0) {
                current().memTiming = mt;
            } else {
                std::cerr << " [!] Unknown memtiming value: " << arg.substr(10)
                          << " (use default|fast|fast2|auto|level1|level2)" << std::endl;
                ok = false;
            }
            return true;
        }
        if (starts("fancurve=")) {
            FanCurve c;
            if (ParseFanCurve(arg.substr(9), c)) {
                current().fanCurve = c;
            } else {
                std::cerr << " [!] Invalid fancurve '" << arg.substr(9) << "' (expected "
                          << "temp:speed pairs, e.g. 40:20,55:35,70:55,85:80,95:100)." << std::endl;
                ok = false;
            }
            return true;
        }
        return false;
    }

    // With several groups, one that holds no settings is a mistake in the
    // command (a lone "-set gpu=1" stays the harmless no-op it always was).
    bool AllHaveSettings(size_t first) const {
        bool good = true;
        for (size_t i = first; i < groups.size(); ++i) {
            if (groups[i].q.Any()) continue;
            std::cerr << " [!] gpu=" << groups[i].index.value_or(0) << " has no settings after it." << std::endl;
            good = false;
        }
        return good;
    }
};

std::string GpuName(IADLXGPUListPtr gpus, int index) {
    IADLXGPUPtr gpu;
    const char* name = nullptr;
    if (ADLX_SUCCEEDED(gpus->At(index, &gpu)) && gpu) gpu->Name(&name);
    return name ? name : "Unknown GPU";
}

// A GPU that is not there (an eGPU left at home) is reported and skipped; it is
// not a reason to leave the other cards and the displays untouched.
bool GpuPresent(IADLXGPUListPtr gpus, int index) {
    if (index >= 0 && index < (int)gpus->Size()) return true;
    std::cerr << "\n\033[1;31m[!] GPU " << index << " not found (" << gpus->Size()
              << " GPU(s) present) - skipped.\033[0m" << std::endl;
    return false;
}

// onreset=check|apply - what the watchdog (RadTuneWatch.exe) adds to the command
// it was given. A GPU group then only counts where the card's tuning is back at
// factory settings, the state the AMD driver leaves it in after a crash, a
// driver update or (on some systems) a resume:
//   check  reports it and applies nothing
//   apply  applies the group to the cards that were reset, and only to those
// Display settings are left out in both: the driver does not reset them.
enum class ResetMode { Off, Check, Apply };

// Takes arg if it is onreset= and returns true. A bad value clears ok.
bool ConsumeResetMode(const std::string& arg, ResetMode& mode, bool& ok) {
    if (arg.rfind("onreset=", 0) != 0) return false;
    const std::string v = arg.substr(8);
    if (v == "check") mode = ResetMode::Check;
    else if (v == "apply") mode = ResetMode::Apply;
    else {
        std::cerr << " [!] Invalid value in '" << arg << "' (use onreset=check or onreset=apply)." << std::endl;
        ok = false;
    }
    return true;
}

// Prints "gpuN.factory=1|0|unknown", the line the watchdog reads. True when the
// card is at factory settings.
bool ReportFactory(IADLXGPUPtr gpu, IADLXGPUTuningServicesPtr tuningServices, int index) {
    adlx_bool factory = false;
    const bool known = ADLX_SUCCEEDED(tuningServices->IsAtFactory(gpu, &factory));
    std::cout << "gpu" << index << ".factory=" << (!known ? "unknown" : factory ? "1" : "0") << std::endl;
    return known && factory;
}

// Applies every group to its GPU. Returns false if anything failed.
bool RunGpuGroups(const GpuArgs& ga, IADLXGPUListPtr gpus, IADLXGPUTuningServicesPtr tuningServices,
                  ResetMode reset = ResetMode::Off) {
    static const GpuGroup kDefault;   // no GPU key at all: GPU 0, nothing to apply
    std::vector<const GpuGroup*> todo;
    for (const GpuGroup& g : ga.groups) todo.push_back(&g);
    if (todo.empty()) todo.push_back(&kDefault);

    bool allOk = true;
    for (const GpuGroup* g : todo) {
        const int index = g->index.value_or(0);
        if (reset != ResetMode::Off && !g->q.Any()) continue;   // nothing of this card to watch
        if (!GpuPresent(gpus, index)) { allOk = false; continue; }
        IADLXGPUPtr gpu;
        gpus->At(index, &gpu);
        if (reset != ResetMode::Off) {
            const bool wasReset = ReportFactory(gpu, tuningServices, index);
            if (reset == ResetMode::Check || !wasReset) continue;
        }
        if (todo.size() > 1)
            std::cout << "\n\033[1;33m[*] GPU " << index << ": " << GpuName(gpus, index) << "\033[0m" << std::endl;
        if (ApplySettings(gpu, tuningServices, g->q).failed > 0) allOk = false;
    }
    return allOk;
}

// One command line can carry several displays, each with its own values:
//   -set core=-100 display=0 colortemp=5500 display=1 colortemp=6500 brightness=5
// "display=" opens a group; the display keys after it belong to that group. This
// is what lets ONE scheduled command restore every monitor's own settings.
struct DisplayGroup {
    std::optional<std::string> target;   // N, all or a display name; unset = keys before any display=
    ColorRequest q;
};

struct DisplayArgs {
    std::vector<DisplayGroup> groups;
    bool confirm = true;                 // confirm=0 skips the keep/restore prompt
    bool Any() const { return !groups.empty(); }

    // Takes arg if it is a display key and returns true; false = not ours.
    // A bad value is reported and clears ok.
    bool Consume(const std::string& arg, bool& ok) {
        auto starts = [&](const char* p) { return arg.rfind(p, 0) == 0; };
        auto current = [&]() -> ColorRequest& {
            if (groups.empty()) groups.emplace_back();
            return groups.back().q;
        };
        if (starts("display=")) {
            // Keys written before the first display= belong to it, so the
            // single-display form "colortemp=6500 display=0" keeps working.
            if (groups.size() == 1 && !groups[0].target) groups[0].target = arg.substr(8);
            else { groups.emplace_back(); groups.back().target = arg.substr(8); }
            return true;
        }
        if (starts("colordepth=")) {
            const int d = ParseColorDepth(arg.substr(11));
            if (d >= 0) current().colorDepth = d;
            else {
                std::cerr << " [!] Unknown colordepth value: " << arg.substr(11)
                          << " (use 6|8|10|12|14|16)" << std::endl;
                ok = false;
            }
            return true;
        }
        if (starts("pixelformat=")) {
            const int f = ParsePixelFormat(arg.substr(12));
            if (f >= 0) current().pixelFormat = f;
            else {
                std::cerr << " [!] Unknown pixelformat value: " << arg.substr(12)
                          << " (use rgb|rgb-limited|ycbcr444|ycbcr422|ycbcr420)" << std::endl;
                ok = false;
            }
            return true;
        }
        if (arg == "confirm=0" || arg == "confirm=1") {
            confirm = (arg == "confirm=1");
            return true;
        }
        for (const ColorControl& c : kColorControls) {
            const std::string prefix = std::string(c.key) + "=";
            if (!starts(prefix.c_str())) continue;
            const std::string v = arg.substr(prefix.size());
            try {
                size_t used = 0;
                const int n = std::stoi(v, &used);
                if (used == v.size()) { current().*c.value = n; return true; }
            } catch (...) {}
            std::cerr << " [!] Invalid value in '" << arg << "' (expected a whole number)." << std::endl;
            ok = false;
            return true;
        }
        return false;
    }
};

// One (display, settings) pair to apply.
struct DisplayJob {
    int index = -1;                // -1: that display is not connected right now
    std::string target;            // as written on the command line, for messages
    const ColorRequest* q = nullptr;
};

// Turns the groups into jobs. Mistakes in the command itself (an empty group,
// no display= with several monitors) return false: nothing may be applied then.
// A display that simply isn't connected is NOT such a mistake - it becomes a job
// that fails on its own, so a logon task still applies the GPU tuning and the
// other monitors when one screen is unplugged.
bool ResolveDisplayJobs(const DisplayArgs& args, IADLXSystem* systemServices,
                        IADLXDisplayServicesPtr& services, IADLXDisplayListPtr& displays,
                        std::vector<DisplayJob>& jobs) {
    if (!args.Any()) return true;
    bool ok = true;
    for (const DisplayGroup& g : args.groups) {
        if (g.q.Any()) continue;
        std::cerr << " [!] display=" << g.target.value_or("") << " needs at least one of colortemp=, "
                     "brightness=, contrast=, saturation=, hue=, colordepth=, pixelformat=." << std::endl;
        ok = false;
    }
    if (!ok) return false;
    if (!GetDisplays(systemServices, services, displays)) {
        std::cerr << " [!] Display services are not available." << std::endl;
        return false;
    }
    auto lower = [](std::string v) {
        std::transform(v.begin(), v.end(), v.begin(), [](unsigned char ch) { return (char)std::tolower(ch); });
        return v;
    };
    const int count = (int)displays->Size();
    for (const DisplayGroup& g : args.groups) {
        if (!g.target) {
            // With two monitors and no display=, guessing one would change the wrong screen.
            if (count == 1) jobs.push_back({ 0, "0", &g.q });
            else {
                std::cerr << " [!] " << count << " displays found - add display=N, display=NAME "
                             "or display=all (run RadTune -displays to list them)." << std::endl;
                ok = false;
            }
            continue;
        }
        const std::string& t = *g.target;
        if (t.empty()) {
            std::cerr << " [!] display= needs a display index, a display name or all." << std::endl;
            ok = false;
        } else if (t == "all") {
            if (count == 0) { std::cerr << " [!] No display found." << std::endl; ok = false; }
            for (int i = 0; i < count; ++i) jobs.push_back({ i, t, &g.q });
        } else if (t.find_first_not_of("0123456789") == std::string::npos) {
            int idx = -1;
            try { idx = std::stoi(t); } catch (...) { idx = -1; }
            jobs.push_back({ idx >= 0 && idx < count ? idx : -1, t, &g.q });
        } else {
            // Not a number: a display name. Names survive re-plugging, indexes
            // don't. Identical monitors share a name and all get the values.
            bool found = false;
            for (int i = 0; i < count; ++i) {
                IADLXDisplayPtr d;
                const char* name = nullptr;
                if (ADLX_FAILED(displays->At((adlx_uint)i, &d)) || !d) continue;
                d->Name(&name);
                if (name && lower(name) == lower(t)) { jobs.push_back({ i, t, &g.q }); found = true; }
            }
            if (!found) jobs.push_back({ -1, t, &g.q });
        }
    }
    return ok;
}

// Applies the jobs and prints the display summary. False when anything failed
// or a signal change was not confirmed.
bool RunDisplayJobs(IADLXDisplayServicesPtr services, IADLXDisplayListPtr displays,
                    const std::vector<DisplayJob>& jobs, bool confirm) {
    if (jobs.empty()) return true;
    ApplyResult dr;
    std::vector<SignalUndo> undos;   // holds ADLX interfaces: destroyed on return, before Terminate()
    for (const DisplayJob& j : jobs) {
        IADLXDisplayPtr display;
        if (j.index < 0) {
            std::cout << "\n\033[1;33m[*] Display '" << j.target << "'...\033[0m" << std::endl;
            ReportRejected(dr, "Not connected (" + std::to_string(displays->Size()) +
                               " display(s) found, see RadTune -displays) - skipped.");
            continue;
        }
        if (ADLX_FAILED(displays->At((adlx_uint)j.index, &display)) || !display) {
            ReportRejected(dr, "Display " + std::to_string(j.index) + " could not be opened.");
            continue;
        }
        const ApplyResult one = ApplyDisplayColor(services, display, (adlx_uint)j.index, *j.q, undos);
        dr.applied += one.applied;
        dr.failed  += one.failed;
    }
    // A color depth / pixel format change may have blanked the screen. With a
    // console to answer on, keep it only on an explicit Y; unattended runs
    // (scheduled task, GUI) have nobody to ask.
    bool restored = false;
    if (!undos.empty() && confirm && ConsoleIsInteractive() && !ConfirmKeepSignal(15)) {
        for (auto it = undos.rbegin(); it != undos.rend(); ++it) {
            if (ADLX_SUCCEEDED(it->restore()))
                std::cout << " <- Restored " << it->what << std::endl;
            else
                std::cerr << " [!] Could not restore " << it->what << std::endl;
            // A restored change is no longer in effect: count it as failed.
            if (it->countedApplied) { --dr.applied; ++dr.failed; }
        }
        std::cerr << " [!] Display signal change not confirmed - restored." << std::endl;
        restored = true;
    }
    if (dr.failed > 0)
        std::cerr << "\033[1;31m[!] " << dr.failed << " display setting(s) failed, "
                  << dr.applied << " applied.\033[0m" << std::endl;
    else
        std::cout << "\033[1;32m[+] Successfully applied " << dr.applied
                  << " display setting(s).\033[0m" << std::endl;
    return dr.failed == 0 && !restored;
}

// --- Profile files -----------------------------------------------------------
// A RadTune profile is a saved -set command: its arguments, one per line, "#"
// for comments. So it can hold everything one command can - several GPUs and
// several displays - and -load applies it through the very same code as -set.
// The other kind of profile is the XML that Adrenalin exports (ProfileParser).
enum class ProfileKind { Missing, Xml, RadTune };

// Tells the two kinds apart by content, not by extension, and for a RadTune
// profile returns its lines as arguments.
ProfileKind ReadProfileFile(const std::string& path, std::vector<std::string>& args) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return ProfileKind::Missing;
    std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (data.compare(0, 2, "\xFF\xFE") == 0 || data.compare(0, 2, "\xFE\xFF") == 0)
        return ProfileKind::Xml;                                   // UTF-16: never ours
    if (data.compare(0, 3, "\xEF\xBB\xBF") == 0) data.erase(0, 3);   // UTF-8 BOM
    const size_t first = data.find_first_not_of(" \t\r\n");
    if (first != std::string::npos && data[first] == '<') return ProfileKind::Xml;

    size_t pos = 0;
    while (pos <= data.size()) {
        const size_t nl = data.find('\n', pos);
        std::string line = data.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        pos = (nl == std::string::npos) ? data.size() + 1 : nl + 1;
        const size_t a = line.find_first_not_of(" \t\r");
        if (a == std::string::npos || line[a] == '#') continue;
        const size_t b = line.find_last_not_of(" \t\r");
        args.push_back(line.substr(a, b - a + 1));
    }
    return ProfileKind::RadTune;
}

// Sorts -set style arguments into GPU and display groups. False (with the
// reason printed) on anything that is neither.
bool ParseSetArgs(const std::vector<std::string>& args, GpuArgs& ga, DisplayArgs& da) {
    bool ok = true;
    for (const std::string& arg : args) {
        if (ga.Consume(arg, ok)) {
            // gpu= or a tuning key (see GpuArgs)
        } else if (da.Consume(arg, ok)) {
            // a display key (see DisplayArgs)
        } else {
            // Used to be ignored silently, so a typo like "fanmn=" looked
            // like it had been applied.
            std::cerr << " [!] Unknown argument '" << arg << "'." << std::endl;
            ok = false;
        }
    }
    if (ga.groups.size() > 1 && !ga.AllHaveSettings(0)) ok = false;
    return ok;
}

// The groups written back as arguments, in the spelling -set accepts.
std::vector<std::string> ProfileTokens(const GpuArgs& ga, const DisplayArgs& da) {
    std::vector<std::string> out;
    auto num = [&](const char* key, const std::optional<int>& v) {
        if (v) out.push_back(std::string(key) + "=" + std::to_string(*v));
    };
    for (const GpuGroup& g : ga.groups) {
        if (g.index) out.push_back("gpu=" + std::to_string(*g.index));
        const TuningRequest& q = g.q;
        num("core", q.coreMax); num("coremin", q.coreMin); num("volt", q.voltage); num("vram", q.vramMax);
        if (q.memTiming)
            out.push_back(std::string("memtiming=") + MemTimingName((ADLX_MEMORYTIMING_DESCRIPTION)*q.memTiming));
        num("power", q.powerLimit); num("zerorpm", q.zeroRPM);
        num("fanmin", q.fanMin); num("fantarget", q.fanTarget); num("acoustic", q.acoustic);
        if (q.fanCurve) out.push_back("fancurve=" + FanCurveText(*q.fanCurve));
    }
    for (const DisplayGroup& d : da.groups) {
        if (d.target) out.push_back("display=" + *d.target);
        for (const ColorControl& c : kColorControls) num(c.key, d.q.*c.value);
        if (d.q.colorDepth)
            out.push_back(std::string("colordepth=") + ColorDepthName((ADLX_COLOR_DEPTH)*d.q.colorDepth));
        if (d.q.pixelFormat)
            out.push_back(std::string("pixelformat=") + PixelFormatName((ADLX_PIXEL_FORMAT)*d.q.pixelFormat));
    }
    return out;
}

// Handles "-saveprofile" and "-readprofile". Returns true if the verb was
// consumed. Neither touches the GPU, so they run before ADLX is initialized
// (and work on a machine without an AMD card).
//   -saveprofile <file> [-set] <arguments>   writes the arguments as a profile
//   -readprofile <file> [fancurve=skip]      prints what a profile of either
//                                            kind asks for, one argument per
//                                            line - which is itself a profile
bool HandleProfileFileVerb(int argc, char* argv[], int& exitCode) {
    const std::string verb = argc >= 2 ? argv[1] : "";
    if (verb != "-saveprofile" && verb != "-readprofile") return false;
    exitCode = 1;
    if (argc < 3) {
        std::cerr << "Usage:\n"
                  << "  RadTune -saveprofile <file> [-set] <same arguments as -set>\n"
                  << "  RadTune -readprofile <file> [fancurve=skip]" << std::endl;
        return true;
    }
    const std::string path = argv[2];

    if (verb == "-readprofile") {
        bool skipFan = false, optsOk = true;
        for (int i = 3; i < argc; ++i) {
            if (std::string(argv[i]) == "fancurve=skip") skipFan = true;
            else { std::cerr << "[!] Unknown -readprofile option: " << argv[i] << std::endl; optsOk = false; }
        }
        if (!optsOk) return true;

        GpuArgs ga;
        DisplayArgs da;
        std::vector<std::string> args;
        switch (ReadProfileFile(path, args)) {
        case ProfileKind::Missing:
            std::cerr << "[!] Cannot open profile: " << path << std::endl;
            return true;
        case ProfileKind::Xml:
            ga.groups.emplace_back();   // no gpu=: a profile is exported from one card, for whichever is chosen
            if (!ProfileToRequest(path, !skipFan, ga.groups.back().q, false)) return true;
            break;
        case ProfileKind::RadTune:
            if (!ParseSetArgs(args, ga, da)) {
                std::cerr << "[!] Not a valid RadTune profile: " << path << std::endl;
                return true;
            }
            if (skipFan) for (GpuGroup& g : ga.groups) g.q.fanCurve.reset();
            break;
        }
        for (const std::string& t : ProfileTokens(ga, da)) std::cout << t << "\n";
        std::cout.flush();
        exitCode = 0;
        return true;
    }

    // -saveprofile
    std::vector<std::string> args;
    for (int i = 3; i < argc; ++i) {
        const std::string a = argv[i];
        if (i == 3 && a == "-set") continue;   // "-saveprofile f -set ..." mirrors "-schedule t -set ..."
        if (a == "confirm=0" || a == "confirm=1") continue;   // how to apply, not what
        args.push_back(a);
    }
    GpuArgs ga;
    DisplayArgs da;
    bool ok = ParseSetArgs(args, ga, da);
    for (const DisplayGroup& d : da.groups) {
        if (d.q.Any()) continue;
        std::cerr << " [!] display=" << d.target.value_or("") << " has no settings after it." << std::endl;
        ok = false;
    }
    const std::vector<std::string> tokens = ProfileTokens(ga, da);
    if (ok && !ga.Any() && !da.Any()) {
        std::cerr << " [!] Nothing to save: no settings given." << std::endl;
        ok = false;
    }
    if (!ok) {
        std::cerr << "[!] Profile not saved - fix the arguments above." << std::endl;
        return true;
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        std::cerr << "[!] Cannot write profile: " << path << std::endl;
        return true;
    }
    out << "# RadTune profile - the arguments of \"RadTune -set\", one per line.\r\n"
        << "# Apply it with:  RadTune -load \"" << path << "\"\r\n";
    for (const std::string& t : tokens) {
        if (t.rfind("gpu=", 0) == 0 || t.rfind("display=", 0) == 0) out << "\r\n";
        out << t << "\r\n";
    }
    out.close();
    if (!out) {
        std::cerr << "[!] Cannot write profile: " << path << std::endl;
        return true;
    }
    std::cout << "\033[1;32m[+] Profile saved: \033[0m" << path << " (" << tokens.size() << " line(s))" << std::endl;
    exitCode = 0;
    return true;
}

// Prints the GPU's current tuning as machine-readable key=value lines.
// Consumed by RadTuneGUI's "Read from GPU" button.
//
// NOTE: unlike ShowGPUSettings(), this does NOT gate on IsSupportedManual*Tuning.
// On some drivers/GPUs those queries return false even though GetManual*Tuning
// hands back a usable interface - which is exactly why ApplySettings() (the -set
// path) skips the check and works. We mirror that here so reading matches writing.
void PrintGpuValues(IADLXGPUPtr gpu, IADLXGPUTuningServicesPtr tuningServices) {
    IADLXInterfacePtr ifc;

    tuningServices->GetManualGFXTuning(gpu, &ifc);
    IADLXManualGraphicsTuning2Ptr gfx2(ifc);
    if (gfx2) {
        adlx_int minFreq = 0, maxFreq = 0, voltage = 0;
        gfx2->GetGPUMaxFrequency(&maxFreq);
        gfx2->GetGPUVoltage(&voltage);
        std::cout << "core=" << maxFreq << "\nvolt=" << voltage << "\n";
        // Whether those two are offsets (RDNA4) or absolute values (RDNA2/3), so
        // the GUI can label its fields truthfully. Omitted if the range is unknown.
        ADLX_IntRange rg{};
        if (ADLX_SUCCEEDED(gfx2->GetGPUMaxFrequencyRange(&rg)))
            std::cout << "coremode=" << (IsOffsetRange(rg) ? "offset" : "absolute") << "\n";
        if (ADLX_SUCCEEDED(gfx2->GetGPUVoltageRange(&rg)))
            std::cout << "voltmode=" << (IsOffsetRange(rg) ? "offset" : "absolute") << "\n";
        // Only when the card has a minimum clock: a missing key tells the GUI to
        // disable the field, instead of offering one whose every write fails.
        if (CoreMinSupported(gfx2) && ADLX_SUCCEEDED(gfx2->GetGPUMinFrequency(&minFreq)))
            std::cout << "coremin=" << minFreq << "\n";
    }

    tuningServices->GetManualVRAMTuning(gpu, &ifc);
    IADLXManualVRAMTuning2Ptr vram2(ifc);
    IADLXManualVRAMTuning1Ptr vram1(ifc);
    if (vram2) {
        adlx_int maxFreq;
        vram2->GetMaxVRAMFrequency(&maxFreq);
        std::cout << "vram=" << maxFreq << "\n";
    }
    {
        adlx_bool mtSupported = false;
        ADLX_MEMORYTIMING_DESCRIPTION mt;
        ADLX_RESULT mtRes = ADLX_FAIL;
        if (vram2) {
            vram2->IsSupportedMemoryTiming(&mtSupported);
            if (mtSupported) mtRes = vram2->GetMemoryTimingDescription(&mt);
        } else if (vram1) {
            vram1->IsSupportedMemoryTiming(&mtSupported);
            if (mtSupported) mtRes = vram1->GetMemoryTimingDescription(&mt);
        }
        if (mtSupported && ADLX_SUCCEEDED(mtRes)) {
            std::cout << "memtiming=" << MemTimingName(mt) << "\n";
            // The GUI builds its dropdown from this: the ADLX enum is a superset
            // across architectures, so offering all of it would let the user pick
            // a preset this card will refuse.
            std::vector<ADLX_MEMORYTIMING_DESCRIPTION> presets;
            GetSupportedMemTimings(vram2, vram1, presets);
            if (!presets.empty())
                std::cout << "memtimingsupported=" << JoinMemTimingNames(presets, ",") << "\n";
        }
    }

    tuningServices->GetManualPowerTuning(gpu, &ifc);
    IADLXManualPowerTuningPtr power(ifc);
    if (power) {
        adlx_int powerLimit;
        power->GetPowerLimit(&powerLimit);
        std::cout << "power=" << powerLimit << "\n";
    }

    tuningServices->GetManualFanTuning(gpu, &ifc);
    IADLXManualFanTuningPtr fan(ifc);
    if (fan) {
        adlx_bool zeroRPM = false;
        if (ADLX_SUCCEEDED(fan->GetZeroRPMState(&zeroRPM)))
            std::cout << "zerorpm=" << (zeroRPM ? 1 : 0) << "\n";
        // Like coremin: each fan key appears only if this card supports it.
        const FanCaps fc = ProbeFan(fan);
        adlx_int v = 0;
        if (fc.minSpeed && ADLX_SUCCEEDED(fan->GetMinFanSpeed(&v)))      std::cout << "fanmin=" << v << "\n";
        if (fc.target   && ADLX_SUCCEEDED(fan->GetTargetFanSpeed(&v)))   std::cout << "fantarget=" << v << "\n";
        if (fc.acoustic && ADLX_SUCCEEDED(fan->GetMinAcousticLimit(&v))) std::cout << "acoustic=" << v << "\n";
        FanCurve cur;
        if (fc.curve && ReadFanCurve(fan, cur)) std::cout << "fancurve=" << FanCurveText(cur) << "\n";
    }

    // Flush now. When stdout is a pipe (launched by the GUI) it is block-
    // buffered; these lines use "\n", not std::endl, so without an explicit
    // flush they sit in the buffer and are lost when ADLX teardown skips the
    // normal exit-time flush. From a console each "\n" flushes, hiding the bug.
    std::cout.flush();
}

// Prints the GPU's current LIVE telemetry as machine-readable key=value lines.
// Consumed by RadTuneGUI's "Live" tab (Refresh). Unlike the tuning values, these
// are the real, in-the-moment readings (actual boost clock, temps, fan, power).
// Each metric is emitted only if the driver reports it, so unsupported ones are
// silently skipped. Note: `power=` here is watts (GPU power), distinct from the
// tuning `power=` percentage in -get.
void PrintGpuMetrics(IADLXGPUPtr gpu, IADLXPerformanceMonitoringServicesPtr perf) {
    IADLXGPUMetricsPtr m;
    if (ADLX_FAILED(perf->GetCurrentGPUMetrics(gpu, &m)) || !m) {
        std::cerr << "[!] Could not read GPU metrics." << std::endl;
        return;
    }
    adlx_int i;
    adlx_double d;
    if (ADLX_SUCCEEDED(m->GPUClockSpeed(&i)))         std::cout << "gpuclock="  << i << "\n";
    if (ADLX_SUCCEEDED(m->GPUVRAMClockSpeed(&i)))     std::cout << "vramclock=" << i << "\n";
    if (ADLX_SUCCEEDED(m->GPUTemperature(&d)))        std::cout << "temp="      << d << "\n";
    if (ADLX_SUCCEEDED(m->GPUHotspotTemperature(&d))) std::cout << "hotspot="   << d << "\n";
    if (ADLX_SUCCEEDED(m->GPUFanSpeed(&i)))           std::cout << "fan="       << i << "\n";
    if (ADLX_SUCCEEDED(m->GPUPower(&d)))              std::cout << "power="      << d << "\n";
    if (ADLX_SUCCEEDED(m->GPUTotalBoardPower(&d)))    std::cout << "boardpower=" << d << "\n";
    if (ADLX_SUCCEEDED(m->GPUVoltage(&i)))            std::cout << "voltage="   << i << "\n";
    if (ADLX_SUCCEEDED(m->GPUUsage(&d)))              std::cout << "usage="     << d << "\n";
    if (ADLX_SUCCEEDED(m->GPUVRAM(&i)))               std::cout << "vramused="  << i << "\n";
    std::cout.flush();
}

int main(int argc, char* argv[]) {
    // Banner only when a human is watching. Piped output feeds the GUI, scripts
    // and machine-readable verbs (-get/-gpus/-monitor), where five lines of
    // ASCII art are pure noise - and they used to land inside the GUI's dialogs.
    if (_isatty(_fileno(stdout))) {
        std::cout << "\033[1;31m" << "  ____           _ _____                 " << "\033[0m" << std::endl;
        std::cout << "\033[1;31m" << " |  _ \\ __ _  __| |_   _|   _ _ __   ___ " << "\033[0m" << std::endl;
        std::cout << "\033[1;31m" << " | |_) / _` |/ _` | | || | | | '_ \\ / _ \\" << "\033[0m" << std::endl;
        std::cout << "\033[1;31m" << " |  _ < (_| | (_| | | || |_| | | | |  __/" << "\033[0m" << std::endl;
        std::cout << "\033[1;31m" << " |_| \\_\\__,_|\\__,_| |_| \\__,_|_| |_|\\___|" << "\033[0m"
                  << " v" << RADTUNE_VERSION << " (ADLX)" << std::endl;
    }

    // Task Scheduler management does not need the GPU/ADLX; handle it first.
    int scheduleExit = 0;
    if (HandleScheduleVerb(argc, argv, scheduleExit))
        return scheduleExit;
    // Saving and reading profile files does not need it either.
    int profileExit = 0;
    if (HandleProfileFileVerb(argc, argv, profileExit))
        return profileExit;

    ADLX_RESULT res = g_ADLX.Initialize();
    if (ADLX_FAILED(res)) {
        std::cerr << "\n\033[1;31m[!] ADLX Initialization failed.\033[0m" << std::endl;
        return 1;
    }

    IADLXSystem* systemServices = g_ADLX.GetSystemServices();
    IADLXGPUTuningServicesPtr tuningServices;
    systemServices->GetGPUTuningServices(&tuningServices);

    IADLXGPUListPtr gpus;
    systemServices->GetGPUs(&gpus);

    // Exit code contract: 0 only when the requested work actually succeeded.
    // Unattended runs (Task Scheduler) are the main consumer, and nobody is
    // watching the console - so failures must be visible to the caller.
    int exitCode = 0;

    if (argc > 1) {
        std::string cmd = argv[1];

        // The -set command, also what -load runs for a RadTune profile.
        // skipFan drops every fan curve first (-load ... fancurve=skip).
        auto runSet = [&](const std::vector<std::string>& allArgs, bool skipFan) -> int {
            GpuArgs ga;                             // gpu=N core=... groups
            DisplayArgs da;                         // display=... colortemp=... groups
            ResetMode reset = ResetMode::Off;       // onreset=check|apply (the watchdog)
            bool argsOk = true;
            std::vector<std::string> args;
            for (const std::string& a : allArgs)
                if (!ConsumeResetMode(a, reset, argsOk)) args.push_back(a);
            if (!ParseSetArgs(args, ga, da)) argsOk = false;
            if (skipFan) for (GpuGroup& g : ga.groups) g.q.fanCurve.reset();

            // Which display each group goes to - settled before anything is applied.
            IADLXDisplayServicesPtr displayServices;
            IADLXDisplayListPtr displays;
            std::vector<DisplayJob> jobs;
            if (argsOk && reset == ResetMode::Off &&
                !ResolveDisplayJobs(da, systemServices, displayServices, displays, jobs))
                argsOk = false;

            if (!argsOk) {
                // Validate first, apply second: with a malformed command line the
                // user's intent is unclear, so nothing is touched.
                std::cerr << "[!] Nothing applied - fix the arguments above." << std::endl;
                return 1;
            }
            if (reset != ResetMode::Off)
                return RunGpuGroups(ga, gpus, tuningServices, reset) ? 0 : 1;
            int code = 0;
            // GPU tuning runs unless the command holds display settings only.
            const bool gpuWork = ga.Any() || !da.Any();
            if (gpuWork && !RunGpuGroups(ga, gpus, tuningServices)) code = 1;
            if (!RunDisplayJobs(displayServices, displays, jobs, da.confirm)) code = 1;
            return code;
        };

        if (cmd == "-list") {
            for (adlx_uint i = 0; i < gpus->Size(); ++i) {
                IADLXGPUPtr gpu;
                gpus->At(i, &gpu);
                ShowGPUSettings(gpu, tuningServices);
            }
        } else if (cmd == "-get") {
            int targetGpu = 0;
            for (int i = 2; i < argc; ++i) {
                std::string arg = argv[i];
                if (arg.find("gpu=") == 0) targetGpu = std::stoi(arg.substr(4));
            }
            if (targetGpu < (int)gpus->Size()) {
                IADLXGPUPtr gpu;
                gpus->At(targetGpu, &gpu);
                PrintGpuValues(gpu, tuningServices);
            } else {
                std::cerr << "[!] GPU index " << targetGpu << " out of range." << std::endl;
                exitCode = 1;
            }
        } else if (cmd == "-displays") {
            // Scoped so the display interfaces are released before Terminate().
            IADLXDisplayServicesPtr displayServices;
            IADLXDisplayListPtr displays;
            if (GetDisplays(systemServices, displayServices, displays)) {
                ShowDisplays(displayServices, displays);
            } else {
                std::cerr << "[!] Display services are not available." << std::endl;
                exitCode = 1;
            }
        } else if (cmd == "-getdisplay") {
            int target = 0;   // -1 = all
            bool ok = true;
            for (int i = 2; i < argc; ++i) {
                const std::string arg = argv[i];
                if (arg.find("display=") != 0) continue;
                if (arg == "display=all") { target = -1; continue; }
                try {
                    size_t used = 0;
                    target = std::stoi(arg.substr(8), &used);
                    if (used != arg.size() - 8 || target < 0) ok = false;
                } catch (...) { ok = false; }
            }
            IADLXDisplayServicesPtr displayServices;
            IADLXDisplayListPtr displays;
            if (!ok) {
                std::cerr << "[!] Invalid display= value (expected a display index or all)." << std::endl;
                exitCode = 1;
            } else if (!GetDisplays(systemServices, displayServices, displays)) {
                std::cerr << "[!] Display services are not available." << std::endl;
                exitCode = 1;
            } else if (displays->Size() == 0) {
                std::cerr << "[!] No display found." << std::endl;
                exitCode = 1;
            } else if (!PrintDisplayValues(displayServices, displays, target)) {
                exitCode = 1;
            }
        } else if (cmd == "-gpus") {
            // Machine-readable GPU list for the GUI's device dropdown (-list is
            // formatted for humans).
            for (adlx_uint i = 0; i < gpus->Size(); ++i) {
                IADLXGPUPtr gpu;
                gpus->At(i, &gpu);
                const char* name = nullptr;
                gpu->Name(&name);
                std::cout << "gpu" << i << "=" << (name ? name : "Unknown GPU") << "\n";
            }
            std::cout.flush();
        } else if (cmd == "-monitor") {
            int targetGpu = 0;
            int watchMs = 0;   // 0 = single sample and exit
            for (int i = 2; i < argc; ++i) {
                std::string arg = argv[i];
                if (arg.find("gpu=") == 0) targetGpu = std::stoi(arg.substr(4));
                else if (arg.find("watch=") == 0) watchMs = std::stoi(arg.substr(6));
            }
            // Scoped locally so the perf-monitoring interface is released before
            // g_ADLX.Terminate() (same teardown rule as the other interfaces).
            IADLXPerformanceMonitoringServicesPtr perf;
            if (ADLX_FAILED(systemServices->GetPerformanceMonitoringServices(&perf)) || !perf) {
                std::cerr << "[!] Performance monitoring not available." << std::endl;
                exitCode = 1;
            } else if (targetGpu < (int)gpus->Size()) {
                IADLXGPUPtr gpu;
                gpus->At(targetGpu, &gpu);
                if (watchMs <= 0) {
                    PrintGpuMetrics(gpu, perf);
                } else {
                    // Streaming mode. ADLX init costs ~600 ms, so re-launching
                    // the process per sample would make "live" both wasteful and
                    // permanently half a second stale. Here we init once and emit
                    // a sample every watchMs, each terminated by a blank line so
                    // the reader can tell complete records apart. Runs until the
                    // parent closes the pipe or kills us.
                    if (watchMs < 100) watchMs = 100;   // no busy-looping
                    while (std::cout) {
                        PrintGpuMetrics(gpu, perf);
                        std::cout << std::endl;         // record separator + flush
                        std::this_thread::sleep_for(std::chrono::milliseconds(watchMs));
                    }
                }
            } else {
                std::cerr << "[!] GPU index " << targetGpu << " out of range." << std::endl;
                exitCode = 1;
            }
        } else if (cmd == "-load" && argc > 2 && [&] {
                       // A RadTune profile is a saved -set command: run it as one.
                       // Arguments after the file name are added to it (confirm=0,
                       // more groups); fancurve=skip drops the profile's fan curves.
                       std::vector<std::string> args;
                       const ProfileKind kind = ReadProfileFile(argv[2], args);
                       if (kind == ProfileKind::Missing) {
                           std::cerr << "[!] Cannot open profile: " << argv[2] << std::endl;
                           exitCode = 1;
                           return true;
                       }
                       if (kind != ProfileKind::RadTune) return false;   // Adrenalin XML: below
                       bool skipFan = false;
                       for (int i = 3; i < argc; ++i) {
                           if (std::string(argv[i]) == "fancurve=skip") skipFan = true;
                           else args.push_back(argv[i]);
                       }
                       std::cout << "\033[1;33m[*] Loading RadTune profile: \033[0m" << argv[2] << std::endl;
                       exitCode = runSet(args, skipFan);
                       return true;
                   }()) {
            // handled above
        } else if (cmd == "-load" && argc > 2) {
            std::string path = argv[2];
            bool loadFan = true, argsOk = true;
            GpuArgs ga;       // first gpu= : the card the profile goes to; later ones: plain -set groups
            DisplayArgs da;   // a profile holds no display settings; they can ride along as display= groups
            ResetMode reset = ResetMode::Off;   // onreset=check|apply (the watchdog)
            for (int i = 3; i < argc; ++i) {
                const std::string a = argv[i];
                if (a == "fancurve=skip") {
                    loadFan = false;
                } else if (ConsumeResetMode(a, reset, argsOk)) {
                    // see ResetMode
                } else if (ga.Consume(a, argsOk)) {
                    // gpu= or a tuning key (see GpuArgs)
                } else if (da.Consume(a, argsOk)) {
                    // a display key (see DisplayArgs)
                } else {
                    std::cerr << "[!] Unknown -load option: " << a
                              << " (expected gpu=N, fancurve=skip, gpu=N settings or display=... settings)" << std::endl;
                    argsOk = false;
                }
            }
            // The profile itself sets the first GPU, so values typed for that
            // card would fight with it; they are only taken for OTHER cards.
            int targetGpu = 0;
            GpuArgs extra;
            if (!ga.groups.empty()) {
                if (ga.groups[0].q.Any()) {
                    std::cerr << " [!] After -load, tuning values need a gpu= of their own; the first gpu= names "
                              << "the card the profile goes to (e.g. -load p.xml gpu=0 gpu=1 volt=-50)." << std::endl;
                    argsOk = false;
                }
                targetGpu = ga.groups[0].index.value_or(0);
                extra.groups.assign(ga.groups.begin() + 1, ga.groups.end());
                if (!ga.AllHaveSettings(1)) argsOk = false;
            }
            IADLXDisplayServicesPtr displayServices;
            IADLXDisplayListPtr displays;
            std::vector<DisplayJob> jobs;
            if (argsOk && reset == ResetMode::Off &&
                !ResolveDisplayJobs(da, systemServices, displayServices, displays, jobs))
                argsOk = false;

            if (!argsOk) {
                std::cerr << "[!] Nothing applied - fix the arguments above." << std::endl;
                exitCode = 1;
            } else {
                if (GpuPresent(gpus, targetGpu)) {
                    IADLXGPUPtr gpu;
                    gpus->At(targetGpu, &gpu);
                    // With onreset= the profile only goes to a card that was reset.
                    bool go = true;
                    if (reset != ResetMode::Off)
                        go = ReportFactory(gpu, tuningServices, targetGpu) && reset == ResetMode::Apply;
                    if (go && !extra.groups.empty())
                        std::cout << "\n\033[1;33m[*] GPU " << targetGpu << ": " << GpuName(gpus, targetGpu)
                                  << "\033[0m" << std::endl;
                    if (go && LoadProfileOnGpu(gpu, tuningServices, path, loadFan).failed > 0) exitCode = 1;
                } else {
                    exitCode = 1;
                }
                if (!extra.groups.empty() && !RunGpuGroups(extra, gpus, tuningServices, reset)) exitCode = 1;
                if (reset == ResetMode::Off && !RunDisplayJobs(displayServices, displays, jobs, da.confirm))
                    exitCode = 1;
            }
        } else if (cmd == "-reset") {
            // Back to factory tuning, like Adrenalin's own reset. Also the way to
            // try the watchdog: it sees the reset and puts the tuning back.
            int targetGpu = 0;
            bool argsOk = true;
            for (int i = 2; i < argc; ++i) {
                const std::string a = argv[i];
                size_t used = 0;
                try {
                    if (a.rfind("gpu=", 0) == 0) targetGpu = std::stoi(a.substr(4), &used);
                } catch (...) {}
                if (a.rfind("gpu=", 0) != 0 || used == 0 || used != a.size() - 4) {
                    std::cerr << "[!] Unknown -reset option: " << a << " (expected gpu=N)" << std::endl;
                    argsOk = false;
                }
            }
            if (!argsOk || !GpuPresent(gpus, targetGpu)) {
                exitCode = 1;
            } else {
                IADLXGPUPtr gpu;
                gpus->At(targetGpu, &gpu);
                std::cout << "\033[1;33m[*] Resetting the tuning of GPU " << targetGpu << " ("
                          << GpuName(gpus, targetGpu) << ") to factory settings...\033[0m" << std::endl;
                const ADLX_RESULT r = tuningServices->ResetToFactory(gpu);
                adlx_bool factory = false;
                tuningServices->IsAtFactory(gpu, &factory);
                if (ADLX_SUCCEEDED(r) && factory) {
                    std::cout << " -> Tuning is at factory settings." << std::endl;
                } else {
                    std::cerr << " [!] Reset failed (code " << r << ")"
                              << (ADLX_SUCCEEDED(r) ? ": the card still reports custom tuning." : ".") << std::endl;
                    exitCode = 1;
                }
            }
        } else if (cmd == "-set" && argc > 2) {
            exitCode = runSet(std::vector<std::string>(argv + 2, argv + argc), false);

        } else {
            std::cout << "Usage:" << std::endl;
            std::cout << "  RadTune -list" << std::endl;
            std::cout << "  RadTune -get [gpu=N]" << std::endl;
            std::cout << "  RadTune -gpus                 (machine-readable GPU list)" << std::endl;
            std::cout << "  RadTune -monitor [gpu=N] [watch=ms]   (live telemetry; watch= streams samples)" << std::endl;
            std::cout << "  RadTune -set [gpu=N] [core=MHz] [coremin=MHz] [volt=mV] [vram=MHz] [memtiming=default|fast|fast2|auto|level1|level2] [power=%]" << std::endl;
            std::cout << "               [zerorpm=0|1] [fanmin=RPM] [fantarget=RPM] [acoustic=MHz] [fancurve=T:S,T:S,...]" << std::endl;
            std::cout << "               (run -list to see which of these your GPU supports, and their ranges;" << std::endl;
            std::cout << "                repeat gpu=N ... for more GPUs)" << std::endl;
            std::cout << "  RadTune -displays             (displays, current color values and ranges)" << std::endl;
            std::cout << "  RadTune -set display=N|NAME|all [colortemp=K] [brightness=N] [contrast=N] [saturation=N] [hue=N]" << std::endl;
            std::cout << "               [colordepth=6|8|10|12|14|16] [pixelformat=rgb|rgb-limited|ycbcr444|ycbcr422|ycbcr420] [confirm=0]" << std::endl;
            std::cout << "               (repeat display=... for more displays; also accepted after -load <xml>)" << std::endl;
            std::cout << "  RadTune -load profile.xml [gpu=N] [fancurve=skip] [gpu=M settings for other GPUs...]" << std::endl;
            std::cout << "  RadTune -load profile.radtune [fancurve=skip] [more -set arguments]" << std::endl;
            std::cout << "  RadTune -saveprofile <file> [-set] <same arguments as -set>   (a RadTune profile: GPUs and displays)" << std::endl;
            std::cout << "  RadTune -readprofile <file> [fancurve=skip]                   (what a profile asks for; nothing is applied)" << std::endl;
            std::cout << "  RadTune -reset [gpu=N]        (GPU tuning back to factory settings)" << std::endl;
            std::cout << "  RadTune -schedule <logon|startup|daily=HH:MM> <-set ...|-load ...>" << std::endl;
            std::cout << "  RadTune -schedule watchdog [max=N] [interval=seconds] <-set ...|-load ...>" << std::endl;
            std::cout << "               (re-applies the GPU tuning when the driver resets it; see the README)" << std::endl;
            std::cout << "  RadTune -schedule status | remove" << std::endl;
            exitCode = 1;   // unknown verb
        }
    } else {
        std::cout << "RadTune v" << RADTUNE_VERSION << " (ADLX based)" << std::endl;
        std::cout << "Usage: RadTune [-list | -get | -monitor | -set ... | -load ...]" << std::endl;
    }

    // ADLX invalidates every outstanding interface when Terminate() runs;
    // releasing a smart pointer *after* that dereferences a freed vtable -> an
    // access violation on exit (see the WARNING in ADLXHelper.h). Release the
    // interfaces we still hold BEFORE terminating so teardown is clean. Any
    // per-GPU interfaces are already scoped inside the dispatch above.
    tuningServices = nullptr;
    gpus = nullptr;

    g_ADLX.Terminate();
    return exitCode;
}
