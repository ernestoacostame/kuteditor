#include "UpdateManager.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDesktopServices>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QSysInfo>
#include <QTimer>
#include <QUrl>
#include <QVersionNumber>
#include <algorithm>

#ifndef APP_VERSION
#define APP_VERSION "2.93"
#endif

static const char *kReleasesApiUrl = "https://api.github.com/repos/ernestoacostame/kuteditor/releases/latest";

UpdateManager::UpdateManager(QObject *parent)
    : QObject(parent)
    , m_currentVersion(QStringLiteral(APP_VERSION))
{
}

UpdateManager::~UpdateManager()
{
    cancelDownload();
}

QString UpdateManager::normalizeVersionString(const QString &tag)
{
    QString v = tag.trimmed();
    if (v.startsWith(QLatin1Char('v'), Qt::CaseInsensitive))
        v = v.mid(1);
    return v;
}

int UpdateManager::compareVersions(const QString &a, const QString &b)
{
    const QVersionNumber va = QVersionNumber::fromString(normalizeVersionString(a));
    const QVersionNumber vb = QVersionNumber::fromString(normalizeVersionString(b));
    return QVersionNumber::compare(va, vb);
}

void UpdateManager::checkForUpdates(bool silent)
{
    if (m_checking || m_downloading || m_installing)
        return;

    m_checking = true;
    m_errorMessage.clear();
    m_statusMessage = silent ? QString() : tr("Buscando actualizaciones...");
    emit stateChanged();

    QNetworkRequest req{QUrl(QString::fromLatin1(kReleasesApiUrl))};
    req.setRawHeader("User-Agent", QStringLiteral("KutEditor/%1").arg(m_currentVersion).toUtf8());
    req.setRawHeader("Accept", "application/vnd.github+json");
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);

    QNetworkReply *reply = m_nam.get(req);
    m_activeReply = reply;

    connect(reply, &QNetworkReply::finished, this, [this, reply, silent]() {
        m_checking = false;
        if (reply->error() != QNetworkReply::NoError) {
            if (!silent) {
                m_errorMessage = tr("No se pudo comprobar si hay actualizaciones: %1").arg(reply->errorString());
                m_statusMessage.clear();
            }
            reply->deleteLater();
            emit stateChanged();
            emit updateCheckFinished(false, silent);
            return;
        }

        const QByteArray payload = reply->readAll();
        reply->deleteLater();
        parseReleaseJson(payload, silent);
    });
}

