// SPDX-License-Identifier: GPL-3.0-only

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QSettings>
#include <QStandardPaths>

#include "lichii/configuration/lsfg4_steam.h"

namespace Lsfg4 {
namespace {

#ifdef Q_OS_WIN
constexpr auto PathCase = Qt::CaseInsensitive;
#else
constexpr auto PathCase = Qt::CaseSensitive;
#endif

bool IsLocal(const QString& path) {
#ifdef Q_OS_WIN
    static const QRegularExpression drive(QStringLiteral("^[A-Za-z]:/"));
    return drive.match(path).hasMatch() && path.indexOf(QLatin1Char(':'), 2) < 0;
#else
    return path.startsWith(QLatin1Char('/')) && !path.startsWith(QLatin1String("//"));
#endif
}

void AddRoot(QStringList& roots, const QString& candidate) {
    const QString path = QDir::fromNativeSeparators(candidate);
    if (!IsLocal(path) || path.contains(QChar::Null) ||
        path.split(QLatin1Char('/')).contains(QLatin1String(".."))) {
        return;
    }
    const QString root = QDir(path).canonicalPath();
    if (IsLocal(root) && !roots.contains(root, PathCase)) {
        roots.append(root);
    }
}

QString SteamFile(const QString& root, const QString& relative) {
    const QFileInfo file(QDir(root), relative);
    if (file.isFile() && file.canonicalFilePath().compare(file.filePath(), PathCase) == 0) {
        return file.filePath();
    }
    return {};
}

void AddLibraries(QStringList& libraries, const QString& root) {
    QFile file(SteamFile(root, QStringLiteral("steamapps/libraryfolders.vdf")));
    if (file.fileName().isEmpty() || !file.open(QIODevice::ReadOnly) || file.size() > 1024 * 1024) {
        return;
    }

    // Only libraryfolders/N (legacy) and libraryfolders/N/path name libraries. In particular,
    // numeric keys inside the nested "apps" table are not paths.
    static const QRegularExpression token(
        QStringLiteral(R"vdf(//[^\r\n]*|[{}]|"((?:[^"\\]|\\.)*)")vdf"));
    static const QRegularExpression index(QStringLiteral("^[0-9]+$"));
    const QString data = QString::fromUtf8(file.readAll());
    auto tokens = token.globalMatch(data);
    QStringList sections;
    QString key;
    while (tokens.hasNext()) {
        const auto match = tokens.next();
        if (match.capturedView().startsWith(QLatin1Char('{'))) {
            sections.append(key);
            key.clear();
        } else if (match.capturedView().startsWith(QLatin1Char('}'))) {
            if (sections.isEmpty()) {
                return;
            }
            sections.removeLast();
            key.clear();
        } else if (match.capturedStart(1) >= 0) {
            if (key.isNull()) {
                key = match.captured(1).toLower();
                continue;
            }
            if (!sections.isEmpty() && sections.first() == QLatin1String("libraryfolders") &&
                ((sections.size() == 1 && index.match(key).hasMatch()) ||
                 (sections.size() == 2 && index.match(sections.last()).hasMatch() &&
                  key == QLatin1String("path")))) {
                QString path = match.captured(1);
                AddRoot(libraries, path.replace(QStringLiteral("\\\\"), QStringLiteral("\\")));
            }
            key.clear();
        }
    }
}

} // namespace

QStringList SteamRoots() {
    QStringList roots;
#ifdef Q_OS_WIN
    const QSettings user(QStringLiteral("HKEY_CURRENT_USER\\Software\\Valve\\Steam"),
                         QSettings::NativeFormat);
    AddRoot(roots, user.value(QStringLiteral("SteamPath")).toString());
    for (const auto format : {QSettings::Registry32Format, QSettings::Registry64Format}) {
        const QSettings machine(QStringLiteral("HKEY_LOCAL_MACHINE\\SOFTWARE\\Valve\\Steam"),
                                format);
        AddRoot(roots, machine.value(QStringLiteral("InstallPath")).toString());
    }
    for (const char* name : {"ProgramFiles(x86)", "ProgramFiles"}) {
        AddRoot(roots, qEnvironmentVariable(name) + QStringLiteral("/Steam"));
    }
#elif defined(Q_OS_LINUX)
    AddRoot(roots, QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) +
                       QStringLiteral("/Steam"));
    for (const char* path : {".steam/steam", ".steam/root", ".local/share/Steam",
                             ".var/app/com.valvesoftware.Steam/.local/share/Steam",
                             "snap/steam/common/.local/share/Steam"}) {
        AddRoot(roots, QDir::home().filePath(QLatin1String(path)));
    }
#endif
    return roots;
}

QStringList FindSteamModels(const QStringList& roots) {
    QStringList libraries;
    for (const QString& root : roots) {
        AddRoot(libraries, root);
    }
    const QStringList clients = libraries;
    for (const QString& client : clients) {
        AddLibraries(libraries, client);
    }
    QStringList models;
    for (const QString& library : libraries) {
        const QString model =
            SteamFile(library, QStringLiteral("steamapps/common/Lossless Scaling/Lossless.dll"));
        if (!model.isEmpty()) {
            models.append(model);
        }
    }
    return models;
}

} // namespace Lsfg4
