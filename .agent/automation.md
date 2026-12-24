# Automation & persistence (the domain)

This is the least-obvious dimension of the project and its active line of work: not *how* to tune the GPU, but how to make tuning **stick**.

## The problem RadTune exists to solve

AMD Adrenalin frequently loses manual tuning after a reboot, a system crash, or a **driver timeout (TDR)**. RadTune re-applies settings deterministically from the CLI, independent of the Adrenalin UI state. Persistence is the product; the ADLX tuning is just the mechanism.

Key insight for prioritisation: a *logon/startup* task only fixes the **reboot** case. The **mid-session driver TDR** — settings vanish while you're gaming, hours after login — is NOT covered by a one-shot scheduled task. That case is what the watchdog covers (below).

## The `-schedule` verb — [Scheduler.cpp](../src/Scheduler.cpp)

Registers a Windows Task Scheduler task named `RadTune` that re-runs a chosen apply command automatically.

```bash
RadTune -schedule logon      -set gpu=0 core=2500 volt=1050
RadTune -schedule startup    -load "C:\profile.xml"
RadTune -schedule logon      -load "C:\my.radtune"     # a RadTune profile: the task re-reads the file every time it fires
RadTune -schedule daily=09:00 -set core=2500 power=15
RadTune -schedule logon      -set volt=-50 display=AQ16TH colortemp=5500 display=1 colortemp=6500   # GPU + per-display settings in ONE task
RadTune -schedule logon      -set gpu=0 volt=-50 gpu=1 volt=-30   # several GPUs in ONE task
RadTune -schedule watchdog max=3 interval=30 -set gpu=0 volt=-50   # logon + watchdog (options BEFORE the command)
RadTune -schedule status     # schtasks /query
RadTune -schedule remove     # schtasks /delete, then stops a running watchdog
```

How it works:

1. Handled in `HandleScheduleVerb()` ([main.cpp:26](../src/main.cpp:26)) **before ADLX init** — no GPU needed to register a task.
2. `Scheduler::Install()` builds a **Task Scheduler XML** (trigger + `Principal RunLevel=HighestAvailable` + the exe path from `GetModuleFileNameA` + the re-serialized payload args), writes it to `%TEMP%\radtune_task.xml`, then runs `schtasks /create /tn "RadTune" /xml <file> /f`.
3. Payload must start with `-set` or `-load`; args containing spaces are re-quoted so they survive as one token when the task fires.

**Design choice — XML import over inline `schtasks` args**: passing the command inline forces fragile double-quoting for paths like `C:\Program Files\...`. Generating the XML sidesteps the quoting entirely and gives clean control over `RunLevel=HighestAvailable` (the "Run with highest privileges" checkbox the README used to require by hand).

**Gotcha**: creating a highest-privileges task needs an **elevated** console. On `Access Denied`, `Install()` returns an error telling the user to run as Administrator. Once created, the task fires with no further prompts.

Supported triggers today: `logon`, `startup` (BootTrigger), `daily=HH:MM`, and `watchdog` (a logon trigger whose action is `RadTuneWatch.exe`). Only static triggers — dynamic ones (game launch, temperature) were explicitly out of scope for this iteration.

## The watchdog — [src/Watchdog.cpp](../src/Watchdog.cpp)

`RadTuneWatch.exe [max=N] [interval=S] -set ...|-load ...` — the command is kept in the task's arguments, like every other schedule; there is no separate config file. From the first `-` on, the command line is handed to `RadTune.exe` verbatim.

What it does, in order:

1. **Start**: runs the command once (`JOB_START`) — everything, displays included. Retries up to 6 times, 10 s apart, while the output says `ADLX Initialization failed` (driver not up yet at logon).
2. **Verify** (`JOB_VERIFY`): `<command> onreset=check`. If a GPU reads as factory *right after applying*, the scheduled values equal the defaults (or the apply failed) and a reset could never be told apart → `g_factoryHome`, no watching.
3. **Poll** (`TIMER_POLL`, every `interval` s, default 30): `<command> onreset=check` (~110 ms per run on the dev machine). `gpuN.factory=1` → state `ST_PENDING`, look again after `CONFIRM_DELAY_S` (10 s).
4. **Re-apply** (`JOB_REAPPLY`): `<command> onreset=apply` — RadTune.exe checks once more and applies the GPU groups only to cards at factory. Counted against `max`; at least `COOLDOWN_S` (60 s) between two. When a reset shows up and the count is used up → `ST_PAUSED` + a warning balloon; the card stays at factory.

