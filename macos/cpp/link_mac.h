/*
 * link_mac.h — VJVision 3.0 macOS ProDJ Link read-only monitor (Qt-free C API).
 *
 * Runs the vendored beat-link-cpp stack (third_party/beatlink-macos, EPL-2.0)
 * on a background thread and exposes lock-free-to-call JSON snapshots for the
 * Swift AppModel / WKWebView console.  This is an additive, read-only data
 * source: it never touches the fingerprint / ChargeBar recognition pipeline and
 * shares no state with it.  It only listens to ProDJ Link UDP broadcasts and
 * performs the standard virtual-CDJ number claim / keep-alive handshake that
 * real CDJ-3000X players require before they will broadcast status; it never
 * sends load, play, sync, master or other control commands.
 *
 * ── Swift bridging header ──────────────────────────────────────────────────
 *   #include "link_mac.h"
 * (add `-I <repo>/macos/cpp`; link `libbeatlink_macos.a` — see
 *  macos/build/beatlink-macos/app-libs.txt and macos/docs/link-notes.md).
 *
 * ── Lifecycle (warm worker, Windows 5197ca2 parity) ────────────────────────
 *   VJLinkService *svc = vj_link_create();
 *   vj_link_warmup(svc);                  // passive warm: DeviceFinder + dbserver map,
 *                                         // NO VirtualCdj / HELLO / claim packets
 *   vj_link_start(svc, "VJVision", 0);    // non-blocking; starts the warm worker
 *   ... poll vj_link_snapshot() (e.g. 4 Hz) ...
 *   // LINK toggle OFF: do NOT call vj_link_stop — keep the worker connected
 *   // (UI hides only; VirtualCdj stays joined, so no re-claim and no second
 *   // CDJ "Unencrypted connection" prompt / trackId=0 transient).
 *   // LINK toggle ON: vj_link_start() is a no-op while the worker is warm
 *   // (returns true immediately, does NOT restart VirtualCdj); or check
 *   // vj_link_available() and adopt the current snapshot.
 *   // error snapshot: vj_link_stop(); retry with vj_link_start() later.
 *   vj_link_stop(svc);                    // explicit stop: joins the worker;
 *                                         // warm listeners stay up for a fast next start
 *   vj_link_destroy(svc);                 // stops warm listeners too; clean exit
 *
 * All functions are thread-safe.  A single process may run at most one
 * service worker at a time (beat-link-cpp's finders are process-wide
 * singletons); vj_link_start() returns false if another instance is active.
 * A warm AppModel should: create + warmup + start at launch (even when
 * proLinkOn=false — it just does not display the snapshot), never call
 * vj_link_stop on a LINK toggle-off, and call vj_link_destroy at shutdown.
 *
 * ── Snapshot JSON ───────────────────────────────────────────────────────────
 * vj_link_snapshot() returns a newly malloc'd, NUL-terminated UTF-8 JSON
 * document; free it with vj_link_free_string().  The shape mirrors the
 * Windows bridge (src/link/prodjlink_service.cpp) and the existing console
 * JS (src/ui/web/app.js):
 *
 * {
 *   "seq": 12,
 *   "link": {
 *     "enabled": true,          // wanted & healthy: false before start, after stop, and on error
 *     "listening": true,        // VirtualCdj is claiming/listening; true once the stack is up
 *     "error": "",              // non-empty = failed; on fast-fail enabled=false, listening=false
 *     "node": "192.0.2.10",  // local IPv4 chosen by the virtual CDJ ("" unless listening)
 *     "interface": "",          // auto (Windows parity; interface selection not exposed)
 *     "interfaces": []          // auto only (Windows parity)
 *   },
 *   "players": [                // ALWAYS exactly 6 entries, numbers 1..6, all fields present
 *     {
 *       "number": 1, "online": false, "playing": false, "paused": false, "cued": false,
 *       "state": "stopped", "onAir": false, "master": false, "synced": false,
 *       "bpm": 0, "effectiveBpm": 0, "pitch": 0, "pitchText": "+0.0%",
 *       "beatWithinBar": 0, "beatNumber": 0, "trackId": 0, "loaded": false,
 *       "sourceSlot": 0, "source": "—",
 *       "title": "", "artist": "", "album": "", "genre": "", "key": "",
 *       "durationMs": 0, "timePlayedMs": 0, "artDataUrl": ""
 *     }, ... 6 total ...
 *   ]
 * }
 *
 * Field semantics (same as the Windows service unless noted):
 *   seq            monotonically increasing snapshot counter (0 before first start)
 *   state          "playing" | "cued" | "paused" | "stopped"
 *   playing        CDJ reports PlayState PLAYING/LOOPING etc.
 *   cued           true when the CDJ is sitting at its cue point (macOS derives
 *                  this from CdjStatus::isAtCue(); Windows always sent false)
 *   paused         loaded && !playing && !cued
 *   bpm            status BPM / 100, falling back to metadata tempo / 100
 *   effectiveBpm   status effective tempo (BPM × pitch multiplier)
 *   pitch          percent pitch (0 = neutral), pitchText formatted "+0.0%"
 *   sourceSlot     0 none, 1 CD, 2 SD 1, 3 USB 1, 4 COLLECTION, 7 USB 2
 *   durationMs     metadata duration in ms (0 when unknown)
 *   timePlayedMs   TimeFinder playback position in ms, clamped to durationMs
 *   artDataUrl     "data:image/jpeg;base64,…" or "data:image/png;base64,…" for
 *                  the raw artwork; base64 is cached per player and only
 *                  recomputed when trackId/raw size/format change.  While the
 *                  CDJ-3000X flickers trackId=0 after a new VirtualCdj joins,
 *                  the cache key falls back to the metadata track id (Windows
 *                  5197ca2 behaviour) so the cover does not disappear.
 *
 * Timing: vj_link_start() publishes an "enabled":true,"listening":false
 * snapshot synchronously before returning.  The worker probes DeviceFinder
 * for up to 15 × 200 ms (~3 s): on an empty LAN it publishes
 * "enabled":false,"listening":false, error="未发现 ProDJ Link 设备…" and
 * exits (never the upstream ~100 s VirtualCdj wait).  With warm DeviceFinder
 * (vj_link_warmup) the device map is already populated, so the probe returns
 * immediately and only the VirtualCdj claim staircase remains (120 ms spacing
 * in the 2026-12-25 vendored copy, ~1.5 s).  While listening the worker
 * refreshes the snapshot every 250 ms (4 Hz), plus immediate
 * start / listening / error / stop transitions.  WaveformFinder is started
 * alongside MetadataFinder/TimeFinder/ArtFinder (THREE_BAND, findDetails
 * off; stopped first on cleanup) and kept warm with the worker.
 *
 * Error snapshots (enabled=false, error non-empty, players all offline) are
 * terminal: the worker has exited and vj_link_running() is false.  Call
 * vj_link_start() again to retry (the warm DeviceFinder makes the retry skip
 * LAN discovery).  vj_link_stop() always leaves the service in the clean
 * stopped state (enabled=false, listening=false, error="", players offline),
 * joins the worker thread, but KEEPS the passive DeviceFinder +
 * ConnectionManager listeners warm until vj_link_destroy().
 *
 * Testing hook: the environment variable VJ_LINK_FAULT_INJECT=no-devices makes
 * the probe treat the LAN as empty so the ~3 s fast-fail path can be verified
 * deterministically on a network that does have CDJs.  It is never set by the
 * app.  (A second env, VJVISION_LINK_DEBUG=1, enables stderr timing traces in
 * the vendored beatlink and in this service; inactive by default.)
 */
