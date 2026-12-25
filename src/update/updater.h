// GitHub Releases auto-updater for VJVision.
//
// Flow: background check -> semver compare with the compile-time version ->
// pick the Windows x64 zip asset -> stream download to data/update-cache ->
// verify size + GitHub's sha256 digest -> wait for the user to press
// "restart & update" -> PowerShell helper waits for the old process, extracts
// the zip over the app folder (data/ is never touched), restarts.
//
// It never restarts the app on its own: an update must not interrupt a live
// DJ set. The helper is launched before the app quits and waits on the old PID.
#pragma once

#include <QJsonObject>
#include <QObject>
#include <QString>

#include <functional>

class QFile;
class QNetworkAccessManager;
class QNetworkReply;

namespace vj {

class Updater : public QObject {
public:
    using StateCallback = std::function<void(const QJsonObject&)>;
    using LogCallback = std::function<void(const QString&)>;
    using ApplyCallback = std::function<void()>;

    explicit Updater(const QString& appDir, const QString& dataDir, QObject* parent = nullptr);
    ~Updater() override;

    void setStateCallback(StateCallback cb) { onState_ = std::move(cb); }
    void setLogCallback(LogCallback cb) { onLog_ = std::move(cb); }
    void setApplyCallback(ApplyCallback cb) { onApply_ = std::move(cb); }

    // manual=true -> user pressed "check for updates" (errors/up-to-date get a
    // toast); manual=false -> silent startup check (only a new version notifies).
    void check(bool manual = false);
    // Only valid in Ready state: spawns the helper and then asks the bridge to
    // quit so the helper can replace the locked exe. Returns false on error
    // (the state becomes Error and the app keeps running).
    bool applyAndRestart();

    QJsonObject snapshot() const;
    QString releasePageUrl() const;

    static QString normalizeVersion(const QString& tag);
    static int compareVersions(const QString& a, const QString& b);

private:
    enum class Status { Idle, Checking, UpToDate, Available, Downloading, Ready, Error, Applying };
    static QString statusName(Status s);

    void setStatus(Status s, const QString& message = QString());
    void fail(const QString& message);
    void emitState();
    void emitLog(const QString& line);
    void onCheckFinished(QNetworkReply* reply);
    void startDownload();
    void onDownloadFinished(QNetworkReply* reply);
    void abortActiveReply();
    bool verifyZip(const QString& path, QString* actualSha, QString* error) const;
    bool launchApplyHelper(QString* error);

    QString appDir_;
    QString dataDir_;
    QString cacheDir_;
    QString exeName_ = QStringLiteral("VJVision.exe");
    bool installedEdition_ = false;
    QString feedUrl_;

    Status status_ = Status::Idle;
    QString message_;
    QString error_;
    QString checkedAt_;
    bool manual_ = false;

    // release under consideration
    QString latest_;       // e.g. "3.0.1" (normalised)
    QString tag_;          // e.g. "v3.0.1"
    QString releaseName_;
    QString releaseNotes_;
    QString releaseUrl_;
    QString publishedAt_;

    // selected asset / download
    QString assetName_;
    QString assetUrl_;
    QString assetSha256_;  // lowercase hex, may be empty if GitHub omitted digest
    qint64 assetSize_ = 0;
    qint64 downloaded_ = 0;
    int lastProgressPct_ = -1;
    QString localZip_;

    QNetworkAccessManager* nam_ = nullptr;
    QNetworkReply* reply_ = nullptr;
    QFile* downloadFile_ = nullptr;

    StateCallback onState_;
    LogCallback onLog_;
    ApplyCallback onApply_;
};

} // namespace vj
