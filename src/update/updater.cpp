#include "updater.h"

#include "../util/version.h"

#include <QCryptographicHash>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QNetworkProxyFactory>
#include <QProcess>
#include <QTimer>
#include <QUrl>

#include <algorithm>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>

namespace vj {

namespace {

constexpr const char* kRepoSlug = "ichiryu0021/VJVision";
constexpr const char* kReleasesApi =
    "https://api.github.com/repos/ichiryu0021/VJVision/releases?per_page=20";
constexpr const char* kReleasesPage =
    "https://github.com/ichiryu0021/VJVision/releases";

struct SemVer {
    int major = 0;
    int minor = 0;
    int patch = 0;
    QString pre; // pre-release suffix, empty for a stable version
    bool ok = false;
};

SemVer parseSemVer(const QString& raw) {
    SemVer v;
    QString s = raw.trimmed();
    if (s.startsWith(QLatin1Char('v'), Qt::CaseInsensitive)) s = s.mid(1);
    const int plus = s.indexOf(QLatin1Char('+'));
    if (plus >= 0) s = s.left(plus);
    const int dash = s.indexOf(QLatin1Char('-'));
    if (dash >= 0) {
        v.pre = s.mid(dash + 1);
        s = s.left(dash);
    }
    const QStringList parts = s.split(QLatin1Char('.'));
    if (parts.size() < 2 || parts.size() > 3) return v;
    bool okA = false, okB = false, okC = true;
    const int a = parts[0].toInt(&okA);
    const int b = parts[1].toInt(&okB);
    const int c = parts.size() == 3 ? parts[2].toInt(&okC) : 0;
    if (!okA || !okB || !okC || a < 0 || b < 0 || c < 0) return v;
    v.major = a;
    v.minor = b;
    v.patch = c;
    v.ok = true;
    return v;
}

bool isWindowsZipAsset(const QString& name) {
    const QString n = name.toLower();
    if (!n.endsWith(QStringLiteral(".zip"))) return false;
    if (n.contains(QStringLiteral("macos")) || n.contains(QStringLiteral("darwin")) ||
        n.contains(QStringLiteral("arm64")) || n.contains(QStringLiteral("linux"))) {
        return false;
    }
    return n.contains(QStringLiteral("windows")) || n.contains(QStringLiteral("win64")) ||
           n.contains(QStringLiteral("win-x64"));
}

QString safeBookName(const QString& name) {
    const QString base = QFileInfo(name).fileName();
    QString out;
    for (const QChar ch : base) {
        if (ch.isLetterOrNumber() || ch == QLatin1Char('.') || ch == QLatin1Char('-') ||
            ch == QLatin1Char('_')) {
            out += ch;
        }
    }
    return out.isEmpty() ? QStringLiteral("update.zip") : out;
}

QString quoteWinArg(const QString& arg) {
    QString escaped = arg;
    escaped.replace(QLatin1Char('"'), QStringLiteral("\\\""));
    return QLatin1Char('"') + escaped + QLatin1Char('"');
}

// PowerShell 5-compatible helper. ASCII only (paths arrive as JSON args).
const char* kApplyScript = R"PS(
param([Parameter(Mandatory=$true)][string]$Config)
$ErrorActionPreference = 'Stop'
$stage = $null
try {
  $cfg = Get-Content -LiteralPath $Config -Raw -Encoding UTF8 | ConvertFrom-Json
  $appDir = [string]$cfg.appDir
  $exeName = [string]$cfg.exeName
  $log = [string]$cfg.logPath
  function Log([string]$m) {
    try { Add-Content -LiteralPath $log -Value ((Get-Date -Format 'yyyy-MM-dd HH:mm:ss') + ' ' + $m) -Encoding UTF8 } catch {}
  }
  Log ('helper start; oldPid=' + [int]$cfg.oldPid + '; elevated=' + [bool]$cfg.elevated)
  $oldExe = Join-Path $appDir $exeName
  $oldFull = $null
  try { $oldFull = [System.IO.Path]::GetFullPath($oldExe) } catch { $oldFull = $oldExe }
  $deadline = (Get-Date).AddSeconds(45)
  $still = $true
  while ((Get-Date) -lt $deadline) {
    $still = $false
    if (Get-Process -Id ([int]$cfg.oldPid) -ErrorAction SilentlyContinue) { $still = $true }
    try {
      foreach ($p in @(Get-Process -Name 'VJVision' -ErrorAction SilentlyContinue)) {
        try {
          if ($p.Path -and ([System.IO.Path]::GetFullPath($p.Path) -ieq $oldFull)) { $still = $true }
        } catch {}
      }
    } catch {}
    if (-not $still) { break }
    Start-Sleep -Milliseconds 300
  }
  if ($still) { Log 'warning: old process still present after wait; continuing' }
  Start-Sleep -Milliseconds 500
  $stage = Join-Path $env:TEMP ('VJVisionUpdate_' + [Guid]::NewGuid().ToString('N'))
  New-Item -ItemType Directory -Force -Path $stage | Out-Null
  Add-Type -AssemblyName System.IO.Compression.FileSystem
  [System.IO.Compression.ZipFile]::ExtractToDirectory([string]$cfg.zip, $stage)
  $src = $stage
  if (-not (Test-Path -LiteralPath (Join-Path $src $exeName))) {
    $dirs = @(Get-ChildItem -LiteralPath $stage -Directory)
    if ($dirs.Count -eq 1 -and (Test-Path -LiteralPath (Join-Path $dirs[0].FullName $exeName))) {
      $src = $dirs[0].FullName
    }
  }
  if (-not (Test-Path -LiteralPath (Join-Path $src $exeName))) { throw 'VJVision.exe not found in update zip' }
  if (Test-Path -LiteralPath $oldExe) {
    try { Copy-Item -LiteralPath $oldExe -Destination (Join-Path $appDir 'VJVision.previous.exe') -Force } catch { Log ('backup skipped: ' + $_.Exception.Message) }
  }
  $rc = Start-Process -FilePath (Join-Path $env:WINDIR 'System32\robocopy.exe') -ArgumentList ('"' + $src + '" "' + $appDir + '" /E /XD data /R:5 /W:1 /NFL /NDL /NJH /NJS /NP') -Wait -PassThru -WindowStyle Hidden
  Log ('robocopy exit ' + $rc.ExitCode)
  if ($rc.ExitCode -ge 8) { throw ('robocopy failed: ' + $rc.ExitCode) }
  try { Set-Content -LiteralPath (Join-Path $appDir 'update-applied.txt') -Value ('applied ' + (Get-Date -Format 'yyyy-MM-dd HH:mm:ss') + ' from ' + [string]$cfg.zip) -Encoding UTF8 } catch {}
  $newExe = Join-Path $appDir $exeName
  if ([bool]$cfg.elevated) {
    try { Start-Process -FilePath (Join-Path $env:WINDIR 'explorer.exe') -ArgumentList ('"' + $newExe + '"') }
    catch { Start-Process -FilePath $newExe -WorkingDirectory $appDir }
  } else {
    Start-Process -FilePath $newExe -WorkingDirectory $appDir
  }
  Log 'restart requested'
  try { Remove-Item -LiteralPath ([string]$cfg.zip) -Force -ErrorAction SilentlyContinue } catch {}
  exit 0
} catch {
  try {
    $c = Get-Content -LiteralPath $Config -Raw -Encoding UTF8 | ConvertFrom-Json
    $log = [string]$c.logPath
    Add-Content -LiteralPath $log -Value ((Get-Date -Format 'yyyy-MM-dd HH:mm:ss') + ' ERROR ' + $_.Exception.Message) -Encoding UTF8
    try { Set-Content -LiteralPath (Join-Path ([string]$c.appDir) 'update-error.txt') -Value ($_.Exception.Message + "`n" + $_.ScriptStackTrace) -Encoding UTF8 } catch {}
    try { Start-Process -FilePath (Join-Path ([string]$c.appDir) ([string]$c.exeName)) -WorkingDirectory ([string]$c.appDir) } catch {}
  } catch {}
  exit 1
} finally {
  if ($stage) { try { Remove-Item -LiteralPath $stage -Recurse -Force -ErrorAction SilentlyContinue } catch {} }
}
)PS";

} // namespace