void UpdateManager::parseReleaseJson(const QByteArray &data, bool silent)
{
    const QJsonDocument doc = QJsonDocument::fromJson(data);
    if (!doc.isObject()) {
        if (!silent)
            m_errorMessage = tr("Respuesta inválida del servidor de actualizaciones.");
        emit stateChanged();
        emit updateCheckFinished(false, silent);
        return;
    }

    const QJsonObject obj = doc.object();
    const QString tag = normalizeVersionString(obj.value(QStringLiteral("tag_name")).toString());
    m_latestVersion = tag;
    m_releaseNotes = obj.value(QStringLiteral("body")).toString().trimmed();
    m_releaseUrl = obj.value(QStringLiteral("html_url")).toString();
    m_sha256SumsUrl.clear();
    m_packages.clear();
    m_availablePackages.clear();

    const bool newer = !tag.isEmpty() && compareVersions(tag, m_currentVersion) > 0;
    m_updateAvailable = newer;

    if (!newer) {
        m_statusMessage = silent ? QString() : tr("Ya tienes la última versión (%1).").arg(m_currentVersion);
        emit stateChanged();
        emit updateCheckFinished(false, silent);
        return;
    }

    // Detect OS / distro / architecture preferences
    const QString arch = QSysInfo::currentCpuArchitecture().toLower();
    const bool isArm64 = arch.contains(QStringLiteral("arm64")) || arch.contains(QStringLiteral("aarch64"));

#ifdef Q_OS_LINUX
    bool isDebianLike = false;
    bool isArchLike = false;
    QFile osRelease(QStringLiteral("/etc/os-release"));
    if (osRelease.open(QIODevice::ReadOnly | QIODevice::Text)) {
        const QString text = QString::fromUtf8(osRelease.readAll()).toLower();
        isDebianLike = text.contains(QStringLiteral("debian")) || text.contains(QStringLiteral("ubuntu"))
                    || text.contains(QStringLiteral("linuxmint")) || text.contains(QStringLiteral("pop"));
        isArchLike = text.contains(QStringLiteral("arch")) || text.contains(QStringLiteral("manjaro"))
                  || text.contains(QStringLiteral("cachyos")) || text.contains(QStringLiteral("endeavouros"));
    }
#endif

    const QJsonArray assets = obj.value(QStringLiteral("assets")).toArray();
    for (const QJsonValue &val : assets) {
        const QJsonObject asset = val.toObject();
        const QString name = asset.value(QStringLiteral("name")).toString();
        const QString lower = name.toLower();
        const QString url = asset.value(QStringLiteral("browser_download_url")).toString();
        const qint64 size = static_cast<qint64>(asset.value(QStringLiteral("size")).toDouble(0));

        if (lower.contains(QStringLiteral("sha256")) || lower.endsWith(QStringLiteral(".sha256sum"))) {
            m_sha256SumsUrl = url;
            continue;
        }

        // Skip assets clearly meant for another architecture when tagged
        if (isArm64 && (lower.contains(QStringLiteral("amd64")) || lower.contains(QStringLiteral("x86_64")) || lower.contains(QStringLiteral("win64"))))
            continue;
        if (!isArm64 && (lower.contains(QStringLiteral("arm64")) || lower.contains(QStringLiteral("aarch64"))))
            continue;

#ifdef Q_OS_LINUX
        if (lower.endsWith(QStringLiteral(".exe")) || lower.endsWith(QStringLiteral(".msi"))
            || lower.endsWith(QStringLiteral(".dmg")) || lower.contains(QStringLiteral("windows"))
            || lower.contains(QStringLiteral("macos"))) {
            continue;
        }

        PackageAsset pkg;
        pkg.url = url;
        pkg.fileName = name;
        pkg.size = size;

        if (lower.endsWith(QStringLiteral(".deb"))) {
            pkg.format = QStringLiteral("deb");
            pkg.label = tr("Paquete Debian / Ubuntu (.deb)");
            pkg.priority = isDebianLike ? 100 : 40;
        } else if (lower.endsWith(QStringLiteral(".pkg.tar.zst"))) {
            pkg.format = QStringLiteral("pkg.tar.zst");
            pkg.label = tr("Paquete Arch Linux (.pkg.tar.zst)");
            pkg.priority = isArchLike ? 100 : 35;
        } else if (lower.endsWith(QStringLiteral(".tar.zst"))) {
            pkg.format = QStringLiteral("tar.zst");
            pkg.label = tr("Archivo comprimido (.tar.zst)");
            pkg.priority = isArchLike ? 80 : 50;
        } else if (lower.endsWith(QStringLiteral(".tar.gz")) || lower.endsWith(QStringLiteral(".tgz"))) {
            pkg.format = QStringLiteral("tar.gz");
            pkg.label = tr("Archivo comprimido (.tar.gz)");
            pkg.priority = 30;
        } else if (lower.endsWith(QStringLiteral(".tar.xz"))) {
            pkg.format = QStringLiteral("tar.xz");
            pkg.label = tr("Archivo comprimido (.tar.xz)");
            pkg.priority = 30;
        } else {
            continue;
        }
        m_packages.append(pkg);
#elif defined(Q_OS_WIN)
        if (lower.endsWith(QStringLiteral(".deb")) || lower.endsWith(QStringLiteral(".rpm"))
            || lower.endsWith(QStringLiteral(".pkg.tar.zst")) || lower.endsWith(QStringLiteral(".dmg"))
            || lower.contains(QStringLiteral("linux")) || lower.contains(QStringLiteral("macos"))) {
            continue;
        }

        PackageAsset pkg;
        pkg.url = url;
        pkg.fileName = name;
        pkg.size = size;

        if (lower.endsWith(QStringLiteral(".exe"))) {
            pkg.format = QStringLiteral("exe");
            pkg.label = tr("Instalador Windows (.exe)");
            pkg.priority = 100;
        } else if (lower.endsWith(QStringLiteral(".msi"))) {
            pkg.format = QStringLiteral("msi");
            pkg.label = tr("Paquete Windows Installer (.msi)");
            pkg.priority = 90;
        } else if (lower.endsWith(QStringLiteral(".zip"))) {
            pkg.format = QStringLiteral("zip");
            pkg.label = tr("Versión portable (.zip)");
            pkg.priority = 60;
        } else {
            continue;
        }
        m_packages.append(pkg);
#endif
    }

    std::sort(m_packages.begin(), m_packages.end(), [](const PackageAsset &a, const PackageAsset &b) {
        return a.priority > b.priority;
    });

    for (const PackageAsset &p : m_packages) {
        QVariantMap map;
        map.insert(QStringLiteral("label"), QStringLiteral("%1 — %2").arg(p.label, p.fileName));
        map.insert(QStringLiteral("format"), p.format);
        map.insert(QStringLiteral("url"), p.url);
        map.insert(QStringLiteral("size"), p.size);
        m_availablePackages.append(map);
    }

    if (!m_packages.isEmpty()) {
        selectPackage(0);
        m_statusMessage = tr("Nueva versión %1 disponible.").arg(m_latestVersion);
    } else {
        m_packageLabel.clear();
        m_packageUrl.clear();
        m_packageFileName.clear();
        m_packageFormat.clear();
        m_packageSizeBytes = 0;
        m_statusMessage = tr("Nueva versión %1 disponible en GitHub.").arg(m_latestVersion);
    }

    emit stateChanged();
    emit updateCheckFinished(true, silent);
}

