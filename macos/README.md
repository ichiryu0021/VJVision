# VJVision 3.0.1 — macOS (Apple silicon / arm64)

macOS 13+ native Swift/AppKit + system WKWebView port, aligned with Windows VJVision 3.0.1 (source baseline `5197ca2`). Version stays **3.0.1**.

The console and visual UI reuse the repository's `src/ui/web/**` and `src/ui/web/viz/**` assets directly. No local HTTP port is opened; UI ↔ native traffic is an in-process WKWebView message bridge. Audio capture uses CoreAudio **input devices** (no WASAPI loopback; use a physical input or a virtual audio device). ProDJ Link is a read-only beat-link-cpp service. The auto-updater is Swift/Foundation with a `/bin/sh` helper.

Detailed engineering notes, test logs, screenshots and the parity report are delivered separately as private evidence and are intentionally not part of this source tree.

## Requirements

- macOS 13+, Apple silicon (arm64).
- Xcode 15+ or Command Line Tools; `swiftc` (Swift 5 mode) and `clang++`.
- No CMake, Qt, Homebrew, or network access required to build.
- For ProDJ Link: same LAN as the players; macOS local-network permission. Optional.

## Build

```bash
bash macos/build_macos.sh --clean      # full clean build; beats archive + engine + Swift + app + zip + sha
# options: --skip-beatlink (reuse macos/build/beatlink-macos), --no-zip
open dist/VJVision.app
```

Outputs:
- `dist/VJVision.app` (ad-hoc signed; not Developer ID/notarized)
- `dist/VJVision-3.0.1-macOS-arm64.zip` (zip root `VJVision.app/`)
- `dist/SHA256SUMS-macOS.txt` (binary + zip)

Build steps: ① compile beat-link-cpp/deps from `third_party/beatlink-macos` via `macos/scripts/build_beatlink_macos.sh`; ② clang++ compile the shared C++ engine + `macos/cpp`; ③ swiftc compile `macos/Sources/{App,Console,Visual,Update}` and link `libbeatlink_macos.a`; ④ assemble the bundle: latest `src/ui/web` → `Contents/Resources/ConsoleWeb`, `Contents/Resources/Visual` → relative symlink to `ConsoleWeb/viz` (avoids duplicating ~30 MB fonts), `macos/Resources/Console` shim, licenses; ⑤ ad-hoc codesign, zip, SHA-256. Build paths in compiled artifacts are prefix-mapped to `/build`; private notes/evidence are not copied into the app.

Only cross-platform edits outside new macOS files are POSIX branches in `src/util/{path_util.h,wav.h,audio_file.cpp,tags.cpp}` (original `_WIN32` logic preserved). `src/ui/web/**` is not forked or modified.

## Run & data

- Data dir: `$HOME/Library/Application Support/VJVision` (override with `VJVISION_DATA_DIR=...`).
- Contains `VJVision.db`, `VJVision_prefs.json`, cover cache, `console.log`, `update-cache/`.
- Single instance is enforced with a lock in the data dir.
- `VJVISION_NO_ACTIVATE=1` prevents focus stealing for scripted runs.

## Behavior summary

- **Console**: latest Windows web console (UPDATE rail/modal, DJ-name input capped at 20 chars, Tongli 57-seg LCD, 5 pages). The Mac bridge replaces only platform-specific static labels (WASAPI→CoreAudio, WebView2→WKWebView, loopback→input) at runtime and rewrites the macOS music-folder placeholder. No changes to shared HTML/JS/CSS.
- **Visual**: latest Windows `src/ui/web/viz/**` in a WKWebView (`?demo=0`), including hero LCD (20 fixed slots, ON AIR red, DJ-name/STANDBY cycle), motion-v3 backgrounds/FX/performance modes, and full-screen zoom without local font/slot scaling. A Mac-only WKUserScript connects window-chrome buttons, drag/resize messages, minimised/full-screen states, and compensates WebKit's `cqw/cqh` zoom behaviour. `src/ui/web/viz` files are untouched.
- **Audio/engine**: CoreAudio input → shared ring buffer → fingerprint/ChargeBar recognition; new 64-band log-frequency spectrum (8192-point zero-padded display FFT; BeatTracker keeps Mel pre-AGC bins); ProDJ metadata fallback while no fingerprint track is locked; reference-waveform 3-band display gain via `WaveformFinder`; engine exposes `vj_engine_read_level()` 64 display bins.
- **ProDJ Link**: read-only beat-link-cpp macOS service. Launch warmup + warm worker; LINK OFF hides/clears fallback without tearing down the worker; LINK ON adopts the warm snapshot. Automatic device number policy on macOS: use free 4, otherwise listen-only 6 (never auto-claim 1–3 to avoid colliding with another VJVision instance); explicit 1–12 is supported. `VJ_LINK_FAULT_INJECT=no-devices` yields a deterministic ~3 s error path for tests. Encrypted player firmware may require an on-device “Unencrypted connection” confirmation; without it player status stays offline and no fake data is produced.
- **Auto-update**: GitHub Releases check (default `api.github.com/repos/ichiryu0021/VJVision/releases?per_page=20`), ignores drafts/prereleases, highest stable semver. Selects only a macOS arm64 zip; checks asset byte size and GitHub `sha256:<hex>` digest; downloads to `<dataDir>/update-cache`. State machine: `idle/checking/upToDate/available/downloading/ready/error/applying` with Windows-compatible snapshot fields. It never restarts automatically: the user must press “Restart & update” and confirm again (`updateApply`). The helper waits for the old PID, extracts with `ditto`, backs up `VJVision.previous.app`, swaps the app atomically, and reopens; failures roll back and relaunch the old version. User data is never touched. No elevation prompt; a non-writable app folder is reported as an error. Env test hooks: `VJVISION_UPDATE_FEED_URL`, `VJVISION_UPDATE_ALLOW_INSECURE=1`. The release check compares against the newest stable GitHub Release and picks the matching macOS arm64 zip when present.
- **Release contract**: bump `macos/Resources/App/Info.plist` `CFBundleShortVersionString`, `AppModel.stateSnapshot()["version"]`, and the zip name in `macos/build_macos.sh` together; publish `VJVision-X.Y.Z-macOS-arm64.zip` as a GitHub Release asset. Never publish from the Mac build script.

