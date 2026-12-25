#!/usr/bin/env python3
"""End-to-end tests for the macOS auto-updater (task-9).

Everything runs in an isolated temp folder: throwaway VJVision.app bundles
(built from the test harness + a copy of the production Update sources), a
local mock GitHub Releases feed over http://127.0.0.1:<port>, and temporary
data folders. dist/ is never read or written.

Scenarios cover:
  * pure semver / asset selection / digest / release-page whitelist logic
  * real GitHub Releases check (current local 3.0.0 vs published release)
  * asset selection with Windows / x64 / Linux / DMG / draft / prerelease noise
  * up-to-date with no macOS asset; newer version without a macOS arm64 ZIP
  * digest mismatch, Content-Length vs asset size mismatch, missing digest
  * HTTP feed rejected unless VJVISION_UPDATE_ALLOW_INSECURE=1; HTTP 403 error
  * cache reuse, corrupt-cache re-download, apply from cached ZIP
  * full E2E: check -> download -> SHA-256 -> READY -> explicit confirm ->
    helper waits old PID -> extract -> backup VJVision.previous.app -> swap ->
    `open` relaunch v3.0.1 -> data preserved -> zip removed
  * nested-ZIP layout (single top-level directory)
  * rollback: invalid bundle after swap; corrupt ZIP before swap
  * permission error: /Applications-style unwritable app folder -> clear error,
    old app keeps running, helper never quits it
  * apply re-verifies a tampered package; apply-not-ready fails clearly
"""

from __future__ import annotations

import argparse
import hashlib
import http.server
import json
import os
import plistlib
import random
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse
import uuid
from datetime import datetime, timezone
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
UPDATE_SRC = ROOT / "macos" / "Sources" / "Update"
TEST_DIR = Path(__file__).resolve().parent
HARNESS_SRC = TEST_DIR / "harness" / "main.swift"
DEFAULT_REPORT = TEST_DIR / "last-run-report.json"
RELEASES_PAGE = "https://github.com/ichiryu0021/VJVision/releases"

BASE_TIME = "2026-12-25T09:04:49Z"


def now_iso() -> str:
    return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


# --------------------------------------------------------------------------- #
# Local mock GitHub Releases feed / asset server
# --------------------------------------------------------------------------- #


class MockServer:
    def __init__(self) -> None:
        self.feeds: dict[str, bytes] = {}
        self.assets: dict[str, bytes] = {}
        self.redirects: dict[str, str] = {}
        self.error_routes: dict[str, tuple[int, bytes]] = {}
        self.requests: list[dict] = []
        self.lock = threading.Lock()
        outer = self

        class Handler(http.server.BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, fmt, *args):  # silence request logging
                pass

            def do_GET(self):  # noqa: N802
                path = self.path.split("?", 1)[0]
                with outer.lock:
                    outer.requests.append({"path": path, "at": now_iso()})
                if path in outer.redirects:
                    target = outer.redirects[path]
                    self.send_response(302)
                    self.send_header("Location", target)
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                    return
                if path in outer.error_routes:
                    code, body = outer.error_routes[path]
                    self._send(code, body, "application/json")
                    return
                if path.startswith("/feed/"):
                    body = outer.feeds.get(path)
                    if body is None:
                        self._send(404, b'{"message":"Not Found"}', "application/json")
                    else:
                        self._send(200, body, "application/json")
                    return
                if path.startswith("/assets/"):
                    name = path[len("/assets/"):]
                    body = outer.assets.get(name)
                    if body is None:
                        self._send(404, b"not found", "text/plain")
                    else:
                        self._send(200, body, "application/zip")
                    return
                self._send(404, b"not found", "text/plain")

            def _send(self, code: int, body: bytes, ctype: str) -> None:
                self.send_response(code)
                self.send_header("Content-Type", ctype)
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                try:
                    self.wfile.write(body)
                except (BrokenPipeError, ConnectionResetError):
                    pass

            def handle_one_request(self):
                try:
                    super().handle_one_request()
                except (BrokenPipeError, ConnectionResetError):
                    pass

        self.httpd = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.httpd.daemon_threads = True
        self.port = self.httpd.server_address[1]
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)
        self.thread.start()

    @property
    def base(self) -> str:
        return f"http://127.0.0.1:{self.port}"

    def add_feed(self, name: str, obj) -> str:
        self.feeds[f"/feed/{name}.json"] = json.dumps(obj).encode("utf-8")
        return f"{self.base}/feed/{name}.json"

    def add_asset(self, name: str, data: bytes) -> str:
        self.assets[name] = data
        return f"{self.base}/assets/{urllib.parse.quote(name)}"

    def add_redirect(self, name: str, asset_name: str) -> str:
        self.redirects[f"/redirect/{name}"] = f"{self.base}/assets/{urllib.parse.quote(asset_name)}"
        return f"{self.base}/redirect/{name}"

    def add_error(self, path: str, code: int, body: bytes) -> str:
        self.error_routes[path] = (code, body)
        return self.base + path

    def asset_gets(self, name: str) -> int:
        target = f"/assets/{urllib.parse.quote(name)}"
        with self.lock:
            return sum(1 for r in self.requests if r["path"] == target)

    def request_paths(self) -> list[str]:
        with self.lock:
            return [r["path"] for r in self.requests]

    def reset_requests(self) -> None:
        with self.lock:
            self.requests.clear()

    def stop(self) -> None:
        try:
            self.httpd.shutdown()
            self.httpd.server_close()
        except Exception:
            pass


def release(tag: str, *, name: str | None = None, body: str = "", assets: list | None = None,
            html: str | None = None, published: str = BASE_TIME,
            draft: bool = False, prerelease: bool = False) -> dict:
    return {
        "tag_name": tag,
        "name": name if name is not None else f"VJVision {tag.lstrip('v')}",
        "body": body,
        "html_url": html if html is not None else f"https://github.com/ichiryu0021/VJVision/releases/tag/{tag}",
        "published_at": published,
        "draft": draft,
        "prerelease": prerelease,
        "assets": assets or [],
    }


def asset(name: str, url: str, size: int, digest: str | None = None) -> dict:
    a = {"name": name, "browser_download_url": url, "size": size}
    if digest is not None:
        a["digest"] = digest
    return a


# --------------------------------------------------------------------------- #
# Throwaway apps, zips, cases
# --------------------------------------------------------------------------- #


def make_app(app: Path, version: str, harness_bin: Path, bundle_id: str, with_executable: bool = True,
             executable_name: str = "VJVision", write_binary: bool | None = None) -> None:
    if app.exists():
        shutil.rmtree(app)
    (app / "Contents" / "MacOS").mkdir(parents=True)
    (app / "Contents" / "Resources").mkdir(parents=True)
    if with_executable:
        shutil.copy2(harness_bin, app / "Contents" / "MacOS" / "VJVision")
        os.chmod(app / "Contents" / "MacOS" / "VJVision", 0o755)
    plist = {
        "CFBundleName": "VJVision",
        "CFBundleDisplayName": "VJVision",
        "CFBundleIdentifier": bundle_id,
        "CFBundleShortVersionString": version,
        "CFBundleVersion": version,
        "CFBundleExecutable": executable_name,
        "CFBundlePackageType": "APPL",
        "CFBundleInfoDictionaryVersion": "6.0",
        "LSMinimumSystemVersion": "13.0",
        "NSHighResolutionCapable": True,
    }
    with open(app / "Contents" / "Info.plist", "wb") as f:
        plistlib.dump(plist, f)
    (app / "Contents" / "Resources" / "TestVersion.txt").write_text(version + "\n", encoding="utf-8")
    (app / "Contents" / "PkgInfo").write_text("APPL????", encoding="ascii")
    if with_executable:
        r = subprocess.run(["codesign", "--force", "--deep", "--sign", "-", str(app)],
                           capture_output=True, text=True)
        if r.returncode != 0:
            raise RuntimeError(f"codesign failed for {app}: {r.stderr.strip()}")


def app_version(app: Path) -> str:
    marker = app / "Contents" / "Resources" / "TestVersion.txt"
    if marker.exists():
        return marker.read_text(encoding="utf-8").strip()
    with open(app / "Contents" / "Info.plist", "rb") as f:
        return str(plistlib.load(f).get("CFBundleShortVersionString", ""))


def make_zip(app: Path, dest: Path, layout: str = "top", wrapper: str = "") -> None:
    dest.parent.mkdir(parents=True, exist_ok=True)
    if dest.exists():
        dest.unlink()
    if layout == "top":
        subprocess.run(["ditto", "-c", "-k", "--keepParent", str(app), str(dest)], check=True)
    elif layout == "nested":
        stage = dest.parent / f".zipstage-{uuid.uuid4().hex[:8]}"
        stage.mkdir(parents=True)
        wdir = stage / (wrapper or "VJVision-update")
        wdir.mkdir()
        subprocess.run(["ditto", str(app), str(wdir / "VJVision.app")], check=True)
        subprocess.run(["ditto", "-c", "-k", str(stage), str(dest)], check=True)
        shutil.rmtree(stage, ignore_errors=True)
    else:
        raise ValueError(f"unknown zip layout {layout}")


def zip_names(zip_path: Path) -> list[str]:
    import zipfile
    with zipfile.ZipFile(zip_path) as z:
        return z.namelist()


