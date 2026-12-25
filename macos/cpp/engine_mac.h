// VJVision 3.0 — macOS audio engine, pure C API.
//
// This is the ONLY header the Swift/AppKit shell needs: import it from the
// bridging header (or add macos/cpp to the bridging header search path).
//
// Everything string-valued is UTF-8 JSON in a malloc()'d buffer that the
// caller releases with vj_engine_free_string().  NULL is never a valid JSON
// document: functions that return `char*` return at least "{}" / "[]".
//
// Threading contract (see macos/docs/audio-notes.md for details):
//   * Any thread may call any function; the engine serialises access.
//   * vj_engine_session_start*() / vj_engine_index_start() return immediately;
//     poll the matching *_snapshot_json() for progress/state (2–10 Hz is fine).
//   * vj_engine_session_stop() joins the worker (bounded, normally < 150 ms).
//   * Do NOT call vj_engine_destroy() from a callback — there are no callbacks;
//     polling only.
//
// macOS only: capture is CoreAudio/AVFoundation input.  There is no system
// loopback; select a BlackHole/Loopback virtual input or a physical interface
// in device_id (see audio-notes.md).
//
// Parity with Windows master 5197ca2 (audio-core, 2026-12-25):
//   * follow the new SpectrumAnalyzer (log display bands + rawOut for
//     BeatTracker + logRawOut for the reference waveform), new display peak;
//   * ProDJ Link metadata fallback (set/clear/paused, hold semantics);
//   * reference-waveform 3-band display matching (read directly from the
//     in-process beatlink singletons when built with beatlink headers);
//   * lightweight read_level() for the console's 01 / AUDIO LINK meter;
//   * snapshot gains `key`, `trackSource`, `refActive`, `reference`,
//     `samplePeak`; `bins` and `peak` now carry the new DISPLAY values.
#ifndef VJ_ENGINE_MAC_H
#define VJ_ENGINE_MAC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct VjEngine VjEngine;

/* Input mode for vj_engine_session_start_ex(). */
#define VJ_ENGINE_SESSION_CAPTURE      0 /* CoreAudio input device (default)     */
#define VJ_ENGINE_SESSION_INJECT_ONLY  1 /* no device opened; PCM is injected    */

/* ---- Lifecycle ---------------------------------------------------------- */

typedef struct VjEngineConfig {
    uint32_t    struct_size;    /* sizeof(VjEngineConfig) — set it            */
    const char* db_path;        /* optional default fingerprint DB (UTF-8)    */
    const char* data_dir;       /* optional data folder (informational)       */
    int         index_workers;  /* 0 = auto (hardware_concurrency)            */
} VjEngineConfig;

/* Static build-version string, never freed. */
const char* vj_engine_version(void);

/* Create an engine (never NULL on allocation failure — returns NULL only
 * when out of memory; a missing DB is NOT an error at create time). */
VjEngine* vj_engine_create(const VjEngineConfig* config /* may be NULL */);
/* Stops any running session/index job, joins threads and frees everything. */
void vj_engine_destroy(VjEngine* engine);
/* Release a string returned by any vj_engine_* JSON getter. NULL is a no-op. */
void vj_engine_free_string(char* s);

/* ---- Audio input devices ------------------------------------------------ */

/* Enumerate macOS audio INPUT devices (CoreAudio HAL, no microphone permission
 * needed for enumeration).  JSON array, one object per input-capable device:
 *
 *   [{"index":0,"id":"<AudioDevice UID>","name":"MacBook Pro Microphone",
 *     "shortName":"MacBook Pro Microphone","isLoopback":false,
 *     "isDefault":true,"channels":1,"sampleRate":48000}]
 *
 * `id` is the stable device UID to pass as `device_id` (or persist in prefs).
 * `index` is a volatile array position (for display / legacy deviceIdx).
 * isLoopback is always false: macOS exposes no render-loopback endpoint; use
 * BlackHole / Loopback (a virtual input device) to capture an application mix.
 * Empty array "[]" when no input device exists. */
char* vj_engine_list_devices_json(void);

/* Microphone TCC authorisation (AVFoundation).
 * Returns 0 = notDetermined, 1 = restricted, 2 = denied, 3 = authorized,
 * -1 = unknown (non-macOS build).
 * vj_engine_request_mic_access() blocks until the user answers or timeout_s
 * expires (<= 0 → 30 s).  Returns 1 granted, 0 denied/timeout.  Call it from
 * a background queue / before starting capture; the Swift shell is
 * responsible for NSMicrophoneUsageDescription in Info.plist. */
