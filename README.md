# RadTune (ADLX)

A lightweight command-line tool to tune AMD GPU parameters using the AMD ADLX SDK. It allows for quick overclocking, undervolting, and power limit adjustments, as well as loading tuning profiles from XML files.

> **Use at your own risk.** RadTune changes clock, voltage, power and fan settings of your GPU. It only writes values the AMD driver accepts for your card, but an overclock or undervolt can still make a system unstable, crash it or lose unsaved work, and a fan curve that is too low can let the card run hot. RadTune is not affiliated with or endorsed by AMD. It comes with no warranty: you are responsible for the values you apply.

## Features

- **Query GPU Info**: List all detected AMD GPUs, their VRAM size, type, and current tuning settings.
- **Manual Tuning**: 
  - **GFX**: Set Min/Max Core Frequency (MHz) and Voltage (mV).
  - **VRAM**: Set Max Memory Frequency (MHz).
  - **Power**: Adjust Power Limit percentage.
  - **Fan**: Toggle Zero RPM mode.
- **Display Color**: Per-display color temperature, brightness, contrast, saturation and hue (Adrenalin's "Custom Color"), plus color depth and pixel format.
- **Profiles**: Save your settings (GPUs and displays) to a RadTune profile file and load them back, or load tuning profiles (`.xml`) exported from AMD Software: Adrenalin Edition, with mapping for undervolting, power limit and fan curve.
- **Watchdog**: An optional notification-area watchdog that puts the tuning back when the AMD driver resets it (after a driver timeout, a driver update, a resume) - a limited number of times, and never without asking after a crash.
- **Modern ADLX Integration**: Uses the latest ADLX SDK for compatibility with RDNA 2 (Navi 2x) and RDNA 3 (Navi 3x) architectures.

## Prerequisites

- **Windows 10/11**
- **AMD Radeon GPU** (Navi 2x/3x recommended for full feature support).
- **AMD ADLX SDK** — vendored as a pinned git submodule in `adlx_sdk/` (ADLX V1.5). Fetch it with `git submodule update --init` (see below).
- **CMake** (v3.10+)
- **Visual Studio 2022** (with C++ development workload).

## How to Build

### Getting the source
The ADLX SDK is a **pinned git submodule** (`adlx_sdk/`), so clone with submodules:
```bash
git clone --recurse-submodules https://github.com/banorz/radtune.git
```
Already cloned without it? Pull the SDK in:
```bash
git submodule update --init
```

### Using the provided batch script
Simply run:
```bash
build.bat
```
By default CMake auto-detects the newest Visual Studio installed (2022, 2026, …). To force a specific version, pass the generator name:
```bash
build.bat "Visual Studio 18 2026"
```

### Manual Build
```bash
mkdir build
cd build
cmake ..
cmake --build . --config Release
```

## Usage

### 1. List GPUs and Current Settings
```bash
RadTune.exe -list
```
It also prints the **allowed range** for each tunable and the memory-timing
presets your card actually supports, so you don't have to guess values:
```
 [GFX]         Core min: 0 MHz     Core max offset: 0 MHz     Voltage offset: -50 mV
 [GFX range]   core=[-500 .. 1000] volt=[-200 .. 0]
 [VRAM]        Max Frequency: 2518 MHz    vram=[2518 .. 3000]
 [VRAM Timing] Preset: default   Supported: default, fast
 [Power]       Power Limit: +10%        power=[-30 .. 10]
```

### 2. Apply Manual Tuning
You can combine multiple parameters in a single command.
```bash
# Available parameters:
# gpu=       (Index of the GPU, default 0; repeat it to tune several GPUs - see below)
# core=      (Max GPU clock in MHz - an OFFSET on RX 9000 / RDNA4, absolute on RX 6000/7000)
# coremin=   (Min GPU Frequency in MHz - not available on RX 9000 / RDNA4)
# volt=      (GPU voltage in mV - an OFFSET on RDNA4 (negative = undervolt), absolute on RDNA2/3)
# vram=      (Max VRAM Frequency in MHz - absolute, not an offset)
# memtiming= (VRAM memory timing preset: default|fast|fast2|auto|level1|level2)
# power=     (Power Limit percentage, e.g. 15 for +15%)
# zerorpm=   (0 to disable, 1 to enable)
# fancurve=  (Fan curve: temperature C : fan speed %, comma separated, e.g. 30:15,50:32,62:49,74:66,83:100)
# fanmin=    (Minimum fan speed in RPM)        - only on cards that expose it
# fantarget= (Target fan speed in RPM)         - only on cards that expose it
# acoustic=  (Minimum acoustic limit in MHz)   - only on cards that expose it

# RX 9000 (RDNA4): core and volt are offsets from the card's stock values
RadTune.exe -set gpu=0 core=-100 volt=-50 vram=2600 memtiming=fast power=10 zerorpm=1
# RX 6000 / 7000 (RDNA2/3): core and volt are absolute values
RadTune.exe -set gpu=0 core=2500 coremin=2100 volt=1050 vram=2600 power=10
# Fan curve (temperature C : fan speed %)
RadTune.exe -set gpu=0 fancurve=30:20,50:35,62:50,74:70,83:100
```
`-list` labels each value for your card (`Core max offset` / `Core max`), so you
can see which kind of number it expects.
Only the parameters you pass are touched; everything else is left alone.
Run `-list` first: it shows the valid range for each parameter and which ones
your card supports at all. RX 9000 (RDNA4) cards, for example, have no minimum
core clock and expose fan control only as a 5-point curve:
```
 [GFX]         Core min: n/a       Core max offset: 0 MHz     Voltage offset: -50 mV
 [GFX range]   core=[-500 .. 1000] volt=[-200 .. 0]
 [Fan]         Zero RPM: ON
 [Fan curve]   fancurve=30:15,50:32,62:49,74:66,83:100   (C:%, 5 points, temp [25 .. 100] C, speed [15 .. 100] %)
```

Every value is **read back after it is written**. If the driver accepted a value
but applied a different one, RadTune says so (`requested -500 MHz, but the driver
applied -400 MHz`) instead of reporting success. A typo or an invalid value in
the command line makes RadTune refuse the whole command, so nothing is half-applied.

**More than one GPU.** `gpu=` opens a group and the tuning values after it belong to that card, so one command (and therefore one scheduled task) covers them all:
```bash
RadTune.exe -set gpu=0 volt=-50 power=10 gpu=1 volt=-30 fancurve=30:20,50:35,62:50,74:70,83:100
```
A GPU that is not there when the command runs (an eGPU left unplugged) is reported and skipped; the other cards and any display settings are still applied (exit code 1).

### 2a. Display Color
Color settings belong to a **display**, not to a GPU. List the displays first — the output shows each value as `key=value` with its valid range:
```bash
RadTune.exe -displays
#  [0] MyMonitor   2560x1440 @ 144 Hz
#      colortemp=6500 K      [4000 .. 10000] step 100
#      brightness=0          [-100 .. 100]
#      contrast=100          [0 .. 200]
#      saturation=100        [0 .. 200]
#      hue=0                 [-30 .. 30]
#      colordepth=8          supported: 6, 8, 10
#      pixelformat=rgb       supported: rgb, rgb-limited, ycbcr444, ycbcr422

# Warmer picture on display 0
RadTune.exe -set display=0 colortemp=5500

# Same values on every display
RadTune.exe -set display=all colortemp=6500 brightness=0 contrast=100 saturation=100 hue=0
```
With more than one display connected, `display=` is required — RadTune does not guess which screen you mean. As with every other setting, a value out of range or off the display's step is refused, and each write is read back.

**Color depth and pixel format** change the video signal itself:
```bash
# 10-bit color on display 1
RadTune.exe -set display=1 colordepth=10

# Pixel format: rgb | rgb-limited | ycbcr444 | ycbcr422 | ycbcr420
RadTune.exe -set display=1 pixelformat=ycbcr444
```
RadTune only writes a value the driver lists as supported for that display (the `supported:` column of `-displays`). Because a signal the cable or monitor can't carry can leave the screen black, a change made from a console asks you to **press Y within 15 seconds**; without it the previous setting is restored. Add `confirm=0` to skip the question in a script. A scheduled task has nobody to ask and applies the value directly — confirm it once by hand before scheduling it.

**Several displays, each with its own settings, in one command.** `display=` opens a group and the display keys after it belong to that display:
```bash
RadTune.exe -set display=0 colortemp=5500 display=1 colortemp=6500 brightness=5

# A display can also be named (as -displays prints it) - a name survives re-plugging, an index may not
RadTune.exe -set display=34M2C3500L colortemp=6500 display="My Other Monitor" brightness=5

# Together with GPU tuning - which is what makes one scheduled task restore everything
RadTune.exe -schedule logon -set volt=-50 fancurve=30:15,50:32,62:49,74:66,83:100 display=0 colortemp=5500 display=1 colortemp=6500

# Display groups are also accepted after a profile
RadTune.exe -load "C:\profile.xml" display=0 colortemp=5500
```
A display that is not connected when the command runs is reported and skipped; the GPU tuning and the other displays are still applied (exit code 1). Identical monitors share a name and all get the values — use indexes to tell them apart.

### 2b. Live Telemetry
Reads the *real* current values (the manual tuning above only exposes the
offset, not the resulting clock). No administrator rights needed.
```bash
RadTune.exe -monitor gpu=0
# gpuclock=227  vramclock=132  temp=53  hotspot=55  fan=961
# boardpower=22  voltage=715  usage=12  vramused=3316
```

### 3. Load Tuning Profile from XML
```bash
# Loads voltage, power limit, core min/max clock, VRAM frequency and fan curve from an exported AMD profile
RadTune.exe -load "C:\path\to\performance_profile.xml" [gpu=N]

# Same, but leave the fan curve alone (e.g. another program manages your fans)
RadTune.exe -load "C:\path\to\performance_profile.xml" fancurve=skip

# Profile on GPU 0, plain values on GPU 1 (the first gpu= is the card the profile goes to)
RadTune.exe -load "C:\path\to\performance_profile.xml" gpu=0 gpu=1 volt=-30 power=10
```
Adrenalin writes a fan curve into **every** export, even when you never enabled manual fan control, so `-load` applies it unless you pass `fancurve=skip`. Core clocks are applied when the profile has them (a `0` means "never set" and is skipped), and the VRAM frequency only when VRAM tuning is enabled in the profile. Any other setting in the profile is not applied; RadTune lists those feature IDs on an `[i] Not applied by -load` line.

### 3b. RadTune Profiles
Your own settings can be kept in a file too. A RadTune profile is a plain text file holding the arguments of a `-set` command, one per line (`#` starts a comment) - so it can hold several GPUs and several displays, which an Adrenalin export cannot.
```bash
# Write a command's settings to a file instead of applying them
RadTune.exe -saveprofile "C:\my.radtune" -set gpu=0 volt=-50 power=10 fancurve=30:15,50:32,62:49,74:66,83:100 display=34M2C3500L colortemp=6500

# Apply it - same checks and read-back as -set
RadTune.exe -load "C:\my.radtune"

# Apply it without its fan curve, or with something added on top
RadTune.exe -load "C:\my.radtune" fancurve=skip
RadTune.exe -load "C:\my.radtune" display=0 brightness=5

# Show what a profile asks for (RadTune or Adrenalin), without applying anything
RadTune.exe -readprofile "C:\my.radtune"
```
```
# my.radtune
gpu=0
volt=-50
power=10
fancurve=30:15,50:32,62:49,74:66,83:100

display=34M2C3500L
colortemp=6500
```
`-load` tells the two kinds of profile apart by their content, not by the file name. `-saveprofile` checks the arguments like `-set` does and refuses to write a file that could not be loaded. The file is yours to edit by hand.

### 4. Automatic Scheduling (Task Scheduler)
Register RadTune to re-apply your tuning automatically — no manual Task Scheduler clicking. The task is created with **highest privileges** (required by ADLX) for you.

```bash
# Re-apply manual settings (fan curve included) at every logon
RadTune.exe -schedule logon -set gpu=0 core=-100 volt=-50 fancurve=30:20,50:35,62:50,74:70,83:100

# Apply a profile at system startup
RadTune.exe -schedule startup -load "C:\path\to\profile.xml"

# Apply every day at 09:00
RadTune.exe -schedule daily=09:00 -set core=-100 power=10

# Inspect or remove the scheduled task
RadTune.exe -schedule status
RadTune.exe -schedule remove
```

> Run the `-schedule` command **once from an elevated (Administrator) console** — creating a task that runs with highest privileges requires admin rights. After that, the task fires automatically with no further prompts.

> The task runs **`RadTuneTask.exe`**, a tiny launcher that starts RadTune hidden, so no console window flashes at logon. Keep it in the same folder as `RadTune.exe` (it is in the release zip). Tasks created by older versions point at `RadTune.exe` directly — run `-schedule` again to get the windowless one.

### 4a. Watchdog: when the driver resets the tuning
A logon task applies the tuning once. But the AMD driver puts the tuning back to factory settings on its own — after a driver timeout or a crash, after a driver update, on some systems after a resume — and from then on the card runs stock until the next logon. The watchdog covers that:

```bash
# At logon: apply this, then stay in the notification area and re-apply the GPU part
# whenever the driver resets it - at most 3 times
RadTune.exe -schedule watchdog max=3 -set gpu=0 volt=-50 power=10 fancurve=30:20,50:35,62:50,74:70,83:100

# Options go before the command: max=N (re-applies allowed, default 3), interval=S (seconds between checks, default 30)
RadTune.exe -schedule watchdog max=5 interval=60 -load "C:\my.radtune"

# Try it: reset the tuning by hand and watch the watchdog put it back
RadTune.exe -reset
```

`-schedule watchdog` replaces the logon task (there is still only one RadTune task) and starts the watchdog right away. It is **`RadTuneWatch.exe`**, which has to sit next to `RadTune.exe`. What it does:

- **At start** it runs the whole command once, exactly like the logon task: GPU tuning, fan, displays.
- **Then** every `interval` seconds it asks whether a GPU the command tunes is back at **factory settings**. If one is, it looks again 10 seconds later and re-applies the **GPU tuning and fan** part of the command to that card. Display settings are applied at start only: the driver does not reset them.
- **It only reacts to factory settings.** If you change a value yourself in Adrenalin or in the GUI, the card is not at factory settings and the watchdog leaves it alone.
- **It stops after `max` re-applies** (two re-applies are at least a minute apart, and those of the last hour still count after a restart). A reset is often the driver reacting to a crash that the tuning itself caused; re-applying forever would just crash it again. After the limit the card stays at factory settings and a notification says so.
- **After a session that did not end cleanly** — a crash, a hard reset, a power cut, or the watchdog being killed — it **asks before applying anything** at the next logon. Answer *No* and nothing is applied until you choose **Restart** in its menu.

Its icon in the notification area (it may start in the hidden-icons overflow) has a menu: the current state, **Pause watching / Resume watching**, **Restart** (apply everything again and count from zero), **Open log** and **Quit**. The log is `%LOCALAPPDATA%\RadTune\watchdog.log`. `RadTune.exe -schedule remove` removes the task and stops the watchdog.

`RadTune.exe -reset [gpu=N]` puts the GPU tuning back to factory settings, like the reset in Adrenalin.

> The watchdog cannot tell *why* the driver reset the tuning. If your undervolt or overclock is not stable, the right fix is a milder value — the limit is there so that an unstable tuning ends at factory settings instead of in a crash loop.

### 5. GUI (RadTuneGUI.exe)
Prefer not to type commands? `RadTuneGUI.exe` is a small native frontend for the CLI. It builds the same `-set` / `-schedule` commands from a form and runs `RadTune.exe` for you, showing the output.

- Keep `RadTuneGUI.exe` **next to** `RadTune.exe`, `RadTuneTask.exe` and `RadTuneWatch.exe` (all four land in `build/Release/` and in the release zip); the GUI looks for the CLI in its own folder.
- It requests administrator rights on launch, so the tuning it triggers has the privileges ADLX needs.
- Six tabs: **Tuning** (clocks, voltage, VRAM, power), **Fan** (Zero RPM and the fan curve — plus min/target speed and acoustic limit on cards that have them), **Display** (per-monitor color sliders, color depth and pixel format), **Profile**, **Schedule** and **Live**.
- The red button under Tuning and Fan applies **the tab you are looking at** and says so: **Apply tuning** on Tuning, **Apply fan** on Fan. Values on the other tab are not sent.
- The **Display** tab has its own **Apply to display**, which sends only what you changed. After a color depth or pixel format change it asks whether to keep it and goes back to the previous setting if you don't answer within 15 seconds.
- The **Schedule** tab is the one place for the logon/startup/daily task. Tick what it should re-apply: **GPU tuning** (the values on the Tuning tab), **Fan** (the values on the Fan tab) and any **display** — each ticked display gets back what it is set to when you press **Create schedule**, so different monitors keep different settings. Tuning and fan are separate boxes, so the task can restore only one of them (e.g. just the fan curve, or everything but the fans when another program drives them). With more than one GPU there is a row per card with its own Tuning and Fan boxes: the one selected on the Tuning tab is scheduled with the values in the form, the others with what they are set to at that moment (so tune each card, then create the schedule once). There is one task; creating it again replaces it. **Show status** / **Remove schedule** manage it.
- Tick **Watchdog** on the Schedule tab to schedule the [watchdog](#4a-watchdog-when-the-driver-resets-the-tuning) instead of a one-shot task, and say how many times it may re-apply. It always starts at logon, so the trigger is greyed out; it needs GPU tuning or Fan ticked, since that is what it puts back.
- It **reads the card at startup** — the form shows the GPU's real values without pressing anything. **Read from GPU** re-reads on demand.
- Fields your card doesn't support are **disabled** (e.g. Core min on RX 9000). The **GPU dropdown** lists your actual cards; the **VRAM mem timing** dropdown lists only the presets *your* card supports.
- The fan curve is five points (temperature °C → fan speed %). Fill all ten boxes to change it, or clear them all to leave it as it is.
- The **Profile** tab saves and loads files. **Save profile...** writes a RadTune profile with what you tick — **GPU tuning**, **Fan** (the values on those two tabs) and any **display** (what it is set to right now) — exactly like the Schedule tab's list. **Load profile...** opens a RadTune profile or an Adrenalin `.xml` export and puts its GPU values **into the Tuning and Fan tabs**, then asks whether to apply the profile now. **Yes** applies everything in the file at once — tuning, fan, displays, other GPUs; **No** applies nothing and leaves the values in the two tabs, to check or change and apply from there. A color depth or pixel format change made by a profile gets the same keep-or-revert countdown as on the Display tab. Tick **Leave the fan curve as it is** to load everything but the fan curve (the CLI's `fancurve=skip`) — Adrenalin writes a curve into every export, wanted or not.
- A schedule created from the GUI holds a **copy of the values**, not a link to a profile file: after loading another profile, press **Create schedule** again. (From the command line, `-schedule logon -load "C:\my.radtune"` makes a task that re-reads the file every time.)
- The **Live** tab shows telemetry refreshed once a second (streamed from a single `RadTune -monitor watch=1000` process, started when you open the tab and stopped when you leave it).
- Results appear in a **dialog**, with an error icon when something was rejected.
- The form **remembers your last settings** between runs (stored under `HKCU\Software\RadTune`).

The GUI is a thin wrapper — the CLI remains the engine and is fully usable on its own.

The CLI also exposes machine-readable queries used by the GUI (these omit the
banner when the output is not a terminal):
```bash
RadTune.exe -gpus                          # gpu0=AMD Radeon RX 9070 XT
RadTune.exe -get [gpu=N]                   # current tuning (core=, volt=, memtimingsupported=, ...)
RadTune.exe -getdisplay [display=N|all]    # display0=NAME list, then display=N and its values, ranges and supported signal modes
RadTune.exe -monitor [gpu=N]               # one telemetry sample
RadTune.exe -monitor [gpu=N] watch=1000    # stream a sample every second
```

## Exit Codes

RadTune returns **0 only when the requested work actually succeeded**, so
scheduled tasks and scripts can detect failures:

| Code | Meaning |
|------|---------|
| `0`  | Success (or nothing to do) |
| `1`  | A setting failed or was rejected, bad argument, GPU index out of range, unreadable profile, unknown verb, or ADLX initialization failure |

If a `-set` reports `[!] N setting(s) failed`, the value was outside the range
your card accepts — check `RadTune.exe -list`.

## Why RadTune? (Solving Adrenalin Resets)

One common issue with the official AMD Adrenalin software is that tuning settings (overclocking/undervolting) often reset after a reboot, system crash, or even a simple driver timeout. 

**RadTune** provides a reliable way to force your preferred settings:
- **Persistence**: By using a CLI tool, you can ensure your settings are applied exactly as defined, without relying on the Adrenalin UI state.
- **Automation**: The built-in `-schedule` verb (see [Automatic Scheduling](#4-automatic-scheduling-task-scheduler)) wires RadTune into **Windows Task Scheduler** for you — at logon, at startup, or on a daily timer.

### Automating with Task Scheduler
The recommended way is the one-line `-schedule` command documented above — it creates the task with highest privileges automatically. If you prefer to configure it by hand:

1. Open **Task Scheduler** and click **Create Basic Task**.
2. **Trigger**: Select "When I log on".
3. **Action**: Select "Start a program".
4. **Program/script**: Path to `RadTuneTask.exe` (runs RadTune without a console window; `RadTune.exe` works too but flashes one).
5. **Add arguments**: `-set gpu=0 core=-100 volt=-50 ...` (or `-load "your_profile.xml"`).
6. **Finish**: In the task properties, ensure **"Run with highest privileges"** is checked (required for ADLX tuning).

---

## Project Structure

- `src/`: Source code (`.cpp`) and headers (`.h`).
- `adlx_sdk/`: The AMD ADLX SDK files.
- `CMakeLists.txt`: Build configuration.
- `build.bat`: Windows one-click build script.
- `.gitignore`: Excludes build artifacts and local settings.
- `LICENSE`: MIT License (RadTune's own code).

## License

RadTune is released under the [MIT License](LICENSE).

That license does not cover AMD's code: the ADLX SDK in `adlx_sdk/` (a git submodule) and the three files taken from its samples - `src/ADLXHelper.h`, `src/ADLXHelper.cpp` and `src/WinAPIs.cpp` - are copyright Advanced Micro Devices, Inc. and stay under the ADLX SDK License Agreement that ships with the SDK.