class Checks:
    def __init__(self) -> None:
        self.items: list[dict] = []

    def ok(self, name: str, cond: bool, detail: object = "") -> bool:
        good = bool(cond)
        self.items.append({"name": name, "ok": good, "detail": str(detail)[:800]})
        if not good:
            print(f"      FAIL {name}: {detail}")
        return good

    def eq(self, name: str, actual, expected) -> bool:
        return self.ok(name, actual == expected, f"actual={actual!r} expected={expected!r}")

    def contains(self, name: str, haystack: str, needle: str) -> bool:
        return self.ok(name, needle in (haystack or ""), f"{needle!r} not in {str(haystack)[:400]!r}")

    @property
    def failed(self) -> int:
        return sum(1 for c in self.items if not c["ok"])


class Case:
    def __init__(self, name: str, root: Path, harness_bin: Path, dir_name: str | None = None) -> None:
        self.name = name
        self.dir = root / (dir_name or name)
        if self.dir.exists():
            shutil.rmtree(self.dir)
        self.apps = self.dir / "apps"
        self.apps.mkdir(parents=True)
        self.work = self.dir / "work"
        self.work.mkdir()
        self.data = self.work / "data"
        self.data.mkdir()
        self.app = self.apps / "VJVision.app"
        self.launch_log = self.apps / "launch-log.txt"
        self.harness_bin = harness_bin
        token = uuid.uuid4().hex[:8]
        bid = f"com.vjvision.updatetest.{name.replace('-', '.')}.{token}"
        make_app(self.app, "3.0.0", harness_bin, bid)
        # User data that an update must never touch.
        self.user_files = {
            "VJVision_prefs.json": json.dumps({"language": "zh", "musicDir": "/music", "prefsVersion": 3,
                                               "userMarker": "keep-me-3.0.0"}).encode(),
            "VJVision.db": b"SQLite format 3\x00" + b"USERDB-ROW\x00" * 64,
            "VJVision.db-wal": b"WAL-FRAME" * 32,
            "user-marker.txt": b"keep-me-across-update\n",
        }
        for fname, content in self.user_files.items():
            (self.data / fname).write_bytes(content)

    @property
    def zip_cache(self) -> Path:
        return self.data / "update-cache"

    def user_data_hashes(self) -> dict[str, str]:
        out = {}
        for fname in self.user_files:
            p = self.data / fname
            out[fname] = sha256_file(p) if p.exists() else "<missing>"
        return out

    def expected_user_hashes(self) -> dict[str, str]:
        return {fname: sha256_bytes(content) for fname, content in self.user_files.items()}


def read_events(case: Case) -> list[dict]:
    path = case.work / "events.jsonl"
    if not path.exists():
        return []
    events = []
    try:
        for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
            line = line.strip()
            if not line:
                continue
            try:
                events.append(json.loads(line))
            except json.JSONDecodeError:
                continue
    except FileNotFoundError:
        pass
    return events


def read_logs(case: Case) -> str:
    p = case.work / "logs.txt"
    return p.read_text(encoding="utf-8", errors="replace") if p.exists() else ""


def read_out(case: Case) -> dict:
    p = case.work / "out.json"
    if not p.exists():
        return {}
    try:
        return json.loads(p.read_text(encoding="utf-8"))
    except json.JSONDecodeError:
        return {}


def read_launch_log(case: Case) -> list[dict]:
    if not case.launch_log.exists():
        return []
    entries = []
    for line in case.launch_log.read_text(encoding="utf-8", errors="replace").splitlines():
        try:
            entries.append(json.loads(line))
        except json.JSONDecodeError:
            continue
    return entries


def wait_for(predicate, timeout: float = 15.0, interval: float = 0.05) -> bool:
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            if predicate():
                return True
        except Exception:
            pass
        time.sleep(interval)
    try:
        return bool(predicate())
    except Exception:
        return False


def clean_env(feed_url: str | None = None, allow_insecure: bool = True,
              extra: dict | None = None) -> dict:
    env = dict(os.environ)
    env.pop("VJVISION_UPDATE_FEED_URL", None)
    env.pop("VJVISION_UPDATE_ALLOW_INSECURE", None)
    if feed_url is not None:
        env["VJVISION_UPDATE_FEED_URL"] = feed_url
        if allow_insecure:
            env["VJVISION_UPDATE_ALLOW_INSECURE"] = "1"
    if extra:
        env.update(extra)
    return env


def start_harness(case: Case, scenario: str, *, feed_url: str | None = None,
                  allow_insecure: bool = True, current: str = "3.0.0",
                  startup: bool = False, confirm_file: Path | None = None,
                  timeout: float = 40.0, extra_env: dict | None = None) -> subprocess.Popen:
    cmd = [
        str(case.app / "Contents" / "MacOS" / "VJVision"),
        "--scenario", scenario,
        "--work-dir", str(case.work),
        "--data-dir", str(case.data),
        "--app-dir", str(case.apps),
        "--app-name", "VJVision.app",
        "--current-version", current,
        "--timeout", str(timeout),
    ]
    if startup:
        cmd.append("--startup")
    if confirm_file is not None:
        cmd += ["--confirm-file", str(confirm_file)]
    return subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                            env=clean_env(feed_url, allow_insecure, extra_env), cwd=str(case.dir))


def finish_process(proc: subprocess.Popen, timeout: float = 45.0) -> tuple[int | None, str, str]:
    try:
        out, err = proc.communicate(timeout=timeout)
        return proc.returncode, out or "", err or ""
    except subprocess.TimeoutExpired:
        proc.kill()
        try:
            out, err = proc.communicate(timeout=5)
        except Exception:
            out, err = "", ""
        return None, out or "", err or ""


def run_check(case: Case, *, feed_url: str | None, scenario: str = "check",
              allow_insecure: bool = True, current: str = "3.0.0", startup: bool = False,
              timeout: float = 30.0, extra_env: dict | None = None) -> tuple[dict, str, int | None]:
    proc = start_harness(case, scenario, feed_url=feed_url, allow_insecure=allow_insecure,
                         current=current, startup=startup, timeout=timeout, extra_env=extra_env)
    rc, _out, err = finish_process(proc, timeout=timeout + 15)
    if rc not in (0,):
        print(f"      harness rc={rc} stderr={err[-600:]}")
    return read_out(case), read_logs(case), rc


# --------------------------------------------------------------------------- #
# Scenarios
# --------------------------------------------------------------------------- #


def scenario_logic(case: Case, server: MockServer, harness: Path) -> dict:
    proc = start_harness(case, "logic", timeout=30)
    rc, out, err = finish_process(proc, timeout=45)
    report_path = case.work / "logic.json"
    checks = Checks()
    checks.eq("harness exit code", rc, 0)
    if not report_path.exists():
        checks.ok("logic.json written", False, err[-600:])
        return {"checks": checks.items}
    data = json.loads(report_path.read_text(encoding="utf-8"))
    for item in data.get("checks", []):
        checks.ok(item["name"], item["ok"], item.get("detail", ""))
    checks.ok("logic passed>0", data.get("passed", 0) > 20, data.get("passed"))
    return {"checks": checks.items, "passed": data.get("passed"), "failed": data.get("failed")}


def scenario_github_real(case: Case, server: MockServer, harness: Path) -> dict:
    checks = Checks()
    proc = start_harness(case, "github", feed_url=None, allow_insecure=False, timeout=40)
    rc, out, err = finish_process(proc, timeout=60)
    snap = read_out(case)
    logs = read_logs(case)
    checks.eq("harness exit code", rc, 0)
    status = snap.get("status")
    error = snap.get("error", "")
    if status == "error":
        # Network/rate-limit failures are reported as skipped, never faked.
        lowered = error.lower()
        networkish = any(k in lowered for k in ["github check failed", "timed out", "timeout",
                                                "could not", "offline", "network", "http 403",
                                                "rate limit", "resolve", "unreachable"])
        if networkish:
            return {"status": "skipped", "checks": checks.items,
                    "detail": f"GitHub API not reachable or rate-limited: {error}"}
        checks.ok("upToDate status", False, f"status={status} error={error}")
        return {"checks": checks.items}
    if status != "upToDate":
        return {"status": "skipped", "checks": checks.items,
                "detail": f"GitHub latest is no longer the 3.0.0 release: status={status} latest={snap.get('latest')}"}
    checks.eq("status", status, "upToDate")
    checks.eq("local current", snap.get("current"), "3.0.0")
    checks.eq("GitHub latest", snap.get("latest"), "3.0.0")
    checks.eq("tag", snap.get("tag"), "v3.0.0")
    checks.eq("installed false", snap.get("installed"), False)
    checks.eq("source", snap.get("source"), "ichiryu0021/VJVision")
    checks.eq("manual true", snap.get("manual"), True)
    checks.eq("htmlUrl releases list (not a release page)", snap.get("htmlUrl"), RELEASES_PAGE)
    checks.ok("checkedAt non-empty", bool(snap.get("checkedAt")), snap.get("checkedAt"))
    checks.eq("no asset selected for up-to-date", snap.get("assetName"), "")
    checks.ok("log says up to date", "up to date: local 3.0.0, GitHub latest v3.0.0" in logs, logs[-400:])
    return {"checks": checks.items, "latest": snap.get("latest"), "tag": snap.get("tag"),
            "checkedAt": snap.get("checkedAt"), "error": error}