int  vj_engine_mic_authorization_status(void);
int  vj_engine_request_mic_access(double timeout_s);

/* ---- Library indexing (asynchronous, one job at a time) ----------------- */

/* Start a non-blocking index of `dir` (recursively walks *.wav, *.flac and *.mp3)
 * into `db_path` (NULL/"" → engine's configured db_path).  Returns 1 if the
 * job started, 0 if busy or invalid arguments.  Errors that happen later
 * (DB cannot open, directory unreadable, …) appear in the snapshot's
 * "error" field and in vj_engine_drain_logs_json(). */
int   vj_engine_index_start(VjEngine* engine, const char* dir, const char* db_path);

/* Ask the running index job to stop after the current file.  The partial
 * commit is kept.  Returns 1 if a job was signalled, 0 if idle. */
int   vj_engine_index_cancel(VjEngine* engine);

/* Index snapshot JSON (also persists after the job finishes):
 *
 * {
 *   "busy": false, "cancelling": false,
 *   "done": 2, "total": 2,
 *   "info": "Analysis complete: ok=2 skipped=0 failed=0",
 *   "error": "",
 *   "result": null | {"ok":2,"skipped":0,"failed":0,"cancelled":false},
 *   "songCount": 2, "dbPath": "/…/VJVision.db", "dbExists": true
 * }
 *
 * `result` is null until the first run finishes and stays as the last run's
 * summary.  `songCount` is the DB's fingerprinted-song count (-1 if the DB
 * cannot be read).  `done`/`total` reflect the current (or last) run. */
char* vj_engine_index_snapshot_json(VjEngine* engine);

/* ---- Library DB helpers (short blocking calls) -------------------------- */

/* Number of indexed songs; -1 when the DB cannot be opened.
 * db_path NULL/"" → last index / configured DB path. */
int   vj_engine_db_song_count(VjEngine* engine, const char* db_path);

/* JSON array of songs, ordered by song_id (limit <= 0 → all):
 *   [{"songId":1,"songName":"01_signal_anchor","filePath":"/…/x.wav",
 *     "totalHashes":12345}]
 * "[]" when empty; "[]" on error (error goes to logs). */
char* vj_engine_db_songs_json(VjEngine* engine, const char* db_path, int limit);

/* Delete every song/fingerprint (tables are recreated, schema version kept).
 * Refuses while an index job is busy (returns 0).  db_path NULL/"" → last
 * index / configured DB path.  Returns 1 on success. Resets the last index
 * result/progress. */
int   vj_engine_db_clear(VjEngine* engine, const char* db_path);

/* ---- Recognition session ------------------------------------------------ */

/* Start the capture + recognition worker.  Non-blocking.  `db_path` may be
 * NULL/"" → standby-only (spectrum/beat still work, no track matching).
 * `device_id` is a UID from vj_engine_list_devices_json(); NULL/"" = system
 * default input device.  Returns 1 if accepted, 0 if a session is already
 * running (or the engine is NULL).  A missing device, denied microphone
 * permission or capture failure is reported asynchronously:
 *   snapshot.running == true, snapshot.captureActive == false,
 *   snapshot.error == "<human readable reason>"
 * The worker stays alive in that state so that PCM injection still works. */
int   vj_engine_session_start(VjEngine* engine, const char* db_path, const char* device_id);

/* Same, plus flags = VJ_ENGINE_SESSION_CAPTURE (0) or
 * VJ_ENGINE_SESSION_INJECT_ONLY (1).  INJECT_ONLY never touches CoreAudio,
 * never triggers a microphone prompt, and takes audio only from
 * vj_engine_inject_pcm_*(). */
int   vj_engine_session_start_ex(VjEngine* engine, const char* db_path,
                                 const char* device_id, int flags);

/* Stop the session (stops capture, joins the worker).  Idempotent.  Returns
 * 1 when a worker was stopped or none was running (always ends stopped). */
int   vj_engine_session_stop(VjEngine* engine);

/* 1 while the session worker is alive. */
int   vj_engine_session_running(VjEngine* engine);

