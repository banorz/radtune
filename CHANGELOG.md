# Changelog

All notable changes to RadTune are documented here.
This project adheres to [Semantic Versioning](https://semver.org/).

## [1.7.0] - 2026-12-24

A watchdog that puts the tuning back when the AMD driver resets it, a command
to reset the tuning to factory settings, and an MIT license.

### Added
- **Watchdog.** `-schedule watchdog [max=N] [interval=seconds] <-set ...|-load ...>`
  schedules `RadTuneWatch.exe` at logon instead of a one-shot apply. It runs
  the command once, then stays in the notification area and re-applies the GPU
  tuning and fan part when the AMD driver has put the card back to factory
  settings (a driver timeout, a driver update, a resume). It reacts only to
  factory settings, so values changed by hand are left alone; it re-applies at
  most `max` times (default 3; re-applies of the last hour still count after a
  restart) and then leaves the card at factory settings; and after a session
  that did not end cleanly it asks before applying anything. Its icon's menu
  has Pause/Resume, Restart, Open log and Quit. It starts as soon as the
  schedule is created; `-schedule remove` stops it.
- **`-reset [gpu=N]`** puts the GPU tuning back to factory settings.
- **`onreset=check|apply`** after `-set` / `-load` (what the watchdog uses):
  `check` prints `gpuN.factory=1|0|unknown` for every GPU the command tunes and
  applies nothing; `apply` applies the GPU groups only to cards that are at
  factory settings. Display settings are left out in both.
- **GUI: Watchdog on the Schedule tab** - a box that schedules the watchdog
  instead of the one-shot task, with the number of re-applies allowed.

- **MIT License** (`LICENSE`) for RadTune's own code, and a use-at-your-own-risk
  notice at the top of the README. AMD's ADLX SDK and the files taken from its
  samples stay under AMD's license.

### Changed
- The release is now four executables: `RadTuneWatch.exe` joins `RadTune.exe`,
  `RadTuneGUI.exe` and `RadTuneTask.exe`. Keep them in one folder.
- Creating or removing a schedule stops a running watchdog, since it holds the
  command of the task that was just replaced.

## [1.6.0] - 2026-12-21

Display settings, several GPUs and displays in one command, RadTune's own
profile files, and a GUI reorganised around Display, Profile and Schedule tabs.

### Added
- **Display color settings** (#1). `-set display=N|all` with `colortemp=` (K),
  `brightness=`, `contrast=`, `saturation=` and `hue=` sets Adrenalin's "Custom
  Color" values per display; `-displays` lists the displays with their current
  values and ranges. With more than one display connected `display=` is
  required. Values are checked against the display's range and step and read
  back after writing, like every other setting. Display keys can be combined
  with GPU tuning in one `-set`, so `-schedule` restores them too.
- **Color depth and pixel format** (#1): `-set display=N colordepth=6|8|10|12|14|16`
  and `pixelformat=rgb|rgb-limited|ycbcr444|ycbcr422|ycbcr420`. Only values the
  driver lists for that display are written. Run from a console, a change asks
  for **Y within 15 seconds** and restores the previous setting otherwise, in
  case the screen went black; `confirm=0` skips the question.
- **Several displays in one command.** `display=` opens a group, so
  `-set display=0 colortemp=5500 display=1 colortemp=6500` gives each monitor
  its own settings - and one scheduled task can restore all of them together
  with the GPU tuning. A display can be named instead of numbered
  (`display=34M2C3500L`). Display groups are also accepted after `-load`. A
  display that is not connected is skipped; everything else is still applied.
- **GUI: Display tab** - per-monitor sliders, color depth and pixel format, with
  a keep-or-revert countdown after a signal change.
- `-getdisplay [display=N|all]`: machine-readable display values for the GUI.
- **RadTune profiles.** `-saveprofile <file> -set ...` writes a command's
  settings to a text file - the arguments of `-set`, one per line, `#` for
  comments - and `-load <file>` applies it, with the same checks as `-set`. One
  file can hold several GPUs and displays. `-load` tells a RadTune profile from
  an Adrenalin XML by its content. `-readprofile <file>` prints what a profile
  of either kind asks for without applying anything.
- **GUI: Profile tab.** **Save profile...** writes what you tick (GPU tuning,
  fan, each display) to a RadTune profile. **Load profile...** opens a RadTune
  profile or an Adrenalin XML and puts its GPU values into the Tuning and Fan
  tabs and asks whether to apply the whole profile now (GPU, fan, displays,
  other GPUs) or leave the values in the tabs to be checked first. Signal
  changes get the keep-or-revert countdown. **Leave the fan curve as it is** is the CLI's
  `fancurve=skip`, which the GUI could not pass until now.
- **Several GPUs in one command.** `gpu=` opens a group, so
  `-set gpu=0 volt=-50 gpu=1 volt=-30` tunes each card with its own values and
  one scheduled task covers them all. After `-load`, the first `gpu=` is the
  card the profile goes to and later `gpu=N` groups carry plain values for the
  other cards. The GUI's Schedule tab lists every GPU. Not yet run on a
  machine with two AMD GPUs.

### Changed
- **GUI: scheduling moved to its own Schedule tab.** It lists what the task
  re-applies - GPU tuning, fan, and each display, each with its own box -
  instead of living under the Tuning and Fan tabs.
  Tuning and fan can be scheduled separately (only the fan curve, or
  everything but the fans).
- **GUI: Apply covers the tab on screen.** The button under Tuning and Fan is
  now **Apply tuning** / **Apply fan** and sends only that tab's values; it
  used to send both tabs, including a value typed on the other one and
  forgotten there.
- **GUI: the Source selector on the Tuning tab is gone.** Profiles are loaded
  from the Profile tab into the form, so Apply and **Create schedule**
  always work from the values on screen. A schedule created from the GUI
  therefore holds a copy of the values instead of a `-load <file>` command;
  existing tasks are not touched, and the CLI can still schedule `-load`.
- A `gpu=` index that is not present is now reported and skipped instead of
  stopping the whole command, so display settings (and other GPUs) in the same
  command are still applied. The exit code is still 1.

## [1.5.0] - 2026-12-21

`-load` now applies the core clocks and VRAM frequency of an Adrenalin profile.

### Added
- **`-load` applies the core clocks and VRAM frequency of the profile** (follow-up
  to #13). Core min / max come from FEATURE 26, VRAM max from FEATURE 5, and go
  through the same range checks and read-back as `-set`. A clock of `0` means
  "never set" and is skipped; the VRAM frequency is applied only when VRAM tuning
  is enabled in the profile, otherwise `-load` says it was left alone. **An
  existing `-load` schedule will now set these too.**
- Not yet covered: the core *offset* of RX 9000 (RDNA4) profiles - no export
  with a non-zero offset has been checked, so nothing is applied for it.

## [1.4.1] - 2026-12-04

`-load` now applies the fan curve stored in an Adrenalin profile.

### Fixed
- **`-load` now applies the profile's fan curve** (#13). Adrenalin stores it as
  FEATURE 22 (temperature/speed pairs); it used to be dropped silently. It goes
  through the same checks and read-back as `-set fancurve=`. Adrenalin writes a
  curve into every export, so **an existing `-load` schedule will now set the fan
  curve too** — add `fancurve=skip` to keep the old behaviour.
- `-load` with a malformed profile (non-numeric `ID`/`Value`) reports a parse
  error instead of crashing; an invalid `gpu=` or unknown option is rejected
  before anything is applied.

### Added
- `-load` prints the profile feature IDs it does **not** apply, so a profile is
  never assumed to have taken effect in full.

### Changed
- Built against ADLX SDK 1.5 (was 1.4).

## [1.4.0] - 2026-10-07

Fan control, a scheduled task that no longer flashes a console window, and
read-back of every setting so a value the driver quietly changed is reported.

### Added
- **Fan control.** `fancurve=` sets the fan curve as `temperature:speed` points
  (°C : %), e.g. `fancurve=30:15,50:32,62:49,74:66,83:100`; `fanmin=` (RPM),
  `fantarget=` (RPM) and `acoustic=` (MHz) cover cards that expose them. Each
  feature is checked against the card's own support flag and range, and `-list`
  shows what is available — RDNA4 (RX 9000) offers only the 5-point curve and
  Zero RPM. Requested in #1.
- **GUI "Fan" tab** with Zero RPM, a 5-point curve editor and the per-card
  settings above. Apply and the schedule controls now sit in a bar shared by the
  Tuning and Fan tabs and always carry both, so a scheduled task restores the fan
  curve too.
- **`RadTuneTask.exe`**, a windowless launcher that scheduled tasks now run, so no
  console window flashes at logon/startup (#5). It runs RadTune hidden and passes
  its exit code back to Task Scheduler. Re-run `-schedule` to upgrade an existing
  task.

### Changed
- **Every write is read back.** If the driver accepts a value but applies another
  one, RadTune reports `requested X, but the driver applied Y` and exits 1 instead
  of claiming success. Seen on an RX 9060 XT, where a −500 MHz core offset — within
  the range the card advertises — is applied as −400 (#11).
- **`-set` validates its arguments before touching the GPU.** An unknown argument
  (a typo was silently ignored) or a non-numeric value (which used to crash the
  run) now prints an error and nothing is applied.
- The GUI window is sized from its layout (`AdjustWindowRect`) and is shorter than
  before despite the new tab.
- **Core max and voltage are labelled for what they are on each card.** Since
  RDNA4 they are offsets from the base values; on RDNA2/3 they are absolute MHz /
  mV. 1.3.0 labelled them "offset" everywhere; the label is now chosen from the
  card's own range (an offset range contains 0), in `-list`, in `-set` messages
  and in the GUI. `-get` reports it as `coremode=` / `voltmode=`.

### Fixed
- **Core min on cards without a minimum clock** (RX 9060 XT / 9070 XT, #10).
  `-list` shows `n/a`, `-get` omits it, the GUI disables the field, and
  `-set coremin=` explains that the card has no minimum core clock instead of
  failing with a raw driver error.
- **Non-ASCII text in the GUI.** Sources are now compiled as UTF-8 (`/utf-8`);
  the fan curve's "°C" label rendered as "Â°C".

## [1.3.0] - 2026-09-04

Tuning correctness & visibility release. RadTune gains VRAM memory timing
control and live telemetry, stops silently swallowing failures, and shows the
valid range for every tunable so values no longer have to be guessed.

### Added
- **VRAM memory timing control (`memtiming=`)** — set Adrenalin's "Memory Timing
  Control" preset (`default` / `fast` / `fast2` / `auto` / `level1` / `level2`)
  via `-set`, read it back with `-get` and `-list`, and pick it from the GUI's
  "VRAM mem timing" dropdown. Gated per-GPU by ADLX `IsSupportedMemoryTiming`.
- **`-monitor` verb** — live GPU telemetry (real clock, VRAM clock, temperature,
  hotspot, fan RPM, power, voltage, usage, VRAM used) via ADLX
  `GetCurrentGPUMetrics`, as machine-readable `key=value` lines. Only metrics the
  driver reports are emitted. This is where the *real* boost clock comes from,
  since the manual-tuning interface exposes only the offset, not the base clock.
- **GUI "Live" tab** — a second tab next to "Tuning" showing the card's telemetry,
  refreshed once a second. It streams from a single long-running
  `-monitor watch=1000` process: ADLX init costs ~600 ms, so re-launching per
  sample would have made "live" permanently half a second stale.
- **`-gpus` verb** — machine-readable device list (`gpu0=NAME`), used by the GUI's
  new GPU dropdown.
- **`-monitor watch=<ms>`** — streaming mode. ADLX is initialised once and a
  sample is printed every `<ms>`, each terminated by a blank line.

- **`-list` shows the allowed range for each tunable** (`core`, `volt`, `vram`,
  `power`), read from ADLX. The core max is an offset, so its span was not
  guessable — on an RX 9070 XT it reads `core=[-500 .. 1000]`,
  `volt=[-200 .. 0]`, `vram=[2518 .. 3000]`, `power=[-30 .. 10]`.

### Changed
- **Meaningful exit codes.** RadTune now exits non-zero when the requested work
  did not succeed: a failed or rejected setting, an out-of-range GPU index, an
  unreadable profile, a bad argument, or an unknown verb. Previously every run
  returned 0 — a scheduled task could report success while applying nothing.
- **Out-of-range values are rejected instead of silently ignored.** ADLX accepts
  an impossible value (e.g. `core=99999`), returns `ADLX_OK` and changes nothing,
  so RadTune used to report it as applied. Each value is now validated against
  the card's advertised range first: `[!] Core max offset 99999 MHz is out of
  range [-500 .. 1000] for this GPU.` and a non-zero exit.
- **Honest apply summary.** The final line reports what actually happened
  ("applied N", "N failed", or "nothing to apply") instead of unconditionally
  printing "Successfully applied!" even when every setting had been rejected.
- **Every `Set*` result is checked.** Core max/min, VRAM frequency and Zero RPM
  previously ignored the ADLX return value and were reported as successful even
  when the driver rejected them.
- **`-list` reports supported memory-timing presets per GPU** (via ADLX
  `GetSupportedMemoryTimingDescriptionList`), and `-set` now rejects a preset the
  card doesn't expose with a clear "Supported: …" message instead of a raw ADLX
  error. The `memtiming=` names are ADLX enum values (a superset); a given card
  exposes only a subset (e.g. Adrenalin's Standard/Accelerated).
- **Clearer `-list` / GUI labels**: the GPU max clock is an offset, now shown as
  "Core max offset" (CLI) and "Core max offset (MHz)" (GUI); voltage is likewise
  labelled "Voltage offset".
- **The GUI's memory-timing dropdown now lists only what the card supports.** It
  was hardcoded with all six ADLX enum values, so it offered presets the GPU would
  refuse — the same superset mistake the CLI already guards against. `-get` now
  reports `memtimingsupported=` and the dropdown is built from it (an RX 9070 XT
  shows just `default` and `fast`).
- **GPU picker instead of a numeric index**, populated from `-gpus`.
- **The GUI reads the card at startup.** If a GPU is found the form is filled
  without pressing anything; "Read from GPU" stays for a manual re-read.
- **Results are reported in a dialog, not a side panel.** The Output box is gone
  (the window is ~150 px shorter); each operation shows a message box using the
  CLI's exit code to pick an error or success icon. Reads stay silent unless they
  fail — the values are visible in the fields.
- **The ASCII banner is only printed to a terminal.** Piped output feeds the GUI,
  scripts and the machine-readable verbs, where it was noise (and it used to end
  up inside the GUI's dialogs).

### Fixed
- **`-schedule` no longer blames elevation for every failure.** `schtasks`
  returns a generic code 1 for very different causes, and the message
  unconditionally told users to run as Administrator — which sent them chasing
  an elevated console while the real cause (a malformed task XML) was printed
  right above. The message now points at the schtasks error and only mentions
  elevation when the process actually lacks it.
- **Negative core/voltage offsets are now applied.** Tuning params moved from
  magic sentinels to `std::optional`, so a valid `core=-500` (RDNA4 offset) is no
  longer indistinguishable from "unset" and silently dropped.
- **Access violation on exit.** ADLX interfaces are now released before
  `g_ADLX.Terminate()`; releasing them afterwards dereferenced freed vtables and
  crashed the process on teardown (non-zero exit code, harmless but ugly for
  scripts and the scheduler).

## [1.2.0] - 2026-07-01

Automation & GUI release. RadTune can now schedule itself and ships an optional
native GUI. The CLI remains the engine — the GUI is just a frontend that runs it.

### Added
- **`-schedule` verb** — register a Windows Task Scheduler task (`logon` /
  `startup` / `daily=HH:MM`) that re-applies your tuning automatically, created
  with highest privileges. Manage it with `-schedule status` / `-schedule remove`.
- **`-get` verb** — print the GPU's current tuning as machine-readable
  `key=value` lines.
- **RadTuneGUI.exe** — a native Win32 frontend for the CLI:
  - Build and apply `-set` / `-load` tunings from a form.
  - **Read from GPU** to prefill the fields with the card's current values.
  - Create, inspect, and remove the scheduled task.
  - Remembers your settings between runs (`HKCU\Software\RadTune`).
  - Runs the CLI on a worker thread, so the window never freezes.
  - Modern look (header, group boxes, app icon); runs elevated so tuning has
    the rights ADLX requires.
- **`.agent/` documentation** so any coding agent can get oriented on the project.

### Fixed
- **"Read from GPU" returned nothing under the GUI** — `-get` no longer gates on
  `IsSupportedManual*Tuning` (which can report false on GPUs where tuning still
  works), and it flushes stdout so output isn't lost when piped.
- **"Show status" did nothing under the GUI** — scheduler commands now capture
  `schtasks` output through inherited handles instead of `std::system`.
- **Unreadable buttons** — the GUI's buttons are owner-drawn with explicit
  colours, so labels stay legible regardless of the Windows 11 theme / dark mode.

## [1.0.0] - 2025-12-23

Initial release: ADLX-based CLI for AMD GPU tuning (`-list`, `-set`, `-load`).

[1.2.0]: https://github.com/banorz/radtune/compare/v1.0.0...v1.2.0
[1.0.0]: https://github.com/banorz/radtune/releases/tag/v1.0.0