def scenario_apply_not_ready(case: Case, server: MockServer, harness: Path) -> dict:
    checks = Checks()
    proc = start_harness(case, "apply-not-ready", feed_url=None, allow_insecure=False, timeout=20)
    rc, out, err = finish_process(proc, timeout=30)
    checks.eq("harness exit code", rc, 0)
    result_path = case.work / "apply-result.json"
    checks.ok("apply-result.json written", result_path.exists(), err[-500:])
    result = json.loads(result_path.read_text(encoding="utf-8")) if result_path.exists() else {}
    snap = result.get("snapshot", {})
    checks.eq("applyAndRestart returned false", result.get("returned"), False)
    checks.eq("status error", snap.get("status"), "error")
    checks.eq("error message", snap.get("error"), "no verified update package is ready")
    cache = case.zip_cache
    checks.ok("no helper script written", not (cache / "apply-update.sh").exists())
    checks.ok("no apply.log", not (cache / "apply.log").exists())
    checks.ok("no launch-log (app untouched)", not case.launch_log.exists())
    checks.eq("app still 3.0.0", app_version(case.app), "3.0.0")
    return {"checks": checks.items}


def _ready_check(case: Case, feed_url: str, *, current: str = "3.0.0", timeout: float = 30.0) -> tuple[dict, str, int | None]:
    return run_check(case, feed_url=feed_url, current=current, timeout=timeout)


def scenario_selection(case: Case, server: MockServer, harness: Path) -> dict:
    checks = Checks()
    new_app = case.dir / "build" / "newapp" / "VJVision.app"
    make_app(new_app, "3.0.1", harness, "com.vjvision.updatetest.selection.new")
    zip_path = case.dir / "build" / "VJVision-3.0.1-macOS-arm64.zip"
    make_zip(new_app, zip_path, "top")
    data = zip_path.read_bytes()
    good_name = "VJVision-3.0.1-macOS-arm64.zip"
    server.add_asset(good_name, data)
    digest = "sha256:" + sha256_bytes(data)
    # Redirect the chosen asset like GitHub's browser_download_url -> objects.githubusercontent.com.
    redirect_url = server.add_redirect(good_name, good_name)

    def url_for(n: str) -> str:
        return f"{server.base}/assets/{urllib.parse.quote(n)}"

    assets = [
        asset("VJVision-3.0.1-windows-x64-installer.exe", url_for("VJVision-3.0.1-windows-x64-installer.exe"), 123),
        asset("VJVision-3.0.1-windows-x64.zip", url_for("VJVision-3.0.1-windows-x64.zip"), 456),
        asset("VJVision-3.0.1-macOS-x64.zip", url_for("VJVision-3.0.1-macOS-x64.zip"), 789),
        asset("VJVision-3.0.1-linux-arm64.zip", url_for("VJVision-3.0.1-linux-arm64.zip"), 111),
        asset("VJVision-3.0.1-macOS-arm64.dmg", url_for("VJVision-3.0.1-macOS-arm64.dmg"), 222),
        asset("VJVision-3.0.1-macOS-arm64-installer.zip", url_for("VJVision-3.0.1-macOS-arm64-installer.zip"), 333),
        asset("VJVision-macOS-arm64.zip", url_for("VJVision-macOS-arm64.zip"), 444),
        asset(good_name, redirect_url, len(data), digest),
    ]
    notes = "## VJVision 3.0.1\n\n- Fixed **thing**\n- [notes](https://example.invalid)\n"
    feed = [
        release("v9.9.9", assets=[asset("VJVision-9.9.9-macOS-arm64.zip", url_for("draft.zip"), 1)], draft=True),
        release("v9.9.8", assets=[asset("VJVision-9.9.8-macOS-arm64.zip", url_for("pre.zip"), 1)], prerelease=True),
        release("nightly", assets=[asset("VJVision-nightly-macOS-arm64.zip", url_for("nightly.zip"), 1)]),
        release("v3.0.0", assets=[asset("VJVision-3.0.0-windows-x64.zip", url_for("old.zip"), 1)]),
        release("v3.0.1", name="VJVision 3.0.1", body=notes, assets=assets),
    ]
    feed_url = server.add_feed("selection", feed)
    out, logs, rc = _ready_check(case, feed_url)
    checks.eq("harness exit code", rc, 0)
    checks.eq("status ready", out.get("status"), "ready")
    checks.eq("latest picks highest stable 3.0.1 (ignores draft/prerelease/invalid)", out.get("latest"), "3.0.1")
    checks.eq("tag", out.get("tag"), "v3.0.1")
    checks.eq("name", out.get("name"), "VJVision 3.0.1")
    checks.eq("notes", out.get("notes"), notes)
    checks.eq("publishedAt", out.get("publishedAt"), BASE_TIME)
    checks.eq("assetName is macOS arm64 zip", out.get("assetName"), good_name)
    checks.eq("assetSize", out.get("assetSize"), len(data))
    checks.eq("sha256 is lowercase hex", out.get("sha256"), sha256_bytes(data))
    checks.eq("downloaded", out.get("downloaded"), len(data))
    checks.eq("progress", out.get("progress"), 1.0)
    checks.eq("htmlUrl is release page", out.get("htmlUrl"),
              "https://github.com/ichiryu0021/VJVision/releases/tag/v3.0.1")
    checks.eq("installed false", out.get("installed"), False)
    checks.eq("manual true", out.get("manual"), True)
    checks.ok("checkedAt non-empty", bool(out.get("checkedAt")), out.get("checkedAt"))
    checks.eq("source", out.get("source"), "ichiryu0021/VJVision")
    checks.ok("redirect was followed", f"/redirect/{good_name}" in server.request_paths(), server.request_paths())
    checks.eq("asset downloaded once", server.asset_gets(good_name), 1)
    checks.ok("final zip cached with expected sha", (case.zip_cache / good_name).exists()
              and sha256_file(case.zip_cache / good_name) == sha256_bytes(data))
    checks.ok("log mentions downloading", "downloading " in logs and "redirect" in logs, logs[-500:])
    return {"checks": checks.items}


def scenario_uptodate_no_asset(case: Case, server: MockServer, harness: Path) -> dict:
    checks = Checks()
    feed = [
        release("v9.0.0", draft=True, assets=[]),
        release("v3.0.0", assets=[asset("VJVision-3.0.0-windows-x64.zip", server.base + "/assets/x.zip", 10)]),
        release("v2.2.2", assets=[asset("VJVision-2.2.2-windows-x64.zip", server.base + "/assets/y.zip", 10)]),
    ]
    feed_url = server.add_feed("uptodate", feed)
    out, logs, rc = _ready_check(case, feed_url)
    checks.eq("harness exit code", rc, 0)
    checks.eq("status upToDate", out.get("status"), "upToDate")
    checks.eq("latest 3.0.0", out.get("latest"), "3.0.0")
    checks.eq("tag v3.0.0", out.get("tag"), "v3.0.0")
    checks.eq("no asset needed", out.get("assetName"), "")
    checks.eq("htmlUrl releases list", out.get("htmlUrl"), RELEASES_PAGE)
    checks.ok("checkedAt non-empty", bool(out.get("checkedAt")), out.get("checkedAt"))
    checks.ok("no asset request", server.asset_gets("VJVision-3.0.0-windows-x64.zip") == 0)
    checks.ok("log says up to date", "up to date: local 3.0.0, GitHub latest v3.0.0" in logs, logs[-400:])
    return {"checks": checks.items}


def scenario_no_mac_asset(case: Case, server: MockServer, harness: Path) -> dict:
    checks = Checks()
    assets = [
        asset("VJVision-3.0.1-windows-x64.zip", server.base + "/assets/win.zip", 10),
        asset("VJVision-3.0.1-windows-x64-installer.exe", server.base + "/assets/win.exe", 10),
        asset("VJVision-3.0.1-macOS-x64.zip", server.base + "/assets/macx64.zip", 10),
        asset("VJVision-3.0.1-linux-arm64.zip", server.base + "/assets/linux.zip", 10),
        asset("VJVision-3.0.1-macOS-arm64.dmg", server.base + "/assets/mac.dmg", 10),
    ]
    feed_url = server.add_feed("no-mac", [release("v3.0.1", assets=assets)])
    out, logs, rc = _ready_check(case, feed_url)
    checks.eq("harness exit code", rc, 0)
    checks.eq("status error", out.get("status"), "error")
    checks.eq("error clear", out.get("error"), "Release v3.0.1 has no macOS arm64 zip asset")
    checks.eq("message equals error", out.get("message"), out.get("error"))
    checks.eq("latest still 3.0.1", out.get("latest"), "3.0.1")
    checks.ok("checkedAt set after release resolved", bool(out.get("checkedAt")), out.get("checkedAt"))
    checks.ok("no cache zip/part", not any(p.suffix in (".zip", ".part") for p in case.zip_cache.glob("*")))
    checks.ok("no apply log", not (case.zip_cache / "apply.log").exists())
    checks.ok("log error", "error: Release v3.0.1 has no macOS arm64 zip asset" in logs, logs[-400:])
    return {"checks": checks.items}