Updater::Updater(const QString& appDir, const QString& dataDir, QObject* parent)
    : QObject(parent),
      appDir_(QDir::cleanPath(appDir)),
      dataDir_(QDir::cleanPath(dataDir)) {
    cacheDir_ = QDir(dataDir_).filePath(QStringLiteral("update-cache"));
    QDir().mkpath(cacheDir_);
    installedEdition_ = QFileInfo(QDir(appDir_).filePath(QStringLiteral("installed.flag"))).exists();
    feedUrl_ = qEnvironmentVariable("VJVISION_UPDATE_FEED_URL").trimmed();
    if (feedUrl_.isEmpty()) feedUrl_ = QString::fromLatin1(kReleasesApi);
    // Respect the user's Windows system proxy (common with a local proxy for
    // GitHub access). Only Updater uses Qt networking here.
    QNetworkProxyFactory::setUseSystemConfiguration(true);
    nam_ = new QNetworkAccessManager(this);
}

Updater::~Updater() {
    onState_ = nullptr;
    onLog_ = nullptr;
    onApply_ = nullptr;
    abortActiveReply();
}

QString Updater::statusName(Status s) {
    switch (s) {
    case Status::Idle: return QStringLiteral("idle");
    case Status::Checking: return QStringLiteral("checking");
    case Status::UpToDate: return QStringLiteral("upToDate");
    case Status::Available: return QStringLiteral("available");
    case Status::Downloading: return QStringLiteral("downloading");
    case Status::Ready: return QStringLiteral("ready");
    case Status::Error: return QStringLiteral("error");
    case Status::Applying: return QStringLiteral("applying");
    }
    return QStringLiteral("idle");
}

