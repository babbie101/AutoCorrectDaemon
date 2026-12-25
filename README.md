# AutoCorrectDaemon

A small C++20 spelling-correction engine and Windows system-tray autocorrect daemon. The engine uses a SymSpell delete index, QWERTY-weighted edit costs, word frequencies, and bigram context. The CLI also includes a typo benchmark and an interactive correction mode.

## Build and run

Install MinGW-w64 with `g++` on `PATH`, then run these commands from the project folder:

```powershell
.\build.bat release
.\build\autocorrect_cli.exe
.\build\autocorrect_daemon.exe
```

The CLI runs its benchmark and guard checks on startup, then accepts words or phrases. Use `/reset` to clear context and `/quit` to exit. The daemon adds a tray menu for pause/resume, status, and dictionary reload; `Ctrl+Alt+P` toggles correction. Keep the `data` folder with the executables. `data\ignore.txt` is optional and accepts one word per line.

## Current benchmark

Release build with MinGW-w64 GCC 16.1.0 on Windows; three runs on the same machine, whose hardware details were not recorded:

| Measure | Result |
| --- | --- |
| Loaded vocabulary / bigrams | 82,834 words / 242,342 bigrams |
| Single-word typo accuracy | 304 / 376 (80.9%) |
| Startup and index build | 1.07–1.14 s |
| Average lookup | 170.5–176.0 μs per word |
| Context and guard checks | 14 / 18 pass |

The benchmark numbers are local measurements, not performance guarantees. The four current guard misses include `thne`, `gogin`, `odng`, and `raelty`; the context-specific `coming form` case passes when supplied with context.

## Roadmap

- **Completed:** Project setup, C++20 build script, spelling engine and CLI, Windows tray shell, global keyboard hook, live autocorrection, pause/resume controls, and status display.
- **In progress:** Improve correction accuracy and harden behavior for real-world typing.
- **Planned:** Personal correction learning and undo handling, more edge-case testing and optimization, and optional launch at Windows sign-in.

## Privacy and scope

The daemon installs a global Windows keyboard hook, buffers ASCII words locally, and can replace them as they are typed. It makes no network requests; recent corrections are kept in memory for the current run, not written to a log. Pause it before entering sensitive text. The current implementation is English-focused and does not include the planned persistent learning profile or automatic startup setup.

The frequency dictionaries are based on [Wolf Garbe's SymSpell data](https://github.com/wolfgarbe/SymSpell); the corresponding upstream license is in `data/LICENSE-SymSpell.txt`. No license has been specified for the AutoCorrectDaemon source code.