## Tests

```bash
sh macos/cpp/tests/run_smoke.sh
VJ_SMOKE_WITH_BEATLINK=1 sh macos/cpp/tests/run_smoke.sh
bash macos/tests/visual_parity/run.sh all
bash macos/tests/update/run_update_tests.sh
bash macos/tests/run_macos_smoke.sh          # VJ_LINK_FAULT_INJECT defaults to no-devices
bash macos/tests/run_single_instance_test.sh
```

Test fixtures use synthetic audio and placeholder identities. `macos/tests/fixtures/` is generated by `generate_fixtures.py` and ignored by git.

## Known limitations / non-goals

- Apple silicon arm64 only; no Intel build or notarization.
- Build/test host had no physical audio input device: automated recognition covered the same ring/spectrum/fingerprint/ChargeBar path with injected PCM; real microphone/device capture, permissions and hardware latency require a machine with an input device. No WASAPI-loopback equivalent is provided.
- Before a visualizer session starts, the console `level` message sends zeros; the independent lightweight capture lane of the Windows build is not implemented. Visual and in-session console meters are real 64-bin spectra.
- Real ProDJ Link metadata/cover/reference-waveform data could not be validated against encrypted CDJ firmware without an on-device confirmation; the service, warm lifecycle and reference-gain math are covered by smoke/synthetic tests, and real hardware output remains external-dependent.
- `MIXING` cannot be derived from the Mac engine snapshot; visuals distinguish LIVE/LISTENING/STANDBY. Custom video/GIF backgrounds reuse upstream visual logic and were not re-validated here; portrait layout is unverified.
- Physical title-bar drag/edge resize was not automated; message path, synthetic events, window maximize/minimize/full-screen are covered.
- Update playback is replacement-only (no delta), helper waits up to 45 s, keeps one previous bundle, does not health-check a launched update; a missing GitHub digest falls back to size-only verification (same as Windows).
- Ad-hoc signing only; macOS may warn on first launch, and auto-update relies on the user's writable app location (no elevation).

## Layout

| Path | Purpose |
|---|---|
| `macos/Sources/App/` | `AppModel`, `Preferences`, `AppDelegate`, `SingleInstance`, smoke harness |
| `macos/Sources/Console/` | WKWebView console window + in-process bridge |
| `macos/Sources/Visual/` | Windows `src/ui/web/viz` host, Mac-only WKUserScript shims, window lifecycle |
| `macos/Sources/Update/` | `MacUpdateController`, semver, embedded `/bin/sh` helper |
| `macos/Resources/Console/console_shim.js` | `window.chrome.webview` ↔ WKWebView bridge + Mac label overrides |
| `macos/Resources/App/Info.plist` | bundle id `com.vjvision.macos`, version 3.0.1, min OS 13 |
| `macos/cpp/engine_*` | C ABI, shared engine worker, CoreAudio capture |
| `macos/cpp/link_mac.*` | Qt-free read-only ProDJ Link service |
| `macos/scripts/build_beatlink_macos.sh` | vendored beat-link-cpp + deps build |
| `macos/tests/` | fixture generator, engine/app/single-instance/visual/update tests |
| `third_party/beatlink-macos/` | vendored EPL-2.0 beat-link-cpp sources, dependencies, `LICENSE.md` |
| `src/util/{path_util.h,wav.h,audio_file.cpp,tags.cpp}` | Windows-preserving POSIX branches |

License: VJVision MIT (`LICENSE`); beat-link-cpp EPL-2.0 (`third_party/beatlink-macos/LICENSE.md`); dep/font licenses are shipped in the app's `Contents/Resources/Licenses` and in the source assets.