/* Snapshot JSON — poll this at 2–30 Hz.  All fields always present:
 *
 * {
 *   "running": true,
 *   "status": "standby" | "listening" | "matching" | "mixing",
 *   "captureActive": false, "injectOnly": true, "error": "",
 *   "peak": 0.0, "samplePeak": 0.0, "beat": 0.0, "onset": false,
 *   "bins": [48 floats 0..1],              // 48 DISPLAY bands, see below
 *   "hasTrack": false,
 *   "title": "", "artist": "", "album": "", "coverPath": "", "trackId": -1,
 *   "songName": "", "key": "", "trackSource": "",
 *   "conf": 0.0,
 *   "event": "None"|"NoMatch"|"Noise"|"Tentative"|"MixHold"|"Confirmed",
 *   "votes": 0, "offsetSec": 0.0, "localAgc": false,
 *   "candidate": {"songId":-1,"songName":"","votes":0,"bars":0},
 *   "battery": {"curId":-1,"curBar":0,"candId":-1,"candBar":0,"ev":0,"conf":0.0},
 *   "refActive": false,
 *   "reference": {"active":false,"low":1.0,"mid":1.0,"high":1.0,"sig":""},
 *   "dbLoaded": true, "songCount": 2,
 *   "deviceId": "", "deviceName": "",
 *   "sampleRate": 44100, "ticks": 0, "matchTicks": 0, "sessionSec": 0.0,
 *   "captureBlocks": 0, "injectedSamples": 0
 * }
 *
 * Semantics (aligned with Windows 5197ca2 VizController):
 *
 *  - `peak` is the DISPLAY level 0..1 (the value Windows sends to onSpectrum /
 *    the console level meter):  dbLevel = clamp((20*log10(samplePeak)+56)/56,
 *    0,1); bandMax = max(the 64 post-AGC log bins); peak = clamp(max(dbLevel,
 *    0.08 + 0.92*bandMax), 0, 1).  `samplePeak` is the raw 0..1 peak of the
 *    latest 2048-sample window.  Recognition gain / silence detection use an
 *    internal 0.5 s ring peak (the WASAPI block-peak analogue) — NOT `peak`.
 *  - `bins` are the DISPLAY bins the visualizer gets: the new 64-band
 *    log-spaced (30 Hz..16 kHz) post-AGC spectrum from SpectrumAnalyzer,
 *    multiplied by the per-band ProDJ reference-waveform display gain when
 *    `refActive`, then downsampled 64 -> 48 (linear, j*63/47).  The legacy
 *    Mel 64 bins are only used internally for BeatTracker now.
 *  - `beat` / `onset`: BeatTracker on the legacy Mel pre-AGC bins (rawOut),
 *    exactly as on Windows.
 *  - `refActive` / `reference`: ProDJ Link reference-waveform display match
 *    (3-band low/mid/high gain at the current play position, smoothed, and
 *    the change-detection signature "P1#<rekordboxId> ...").  Production
 *    builds read beatlink's VirtualCdj / MetadataFinder / TimeFinder /
 *    WaveformFinder singletons directly (the same process-wide instances the
 *    ProDJ Link worker populates); the standalone smoke test drives the same
 *    code path with vj_engine_test_set_reference().  When refActive the
 *    display peak still comes from the post-AGC log bins, as on Windows.
 *  - `hasTrack` is true for a fingerprint-confirmed track OR a ProDJ Link
 *    fallback track while it is displayed.  `trackSource` says which:
 *    "fingerprint" (DB song; trackId >= 0, songName and key "" as usual) or
 *    "link" (CDJ metadata handed over by vj_engine_set_link_fallback();
 *    trackId == -1, songName == "", key = the caller's opaque link key,
 *    conf == 0.0); "" when no track is shown.
 *  - ProDJ fallback shows ONLY while no fingerprint track is locked and is
 *    not soft-paused.  A Confirmed fingerprint track overrides it
 *    immediately.  After a 10 s silence timeout the fingerprint lock is
 *    released and a still-valid link fallback is shown again on the next
 *    frame.  When a shown track is cleared (silence timeout with no link, or
 *    link clear), title/artist/album/coverPath remain for the fade-out while
 *    hasTrack=false, trackId=-1, trackSource="", key="".  vj_engine_session_
 *    reset_audio() / a new session wipe the metadata.
 *  - `status`: "listening" while a link fallback is shown (as on Windows);
 *    "matching" after a fingerprint Confirmed; "mixing" on MixHold;
 *    "standby" on start / silence timeout without a link / reset / stop.
 *  - `title` comes from the DB song's embedded tags (TITLE), falling back to
 *    `songName` (the Indexer's file stem); `artist`/`album` are "" without
 *    tags.  `coverPath` is the cached cover file (".VJVision_covers/song_<id>.
 *    <ext>" next to the DB) or "".  For link fallback they are the supplied
 *    strings verbatim (title/artist/album trimmed).
 *  - `trackId`: DB song_id for fingerprint tracks, -1 for link / no track.
 *  - `conf`: last match tick's confidence (inputConfidence); 0.0 while a link
 *    fallback is shown.  `votes`/`offsetSec`/`localAgc` are the last match
 *    tick's FpResult fields (0 on silent ticks).
 *  - `event`: "None"|"NoMatch"|"Noise"|"Tentative"|"MixHold"|"Confirmed";
 *    `battery.ev` is the same as the integer enum (None=0, NoMatch=1,
 *    Noise=2, Tentative=3, MixHold=4, Confirmed=5).  `candidate` is non-empty
 *    only for Tentative/MixHold; `battery` is what the console "Music
 *    Battery" window consumes (`{curId,curBar,candId,candBar,ev,conf}`).
 *  - `captureActive`: capture running and device not lost.  On capture
 *    failure the session keeps running with captureActive=false and `error`
 *    set, so PCM injection still works.  `error` stays "" otherwise.
 *  - `sampleRate` is always 44100 (ring/analysis rate).  `ticks` = spectrum
 *    frames (~30 Hz), `matchTicks` = recognition ticks, `sessionSec` = wall
 *    seconds since worker start, `captureBlocks` / `injectedSamples` are
 *    counters (injectedSamples counts input frames, before resampling).
 */