QString Updater::normalizeVersion(const QString& tag) {
    const SemVer v = parseSemVer(tag);
    if (!v.ok) return QString();
    QString out = QStringLiteral("%1.%2.%3").arg(v.major).arg(v.minor).arg(v.patch);
    if (!v.pre.isEmpty()) out += QLatin1Char('-') + v.pre;
    return out;
}

int Updater::compareVersions(const QString& a, const QString& b) {
    const SemVer va = parseSemVer(a);
    const SemVer vb = parseSemVer(b);
    if (!va.ok || !vb.ok) return 0;
    if (va.major != vb.major) return va.major < vb.major ? -1 : 1;
    if (va.minor != vb.minor) return va.minor < vb.minor ? -1 : 1;
    if (va.patch != vb.patch) return va.patch < vb.patch ? -1 : 1;
    if (va.pre == vb.pre) return 0;
    if (va.pre.isEmpty()) return 1;  // stable > pre-release
    if (vb.pre.isEmpty()) return -1;
    return va.pre.compare(vb.pre, Qt::CaseInsensitive) < 0 ? -1 : 1;
}

QString Updater::releasePageUrl() const {
    if (compareVersions(latest_, QString::fromUtf8(kAppVersion)) > 0 &&
        !releaseUrl_.isEmpty() &&
        releaseUrl_.startsWith(QStringLiteral("https://github.com/ichiryu0021/VJVision/"), Qt::CaseInsensitive)) {
        return releaseUrl_;
    }
    return QString::fromLatin1(kReleasesPage);
}