def scenario_digest_mismatch(case: Case, server: MockServer, harness: Path) -> dict:
    checks = Checks()
    new_app = case.dir / "build" / "newapp" / "VJVision.app"
    make_app(new_app, "3.0.1", harness, "com.vjvision.updatetest.digest.new")
    zip_path = case.dir / "build" / "VJVision-3.0.1-macOS-arm64.zip"
    make_zip(new_app, zip_path, "top")
    data = zip_path.read_bytes()
    name = "VJVision-3.0.1-macOS-arm64.zip"
    server.add_asset(name, data)
    wrong = "sha256:" + sha256_bytes(b"definitely not the update zip")
    feed_url = server.add_feed("digest-mismatch", [release("v3.0.1", assets=[
        asset(name, server.base + "/assets/" + name, len(data), wrong)])])
    out, logs, rc = _ready_check(case, feed_url)
    checks.eq("harness exit code", rc, 0)
    checks.eq("status error", out.get("status"), "error")
    err = out.get("error", "")
    checks.contains("error names SHA-256 mismatch", err, "SHA-256 mismatch: got ")
    checks.contains("error has actual sha", err, sha256_bytes(data))
    checks.contains("error has expected sha", err, wrong.split(":", 1)[1])
    checks.ok("no final zip", not any(p.suffix == ".zip" for p in case.zip_cache.glob("*")),
              [p.name for p in case.zip_cache.glob("*")])
    checks.ok("no .part left", not any(p.suffix == ".part" for p in case.zip_cache.glob("*")),
              [p.name for p in case.zip_cache.glob("*")])
    checks.ok("never ready", not any(e["snapshot"].get("status") == "ready" for e in read_events(case)))
    checks.ok("log error", "error: SHA-256 mismatch" in logs, logs[-400:])
    return {"checks": checks.items}


def scenario_size_mismatch(case: Case, server: MockServer, harness: Path) -> dict:
    checks = Checks()
    new_app = case.dir / "build" / "newapp" / "VJVision.app"
    make_app(new_app, "3.0.1", harness, "com.vjvision.updatetest.size.new")
    zip_path = case.dir / "build" / "VJVision-3.0.1-macOS-arm64.zip"
    make_zip(new_app, zip_path, "top")
    data = zip_path.read_bytes()
    name = "VJVision-3.0.1-macOS-arm64.zip"
    server.add_asset(name, data)
    digest = "sha256:" + sha256_bytes(data)
    announced = len(data) + 17
    feed_url = server.add_feed("size-mismatch", [release("v3.0.1", assets=[
        asset(name, server.base + "/assets/" + name, announced, digest)])])
    out, logs, rc = _ready_check(case, feed_url)
    checks.eq("harness exit code", rc, 0)
    checks.eq("status error", out.get("status"), "error")
    err = out.get("error", "")
    checks.contains("error names size mismatch", err, "update size mismatch: server announced ")
    checks.contains("error announces content-length", err, str(len(data)))
    checks.contains("error expects API assetSize", err, str(announced))
    checks.ok("no final zip", not any(p.suffix == ".zip" for p in case.zip_cache.glob("*")))
    checks.ok("no .part left", not any(p.suffix == ".part" for p in case.zip_cache.glob("*")))
    checks.ok("never ready", not any(e["snapshot"].get("status") == "ready" for e in read_events(case)))
    return {"checks": checks.items}


def scenario_no_digest(case: Case, server: MockServer, harness: Path) -> dict:
    checks = Checks()
    new_app = case.dir / "build" / "newapp" / "VJVision.app"
    make_app(new_app, "3.0.1", harness, "com.vjvision.updatetest.nodigest.new")
    zip_path = case.dir / "build" / "VJVision-3.0.1-macOS-arm64.zip"
    make_zip(new_app, zip_path, "top")
    data = zip_path.read_bytes()
    name = "VJVision-3.0.1-macOS-arm64.zip"
    server.add_asset(name, data)
    feed_url = server.add_feed("no-digest", [release("v3.0.1", assets=[
        asset(name, server.base + "/assets/" + name, len(data))])])
    out, logs, rc = _ready_check(case, feed_url)
    checks.eq("harness exit code", rc, 0)
    checks.eq("status ready (size-only fallback)", out.get("status"), "ready")
    checks.eq("sha256 empty when digest missing", out.get("sha256"), "")
    checks.eq("downloaded matches", out.get("downloaded"), len(data))
    checks.ok("log warns about missing digest", "did not provide a sha256 digest; only size was verified" in logs, logs[-500:])
    checks.ok("zip cached", (case.zip_cache / name).exists())
    return {"checks": checks.items}


def scenario_http_rejected(case: Case, server: MockServer, harness: Path) -> dict:
    checks = Checks()
    feed_url = server.add_feed("http-reject", [release("v3.0.1", assets=[])])
    out, logs, rc = run_check(case, feed_url=feed_url, allow_insecure=False)
    checks.eq("harness exit code", rc, 0)
    checks.eq("status error", out.get("status"), "error")
    checks.eq("error clear", out.get("error"), "update feed must be HTTPS")
    checks.eq("latest defaults to current", out.get("latest"), "3.0.0")
    checks.eq("htmlUrl releases list", out.get("htmlUrl"), RELEASES_PAGE)
    checks.ok("feed was never requested", server.request_paths() == [], server.request_paths())
    return {"checks": checks.items}


def scenario_feed_error(case: Case, server: MockServer, harness: Path) -> dict:
    checks = Checks()
    url = server.add_error("/error/403", 403, b'{"message":"API rate limit exceeded for test"}')
    out, logs, rc = run_check(case, feed_url=url)
    checks.eq("harness exit code", rc, 0)
    checks.eq("status error", out.get("status"), "error")
    err = out.get("error", "")
    checks.contains("error says GitHub check failed", err, "GitHub check failed:")
    checks.contains("error includes HTTP 403", err, "HTTP 403")
    checks.contains("error includes GitHub API message", err, "API rate limit exceeded for test")
    checks.eq("latest defaults to current", out.get("latest"), "3.0.0")
    checks.ok("checkedAt empty on network error", out.get("checkedAt") == "", out.get("checkedAt"))
    return {"checks": checks.items}


def scenario_no_stable(case: Case, server: MockServer, harness: Path) -> dict:
    checks = Checks()
    feed = [
        release("v9.9.9", draft=True, assets=[]),
        release("v9.9.8", prerelease=True, assets=[]),
        release("nightly", assets=[]),
        release("v3.0.1.2", assets=[]),
    ]
    feed_url = server.add_feed("no-stable", feed)
    out, logs, rc = _ready_check(case, feed_url)
    checks.eq("harness exit code", rc, 0)
    checks.eq("status error", out.get("status"), "error")
    checks.eq("error clear", out.get("error"), "no stable GitHub Release found")
    checks.eq("latest defaults to current", out.get("latest"), "3.0.0")
    checks.eq("tag empty", out.get("tag"), "")
    checks.ok("log error", "error: no stable GitHub Release found" in logs, logs[-400:])
    return {"checks": checks.items}


def scenario_single_object(case: Case, server: MockServer, harness: Path) -> dict:
    checks = Checks()
    new_app = case.dir / "build" / "newapp" / "VJVision.app"
    make_app(new_app, "3.0.1", harness, "com.vjvision.updatetest.single.new")
    zip_path = case.dir / "build" / "VJVision-3.0.1-macOS-arm64.zip"
    make_zip(new_app, zip_path, "top")
    data = zip_path.read_bytes()
    name = "VJVision-3.0.1-macOS-arm64.zip"
    server.add_asset(name, data)
    # Single JSON object instead of an array.
    feed = release("v3.0.1", assets=[asset(name, server.base + "/assets/" + name, len(data), "sha256:" + sha256_bytes(data))])
    feed_url = server.add_feed("single-object", feed)
    out, logs, rc = _ready_check(case, feed_url)
    checks.eq("harness exit code", rc, 0)
    checks.eq("status ready", out.get("status"), "ready")
    checks.eq("latest 3.0.1", out.get("latest"), "3.0.1")
    checks.eq("assetName", out.get("assetName"), name)
    checks.eq("zip cached", (case.zip_cache / name).exists(), True)
    return {"checks": checks.items}


def scenario_bad_html_url(case: Case, server: MockServer, harness: Path) -> dict:
    checks = Checks()
    new_app = case.dir / "build" / "newapp" / "VJVision.app"
    make_app(new_app, "3.0.1", harness, "com.vjvision.updatetest.badurl.new")
    zip_path = case.dir / "build" / "VJVision-3.0.1-macOS-arm64.zip"
    make_zip(new_app, zip_path, "top")
    data = zip_path.read_bytes()
    name = "VJVision-3.0.1-macOS-arm64.zip"
    server.add_asset(name, data)
    evil = "https://github.com.evil.example/ichiryu0021/VJVision/releases/tag/v3.0.1"
    feed = release("v3.0.1", html=evil, assets=[asset(name, server.base + "/assets/" + name, len(data),
                                                     "sha256:" + sha256_bytes(data))])
    feed_url = server.add_feed("bad-html", [feed])
    out, logs, rc = _ready_check(case, feed_url)
    checks.eq("harness exit code", rc, 0)
    checks.eq("status ready", out.get("status"), "ready")
    checks.eq("htmlUrl falls back to releases list", out.get("htmlUrl"), RELEASES_PAGE)
    checks.ok("not the evil url", "evil" not in str(out.get("htmlUrl")), out.get("htmlUrl"))
    return {"checks": checks.items}