void UpdateManager::selectPackage(int index)
{
    if (index < 0 || index >= m_packages.size())
        return;

    const PackageAsset &p = m_packages.at(index);
    m_packageLabel = p.label;
    m_packageFormat = p.format;
    m_packageUrl = p.url;
    m_packageFileName = p.fileName;
    m_packageSizeBytes = p.size;
    emit stateChanged();
}

void UpdateManager::downloadAndInstall()
{
    if (m_downloading || m_installing || m_packageUrl.isEmpty())
        return;

    m_downloading = true;
    m_errorMessage.clear();
    m_expectedSha256.clear();
    m_downloadProgress = 0.0;
    m_statusMessage = tr("Preparando descarga...");
    emit stateChanged();
    emit progressChanged();

    // Fetch SHA256SUMS first if published alongside the release
    if (!m_sha256SumsUrl.isEmpty()) {
        QNetworkRequest sumReq{QUrl(m_sha256SumsUrl)};
        sumReq.setRawHeader("User-Agent", QStringLiteral("KutEditor/%1").arg(m_currentVersion).toUtf8());
        sumReq.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
        QNetworkReply *sumReply = m_nam.get(sumReq);
        connect(sumReply, &QNetworkReply::finished, this, [this, sumReply]() {
            if (sumReply->error() == QNetworkReply::NoError) {
                m_expectedSha256 = detectExpectedSha256(sumReply->readAll(), m_packageFileName);
            }
            sumReply->deleteLater();
            if (m_downloading)
                startPackageDownload(m_packageUrl, m_packageFileName);
        });
        return;
    }

    startPackageDownload(m_packageUrl, m_packageFileName);
}