char* vj_engine_viz_snapshot_json(VjEngine* engine);

/* ---- ProDJ Link metadata fallback (Windows VizController parity) ----------
 *
 * The console's ProDJ bridge hands the playing CDJ's metadata to the engine.
 * It is DISPLAYED ONLY while no fingerprint track is locked.  Semantics are
 * identical to the Windows VizController (src/viz/viz_controller.cpp):
 *
 *  vj_engine_set_link_fallback()
 *      Trims title/artist/album (cover_path/key are kept as given), clears the
 *      audio-hold and paused flags, and stores the fallback.  An empty/NULL
 *      title clears the fallback (Windows: title.trimmed().isEmpty()).
 *      `key` is the caller's opaque change-detection key (ConsoleBridge uses
 *      "player|trackId|title|artist|album|artHash"); it is echoed as
 *      snapshot."key" and decides when the displayed link track changes.
 *  vj_engine_clear_link_fallback(allow_audio_hold)
 *      Clears the fallback and the paused flag.  allow_audio_hold=1 keeps an
 *      already-shown link track alive while real audio energy is still
 *      audible (scratch / touch-jog / pause transitions); it is cleared 1.4 s
 *      after the sound stops.  0 clears immediately (unless already paused).
 *  vj_engine_set_link_paused(paused)
 *      CDJ soft-pause (playing deck -> paused while the same track is still
 *      loaded).  While paused the shown link track is held only while real
 *      audio energy is still audible — it clears ~1.4 s after the sound stops
 *      (clearing sets status standby and hasTrack=false).  paused=0 shows a
 *      still-valid fallback again on the next frame.
 *
 * "Audible" for the hold decision = the latest 2048-sample window peak is
 * above ~-50 dBFS (0.003), matching Windows' audibleHoldPeak.  The hold is
 * evaluated every 30 ms worker loop.  Calling any of these is safe from any
 * thread, before/after session start/stop (state persists across a session
 * restart within the same engine).  All return 1 on success, 0 if engine is
 * NULL (set_link_fallback also returns 1 for the empty-title clearing case).
 * Typically driven from the link snapshot at ~4 Hz:
 *   set_link_fallback(title, artist, album, cached_cover_path, key)
 *   set_link_paused(true)   // when a paused-but-loaded deck matches the shown track
 *   set_link_paused(false)  // when a playing deck is visible
 *   clear_link_fallback(0)  // when link is switched off / no deck is loaded
 */