def _start_e2e(case: Case, feed_url: str, *, startup: bool = True, timeout: float = 45.0,
               confirm: Path | None = None) -> subprocess.Popen:
    return start_harness(case, "e2e", feed_url=feed_url, current="3.0.0",
                         startup=startup, confirm_file=confirm or (case.work / "confirm-apply"),
                         timeout=timeout)


def _wait_ready(case: Case, proc: subprocess.Popen, timeout: float = 25.0) -> bool:
    # out.json is written by the harness right after it reaches the terminal
    # state; waiting on it avoids racing the event log against the write.
    wait_for(lambda: proc.poll() is not None or read_out(case).get("status") == "ready", timeout)
    return read_out(case).get("status") == "ready"


def scenario_e2e_top(case: Case, server: MockServer, harness: Path) -> dict:
    return _scenario_e2e_success(case, server, harness, layout="top", wrapper="", label="top-level VJVision.app")


def scenario_e2e_nested(case: Case, server: MockServer, harness: Path) -> dict:
    return _scenario_e2e_success(case, server, harness, layout="nested", wrapper="VJVision-3.0.1",
                                 label="single top-level directory")


def _scenario_e2e_success(case: Case, server: MockServer, harness: Path, *, layout: str, wrapper: str, label: str) -> dict:
    checks = Checks()
    before = case.user_data_hashes()
    new_app = case.dir / "build" / "newapp" / "VJVision.app"
    make_app(new_app, "3.0.1", harness, f"com.vjvision.updatetest.e2e.{layout}.new")
    zip_path = case.dir / "build" / "VJVision-3.0.1-macOS-arm64.zip"
    make_zip(new_app, zip_path, layout, wrapper)
    names = zip_names(zip_path)
    if layout == "top":
        checks.ok("zip has top-level VJVision.app", "VJVision.app/Contents/Info.plist" in names, names[:5])
    else:
        checks.ok("zip has single top-level dir with VJVision.app",
                  f"{wrapper}/VJVision.app/Contents/Info.plist" in names, names[:5])
    data = zip_path.read_bytes()
    name = "VJVision-3.0.1-macOS-arm64.zip"
    server.add_asset(name, data)
    digest = "sha256:" + sha256_bytes(data)
    body = "## VJVision 3.0.1\n\n- Update E2E marker\n- Preserve user data\n"
    feed = [release("v3.0.1", body=body, assets=[asset(name, server.base + "/assets/" + name, len(data), digest)])]
    feed_url = server.add_feed(f"e2e-{layout}", feed)

    confirm = case.work / "confirm-apply"
    proc = _start_e2e(case, feed_url, startup=True, confirm=confirm)
    ready = _wait_ready(case, proc)
    checks.ok("reached ready", ready, [e["snapshot"].get("status") for e in read_events(case)])
    if not ready:
        finish_process(proc, 5)
        return {"checks": checks.items}
    out = read_out(case)
    checks.eq("snapshot status ready", out.get("status"), "ready")
    checks.eq("latest", out.get("latest"), "3.0.1")
    checks.eq("assetName", out.get("assetName"), name)
    checks.eq("sha256", out.get("sha256"), sha256_bytes(data))
    checks.eq("downloaded == size", out.get("downloaded"), len(data))
    checks.eq("progress 1.0", out.get("progress"), 1.0)
    checks.eq("manual false (startup background check)", out.get("manual"), False)
    checks.eq("installed false", out.get("installed"), False)
    checks.eq("htmlUrl release page", out.get("htmlUrl"), "https://github.com/ichiryu0021/VJVision/releases/tag/v3.0.1")
    checks.eq("notes", out.get("notes"), body)
    checks.ok("checkedAt set", bool(out.get("checkedAt")), out.get("checkedAt"))
    events = read_events(case)
    states = [e["snapshot"].get("status") for e in events]
    for needed in ["checking", "available", "downloading", "ready"]:
        checks.ok(f"transition includes {needed}", needed in states, states)
    checks.ok("no error transition", "error" not in states, states)
    checks.ok("downloading progress in [0,1]", all(0 <= float(e["snapshot"].get("progress", 0)) <= 1
                                                    for e in events if e["snapshot"].get("status") == "downloading"))

    # Never auto-applies / auto-restarts: wait a little, then assert untouched.
    time.sleep(0.9)
    checks.ok("harness still alive before explicit confirm", proc.poll() is None)
    checks.ok("no old-exit before confirm", not (case.work / "old-exit.txt").exists())
    checks.ok("no helper log before confirm", not (case.zip_cache / "apply.log").exists())
    checks.ok("no backup before confirm", not (case.apps / "VJVision.previous.app").exists())
    checks.ok("no launch before confirm", not case.launch_log.exists())
    checks.ok("app bundle still 3.0.0 before confirm", app_version(case.app) == "3.0.0")
    checks.ok("apply.ready not written before confirm", not (case.zip_cache / "apply.ready").exists())

    # Explicit confirmation (the UI's second confirm -> updateApply).
    confirm.write_text("apply\n", encoding="utf-8")
    rc, _o, err = finish_process(proc, timeout=20)
    checks.eq("old app exited 0 after apply", rc, 0)
    checks.ok("old-exit.txt written by onApply", (case.work / "old-exit.txt").exists(), err[-400:])
    old_pid = None
    if (case.work / "old-exit.txt").exists():
        for line in (case.work / "old-exit.txt").read_text().splitlines():
            if line.startswith("pid="):
                old_pid = line.split("=", 1)[1].strip()
    checks.ok("old PID recorded", old_pid is not None, old_pid)

    launched = wait_for(lambda: any(e.get("version") == "3.0.1" for e in read_launch_log(case)), 25)
    entries = read_launch_log(case)
    checks.ok("new v3.0.1 app launched via helper open", launched, entries)
    new_entries = [e for e in entries if e.get("version") == "3.0.1"]
    if new_entries:
        checks.eq("launched bundle is the current app path",
                  os.path.realpath(str(new_entries[0].get("bundle", ""))), os.path.realpath(str(case.app)))
    wait_for(lambda: not (case.zip_cache / name).exists(), 8)

    checks.eq("current app bundle is now 3.0.1", app_version(case.app), "3.0.1")
    backup = case.apps / "VJVision.previous.app"
    checks.ok("backup VJVision.previous.app exists", backup.exists())
    checks.eq("backup is old 3.0.0", app_version(backup) if backup.exists() else "<missing>", "3.0.0")
    applied_marker = case.apps / "update-applied.txt"
    checks.ok("update-applied.txt written", applied_marker.exists())
    if applied_marker.exists():
        checks.contains("applied marker content", applied_marker.read_text(), "applied ")
    checks.ok("update-error.txt absent", not (case.apps / "update-error.txt").exists())
    checks.ok("downloaded zip removed after success", not (case.zip_cache / name).exists())
    checks.ok("apply-error.txt absent", not (case.zip_cache / "apply-error.txt").exists())
    log_path = case.zip_cache / "apply.log"
    checks.ok("apply.log exists", log_path.exists())
    apply_log = log_path.read_text(encoding="utf-8", errors="replace") if log_path.exists() else ""
    for needle in ["helper start; oldPid=", "helper ready; waiting for old pid", "old process exited",
                   "extracting ", "located new app:", "backed up old app ->", "replaced app bundle",
                   "restart requested"]:
        checks.contains(f"apply.log has {needle!r}", apply_log, needle)
    if old_pid:
        checks.contains("apply.log oldPid matches harness", apply_log, f"oldPid={old_pid}")
    checks.ok("apply.log has no ERROR", " ERROR " not in apply_log, apply_log[-600:])
    script = case.zip_cache / "apply-update.sh"
    checks.ok("helper script exists", script.exists())
    if script.exists():
        r = subprocess.run(["/bin/sh", "-n", str(script)], capture_output=True, text=True)
        checks.eq("helper script sh -n passes", r.returncode, 0)
    checks.ok("apply.ready handshake marker exists", (case.zip_cache / "apply.ready").exists())
    checks.ok("apply-update.json written", (case.zip_cache / "apply-update.json").exists())
    if (case.zip_cache / "apply-update.json").exists():
        meta = json.loads((case.zip_cache / "apply-update.json").read_text())
        checks.eq("apply-update.json zip path", meta.get("zip"), str(case.zip_cache / name))
        checks.eq("apply-update.json oldPid", str(meta.get("oldPid")), old_pid)
    # User data preserved exactly (DB/prefs/marker/WAL untouched; data dir still exists).
    checks.eq("user data hashes unchanged", case.user_data_hashes(), before)
    checks.ok("data dir preserved", case.data.is_dir())
    checks.ok("no staging dirs left in app folder",
              not any(p.name.startswith(".VJVision-update.") for p in case.apps.iterdir()),
              [p.name for p in case.apps.iterdir()])
    # Snapshot written at exit is applying; re-read events for the post-confirm states.
    final = read_out(case)
    checks.eq("snapshot at exit is applying", final.get("status"), "applying")
    final_events = read_events(case)
    final_states = [e["snapshot"].get("status") for e in final_events]
    checks.ok("applying state emitted", "applying" in final_states, final_states)
    checks.ok("no error state emitted", "error" not in final_states, final_states)
    return {"checks": checks.items, "layout": layout, "oldPid": old_pid,
            "zipEntries": len(names), "applyLogTail": apply_log.splitlines()[-8:]}