QJsonObject Updater::snapshot() const {
    QJsonObject o;
    o[QStringLiteral("status")] = statusName(status_);
    o[QStringLiteral("current")] = QString::fromUtf8(kAppVersion);
    o[QStringLiteral("latest")] = latest_.isEmpty() ? QString::fromUtf8(kAppVersion) : latest_;
    o[QStringLiteral("tag")] = tag_;
    o[QStringLiteral("name")] = releaseName_;
    o[QStringLiteral("notes")] = releaseNotes_;
    o[QStringLiteral("htmlUrl")] = releasePageUrl();
    o[QStringLiteral("publishedAt")] = publishedAt_;
    o[QStringLiteral("assetName")] = assetName_;
    o[QStringLiteral("assetSize")] = static_cast<double>(assetSize_);
    o[QStringLiteral("downloaded")] = static_cast<double>(downloaded_);
    o[QStringLiteral("progress")] = assetSize_ > 0 ? std::clamp(double(downloaded_) / double(assetSize_), 0.0, 1.0) : 0.0;
    o[QStringLiteral("sha256")] = assetSha256_;
    o[QStringLiteral("message")] = message_;
    o[QStringLiteral("error")] = error_;
    o[QStringLiteral("manual")] = manual_;
    o[QStringLiteral("installed")] = installedEdition_;
    o[QStringLiteral("checkedAt")] = checkedAt_;
    o[QStringLiteral("source")] = QString::fromLatin1(kRepoSlug);
    return o;
}

void Updater::emitState() {
    if (onState_) onState_(snapshot());
}

void Updater::emitLog(const QString& line) {
    if (onLog_) onLog_(QStringLiteral("[update] ") + line);
}

void Updater::setStatus(Status s, const QString& message) {
    status_ = s;
    if (s != Status::Error) error_.clear();
    if (!message.isNull()) message_ = message;
    emitState();
}

void Updater::fail(const QString& message) {
    status_ = Status::Error;
    error_ = message;
    message_ = message;
    emitState();
    emitLog(QStringLiteral("error: ") + message);
}

void Updater::abortActiveReply() {
    if (downloadFile_) {
        downloadFile_->close();
        downloadFile_->deleteLater();
        downloadFile_ = nullptr;
    }
    if (reply_) {
        QNetworkReply* r = reply_;
        reply_ = nullptr;
        r->disconnect(this);
        r->abort();
        r->deleteLater();
    }
}

void Updater::check(bool manual) {
    if (status_ == Status::Checking || status_ == Status::Downloading || status_ == Status::Applying) return;
    manual_ = manual;
    abortActiveReply();
    error_.clear();
    const QUrl url(feedUrl_);
    const bool allowInsecure = qEnvironmentVariableIntValue("VJVISION_UPDATE_ALLOW_INSECURE") == 1;
    if (!url.isValid() || url.host().isEmpty() ||
        !(url.scheme() == QStringLiteral("https") ||
          (allowInsecure && url.scheme() == QStringLiteral("http")))) {
        fail(QStringLiteral("update feed must be HTTPS"));
        return;
    }
    status_ = Status::Checking;
    message_ = QStringLiteral("Checking GitHub Releases…");
    emitState();
    emitLog(QStringLiteral("checking GitHub Releases (%1)").arg(feedUrl_));

    QNetworkRequest req(url);
    req.setHeader(QNetworkRequest::UserAgentHeader,
                  QStringLiteral("VJVision/%1 (+https://github.com/%2)")
                      .arg(QString::fromUtf8(kAppVersion), QLatin1String(kRepoSlug)));
    req.setRawHeader("Accept", "application/vnd.github+json");
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    req.setTransferTimeout(20000);
    reply_ = nam_->get(req);
    QNetworkReply* reply = reply_;
    connect(reply, &QNetworkReply::finished, this, [this, reply] {
        if (reply_ != reply) return;
        reply_ = nullptr;
        reply->deleteLater();
        onCheckFinished(reply);
    });
}