Safety rules, and where they live:

- **Reset signature = factory settings**, as ADLX reports it (`IsAtFactory`), not "differs from the desired values": a value changed by hand in Adrenalin or the GUI is never fought. Consequence: a *partial* reset (some values back to default, not all) is not detected.
- **Limit across restarts**: every counted re-apply is a timestamp in `HKCU\Software\RadTune\watchhistory`; at start those younger than `CARRY_WINDOW_S` (1 h) are already "used". **Restart** and **Resume** in the menu clear the count — they are the user saying "go on".
- **Unclean end → ask first**: `watchrunning` is `1` while it runs and `0` after Quit / `-quit` / `WM_ENDSESSION`. Found `1` at start = the session crashed, lost power, or the process was killed → a Yes/No box (default No) before anything is applied; *No* = paused. This is what breaks the crash → logon → apply → crash loop. The window is a real hidden top-level window because a message-only window gets no `WM_ENDSESSION`.
- **Displays are never re-applied** by `onreset=`: the driver does not reset them and a signal change with nobody to confirm can blank a screen.
- **Single instance** per session (mutex `Local\RadTuneWatch`); a second start waits up to 5 s for an ending one, then exits quietly.

Control surface: tray menu (status line, last event, Pause/Resume, Restart, Open log, Quit — the IDs are `IDM_PAUSE=100 … IDM_QUIT=103`, posted as `WM_COMMAND` to window class `RadTuneWatchWnd`, handy for tests), `RadTuneWatch.exe -quit` (posts `WM_CLOSE`, waits for the process; what `Scheduler` calls), log in `%LOCALAPPDATA%\RadTune\watchdog.log` (rotated to `.old` at 256 KB).

Testing it without crashing a driver: start it by hand with `interval=5`, then `RadTune -reset` and read the log. An elevated watchdog (the scheduled one) ignores `-quit` and menu messages from a non-elevated process (UIPI).

Known limits: the real driver-crash reset was simulated with `ResetToFactory`, not reproduced; only an RX 9070 XT was tried; every poll is a process start that initialises ADLX, which on a laptop with switchable graphics may keep the discrete GPU awake (raise `interval=`).

## Roadmap

The agreed direction — **the CLI stays the engine; everything else is a frontend that shells out to `RadTune.exe`.** Do not fuse ADLX logic into the GUI or watchdog.

1. **`-schedule` CLI verb** — done (this file).
2. **GUI** — done: `RadTuneGUI.exe`, a native Win32 frontend (see [architecture.md](architecture.md#gui--guiradtuneguicpp)). Builds `-set` / `-get` commands and drives `-schedule`, shelling out to `RadTune.exe`. Its schedules are always `-set` with a copy of the values (profiles are loaded into the form first - Profile tab), never `-load <file>`. Chose plain Win32 over Dear ImGui (zero extra dependencies, builds with the stock toolchain). It can read current values back (`-get`) and remembers the form in the registry (`HKCU\Software\RadTune`). The desired state can now be exported: the Profile tab / `-saveprofile` write a RadTune profile (`-set` arguments, one per line) and `-readprofile` prints one back - a watchdog can consume that instead of a new `radtune.json` (the registry store is GUI-local).
3. **Anti-reset watchdog** — done: `RadTuneWatch.exe`, see above. Chosen over the first sketch: the command lives in the task (no `radtune.json`), and the reset signature is ADLX's own `IsAtFactory`. Not done: reacting instantly through ADLX tuning-changed events (`IADLXGPUTuningChangedListener`) or the `amdkmdag` TDR entry in the System event log instead of the poll tick, and telling a Windows crash from a killed process with the event log (ID 6008 / Kernel-Power 41) instead of the `watchrunning` flag.
