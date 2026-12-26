# beat-link-cpp (ProDJ Link engine)

VJVision 3.0 uses [beat-link-cpp](https://github.com/daitomanabe/beat-link-cpp) — a C++ port of Deep Symmetry's
`beat-link` (the library behind Beat Link Trigger) — for the additive, read-only ProDJ Link monitor.

- **License:** Eclipse Public License 2.0 (`LICENSE.md`). VJVision's own code remains MIT. The library is kept as a
  separate module, linked through its public headers only. Any modifications to beat-link-cpp files must remain
  available under EPL-2.0 with the copyright/patent/trademark notices intact.
- **Reference revision:** `build/research/beat-link-cpp` shallow clone at upstream commit `0405b47` (2026-01-22,
  "refactor: Convert from C++20 to C++17 for broader compatibility"); dependency revision details are in
  `build/research/beat-link-cpp-build/REPORT.md`.
- **Vendored layout (offline build):** `include/` + `src/` (patched source), `lib/` (MSVC x64 prebuilt static
  libraries: beatlink, fmt, kaitai runtime, utf8proc, miniz) and `deps/` (headers only + licenses for Asio, Kaitai,
  fmt, utf8proc, miniz, stb, sqlite3). The VJVision CMake target links these directly; no ignored `build/` path is
  needed. The prebuilt `.lib` files were produced from the vendored source + patches above; rebuild instructions
  and original dependency sources remain in `build/research/beat-link-cpp-build/REPORT.md` (ignored research tree).

## Local MSVC 2022 x64 portability patches (EPL-2.0 files)

1. `include/beatlink/dbserver/Message.hpp` — `#undef COLOR_MENU/RED/GREEN/BLUE` before the enum to avoid
   `<WinUser.h>` / `<wingdi.h>` macro collisions.
2. `include/beatlink/HandlePool.hpp` — replace C++20 designated initializers in `HandlePool::allocate` with a
   C++17 aggregate initializer.
3. `include/beatlink/SafetyCurtain.hpp` — drop `constexpr` from helpers that use `std::isfinite` (not constexpr in
   MSVC C++17).
4. `win-port/CMakeLists.txt` — compile beatlink with `UTF8PROC_STATIC` (consumer must not import utf8proc as a DLL)
   and use Kaitai's `STRING_ENCODING_TYPE=WIN32API` when building dependencies on Windows.
5. `src/VirtualCdj.cpp` — Windows adapter fix: `GetAdaptersAddresses` resolves the subnet-directed broadcast
   address and the owning NIC's 6-byte MAC for `findBroadcastAddress` / `fillMacAddress` (replaces the previous
   fallback to `255.255.255.255` and all-zero MAC). VJVision links `iphlpapi` for this.
6. `src/VirtualCdj.cpp` — bind the VirtualCdj update socket to `0.0.0.0:50002` on Windows so CDJ broadcast
   status packets are received (binding the unicast local IP misses them). Devices on the real LAN were discovered
   by `DeviceFinder` but no status reached the original unicast-bound socket.
7. `src/VirtualCdj.cpp` — protocol handshake fix: the C++ port reused `HELLO` (0x0a) as the periodic announcement
   and omitted the initial three HELLOs. Use Java beat-link's 54-byte `DEVICE_KEEP_ALIVE` (0x06) template for
   announcements and send the HELLO series before the number claim. Without this, CDJ-3000X devices ignored the
   virtual CDJ and never sent status updates.
8. `include/beatlink/PacketTypes.hpp` — `lookup()` was keyed by `PacketType`, but protocol values are only unique
   per port (`DEVICE_HELLO = 0x0a` collides with `CDJ_STATUS = 0x0a`); status packets on port 50002 were always
   rejected. Look up by an explicit `(port, protocolValue)` table.

## VJVision ProDJ Link latency patches (2026-12-24, later round — EPL-2.0 files)

9. `src/VirtualCdj.cpp` — claim staircase packet spacing `300 ms → 120 ms` (`kClaimStepDelayMs`); the same
   HELLO ×3 + stage1/2/3 ×3 packets still go out, but VirtualCdj init drops from ~3.6 s to ~1.5 s (CDJ-3000X ×2
   real-device verified, device 1 claim + status sender enabled).
10. `src/data/MetadataFinder.cpp` — stop sending `sendMediaQuery` from `recordMount()` (MediaDetails/playlists are
    unused by VJVision). The stock code sent a media query on every 5 Hz status update while MediaDetails were not
    cached; on CDJ-3000X that flood kept the decks reporting `trackId=0` for ~7 s after startup, delaying all
    metadata. Also skip the unused `CUE_LIST` dbserver round trip in `queryMetadata()`, key `activeRequests_` by
    deck + source track (two decks sharing one USB source no longer swallow each other's initial metadata
    request), and keep metadata/covers across the short `trackId=0` flicker (10 s grace before clearing).