void Updater::onCheckFinished(QNetworkReply* reply) {
    const int http = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    const QByteArray body = reply->readAll();
    const QNetworkReply::NetworkError netErr = reply->error();
    if (netErr != QNetworkReply::NoError || http < 200 || http >= 300) {
        QString detail;
        if (netErr != QNetworkReply::NoError) detail = reply->errorString();
        if (http > 0) detail += (detail.isEmpty() ? QString() : QStringLiteral(" ")) + QStringLiteral("(HTTP %1)").arg(http);
        QJsonParseError pe;
        const QJsonDocument errDoc = QJsonDocument::fromJson(body, &pe);
        if (pe.error == QJsonParseError::NoError && errDoc.isObject()) {
            const QString ghMsg = errDoc.object().value(QStringLiteral("message")).toString();
            if (!ghMsg.isEmpty()) detail += QStringLiteral(" — ") + ghMsg;
        }
        fail(QStringLiteral("GitHub check failed: ") + (detail.isEmpty() ? QStringLiteral("unknown network error") : detail));
        return;
    }
    QJsonParseError pe;
    const QJsonDocument doc = QJsonDocument::fromJson(body, &pe);
    if (pe.error != QJsonParseError::NoError) {
        fail(QStringLiteral("GitHub API returned invalid JSON"));
        return;
    }
    QJsonArray releases;
    if (doc.isArray()) releases = doc.array();
    else if (doc.isObject()) releases.append(doc.object());
    QJsonObject best;
    SemVer bestVer;
    for (const QJsonValue& rv : releases) {
        const QJsonObject r = rv.toObject();
        if (r.value(QStringLiteral("draft")).toBool() || r.value(QStringLiteral("prerelease")).toBool()) continue;
        const QString tag = r.value(QStringLiteral("tag_name")).toString();
        const SemVer v = parseSemVer(tag);
        if (!v.ok) continue;
        if (!bestVer.ok) { best = r; bestVer = v; continue; }
        const QString cur = normalizeVersion(tag);
        const QString prev = QStringLiteral("%1.%2.%3").arg(bestVer.major).arg(bestVer.minor).arg(bestVer.patch)
                             + (bestVer.pre.isEmpty() ? QString() : QLatin1Char('-') + bestVer.pre);
        if (compareVersions(cur, prev) > 0) { best = r; bestVer = v; }
    }
    if (!bestVer.ok) {
        fail(QStringLiteral("no stable GitHub Release found"));
        return;
    }
    checkedAt_ = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
    tag_ = best.value(QStringLiteral("tag_name")).toString();
    latest_ = normalizeVersion(tag_);
    releaseName_ = best.value(QStringLiteral("name")).toString();
    if (releaseName_.isEmpty()) releaseName_ = QStringLiteral("VJVision ") + latest_;
    releaseNotes_ = best.value(QStringLiteral("body")).toString();
    if (releaseNotes_.size() > 12000) releaseNotes_ = releaseNotes_.left(12000) + QStringLiteral("\n…");
    releaseUrl_ = best.value(QStringLiteral("html_url")).toString();
    publishedAt_ = best.value(QStringLiteral("published_at")).toString();
    assetName_.clear();
    assetUrl_.clear();
    assetSha256_.clear();
    assetSize_ = 0;
    downloaded_ = 0;
    localZip_.clear();

    if (compareVersions(latest_, QString::fromUtf8(kAppVersion)) <= 0) {
        message_ = QStringLiteral("VJVision %1 is up to date (latest stable: v%2).")
                       .arg(QString::fromUtf8(kAppVersion), latest_);
        status_ = Status::UpToDate;
        emitState();
        emitLog(QStringLiteral("up to date: local %1, GitHub latest v%2")
                    .arg(QString::fromUtf8(kAppVersion), latest_));
        return;
    }

    // Pick the Windows x64 zip (preferred asset; installer fallback is not
    // auto-applied). Prefer an asset whose name carries the new version.
    QJsonObject chosen;
    int chosenScore = -1;
    for (const QJsonValue& av : best.value(QStringLiteral("assets")).toArray()) {
        const QJsonObject a = av.toObject();
        const QString name = a.value(QStringLiteral("name")).toString();
        if (!isWindowsZipAsset(name)) continue;
        int score = 1;
        const QString lower = name.toLower();
        if (lower.contains(latest_.toLower())) score += 2;
        if (lower.contains(QStringLiteral("windows-x64"))) score += 2;
        if (score > chosenScore) { chosen = a; chosenScore = score; }
    }
    if (chosen.isEmpty()) {
        fail(QStringLiteral("Release v%1 has no Windows x64 zip asset").arg(latest_));
        return;
    }
    assetName_ = chosen.value(QStringLiteral("name")).toString();
    assetUrl_ = chosen.value(QStringLiteral("browser_download_url")).toString();
    assetSize_ = static_cast<qint64>(chosen.value(QStringLiteral("size")).toDouble());
    QString digest = chosen.value(QStringLiteral("digest")).toString().trimmed();
    if (digest.startsWith(QStringLiteral("sha256:"), Qt::CaseInsensitive)) digest = digest.mid(7);
    digest = digest.toLower();
    if (digest.size() == 64 && std::all_of(digest.begin(), digest.end(), [](QChar c) { return c.isDigit() || (c >= QLatin1Char('a') && c <= QLatin1Char('f')); })) {
        assetSha256_ = digest;
    }
    const bool allowInsecureAsset = qEnvironmentVariableIntValue("VJVISION_UPDATE_ALLOW_INSECURE") == 1;
    if (assetUrl_.isEmpty() ||
        !(assetUrl_.startsWith(QStringLiteral("https://"), Qt::CaseInsensitive) ||
          (allowInsecureAsset && assetUrl_.startsWith(QStringLiteral("http://"), Qt::CaseInsensitive)))) {
        fail(QStringLiteral("Release asset has no HTTPS download URL"));
        return;
    }
    const QString cachePath = QDir(cacheDir_).filePath(safeBookName(assetName_));
    const QFileInfo cacheInfo(cachePath);
    if (cacheInfo.exists() && (assetSize_ <= 0 || cacheInfo.size() == assetSize_)) {
        QString actual, verr;
        if (verifyZip(cachePath, &actual, &verr) &&
            (assetSha256_.isEmpty() || actual.compare(assetSha256_, Qt::CaseInsensitive) == 0)) {
            localZip_ = cachePath;
            downloaded_ = cacheInfo.size();
            message_ = QStringLiteral("Update v%1 already downloaded and verified.").arg(latest_);
            status_ = Status::Ready;
            emitState();
            emitLog(QStringLiteral("cached update v%1 verified (%2 bytes)").arg(latest_).arg(downloaded_));
            return;
        }
    }
    message_ = QStringLiteral("Update v%1 available — downloading…").arg(latest_);
    status_ = Status::Available;
    emitState();
    emitLog(QStringLiteral("new version v%1 (local %2): asset %3, %4 bytes, sha256=%5")
                .arg(latest_, QString::fromUtf8(kAppVersion), assetName_)
                .arg(assetSize_)
                .arg(assetSha256_.isEmpty() ? QStringLiteral("(not provided; size check only)") : assetSha256_));
    QTimer::singleShot(0, this, [this] {
        if (status_ == Status::Available) startDownload();
    });
}