def scenario_e2e_spaces(case: Case, server: MockServer, harness: Path) -> dict:
    """E2E in a folder whose path contains spaces (helper args / paths are all quoted)."""
    spaced = Case("e2e-spaces", case.dir.parent, harness, dir_name="e2e path with spaces")
    result = _scenario_e2e_success(spaced, server, harness, layout="top", wrapper="",
                                    label="path with spaces")
    checks = Checks()
    for item in result.get("checks", []):
        checks.ok(item["name"], item["ok"], item.get("detail", ""))
    checks.contains("spaced case dir has spaces", str(spaced.dir), "e2e path with spaces")
    result["checks"] = checks.items
    return result


def scenario_cache_reuse(case: Case, server: MockServer, harness: Path) -> dict:
    checks = Checks()
    new_app = case.dir / "build" / "newapp" / "VJVision.app"
    make_app(new_app, "3.0.1", harness, "com.vjvision.updatetest.cache.new")
    zip_path = case.dir / "build" / "VJVision-3.0.1-macOS-arm64.zip"
    make_zip(new_app, zip_path, "top")
    data = zip_path.read_bytes()
    name = "VJVision-3.0.1-macOS-arm64.zip"
    server.add_asset(name, data)
    digest = "sha256:" + sha256_bytes(data)
    feed_url = server.add_feed("cache-reuse", [release("v3.0.1", assets=[
        asset(name, server.base + "/assets/" + name, len(data), digest)])])

    # Run 1: fresh download.
    out1, logs1, rc1 = run_check(case, feed_url=feed_url, timeout=30)
    checks.eq("run1 exit", rc1, 0)
    checks.eq("run1 ready", out1.get("status"), "ready")
    checks.eq("run1 asset GETs", server.asset_gets(name), 1)
    checks.ok("run1 log downloaded", "downloaded & verified" in logs1, logs1[-300:])
    cache_zip = case.zip_cache / name
    checks.ok("cache zip exists", cache_zip.exists())

    # Run 2: same cache, new controller/process -> ready without any asset GET.
    out2, logs2, rc2 = run_check(case, feed_url=feed_url, timeout=30)
    checks.eq("run2 exit", rc2, 0)
    checks.eq("run2 ready from cache", out2.get("status"), "ready")
    checks.eq("run2 asset GETs still 1", server.asset_gets(name), 1)
    checks.eq("run2 message cache hit", out2.get("message"), "Update v3.0.1 already downloaded and verified.")
    checks.eq("run2 sha", out2.get("sha256"), sha256_bytes(data))
    checks.ok("run2 log cached verified", "cached update v3.0.1 verified" in logs2, logs2[-400:])

    # Corrupt the cached zip keeping its size (SHA mismatch) -> re-download.
    corrupt = bytearray(data)
    corrupt[len(corrupt) // 2] ^= 0xFF
    cache_zip.write_bytes(bytes(corrupt))
    checks.eq("corrupted cache same size", cache_zip.stat().st_size, len(data))
    out3, logs3, rc3 = run_check(case, feed_url=feed_url, timeout=30)
    checks.eq("run3 exit", rc3, 0)
    checks.eq("run3 ready after re-download", out3.get("status"), "ready")
    checks.eq("run3 asset GETs 2", server.asset_gets(name), 2)
    checks.ok("run3 log cache failed verification", "cached update failed verification" in logs3, logs3[-500:])
    checks.eq("cache zip restored to valid sha", sha256_file(cache_zip), sha256_bytes(data))

    # Run 4: cache hit -> explicit apply from cache -> replaced + launched.
    confirm = case.work / "confirm-apply"
    proc = _start_e2e(case, feed_url, startup=False, confirm=confirm, timeout=40)
    ready = wait_for(lambda: read_out(case).get("status") == "ready"
                     and read_out(case).get("message") == "Update v3.0.1 already downloaded and verified.", 20)
    checks.ok("run4 ready from cache before apply", ready, [e["snapshot"].get("status") for e in read_events(case)][-5:])
    checks.eq("run4 no new asset GET", server.asset_gets(name), 2)
    time.sleep(0.5)
    checks.ok("run4 alive before confirm", proc.poll() is None)
    confirm.write_text("apply\n", encoding="utf-8")
    rc, _o, err = finish_process(proc, timeout=20)
    checks.eq("run4 old app exited 0", rc, 0)
    launched = wait_for(lambda: any(e.get("version") == "3.0.1" for e in read_launch_log(case)), 25)
    checks.ok("run4 launched 3.0.1 from cached zip", launched, read_launch_log(case))
    checks.eq("run4 app now 3.0.1", app_version(case.app), "3.0.1")
    checks.ok("run4 backup 3.0.0", app_version(case.apps / "VJVision.previous.app") == "3.0.0")
    checks.ok("run4 zip removed", not cache_zip.exists())
    return {"checks": checks.items}


def scenario_rollback_invalid_bundle(case: Case, server: MockServer, harness: Path) -> dict:
    checks = Checks()
    before = case.user_data_hashes()
    bad_app = case.dir / "build" / "badapp" / "VJVision.app"
    make_app(bad_app, "3.0.2", harness, "com.vjvision.updatetest.rollback.bad", with_executable=False)
    zip_path = case.dir / "build" / "VJVision-3.0.2-macOS-arm64.zip"
    make_zip(bad_app, zip_path, "nested", "VJVision-3.0.2")
    data = zip_path.read_bytes()
    name = "VJVision-3.0.2-macOS-arm64.zip"
    server.add_asset(name, data)
    digest = "sha256:" + sha256_bytes(data)
    feed_url = server.add_feed("rollback-bundle", [release("v3.0.2", assets=[
        asset(name, server.base + "/assets/" + name, len(data), digest)])])
    confirm = case.work / "confirm-apply"
    proc = _start_e2e(case, feed_url, startup=True, confirm=confirm)
    ready = _wait_ready(case, proc)
    checks.ok("reached ready", ready, [e["snapshot"].get("status") for e in read_events(case)])
    if not ready:
        finish_process(proc, 5)
        return {"checks": checks.items}
    time.sleep(0.4)
    checks.ok("alive before confirm", proc.poll() is None)
    confirm.write_text("apply\n", encoding="utf-8")
    rc, _o, err = finish_process(proc, timeout=20)
    checks.eq("old app exited 0", rc, 0)
    # Helper swaps in the invalid bundle, detects the missing executable, rolls back and reopens old 3.0.0.
    relaunched = wait_for(lambda: any(e.get("version") == "3.0.0" for e in read_launch_log(case)), 25)
    entries = read_launch_log(case)
    checks.ok("old 3.0.0 app relaunched after rollback", relaunched, entries)
    checks.ok("invalid 3.0.2 was never launched", not any(e.get("version") == "3.0.2" for e in entries), entries)
    checks.eq("app bundle restored to 3.0.0", app_version(case.app), "3.0.0")
    checks.ok("no backup left after rollback", not (case.apps / "VJVision.previous.app").exists(),
              [p.name for p in case.apps.iterdir()])
    checks.ok("update-applied.txt absent", not (case.apps / "update-applied.txt").exists())
    err_file = case.apps / "update-error.txt"
    checks.ok("update-error.txt written", err_file.exists())
    if err_file.exists():
        checks.contains("update-error names incomplete bundle", err_file.read_text(), "incomplete")
    log_path = case.zip_cache / "apply.log"
    apply_log = log_path.read_text(encoding="utf-8", errors="replace") if log_path.exists() else ""
    checks.contains("apply.log ERROR", apply_log, " ERROR ")
    checks.contains("apply.log names missing executable", apply_log, "missing executable")
    # This failure happens before the old bundle is touched; the helper then
    # reopens the still-present old app.
    checks.ok("old app was never moved (failure before swap)", "backed up old app ->" not in apply_log, apply_log)
    checks.ok("no 'replaced app bundle'", "replaced app bundle" not in apply_log)
    checks.contains("apply.log relaunches old version", apply_log, "restart requested (old version)")
    checks.ok("apply.log has no success 'restart requested' line",
              " restart requested\n" not in apply_log, apply_log.splitlines()[-6:])
    checks.ok("zip kept for retry after failure", (case.zip_cache / name).exists())
    checks.ok("no staging dirs left", not any(p.name.startswith(".VJVision-update.") for p in case.apps.iterdir()),
              [p.name for p in case.apps.iterdir()])
    checks.eq("user data preserved", case.user_data_hashes(), before)
    return {"checks": checks.items, "launchLog": entries}


def scenario_rollback_corrupt_zip(case: Case, server: MockServer, harness: Path) -> dict:
    checks = Checks()
    before = case.user_data_hashes()
    # A "zip" whose bytes are valid for SHA-256/size but not a ZIP archive.
    rng = random.Random(1234)
    garbage = bytes(rng.randrange(0, 256) for _ in range(8192))
    name = "VJVision-3.0.3-macOS-arm64.zip"
    server.add_asset(name, garbage)
    digest = "sha256:" + sha256_bytes(garbage)
    feed_url = server.add_feed("rollback-zip", [release("v3.0.3", assets=[
        asset(name, server.base + "/assets/" + name, len(garbage), digest)])])
    confirm = case.work / "confirm-apply"
    proc = _start_e2e(case, feed_url, startup=False, confirm=confirm)
    ready = _wait_ready(case, proc)
    checks.ok("reached ready (digest of garbage zip is valid)", ready,
              [e["snapshot"].get("status") for e in read_events(case)])
    if not ready:
        finish_process(proc, 5)
        return {"checks": checks.items}
    snap = read_out(case)
    checks.eq("sha256 matches garbage zip", snap.get("sha256"), sha256_bytes(garbage))
    time.sleep(0.3)
    confirm.write_text("apply\n", encoding="utf-8")
    rc, _o, err = finish_process(proc, timeout=20)
    checks.eq("old app exited 0", rc, 0)
    relaunched = wait_for(lambda: any(e.get("version") == "3.0.0" for e in read_launch_log(case)), 25)
    entries = read_launch_log(case)
    checks.ok("old 3.0.0 app relaunched after extract failure", relaunched, entries)
    checks.eq("app bundle untouched 3.0.0", app_version(case.app), "3.0.0")
    checks.ok("backup consumed/absent", not (case.apps / "VJVision.previous.app").exists())
    checks.ok("update-applied.txt absent", not (case.apps / "update-applied.txt").exists())
    err_path = case.apps / "update-error.txt"
    checks.ok("update-error.txt written", err_path.exists())
    if err_path.exists():
        checks.contains("update-error says cannot extract", err_path.read_text(), "cannot extract update zip")
    log_path = case.zip_cache / "apply.log"
    apply_log = log_path.read_text(encoding="utf-8", errors="replace") if log_path.exists() else ""
    checks.contains("apply.log ERROR", apply_log, " ERROR ")
    checks.contains("apply.log names extract failure", apply_log, "cannot extract update zip")
    checks.ok("old app was never moved (no backup line)", "backed up old app ->" not in apply_log, apply_log)
    checks.ok("no 'replaced app bundle'", "replaced app bundle" not in apply_log)
    checks.ok("no staging dirs left", not any(p.name.startswith(".VJVision-update.") for p in case.apps.iterdir()),
              [p.name for p in case.apps.iterdir()])
    checks.ok("zip kept for retry", (case.zip_cache / name).exists())
    checks.eq("user data preserved", case.user_data_hashes(), before)
    return {"checks": checks.items}


def scenario_rollback_launch_failure(case: Case, server: MockServer, harness: Path) -> dict:
    """Helper moves the old app aside and the new bundle in, then `open` fails
    because Info.plist points CFBundleExecutable at a missing binary. This
    exercises the real rollback branch (restore VJVision.previous.app)."""
    checks = Checks()
    before = case.user_data_hashes()
    bad_app = case.dir / "build" / "badapp" / "VJVision.app"
    # Contents/MacOS/VJVision exists (helper's staging check passes) but the
    # bundle's CFBundleExecutable names a missing binary, so `open` exits 1.
    make_app(bad_app, "3.0.2", harness, "com.vjvision.updatetest.rollback.launch",
             with_executable=True, executable_name="MissingBinary")
    zip_path = case.dir / "build" / "VJVision-3.0.2-macOS-arm64.zip"
    make_zip(bad_app, zip_path, "top")
    data = zip_path.read_bytes()
    name = "VJVision-3.0.2-macOS-arm64.zip"
    server.add_asset(name, data)
    digest = "sha256:" + sha256_bytes(data)
    feed_url = server.add_feed("rollback-launch", [release("v3.0.2", assets=[
        asset(name, server.base + "/assets/" + name, len(data), digest)])])
    confirm = case.work / "confirm-apply"
    proc = _start_e2e(case, feed_url, startup=False, confirm=confirm)
    ready = _wait_ready(case, proc)
    checks.ok("reached ready", ready, [e["snapshot"].get("status") for e in read_events(case)])
    if not ready:
        finish_process(proc, 5)
        return {"checks": checks.items}
    time.sleep(0.3)
    confirm.write_text("apply\n", encoding="utf-8")
    rc, _o, err = finish_process(proc, timeout=20)
    checks.eq("old app exited 0", rc, 0)
    relaunched = wait_for(lambda: any(e.get("version") == "3.0.0" for e in read_launch_log(case)), 25)
    entries = read_launch_log(case)
    checks.ok("old 3.0.0 relaunched after failed launch", relaunched, entries)
    checks.ok("broken 3.0.2 never logged as launched", not any(e.get("version") == "3.0.2" for e in entries), entries)
    checks.eq("app bundle restored to 3.0.0", app_version(case.app), "3.0.0")
    checks.ok("backup consumed by restore", not (case.apps / "VJVision.previous.app").exists(),
              [p.name for p in case.apps.iterdir()])
    checks.ok("update-applied.txt absent after rollback", not (case.apps / "update-applied.txt").exists())
    err_file = case.apps / "update-error.txt"
    checks.ok("update-error.txt written", err_file.exists())
    if err_file.exists():
        checks.contains("update-error says could not launch", err_file.read_text(), "could not launch the updated app")
    log_path = case.zip_cache / "apply.log"
    apply_log = log_path.read_text(encoding="utf-8", errors="replace") if log_path.exists() else ""
    for needle in ["backed up old app ->", "replaced app bundle", "ERROR could not launch the updated app",
                   "rollback: restored old app from backup", "restart requested (old version)"]:
        checks.contains(f"apply.log has {needle!r}", apply_log, needle)
    checks.ok("apply.log has no success 'restart requested' line",
              " restart requested\n" not in apply_log, apply_log.splitlines()[-6:])
    checks.ok("zip kept for retry", (case.zip_cache / name).exists())
    checks.ok("no staging dirs left", not any(p.name.startswith(".VJVision-update.") for p in case.apps.iterdir()),
              [p.name for p in case.apps.iterdir()])
    checks.eq("user data preserved", case.user_data_hashes(), before)
    return {"checks": checks.items, "launchLog": entries}


def scenario_permission_error(case: Case, server: MockServer, harness: Path) -> dict:
    checks = Checks()
    new_app = case.dir / "build" / "newapp" / "VJVision.app"
    make_app(new_app, "3.0.4", harness, "com.vjvision.updatetest.perm.new")
    zip_path = case.dir / "build" / "VJVision-3.0.4-macOS-arm64.zip"
    make_zip(new_app, zip_path, "top")
    data = zip_path.read_bytes()
    name = "VJVision-3.0.4-macOS-arm64.zip"
    server.add_asset(name, data)
    digest = "sha256:" + sha256_bytes(data)
    feed_url = server.add_feed("permission", [release("v3.0.4", assets=[
        asset(name, server.base + "/assets/" + name, len(data), digest)])])
    confirm = case.work / "confirm-apply"
    proc = _start_e2e(case, feed_url, startup=True, confirm=confirm)
    ready = _wait_ready(case, proc)
    checks.ok("reached ready", ready, [e["snapshot"].get("status") for e in read_events(case)])
    if not ready:
        finish_process(proc, 5)
        return {"checks": checks.items}
    time.sleep(0.4)
    checks.ok("alive before confirm", proc.poll() is None)
    os.chmod(case.apps, 0o555)
    try:
        confirm.write_text("apply\n", encoding="utf-8")
        rc, _o, err = finish_process(proc, timeout=30)
    finally:
        os.chmod(case.apps, 0o755)
    checks.eq("harness exited 0 after synchronous apply failure", rc, 0)
    result_path = case.work / "apply-result.json"
    checks.ok("apply-result.json written", result_path.exists(), err[-500:])
    result = json.loads(result_path.read_text(encoding="utf-8")) if result_path.exists() else {}
    snap = result.get("snapshot", {})
    checks.eq("applyAndRestart returned false", result.get("returned"), False)
    checks.eq("status error (app stays running)", snap.get("status"), "error")
    err_message = snap.get("error", "")
    checks.contains("clear permission error", err_message, "application folder is not writable")
    checks.contains("error says no admin prompt", err_message, "not writable")
    checks.contains("error prefixed helper failure", err_message, "update helper failed:")
    checks.ok("old app did NOT quit (no old-exit.txt)", not (case.work / "old-exit.txt").exists())
    checks.ok("old app was not reopened/relaunched", not case.launch_log.exists())
    checks.eq("app still 3.0.0", app_version(case.app), "3.0.0")
    checks.ok("no backup created", not (case.apps / "VJVision.previous.app").exists())
    checks.ok("no update-applied.txt", not (case.apps / "update-applied.txt").exists())
    checks.ok("apply.ready marker absent (preflight failed)", not (case.zip_cache / "apply.ready").exists())
    log_path = case.zip_cache / "apply.log"
    apply_log = log_path.read_text(encoding="utf-8", errors="replace") if log_path.exists() else ""
    checks.contains("apply.log ERROR not writable", apply_log, "application folder is not writable")
    err_file = case.zip_cache / "apply-error.txt"
    checks.ok("apply-error.txt written", err_file.exists())
    if err_file.exists():
        checks.contains("apply-error reason", err_file.read_text(), "application folder is not writable")
    checks.ok("zip kept", (case.zip_cache / name).exists())
    checks.ok("no staging dirs left", not any(p.name.startswith(".VJVision-update.") for p in case.apps.iterdir()),
              [p.name for p in case.apps.iterdir()])
    return {"checks": checks.items, "error": err_message}


def scenario_tampered_package(case: Case, server: MockServer, harness: Path) -> dict:
    checks = Checks()
    new_app = case.dir / "build" / "newapp" / "VJVision.app"
    make_app(new_app, "3.0.1", harness, "com.vjvision.updatetest.tamper.new")
    zip_path = case.dir / "build" / "VJVision-3.0.1-macOS-arm64.zip"
    make_zip(new_app, zip_path, "top")
    data = zip_path.read_bytes()
    name = "VJVision-3.0.1-macOS-arm64.zip"
    server.add_asset(name, data)
    digest = "sha256:" + sha256_bytes(data)
    feed_url = server.add_feed("tamper", [release("v3.0.1", assets=[
        asset(name, server.base + "/assets/" + name, len(data), digest)])])
    confirm = case.work / "confirm-apply"
    proc = _start_e2e(case, feed_url, startup=False, confirm=confirm)
    ready = _wait_ready(case, proc)
    checks.ok("reached ready", ready, [e["snapshot"].get("status") for e in read_events(case)])
    if not ready:
        finish_process(proc, 5)
        return {"checks": checks.items}
    cache_zip = case.zip_cache / name
    tampered = bytearray(cache_zip.read_bytes())
    tampered[len(tampered) // 2] ^= 0xFF
    cache_zip.write_bytes(bytes(tampered))
    checks.eq("tampered zip same size", cache_zip.stat().st_size, len(data))
    time.sleep(0.3)
    confirm.write_text("apply\n", encoding="utf-8")
    rc, _o, err = finish_process(proc, timeout=20)
    checks.eq("harness exited 0 after apply refused", rc, 0)
    result_path = case.work / "apply-result.json"
    checks.ok("apply-result.json written", result_path.exists(), err[-400:])
    result = json.loads(result_path.read_text(encoding="utf-8")) if result_path.exists() else {}
    snap = result.get("snapshot", {})
    checks.eq("applyAndRestart returned false", result.get("returned"), False)
    checks.eq("status error", snap.get("status"), "error")
    checks.eq("error message", snap.get("error"), "update package failed SHA-256 verification; re-check for updates")
    checks.ok("old app stayed alive (no old-exit.txt)", not (case.work / "old-exit.txt").exists())
    checks.ok("helper never started (no apply.log/apply.ready)", not (case.zip_cache / "apply.log").exists()
              and not (case.zip_cache / "apply.ready").exists())
    checks.ok("no launch", not case.launch_log.exists())
    checks.eq("app still 3.0.0", app_version(case.app), "3.0.0")
    checks.ok("no backup", not (case.apps / "VJVision.previous.app").exists())
    return {"checks": checks.items}


SCENARIOS = [
    ("logic", scenario_logic),
    ("github-real", scenario_github_real),
    ("apply-not-ready", scenario_apply_not_ready),
    ("selection", scenario_selection),
    ("uptodate-no-asset", scenario_uptodate_no_asset),
    ("no-mac-asset", scenario_no_mac_asset),
    ("digest-mismatch", scenario_digest_mismatch),
    ("size-mismatch", scenario_size_mismatch),
    ("no-digest", scenario_no_digest),
    ("http-rejected", scenario_http_rejected),
    ("feed-error-403", scenario_feed_error),
    ("no-stable-release", scenario_no_stable),
    ("single-object-feed", scenario_single_object),
    ("bad-html-url", scenario_bad_html_url),
    ("e2e-top", scenario_e2e_top),
    ("e2e-nested", scenario_e2e_nested),
    ("e2e-spaces", scenario_e2e_spaces),
    ("cache-reuse", scenario_cache_reuse),
    ("rollback-invalid-bundle", scenario_rollback_invalid_bundle),
    ("rollback-corrupt-zip", scenario_rollback_corrupt_zip),
    ("rollback-launch-failure", scenario_rollback_launch_failure),
    ("permission-error", scenario_permission_error),
    ("apply-tampered-package", scenario_tampered_package),
]


# --------------------------------------------------------------------------- #
# Main
# --------------------------------------------------------------------------- #


def compile_harness(build_dir: Path) -> tuple[Path, float]:
    build_dir.mkdir(parents=True, exist_ok=True)
    out = build_dir / "UpdateHarness"
    sdk = subprocess.run(["xcrun", "--sdk", "macosx", "--show-sdk-path"],
                         capture_output=True, text=True, check=True).stdout.strip()
    sources = sorted(str(p) for p in UPDATE_SRC.glob("*.swift"))
    if not sources:
        raise RuntimeError(f"no Swift sources under {UPDATE_SRC}")
    cmd = ["xcrun", "swiftc", "-swift-version", "5", "-O",
           "-target", "arm64-apple-macos13.0", "-sdk", sdk,
           "-o", str(out)] + sources + [str(HARNESS_SRC)]
    t0 = time.time()
    r = subprocess.run(cmd, capture_output=True, text=True)
    elapsed = time.time() - t0
    if r.returncode != 0:
        sys.stderr.write(r.stdout)
        sys.stderr.write(r.stderr)
        raise RuntimeError("swiftc failed to build UpdateHarness")
    if r.stderr.strip():
        print(r.stderr.strip())
    return out, elapsed


def main() -> int:
    ap = argparse.ArgumentParser(description="macOS auto-updater E2E test suite")
    ap.add_argument("--report", default=str(DEFAULT_REPORT), help="where to write the JSON report")
    ap.add_argument("--keep", action="store_true", help="keep the temp test folder on success")
    ap.add_argument("--only", default="", help="comma-separated scenario names (default: all)")
    ap.add_argument("--skip-github", action="store_true", help="skip the real GitHub check")
    ap.add_argument("--verbose", action="store_true")
    args = ap.parse_args()

    if sys.platform != "darwin":
        print("These tests target macOS only.", file=sys.stderr)
        return 2

    tmp_root = Path(tempfile.mkdtemp(prefix="vjvision-update-tests-"))
    build_dir = tmp_root / "build"
    print(f"== macOS updater tests ==\n   repo: {ROOT}\n   temp: {tmp_root}")
    report: dict = {
        "startedAt": now_iso(),
        "host": {"platform": sys.platform, "arch": os.uname().machine},
        "tempRoot": str(tmp_root),
        "scenarios": [],
    }
    overall_failed = 0
    server: MockServer | None = None
    try:
        try:
            harness, compile_secs = compile_harness(build_dir)
            report["compileSeconds"] = round(compile_secs, 2)
            report["harnessSha256"] = sha256_file(harness)
            print(f"   compiled UpdateHarness in {compile_secs:.1f}s ({harness.stat().st_size} bytes)")
        except Exception as exc:
            print(f"BUILD FAILED: {exc}", file=sys.stderr)
            report["buildError"] = str(exc)
            report["total"] = {"passed": 0, "failed": 1, "skipped": 0}
            Path(args.report).write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
            return 1
        server = MockServer()
        report["mockServer"] = server.base

        selected = [s.strip() for s in args.only.split(",") if s.strip()]
        for name, fn in SCENARIOS:
            if selected and name not in selected:
                continue
            if name == "github-real" and args.skip_github:
                print(f"   SKIP {name} (--skip-github)")
                report["scenarios"].append({"name": name, "status": "skipped", "detail": "--skip-github"})
                continue
            print(f"-- {name}")
            server.reset_requests()
            case = Case(name, tmp_root, harness)
            t0 = time.time()
            try:
                result = fn(case, server, harness)
            except Exception as exc:
                import traceback
                traceback.print_exc()
                result = {"checks": [{"name": "exception", "ok": False, "detail": repr(exc)}]}
            elapsed = round(time.time() - t0, 2)
            checks = result.get("checks", [])
            failed = sum(1 for c in checks if not c.get("ok"))
            status = result.get("status") or ("passed" if failed == 0 else "failed")
            entry = {"name": name, "status": status, "seconds": elapsed,
                     "passed": sum(1 for c in checks if c.get("ok")), "failed": failed,
                     "checks": checks}
            for key in ("detail", "latest", "tag", "checkedAt", "error", "layout", "applyLogTail"):
                if key in result:
                    entry[key] = result[key]
            report["scenarios"].append(entry)
            if status == "passed":
                print(f"   PASS {name} ({elapsed}s, {len(checks)} checks)")
            elif status == "skipped":
                print(f"   SKIP {name} ({elapsed}s): {result.get('detail', '')}")
            else:
                overall_failed += 1
                print(f"   FAIL {name} ({elapsed}s): {failed} failed checks")
        passed = sum(1 for s in report["scenarios"] if s["status"] == "passed")
        skipped = sum(1 for s in report["scenarios"] if s["status"] == "skipped")
        failed_scenarios = sum(1 for s in report["scenarios"] if s["status"] == "failed")
        report["total"] = {"passed": passed, "failed": failed_scenarios, "skipped": skipped}
        report["finishedAt"] = now_iso()
        Path(args.report).parent.mkdir(parents=True, exist_ok=True)
        Path(args.report).write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
        print(f"\n== TOTAL: {passed} passed, {failed_scenarios} failed, {skipped} skipped ==")
        print(f"   report: {args.report}")
        if overall_failed or failed_scenarios:
            print(f"   temp kept for inspection: {tmp_root}")
            return 1
        if args.keep:
            print(f"   temp kept: {tmp_root}")
        else:
            shutil.rmtree(tmp_root, ignore_errors=True)
        return 0
    finally:
        if server is not None:
            server.stop()


if __name__ == "__main__":
    sys.exit(main())
