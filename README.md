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

Release build with MinGW-w64 GCC 16.1.0 on Windows; three runs on the same machine (hardware details not recorded):

| Measure | Result |
| --- | --- |
| Loaded vocabulary / bigrams | 82,834 words / 242,342 bigrams |
| Single-word typo accuracy | 304 / 376 (80.9%) |
| Startup and index build | 0.91–1.02 s |
| Average lookup | 156.2–160.1 μs per word |
| Context and guard checks | 14 / 18 pass |

The benchmark numbers are local measurements, not performance guarantees. The four current guard misses include `thne`, `gogin`, `odng`, and `raelty`; the context-specific `coming form` case passes when supplied with context.

## Roadmap

- **Implemented:** C++20 spelling engine and benchmark CLI; Windows tray daemon and global keyboard hook; live correction, pause/resume hotkey, status, profile reload; local profile persistence with deferred word learning, personal bigram/trigram boosts, and Backspace undo/suppression.
- **Current work:** Validate the learning and undo flow in everyday apps, improve correction accuracy, and harden keyboard and focus edge cases. The current guard checks pass 14 of 18 cases.
- **Remaining:** Add focused automated tests for profile save/load and undo; stress-test different keyboard layouts, punctuation, fast typing, shortcuts, and elevated windows; measure idle CPU and memory; consider optional sign-in startup and a simple distribution package.

**End goal:** A dependable, lightweight Windows autocorrect utility that fixes common spelling and context mistakes across everyday apps, learns personal vocabulary locally, makes corrections easy to undo, and is always easy to pause or exit—with real-world tests showing it does not disrupt normal typing.

## Privacy and scope

The daemon installs a global Windows keyboard hook, buffers ASCII words locally, and can replace them as they are typed. It makes no network requests and does not keep a raw keystroke log. Its local `data\user_profile.bin` stores learned words and context counts plus corrections rejected with Backspace; this can reveal personal vocabulary, so keep the file private. The profile is saved periodically and on exit and is excluded from Git. Pause autocorrect before entering sensitive text. The current implementation is English-focused; automatic startup setup is not included.

The frequency dictionaries are based on [Wolf Garbe's SymSpell data](https://github.com/wolfgarbe/SymSpell); the corresponding upstream license is in `data/LICENSE-SymSpell.txt`. No license has been specified for the AutoCorrectDaemon source code.