void Updater::startDownload() {
    if (status_ != Status::Available) return;
    QDir().mkpath(cacheDir_);
    const QString zipPath = QDir(cacheDir_).filePath(safeBookName(assetName_));
    const QString partPath = zipPath + QStringLiteral(".part");
    QFile::remove(partPath);
    downloadFile_ = new QFile(partPath, this);
    if (!downloadFile_->open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        const QString e = downloadFile_->errorString();
        downloadFile_->deleteLater();
        downloadFile_ = nullptr;
        fail(QStringLiteral("cannot create update download file: ") + e);
        return;
    }
    localZip_ = zipPath;
    downloaded_ = 0;
    lastProgressPct_ = -1;
    status_ = Status::Downloading;
    message_ = QStringLiteral("Downloading update v%1…").arg(latest_);
    emitState();
    emitLog(QStringLiteral("downloading %1").arg(assetUrl_));

    QNetworkRequest req{QUrl(assetUrl_)};
    req.setHeader(QNetworkRequest::UserAgentHeader,
                  QStringLiteral("VJVision/%1 (+https://github.com/%2)")
                      .arg(QString::fromUtf8(kAppVersion), QLatin1String(kRepoSlug)));
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    req.setTransferTimeout(45000);
    reply_ = nam_->get(req);
    QNetworkReply* reply = reply_;
    connect(reply, &QNetworkReply::readyRead, this, [this, reply] {
        if (reply_ != reply || !downloadFile_) return;
        const QByteArray chunk = reply->readAll();
        if (!chunk.isEmpty()) {
            if (downloadFile_->write(chunk) != chunk.size()) {
                emitLog(QStringLiteral("download write failed: ") + downloadFile_->errorString());
                reply->abort();
            }
        }
    });
    connect(reply, &QNetworkReply::downloadProgress, this, [this, reply](qint64 received, qint64 total) {
        if (reply_ != reply) return;
        const qint64 known = total > 0 ? total : assetSize_;
        if (known > 0) {
            downloaded_ = std::min(received, known);
            const int pct = int(std::clamp(double(downloaded_) / double(known), 0.0, 1.0) * 100.0);
            if (pct != lastProgressPct_) {
                lastProgressPct_ = pct;
                emitState();
            }
        }
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply] {
        if (reply_ != reply) return;
        reply_ = nullptr;
        reply->deleteLater();
        onDownloadFinished(reply);
    });
}