void UpdateManager::startPackageDownload(const QString &url, const QString &fileName)
{
    // Directorio privado con nombre aleatorio (QTemporaryDir lo crea 0700 y
    // falla si ya existe): evita que otro usuario local pre-cree el directorio
    // en /tmp y sustituya el paquete antes de instalarlo con pkexec.
    const QString baseTmp = QStandardPaths::writableLocation(QStandardPaths::TempLocation);
    m_updateDir = std::make_unique<QTemporaryDir>(baseTmp + QStringLiteral("/kuteditor-update-XXXXXX"));
    if (!m_updateDir->isValid()) {
        m_downloading = false;
        m_errorMessage = tr("No se pudo crear el directorio temporal: %1").arg(m_updateDir->errorString());
        m_updateDir.reset();
        emit stateChanged();
        return;
    }
#ifdef Q_OS_WIN
    // En Windows el instalador / script .bat se ejecuta tras cerrar la app:
    // no borrar el directorio al destruir el QTemporaryDir.
    m_updateDir->setAutoRemove(false);
#endif
    const QString dirPath = m_updateDir->path();

    const QString localPath = dirPath + QLatin1Char('/') + QFileInfo(fileName).fileName();
    if (m_downloadFile) {
        m_downloadFile->close();
        m_downloadFile->deleteLater();
        m_downloadFile = nullptr;
    }

    m_downloadWriteFailed = false;
    m_downloadFile = new QFile(localPath, this);
    if (!m_downloadFile->open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
        m_downloading = false;
        m_errorMessage = tr("No se pudo crear el archivo temporal: %1").arg(localPath);
        m_downloadFile->deleteLater();
        m_downloadFile = nullptr;
        emit stateChanged();
        return;
    }

    m_statusMessage = tr("Descargando %1...").arg(fileName);
    emit stateChanged();

    QNetworkRequest req{QUrl(url)};
    req.setRawHeader("User-Agent", QStringLiteral("KutEditor/%1").arg(m_currentVersion).toUtf8());
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);

    QNetworkReply *reply = m_nam.get(req);
    m_activeReply = reply;

    connect(reply, &QNetworkReply::readyRead, this, [this, reply]() {
        if (m_downloadFile && m_downloadFile->isOpen()) {
            const QByteArray chunk = reply->readAll();
            if (m_downloadFile->write(chunk) != chunk.size()) {
                // Disco lleno / error de E/S: abortar en vez de instalar un paquete truncado.
                m_downloadWriteFailed = true;
                m_downloadFile->close();
                reply->abort();
            }
        }
    });

    connect(reply, &QNetworkReply::downloadProgress, this, [this](qint64 received, qint64 total) {
        if (total > 0) {
            m_downloadProgress = static_cast<double>(received) / static_cast<double>(total);
            emit progressChanged();
        }
    });

    connect(reply, &QNetworkReply::finished, this, [this, reply, localPath]() {
        const bool writeFailed = m_downloadWriteFailed;
        const bool aborted = !writeFailed && (reply->error() == QNetworkReply::OperationCanceledError);
        bool hasErr = writeFailed || (reply->error() != QNetworkReply::NoError);
        QString errStr = reply->errorString();

        if (m_downloadFile) {
            if (m_downloadFile->isOpen()) {
                const QByteArray rest = reply->readAll();
                if (m_downloadFile->write(rest) != rest.size() || !m_downloadFile->flush()) {
                    hasErr = true;
                    errStr = m_downloadFile->errorString();
                }
                m_downloadFile->close();
            } else if (writeFailed) {
                errStr = m_downloadFile->errorString();
            }
            m_downloadFile->deleteLater();
            m_downloadFile = nullptr;
        }
        reply->deleteLater();

        m_downloading = false;

        if (aborted) {
            QFile::remove(localPath);
            m_statusMessage = tr("Descarga cancelada.");
            m_downloadProgress = 0.0;
            emit stateChanged();
            emit progressChanged();
            return;
        }

        if (hasErr || QFileInfo(localPath).size() == 0) {
            QFile::remove(localPath);
            m_errorMessage = tr("Error al descargar la actualización: %1").arg(errStr);
            m_statusMessage.clear();
            emit stateChanged();
            return;
        }

        // Fail-closed: sin hash publicado (o sin entrada exacta para este
        // archivo) no se instala nada.
        if (m_expectedSha256.isEmpty()) {
            QFile::remove(localPath);
            m_errorMessage = tr("No se pudo verificar el paquete descargado (no hay suma SHA-256 publicada). Descarga abortada por seguridad.");
            m_statusMessage.clear();
            emit stateChanged();
            return;
        }
        if (!verifySha256(localPath, m_expectedSha256)) {
            QFile::remove(localPath);
            m_errorMessage = tr("La verificación SHA-256 del paquete descargado falló. Descarga abortada por seguridad.");
            m_statusMessage.clear();
            emit stateChanged();
            return;
        }

        m_downloadProgress = 1.0;
        emit progressChanged();
        installDownloadedPackage(localPath, m_packageFormat);
    });
}