int vj_engine_set_link_fallback(VjEngine* engine,
                                const char* title, const char* artist,
                                const char* album, const char* cover_path,
                                const char* key);
int vj_engine_clear_link_fallback(VjEngine* engine, int allow_audio_hold);
int vj_engine_set_link_paused(VjEngine* engine, int paused);

/* ---- Lightweight realtime level read (console 01 / AUDIO LINK meter) ----
 *
 * Avoids JSON parsing at the console's level cadence.  Copies the latest
 * DISPLAY bins (64 log bands 30 Hz..16 kHz, 0..1, post-AGC and reference-gain
 * applied — the same 64 values the visualizer gets before its 64->48
 * downsample) into out_bins, and writes the display peak (the same value as
 * snapshot."peak") to *out_peak.
 *   out_bins:      may be NULL; up to min(bin_capacity, 64) floats written.
 *   bin_capacity:  pass 64 (Windows VIZ_SPECTRUM_BINS).
 *   out_peak:      may be NULL.
 * Returns 1 when a running session supplied data (out_bins[0..n-1] and
 * *out_peak written; remaining capacity untouched), 0 otherwise (when 0 the
 * arrays are zero-filled up to bin_capacity and *out_peak=0).  Calling it
 * when no session runs mirrors Windows' console fallback path: the console
 * uses its own light monitor instead.
 */
int vj_engine_read_level(VjEngine* engine, float* out_bins, int bin_capacity,
                         float* out_peak);

/* ---- Test / diagnostic hooks ---------------------------------------------- */

/* Synthetic reference-waveform input (see `reference` in the snapshot).
 * Production builds read the 3-band reference directly from beatlink's
 * WaveformFinder/MetadataFinder/TimeFinder/VirtualCdj singletons (populated
 * by the ProDJ Link worker); this override exists for the standalone smoke
 * test (no beatlink linked) and for fault injection:
 *   active=1: low/mid/high = normalised (0..1) reference band levels at the
 *             current play position, summed over the playing decks exactly as
 *             the beatlink provider computes them (0..1 each, NOT gains);
 *             `sig` is the change-detection signature ("P1#123 P2#456"), may
 *             be NULL/"" — the worker logs "reference waveform matched: ..."
 *             when the signature changes.
 *   active=0: return to the production beatlink provider.
 * Takes effect on the next 33 ms spectrum frame.  Returns 1, or 0 if engine
 * is NULL.  State persists across session restarts within the same engine. */
int vj_engine_test_set_reference(VjEngine* engine, int active,
                                 float low, float mid, float high,
                                 const char* sig);

/* ---- PCM injection (test / offline feeding) ----------------------------- */

/* Append PCM into the running session exactly like the capture path does:
 * downmixed to mono (average of interleaved channels), linearly resampled to
 * 44.1 kHz when sample_rate != 44100, written to the 30 s recognition ring.
 * Usable with INJECT_ONLY sessions and with CAPTURE sessions.
 * Returns the number of input frames accepted; 0 when no session is running,
 * the pointer is NULL, channels/sample_rate are invalid, or frames == 0. */
size_t vj_engine_inject_pcm_f32(VjEngine* engine, const float* interleaved,
                                size_t frames, int channels, int sample_rate);
size_t vj_engine_inject_pcm_s16(VjEngine* engine, const int16_t* interleaved,
                                size_t frames, int channels, int sample_rate);

/* Test hook: clear the recognition ring, reset the match engine, spectrum
 * analyser and beat tracker to a fresh standby state (the session keeps
 * running; capture keeps writing).  Used between injected test tracks.
 * Returns 1 on success, 0 when no session is running. */
int   vj_engine_session_reset_audio(VjEngine* engine);

/* ---- Logs --------------------------------------------------------------- */

/* Drain queued log lines as a JSON array of strings (oldest first):
 *   ["[viz] CONFIRMED: 'Title' conf=0.42 votes=120 slice=6.0s", …]
 * The queue is cleared by this call.  Always returns a valid document
 * ("[]" when empty).  Logs are also shown in the Xcode console via stderr. */
char* vj_engine_drain_logs_json(VjEngine* engine);

#ifdef __cplusplus
}
#endif

#endif /* VJ_ENGINE_MAC_H */