void Updater::onDownloadFinished(QNetworkReply* reply) {
    const QString partPath = localZip_ + QStringLiteral(".part");
    if (downloadFile_) {
        const QByteArray rest = reply->readAll();
        if (!rest.isEmpty()) downloadFile_->write(rest);
        downloadFile_->flush();
        downloadFile_->close();
        downloadFile_->deleteLater();
        downloadFile_ = nullptr;
    }
    const int http = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    const QNetworkReply::NetworkError netErr = reply->error();
    if (netErr != QNetworkReply::NoError || http < 200 || http >= 300) {
        QFile::remove(partPath);
        QString detail = netErr != QNetworkReply::NoError ? reply->errorString() : QString();
        if (http > 0) detail += (detail.isEmpty() ? QString() : QStringLiteral(" ")) + QStringLiteral("(HTTP %1)").arg(http);
        fail(QStringLiteral("update download failed: ") + (detail.isEmpty() ? QStringLiteral("network error") : detail));
        return;
    }
    const QFileInfo fi(partPath);
    if (!fi.exists()) {
        fail(QStringLiteral("update download missing"));
        return;
    }
    if (assetSize_ > 0 && fi.size() != assetSize_) {
        QFile::remove(partPath);
        fail(QStringLiteral("update size mismatch: got %1, expected %2").arg(fi.size()).arg(assetSize_));
        return;
    }
    if (!assetSha256_.isEmpty()) {
        QString actual, verr;
        if (!verifyZip(partPath, &actual, &verr)) {
            QFile::remove(partPath);
            fail(QStringLiteral("update verification failed: ") + verr);
            return;
        }
        if (actual.compare(assetSha256_, Qt::CaseInsensitive) != 0) {
            QFile::remove(partPath);
            fail(QStringLiteral("SHA-256 mismatch: got %1, expected %2").arg(actual, assetSha256_));
            return;
        }
    } else {
        emitLog(QStringLiteral("warning: GitHub did not provide a sha256 digest; only size was verified"));
    }
    QFile::remove(localZip_);
    if (!QFile::rename(partPath, localZip_)) {
        QFile::remove(partPath);
        fail(QStringLiteral("cannot finalize update package"));
        return;
    }
    downloaded_ = QFileInfo(localZip_).size();
    status_ = Status::Ready;
    message_ = QStringLiteral("Update v%1 downloaded and verified (SHA-256).").arg(latest_);
    emitState();
    emitLog(QStringLiteral("update v%1 downloaded & verified (%2 bytes) -> %3")
                .arg(latest_).arg(downloaded_).arg(localZip_));
}

bool Updater::verifyZip(const QString& path, QString* actualSha, QString* error) const {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        if (error) *error = QStringLiteral("cannot open file: ") + f.errorString();
        return false;
    }
    QCryptographicHash hash(QCryptographicHash::Sha256);
    if (!hash.addData(&f)) {
        if (error) *error = QStringLiteral("cannot read file");
        return false;
    }
    if (actualSha) *actualSha = QString::fromLatin1(hash.result().toHex()).toLower();
    return true;
}