void UpdateManager::cancelDownload()
{
    if (m_activeReply) {
        m_activeReply->abort();
        m_activeReply = nullptr;
    }
    if (m_downloadFile) {
        m_downloadFile->close();
        m_downloadFile->deleteLater();
        m_downloadFile = nullptr;
    }
    if (m_downloading) {
        m_downloading = false;
        emit stateChanged();
    }
}

QString UpdateManager::detectExpectedSha256(const QByteArray &sumsData, const QString &fileName) const
{
    const QString target = QFileInfo(fileName).fileName();
    const QStringList lines = QString::fromUtf8(sumsData).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    for (const QString &line : lines) {
        // Formato sha256sum: "<hash>  <archivo>" o "<hash> *<archivo>".
        // Comparar el nombre exacto (no substring: foo.deb != foo.deb.zsync).
        const QStringList parts = line.trimmed().split(QRegularExpression(QStringLiteral("\\s+")),
                                                       Qt::SkipEmptyParts);
        if (parts.size() < 2)
            continue;
        QString name = parts.at(1);
        if (name.startsWith(QLatin1Char('*')))
            name.remove(0, 1);
        if (QFileInfo(name).fileName() != target)
            continue;
        const QString hash = parts.at(0).toLower();
        static const QRegularExpression hexRe(QStringLiteral("^[0-9a-f]{64}$"));
        if (hexRe.match(hash).hasMatch())
            return hash;
    }
    return {};
}

bool UpdateManager::verifySha256(const QString &filePath, const QString &expectedHex) const
{
    QFile f(filePath);
    if (!f.open(QIODevice::ReadOnly))
        return false;

    QCryptographicHash hasher(QCryptographicHash::Sha256);
    if (!hasher.addData(&f))
        return false;

    return hasher.result().toHex().toLower() == expectedHex.toLower().toLatin1();
}

void UpdateManager::installDownloadedPackage(const QString &localPath, const QString &format)
{
    m_installing = true;
    m_errorMessage.clear();
    m_statusMessage = tr("Instalando actualización...");
    emit stateChanged();

#ifdef Q_OS_LINUX
    QString program;
    QStringList args;

    if (format == QStringLiteral("deb")) {
        program = QStringLiteral("pkexec");
        if (!QStandardPaths::findExecutable(QStringLiteral("apt")).isEmpty()) {
            args << QStringLiteral("apt") << QStringLiteral("install") << QStringLiteral("-y") << localPath;
        } else {
            args << QStringLiteral("dpkg") << QStringLiteral("-i") << localPath;
        }
    } else if (format == QStringLiteral("pkg.tar.zst")) {
        program = QStringLiteral("pkexec");
        args << QStringLiteral("pacman") << QStringLiteral("-U") << QStringLiteral("--noconfirm") << localPath;
    } else if (format == QStringLiteral("tar.zst") || format == QStringLiteral("tar.gz") || format == QStringLiteral("tar.xz")) {
        const QString appDir = QCoreApplication::applicationDirPath();
        const QString extractDir = QFileInfo(localPath).absolutePath() + QStringLiteral("/extracted");
        QDir().mkpath(extractDir);

        QString tarFlag = QStringLiteral("-xf");
        if (format == QStringLiteral("tar.zst"))
            tarFlag = QStringLiteral("--zstd");

        const QString script = QStringLiteral(
            "mkdir -p \"$1\" && tar %1 \"$2\" -C \"$1\" && "
            "SRC=\"$1\"; "
            "if [ \"$(ls -1 \"$1\" | wc -l)\" = \"1\" ] && [ -d \"$1/$(ls -1 \"$1\")\" ]; then SRC=\"$1/$(ls -1 \"$1\")\"; fi; "
            "cp -rf \"$SRC\"/* \"$3\"/")
            .arg(format == QStringLiteral("tar.zst") ? QStringLiteral("--zstd -xf") : QStringLiteral("-xf"));

        const bool userWritable = QFileInfo(appDir).isWritable();
        if (userWritable) {
            program = QStringLiteral("/bin/sh");
            args << QStringLiteral("-c") << script << QStringLiteral("_") << extractDir << localPath << appDir;
        } else {
            program = QStringLiteral("pkexec");
            args << QStringLiteral("/bin/sh") << QStringLiteral("-c") << script << QStringLiteral("_") << extractDir << localPath << appDir;
        }
    } else {
        m_installing = false;
        m_errorMessage = tr("Formato de paquete no soportado para instalación automática: %1").arg(format);
        emit stateChanged();
        return;
    }

    auto *proc = new QProcess(this);
    m_installProcess = proc;
    connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
            this, [this, proc, localPath](int exitCode, QProcess::ExitStatus status) {
        const QString stdErr = QString::fromUtf8(proc->readAllStandardError()).trimmed();
        proc->deleteLater();
        m_installing = false;

        if (status == QProcess::NormalExit && exitCode == 0) {
            QFile::remove(localPath);
            m_restartRequired = true;
            m_updateAvailable = false;
            m_statusMessage = tr("Actualización instalada correctamente. Reinicia KutEditor para aplicar los cambios.");
        } else {
            m_errorMessage = stdErr.isEmpty()
                ? tr("La instalación fue cancelada o falló (código %1).").arg(exitCode)
                : tr("Error al instalar: %1").arg(stdErr);
            m_statusMessage.clear();
        }
        emit stateChanged();
    });

    proc->start(program, args);

