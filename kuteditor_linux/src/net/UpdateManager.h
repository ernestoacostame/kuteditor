#pragma once

#include <QObject>
#include <QString>
#include <QVariantList>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QPointer>
#include <QFile>
#include <QProcess>
#include <QTemporaryDir>
#include <memory>

class UpdateManager : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool checking READ checking NOTIFY stateChanged)
    Q_PROPERTY(bool downloading READ downloading NOTIFY stateChanged)
    Q_PROPERTY(bool installing READ installing NOTIFY stateChanged)
    Q_PROPERTY(bool updateAvailable READ updateAvailable NOTIFY stateChanged)
    Q_PROPERTY(bool restartRequired READ restartRequired NOTIFY stateChanged)
    Q_PROPERTY(double downloadProgress READ downloadProgress NOTIFY progressChanged)
    Q_PROPERTY(QString currentVersion READ currentVersion CONSTANT)
    Q_PROPERTY(QString latestVersion READ latestVersion NOTIFY stateChanged)
    Q_PROPERTY(QString releaseNotes READ releaseNotes NOTIFY stateChanged)
    Q_PROPERTY(QString releaseUrl READ releaseUrl NOTIFY stateChanged)
    Q_PROPERTY(QString packageLabel READ packageLabel NOTIFY stateChanged)
    Q_PROPERTY(QString packageUrl READ packageUrl NOTIFY stateChanged)
    Q_PROPERTY(qint64 packageSizeBytes READ packageSizeBytes NOTIFY stateChanged)
    Q_PROPERTY(QVariantList availablePackages READ availablePackages NOTIFY stateChanged)
    Q_PROPERTY(QString statusMessage READ statusMessage NOTIFY stateChanged)
    Q_PROPERTY(QString errorMessage READ errorMessage NOTIFY stateChanged)

public:
    explicit UpdateManager(QObject *parent = nullptr);
    ~UpdateManager() override;

    bool checking() const { return m_checking; }
    bool downloading() const { return m_downloading; }
    bool installing() const { return m_installing; }
    bool updateAvailable() const { return m_updateAvailable; }
    bool restartRequired() const { return m_restartRequired; }
    double downloadProgress() const { return m_downloadProgress; }
    QString currentVersion() const { return m_currentVersion; }
    QString latestVersion() const { return m_latestVersion; }
    QString releaseNotes() const { return m_releaseNotes; }
    QString releaseUrl() const { return m_releaseUrl; }
    QString packageLabel() const { return m_packageLabel; }
    QString packageUrl() const { return m_packageUrl; }
    qint64 packageSizeBytes() const { return m_packageSizeBytes; }
    QVariantList availablePackages() const { return m_availablePackages; }
    QString statusMessage() const { return m_statusMessage; }
    QString errorMessage() const { return m_errorMessage; }

    Q_INVOKABLE void checkForUpdates(bool silent = false);
    Q_INVOKABLE void selectPackage(int index);
    Q_INVOKABLE void downloadAndInstall();
    Q_INVOKABLE void cancelDownload();
    Q_INVOKABLE void restartApplication();
    Q_INVOKABLE void openReleasePage();

signals:
    void stateChanged();
    void progressChanged();
    void updateCheckFinished(bool available, bool silent);

private:
    struct PackageAsset {
        QString label;
        QString format;
        QString url;
        QString fileName;
        qint64 size = 0;
        int priority = 0;
    };

    void parseReleaseJson(const QByteArray &data, bool silent);
    void startPackageDownload(const QString &url, const QString &fileName);
    void installDownloadedPackage(const QString &localPath, const QString &format);
    QString detectExpectedSha256(const QByteArray &sumsData, const QString &fileName) const;
    bool verifySha256(const QString &filePath, const QString &expectedHex) const;
    static QString normalizeVersionString(const QString &tag);
    static int compareVersions(const QString &a, const QString &b);

    QNetworkAccessManager m_nam;
    QPointer<QNetworkReply> m_activeReply;
    QPointer<QProcess> m_installProcess;
    QFile *m_downloadFile = nullptr;
    bool m_downloadWriteFailed = false;
    // Directorio privado (0700, nombre aleatorio) para descarga + instalación.
    std::unique_ptr<QTemporaryDir> m_updateDir;

    bool m_checking = false;
    bool m_downloading = false;
    bool m_installing = false;
    bool m_updateAvailable = false;
    bool m_restartRequired = false;
    double m_downloadProgress = 0.0;

    QString m_currentVersion;
    QString m_latestVersion;
    QString m_releaseNotes;
    QString m_releaseUrl;
    QString m_packageLabel;
    QString m_packageFormat;
    QString m_packageUrl;
    QString m_packageFileName;
    qint64 m_packageSizeBytes = 0;
    QString m_sha256SumsUrl;
    QString m_expectedSha256;
    QList<PackageAsset> m_packages;
    QVariantList m_availablePackages;

    QString m_statusMessage;
    QString m_errorMessage;
};