bool Updater::launchApplyHelper(QString* error) {
    QDir().mkpath(cacheDir_);
    const QString scriptPath = QDir(cacheDir_).filePath(QStringLiteral("apply-update.ps1"));
    const QString configPath = QDir(cacheDir_).filePath(QStringLiteral("apply-update.json"));
    const QString logPath = QDir(cacheDir_).filePath(QStringLiteral("apply.log"));
    {
        QFile sf(scriptPath);
        if (!sf.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            if (error) *error = QStringLiteral("cannot write update helper: ") + sf.errorString();
            return false;
        }
        // UTF-8 BOM makes Windows PowerShell 5 read the ASCII script reliably.
        sf.write("\xEF\xBB\xBF");
        sf.write(kApplyScript);
        sf.close();
    }
    QJsonObject cfg;
    cfg[QStringLiteral("oldPid")] = static_cast<double>(QCoreApplication::applicationPid());
    cfg[QStringLiteral("zip")] = QDir::toNativeSeparators(localZip_);
    cfg[QStringLiteral("appDir")] = QDir::toNativeSeparators(appDir_);
    cfg[QStringLiteral("exeName")] = exeName_;
    cfg[QStringLiteral("logPath")] = QDir::toNativeSeparators(logPath);
    cfg[QStringLiteral("elevated")] = installedEdition_;
    {
        QFile cf(configPath);
        if (!cf.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            if (error) *error = QStringLiteral("cannot write update helper config: ") + cf.errorString();
            return false;
        }
        cf.write(QJsonDocument(cfg).toJson(QJsonDocument::Indented));
        cf.close();
    }
    const QStringList args = {
        QStringLiteral("-NoProfile"), QStringLiteral("-ExecutionPolicy"), QStringLiteral("Bypass"),
        QStringLiteral("-WindowStyle"), QStringLiteral("Hidden"),
        QStringLiteral("-File"), scriptPath,
        QStringLiteral("-Config"), configPath,
    };
    if (installedEdition_) {
        QStringList quoted;
        for (const QString& a : args) quoted << quoteWinArg(a);
        const QString params = quoted.join(QLatin1Char(' '));
        const std::wstring wParams = params.toStdWString();
        const std::wstring wDir = QDir::toNativeSeparators(appDir_).toStdWString();
        const HINSTANCE h = ShellExecuteW(nullptr, L"runas", L"powershell.exe", wParams.c_str(),
                                          wDir.c_str(), SW_SHOWNORMAL);
        if (reinterpret_cast<INT_PTR>(h) <= 32) {
            if (error) *error = QStringLiteral("UAC was cancelled or the update helper could not start");
            return false;
        }
    } else {
        if (!QProcess::startDetached(QStringLiteral("powershell.exe"), args, appDir_)) {
            if (error) *error = QStringLiteral("could not start the update helper (powershell.exe)");
            return false;
        }
    }
    return true;
}

bool Updater::applyAndRestart() {
    if (status_ != Status::Ready || localZip_.isEmpty() || !QFileInfo::exists(localZip_)) {
        fail(QStringLiteral("no verified update package is ready"));
        return false;
    }
    if (QFileInfo(localZip_).size() != assetSize_ || assetSize_ <= 0) {
        fail(QStringLiteral("update package size changed; re-check for updates"));
        return false;
    }
    if (!assetSha256_.isEmpty()) {
        QString actual, verr;
        if (!verifyZip(localZip_, &actual, &verr) || actual.compare(assetSha256_, Qt::CaseInsensitive) != 0) {
            fail(QStringLiteral("update package failed SHA-256 verification; re-check for updates"));
            return false;
        }
    }
    status_ = Status::Applying;
    message_ = QStringLiteral("Launching update helper — VJVision will restart…");
    emitState();
    emitLog(QStringLiteral("applying update v%1 (%2)").arg(latest_, QDir::toNativeSeparators(localZip_)));
    QString err;
    if (!launchApplyHelper(&err)) {
        status_ = Status::Error;
        error_ = err;
        message_ = err;
        emitState();
        emitLog(QStringLiteral("apply failed: ") + err);
        return false;
    }
    emitLog(QStringLiteral("update helper started; closing VJVision for replacement"));
    QTimer::singleShot(450, this, [this] {
        if (onApply_) onApply_();
    });
    return true;
}

} // namespace vj