#ifndef VJ_LINK_MAC_H
#define VJ_LINK_MAC_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Opaque service handle. */
typedef struct VJLinkService VJLinkService;

/**
 * Create a service handle in the stopped state (no thread, no sockets).
 * Returns NULL only on allocation failure.  Destroy with vj_link_destroy().
 */
VJLinkService* vj_link_create(void);

/**
 * Stop the worker (if any), join it, release this handle's warm passive
 * listeners (the last owner stops ConnectionManager then DeviceFinder so all
 * their threads are joined), and free the handle.  Safe to call with NULL.
 */
void vj_link_destroy(VJLinkService* svc);

/**
 * Passive warm-up (Windows ProDjLinkService::warmUp parity): start the
 * DeviceFinder + dbserver ConnectionManager listeners only.  No worker, no
 * VirtualCdj and no HELLO/claim/status packets — the CDJ does not see a new
 * player and shows no confirmation prompt.  Idempotent; optional (a cold
 * vj_link_start() starts the same listeners itself and keeps them warm).
 */
void vj_link_warmup(VJLinkService* svc);

/** True when this handle holds the warm passive listeners (warmup or start,
 *  until vj_link_destroy). */
bool vj_link_warm(VJLinkService* svc);

/**
 * True when a warm worker is connected and its latest snapshot is listening
 * with no error (enabled=true, listening=true): a LINK toggle-on can adopt the
 * current snapshot immediately without losing the virtual-CDJ connection.
 * Equivalent to vj_link_running(svc) && snapshot link.listening.
 */