11. `src/dbserver/ConnectionManager.cpp` — dbserver port discovery now retries 5× with a 0.25 s × tries backoff
    (was 4× with 1 s × tries, i.e. up to 6 s) and is pre-warmed at console launch.
12. Env-gated diagnostics in `MetadataFinder.cpp`, `ArtFinder.cpp`, `dbserver/Client.cpp`, `VirtualCdj.cpp`:
    `VJVISION_LINK_DEBUG=1` emits `[vjlink]`/`[vjart]` timing traces to stderr (inactive otherwise).

## VJVision ProDJ Link metadata recovery patch (2026-12-27, EPL-2.0 files)

13. `include/beatlink/dbserver/ConnectionManager.hpp` and `src/dbserver/ConnectionManager.cpp` (also mirrored in
    `third_party/beatlink-macos`): a player may answer `0xffff` while its dbserver is still starting (or change
    its port when the dbserver restarts). Treat that as "not ready" instead of caching it: retry the 12523 lookup
    with capped backoff, start a fresh lookup whenever a port is missing/invalid, and drop the cached port when
    opening its TCP connection fails. Previously a cached `65535` produced endless SynSent connections and all
    track metadata stayed at "loading". The Windows prebuilt `beatlink.lib` is unchanged; CMake compiles
    this patched translation unit into VJVision so its object definitions take precedence over the old library
    member.

14. `src/data/MetadataFinder.cpp`: fixed a recursive `hotCacheMutex_` lock when another deck already had the
    same track cached. `updateMetadata()` was called while holding `hotCacheMutex_`; MSVC threw
    "resource deadlock would occur" and the second deck never updated its title/artist. The cached metadata
    is now copied under the lock and applied after releasing it. A metadata reply is also discarded when the
    deck has already switched to a different track reference, so a slow reply cannot overwrite the new track.
    VJVision's visualizer also listens to `BeatFinder` (UDP 50001) and uses the CDJ's actual beat packets for
    its pulse/flash envelope when they are arriving; audio beat tracking remains the fallback.

15. `src/data/BeatGridFinder.cpp` (started by TimeFinder): same cached-track recursive-lock fix. Once the
    MetadataFinder deadlock was removed, two decks sharing a track reached this finder's `updateBeatGrid()`
    under `hotCacheMutex_` and threw "resource deadlock would occur" on every metadata update; copy the grid
    first, release the lock, then apply it.

VJVision-side (`src/link/prodjlink_service.cpp`, `src/ui/console_bridge.cpp`): the whole worker is **warmed at
console launch**; `停止监听` hides the data but keeps the connection warm for instant re-enable (released on app
exit). If a claim is rejected because another soft player (e.g. the Mac VJVision) holds the chosen number, the
service retries another free 1–4 slot and logs the actual device number. Artwork falls back to the metadata track
id while status `trackId` is 0 so covers arrive together with the title.

## Windows runtime notes

- `VirtualCdj::start()` probes for devices for up to ~100 s; VJVision's `ProDjLinkService` first checks
  `DeviceFinder` for up to 3 s and fails fast when the LAN has no ProDJ Link players.
- Windows broadcast-address / adapter MAC discovery is implemented via `GetAdaptersAddresses`; multi-adapter
  selection follows the local address chosen by Asio.
- `VirtualCdj` auto-selects a free device number 1–4 from the discovered players and enables virtual status
  sending; with none free it listens as device 6. If the chosen number is claimed by another soft player during
  startup, VJVision retries another free 1–4 slot (collision recovery, logged).
- The ProDJ Link worker is started at console launch and kept warm when LINK is toggled off, so re-enabling is
  instant (CDJ-3000X ×2: first title/artist/duration/cover ~2 s after enable; re-enable instant vs 9–15 s before).
- Debug: set `VJVISION_LINK_DEBUG=1` and redirect stderr to capture `[vjlink]`/`[vjart]` timing lines.
- **Real hardware verified 2026-12-24:** two CDJ-3000X players (device 2 at <LAN-IP-A> and device 3 at
  <LAN-IP-B>) on the local LAN. VJVision auto-selected free device 1, received status for both players, and
  fetched title, artist, BPM, duration, playback position and artwork. Log evidence is in
  `build/Release/data/console.log` on the build machine. Other firmware/device-number layouts remain untested.
- Networking uses UDP 50000/50001/50002 and the player dbserver (TCP 12523) for metadata/artwork. It is unrelated to
  the WebView2 console bridge, which is strictly in-process with no ports.