#elif defined(Q_OS_WIN)
    const QString nativePath = QDir::toNativeSeparators(localPath);
    bool launched = false;

    if (format == QStringLiteral("exe")) {
        launched = QProcess::startDetached(nativePath, {QStringLiteral("/SILENT")});
        if (!launched)
            launched = QProcess::startDetached(nativePath, {});
    } else if (format == QStringLiteral("msi")) {
        launched = QProcess::startDetached(QStringLiteral("msiexec.exe"),
                                           {QStringLiteral("/i"), nativePath, QStringLiteral("/qb")});
    } else if (format == QStringLiteral("zip")) {
        const QString appDir = QDir::toNativeSeparators(QCoreApplication::applicationDirPath());
        const QString exePath = QDir::toNativeSeparators(QCoreApplication::applicationFilePath());
        const QString batPath = QDir::toNativeSeparators(QFileInfo(localPath).absolutePath() + QStringLiteral("/update_kuteditor.bat"));
        const qint64 pid = QCoreApplication::applicationPid();

        QFile bat(batPath);
        if (bat.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text)) {
            const QString content = QStringLiteral(
                "@echo off\r\n"
                ":waitloop\r\n"
                "tasklist /FI \"PID eq %1\" 2>NUL | find \"%1\" >NUL\r\n"
                "if not errorlevel 1 (\r\n"
                "  timeout /t 1 /nobreak >NUL\r\n"
                "  goto waitloop\r\n"
                ")\r\n"
                "powershell -NoProfile -ExecutionPolicy Bypass -Command \"Expand-Archive -LiteralPath '%2' -DestinationPath '%3' -Force\"\r\n"
                "del /f /q \"%2\" >NUL 2>&1\r\n"
                "start \"\" \"%4\"\r\n"
                "del /f /q \"%%~f0\" >NUL 2>&1\r\n")
                .arg(pid)
                .arg(nativePath)
                .arg(appDir)
                .arg(exePath);
            bat.write(content.toLocal8Bit());
            bat.close();
            launched = QProcess::startDetached(QStringLiteral("cmd.exe"), {QStringLiteral("/C"), batPath});
        }
    }

    m_installing = false;
    if (launched) {
        m_statusMessage = tr("Instalador iniciado. Cerrando KutEditor para completar la actualización...");
        emit stateChanged();
        QTimer::singleShot(400, qApp, &QCoreApplication::quit);
    } else {
        m_errorMessage = tr("No se pudo iniciar el instalador descargado: %1").arg(nativePath);
        emit stateChanged();
    }
#endif
}

void UpdateManager::restartApplication()
{
    const QString exe = QCoreApplication::applicationFilePath();
    const QStringList args = QCoreApplication::arguments().mid(1);
    if (QProcess::startDetached(exe, args)) {
        QCoreApplication::quit();
    }
}

void UpdateManager::openReleasePage()
{
    const QUrl url(m_releaseUrl.isEmpty()
                       ? QStringLiteral("https://github.com/ernestoacostame/kuteditor/releases/latest")
                       : m_releaseUrl);
    QDesktopServices::openUrl(url);
}