bool vj_link_available(VJLinkService* svc);

/**
 * Start monitoring, non-blocking.
 *
 *   deviceName       virtual CDJ name shown on the ProDJ Link network;
 *                    NULL or empty → "VJVision" (truncated to 20 bytes).
 *   preferredNumber  0 → auto mode (macOS policy): use the free player number
 *                    4 if it is not already on the network; if 4 is taken,
 *                    listen as device 6 without emitting virtual player
 *                    status.  Auto mode never claims 1–3 (Windows VJVision
 *                    defaults to 1, so auto-claiming 1 on the same LAN caused
 *                    claim collisions / CDJ contention).
 *                    1–12 → request that specific device number (1–4 enable
 *                    virtual status sending; 5–12 listen without it).
 *
 * Warm idempotence (Windows 5197ca2 ConsoleBridge parity): if a worker is
 * already running (probing, claiming or listening) this is a no-op returning
 * true — it does NOT restart VirtualCdj and does not reset the snapshot, so
 * toggling LINK back on adopts the warm connection instantly.  deviceName /
 * preferredNumber are ignored while a worker is running (stop() first to change
 * them).  If the worker has exited (error) it is joined and started fresh
 * (DeviceFinder/ConnectionManager stay warm for a fast retry).  Returns false
 * when svc is NULL, another service instance is already active, or the worker
 * thread could not be created.  On success the snapshot already reports
 * enabled=true / listening=false.
 *
 * Claim-rejected retry: if another soft player claims the requested 1–4 slot
 * during discovery, beat-link falls back to 6+.  With an explicit
 * preferredNumber this retries another free 1–4 slot (Windows 5197ca2).  Auto
 * mode never auto-claims 1–3; if 4 was lost it keeps the 6+ listen-only
 * fallback (macOS anti-contention policy).
 */
bool vj_link_start(VJLinkService* svc, const char* deviceName, int preferredNumber);

/**
 * Stop monitoring and join the worker thread.  Idempotent.  Leaves the
 * snapshot in the clean stopped state (enabled=false, error="", players
 * offline).  KEEPS DeviceFinder + ConnectionManager warm for an instant next
 * start (vj_link_destroy releases them).  May block for up to a few seconds if
 * the virtual CDJ is in the middle of its number-claim handshake.
 */
void vj_link_stop(VJLinkService* svc);

/** True while the worker thread is alive (probing, claiming, or listening). */
bool vj_link_running(VJLinkService* svc);

/**
 * Return the latest snapshot as a newly malloc'd UTF-8 JSON string, or NULL if
 * svc is NULL / allocation fails.  The caller owns the string and must release
 * it with vj_link_free_string().  Never blocks on network I/O.
 */
char* vj_link_snapshot(VJLinkService* svc);

/** Free a string returned by vj_link_snapshot().  NULL is ignored. */
void vj_link_free_string(char* s);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* VJ_LINK_MAC_H */
