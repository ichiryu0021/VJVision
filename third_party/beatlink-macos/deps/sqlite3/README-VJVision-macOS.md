# SQLite 3.45.0 amalgamation (macOS vendored copy)

This directory is the **public-domain** SQLite 3.45.0 amalgamation
(`sqlite3.c`, `sqlite3.h`, `sqlite3ext.h`) used by the macOS build of
beat-link-cpp in VJVision 3.0.

- Upstream project: https://www.sqlite.org/ (https://www.sqlite.org/copyright.html)
- Source archive: `https://www.sqlite.org/2024/sqlite-amalgamation-3450000.zip`
  (downloaded 2026-12-24 for the macOS build; the same version is fetched by
  beat-link-cpp commit 0405b47's `CMakeLists.txt`).
- The pre-existing Windows tree only carried `sqlite3.h` and linked a prebuilt
  SQLite inside the app; the macOS copy adds the matching `sqlite3.c` so
  `libbeatlink_macos.a` is self-contained and no `-lsqlite3` is required.
- Compiled with `-DSQLITE_ENABLE_FTS5 -DSQLITE_ENABLE_JSON1
  -DSQLITE_THREADSAFE=1` (matching upstream beat-link-cpp's CMake target).
- SQLite is in the public domain; no license file is required or shipped by
  upstream. `sqlite3ext.h` is included for completeness.
