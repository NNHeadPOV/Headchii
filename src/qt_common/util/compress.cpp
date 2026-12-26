// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "compress.h"
#include "quazipfileinfo.h"

#include <cerrno>
#include <filesystem>
#include <system_error>
#include <utility>
#include <vector>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <aclapi.h>
#ifdef _MSC_VER
#pragma comment(lib, "advapi32.lib")
#endif
#elif defined(__APPLE__)
#include <sys/acl.h>
#include <sys/stat.h>
#include <unistd.h>
#elif defined(__linux__)
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>
#elif defined(__FreeBSD__) || defined(__NetBSD__)
#include <sys/acl.h>
#include <sys/stat.h>
#include <unistd.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QRandomGenerator>
#include <QStringList>
#include <QTemporaryFile>
#include <quazipfile.h>

/** This is a modified version of JlCompress **/
namespace QtCommon::Compress {

static bool compressSubDirImpl(QuaZip* zip, QString dir, QString origDir, const Options& options,
                               std::size_t total, std::size_t& progress,
                               const QtCommon::QtProgressCallback& callback,
                               const QStringList& skipPaths, const QString& destAbs);

static bool SameExistingFile(const QString& path, const QString& other) {
    if (path.isEmpty() || other.isEmpty()) {
        return false;
    }
    if (path == other) {
        return true;
    }
    std::error_code ec;
    const bool same =
        std::filesystem::equivalent(std::filesystem::path{path.toStdU16String()},
                                    std::filesystem::path{other.toStdU16String()}, ec);
    return !ec && same;
}

static bool SameFolder(const QString& path, const QString& other) {
    if (path == other) {
        return true;
    }
#ifdef _WIN32
    if (path.compare(other, Qt::CaseInsensitive) == 0) {
        return true;
    }
#endif
    return SameExistingFile(path, other);
}

// Give each staging file its own exclusive marker. Two interrupted exports must not
// overwrite each other's record, or any existing file beside the archive.
static const QString MarkerSuffix = QStringLiteral(".lichii-staging");
static const QByteArray MarkerContents = QByteArrayLiteral("Lichii zip staging v1\n");

static bool IsExportStagingFile(const QString& path, const QString& destAbs) {
    if (destAbs.isEmpty()) {
        return false;
    }
    const QFileInfo file(path);
    const QFileInfo dest(destAbs);
    QString name = file.fileName();
    if (name.endsWith(MarkerSuffix)) {
        name.chop(MarkerSuffix.size());
    }
#ifdef _WIN32
    constexpr auto comparison = Qt::CaseInsensitive;
#else
    constexpr auto comparison = Qt::CaseSensitive;
#endif
    if (name.size() != dest.fileName().size() + 12 ||
        !name.startsWith(dest.fileName() + QLatin1Char('.'), comparison) ||
        !name.endsWith(QStringLiteral(".part")) ||
        !SameFolder(file.absolutePath(), dest.absolutePath())) {
        return false;
    }
    QFile marker(file.absoluteDir().filePath(name + MarkerSuffix));
    const QFileInfo info(marker);
    return info.isFile() && !info.isSymLink() && marker.open(QIODevice::ReadOnly) &&
           marker.read(MarkerContents.size() + 1) == MarkerContents;
}

static void RestoreStagingWrite(const std::filesystem::path& stagingPath) {
    std::error_code perm_ec;
    std::filesystem::permissions(stagingPath, std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::add, perm_ec);
}

static bool CreateNewStagingFile(const QString& destAbs, QString& partialPath,
                                 std::filesystem::perms& created) {
    static constexpr char Alphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
    for (int attempt = 0; attempt < 128; ++attempt) {
        QString mid(6, QLatin1Char('A'));
        for (int i = 0; i < 6; ++i) {
            mid[i] = QLatin1Char(Alphabet[QRandomGenerator::global()->bounded(62)]);
        }
        const QString path = destAbs + QLatin1Char('.') + mid + QStringLiteral(".part");
        QFile file(path);
        if (file.open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
            // umask 0222 would otherwise leave a 0444 file that WriteZip cannot reopen.
            std::error_code ec;
            const std::filesystem::path native{path.toStdU16String()};
            created = std::filesystem::status(native, ec).permissions();
#ifndef _WIN32
            if (!ec) {
                std::filesystem::permissions(native, std::filesystem::perms::owner_read |
                                                         std::filesystem::perms::owner_write,
                                             std::filesystem::perm_options::add, ec);
            }
#endif
            if (ec) {
                file.remove();
                return false;
            }
            partialPath = QFileInfo(path).absoluteFilePath();
            return true;
        }
    }
    return false;
}

static bool CopyExistingAccess([[maybe_unused]] const std::filesystem::path& from,
                               [[maybe_unused]] const std::filesystem::path& to) {
#ifdef _WIN32
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    PACL dacl = nullptr;
    if (GetNamedSecurityInfoW(from.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr,
                              nullptr, &dacl, nullptr, &descriptor) != ERROR_SUCCESS) {
        return false;
    }
    SECURITY_DESCRIPTOR_CONTROL control = 0;
    DWORD revision = 0;
    SECURITY_INFORMATION info = DACL_SECURITY_INFORMATION;
    if (GetSecurityDescriptorControl(descriptor, &control, &revision) &&
        (control & SE_DACL_PROTECTED) != 0) {
        info |= PROTECTED_DACL_SECURITY_INFORMATION;
    }
    std::wstring dest = to.wstring();
    const DWORD set =
        SetNamedSecurityInfoW(dest.data(), SE_FILE_OBJECT, info, nullptr, nullptr, dacl, nullptr);
    LocalFree(descriptor);
    return set == ERROR_SUCCESS;
#elif defined(__APPLE__)
    acl_t acl = acl_get_file(from.c_str(), ACL_TYPE_EXTENDED);
    if (!acl) {
        if (errno != ENOENT && errno != ENOTSUP && errno != EOPNOTSUPP) {
            return false;
        }
        acl_t empty = acl_init(0);
        if (!empty) {
            return false;
        }
        const bool cleared = acl_set_file(to.c_str(), ACL_TYPE_EXTENDED, empty) == 0;
        const int clear_error = errno;
        acl_free(empty);
        return cleared || clear_error == ENOENT || clear_error == ENOTSUP ||
               clear_error == EOPNOTSUPP;
    }
    const bool copied = acl_set_file(to.c_str(), ACL_TYPE_EXTENDED, acl) == 0;
    acl_free(acl);
    return copied;
#elif defined(__linux__)
    const ssize_t size = getxattr(from.c_str(), "system.posix_acl_access", nullptr, 0);
    if (size < 0) {
        if (errno != ENODATA && errno != ENOTSUP && errno != EOPNOTSUPP) {
            return false;
        }
        return removexattr(to.c_str(), "system.posix_acl_access") == 0 || errno == ENODATA ||
               errno == ENOTSUP || errno == EOPNOTSUPP;
    }
    std::vector<char> acl(static_cast<std::size_t>(size));
    if (getxattr(from.c_str(), "system.posix_acl_access", acl.data(), acl.size()) != size) {
        return false;
    }
    return setxattr(to.c_str(), "system.posix_acl_access", acl.data(), acl.size(), 0) == 0;
#elif defined(__DragonFly__)
    // The native file systems use mode bits.
    return true;
#elif defined(__FreeBSD__) || defined(__NetBSD__)
#if defined(__FreeBSD__) && defined(_PC_ACL_NFS4)
    if (pathconf(from.c_str(), _PC_ACL_NFS4) > 0) {
        // Setting mode bits after a non-trivial NFSv4 list can change its rules.
        acl_t nfs = acl_get_file(from.c_str(), ACL_TYPE_NFS4);
        if (!nfs) {
            return false;
        }
        int trivial = 0;
        const bool safe = acl_is_trivial_np(nfs, &trivial) == 0 && trivial != 0;
        acl_free(nfs);
        return safe;
    }
#endif
    acl_t acl = acl_get_file(from.c_str(), ACL_TYPE_ACCESS);
    if (!acl) {
        return errno == ENOTSUP || errno == EOPNOTSUPP;
    }
    const bool copied = acl_set_file(to.c_str(), ACL_TYPE_ACCESS, acl) == 0;
    acl_free(acl);
    return copied;
#else
    // Preserve the previous mode-only behavior on hosts without a list implementation.
    return true;
#endif
}

static bool WriteZip(const QString& path, const QStringList& skipPaths, const QString& destAbs,
                     const QString& dir, const Options& options,
                     const QtCommon::QtProgressCallback& callback) {
    QuaZip zip(path);
    if (!zip.open(QuaZip::mdCreate)) {
        return false;
    }

    // See how big the overall fs structure is
    // good approx. of total progress
    // TODO(crueter): QDirListing impl... or fs::recursive_dir_iterator
    QDirIterator iter(dir, QDir::NoDotAndDotDot | QDir::Hidden | QDir::Files,
                      QDirIterator::Subdirectories);

    std::size_t total = 0;
    while (iter.hasNext()) {
        total += iter.nextFileInfo().size();
    }

    std::size_t progress = 0;
    if (callback && !callback(total, progress)) {
        return false;
    }

    // Add the files and subdirectories
    if (!compressSubDirImpl(&zip, dir, dir, options, total, progress, callback, skipPaths,
                            destAbs)) {
        return false;
    }

    // Close zip
    zip.close();
    return zip.getZipError() == 0;
}

// Closing a zip does not report a last write that failed, so look for the record that ends it.
// QuaZip can not be asked: it does not open a zip without entries.
static bool HasEndRecord(const QString& path) {
    constexpr qint64 EndRecordSize = 22;
    QFile file(path);
    return file.open(QIODevice::ReadOnly) && file.size() >= EndRecordSize &&
           file.seek(file.size() - EndRecordSize) &&
           file.read(4) == QByteArrayLiteral("PK\x05\x06");
}

bool compressDir(QString fileCompressed, QString dir, const Options& options,
                 QtCommon::QtProgressCallback callback) {
    if (!QDir(dir).exists()) {
        return false;
    }
    namespace fs = std::filesystem;
    std::error_code ec;
    const QString chosenAbs = QFileInfo(fileCompressed).absoluteFilePath();
    auto target = fs::absolute(fs::path{fileCompressed.toStdU16String()}, ec);
    if (ec || target.filename().empty()) {
        return false;
    }
    QString destAbs = chosenAbs;
    // Let the OS resolve parents before interpreting a relative link with "..".
    // Keep the selected spelling unless the final component is itself a link.
    for (int hops = 0;; ++hops) {
        if (hops > 40) {
            return false;
        }
        const auto status = fs::symlink_status(target, ec);
        if (!fs::is_symlink(status)) {
            if (status.type() != fs::file_type::not_found && !fs::is_regular_file(status)) {
                return false;
            }
            if (hops != 0) {
                fs::create_directories(target.parent_path(), ec);
                if (ec) {
                    return false;
                }
                const auto parent = fs::canonical(target.parent_path(), ec);
                if (ec) {
                    return false;
                }
                const auto resolved = parent / target.filename();
#ifdef _WIN32
                destAbs = QString::fromStdWString(resolved.native());
#else
                const auto bytes = QByteArray::fromStdString(resolved.native());
                destAbs = QString::fromUtf8(bytes);
                if (destAbs.toUtf8() != bytes) {
                    return false;
                }
#endif
            }
            break;
        }
        const auto link = fs::read_symlink(target, ec);
        if (ec || link.empty()) {
            return false;
        }
        target = target.parent_path() / link;
    }
    QDir().mkpath(QFileInfo(destAbs).absolutePath());
    auto created = fs::perms::unknown;

    // Write into an exclusively created staging file so an earlier archive or unrelated .part
    // file stays untouched until the new archive is complete. A replacement stays owner-only
    // while it is written. A new archive is created as a normal file, so the system applies
    // the umask and any folder default access list.
    QString partialPath;
    if (QFileInfo::exists(destAbs)) {
        // QTemporaryFile::close() keeps the native handle open on Windows, and that handle
        // does not share deletion. Destroy the owner before the replacement rename.
        QTemporaryFile partial(destAbs + QStringLiteral(".XXXXXX.part"));
        if (!partial.open()) {
            return false;
        }
        partialPath = QFileInfo(partial.fileName()).absoluteFilePath();
        partial.setAutoRemove(false);
    } else if (!CreateNewStagingFile(destAbs, partialPath, created)) {
        return false;
    }
    struct RemovePartial {
        QString path;
        QString marker;
        bool marked = false;
        bool installed = false;
        ~RemovePartial() {
            if ((installed || QFile::remove(path)) && marked) {
                QFile::remove(marker);
            }
        }
    } remove_partial{partialPath, partialPath + MarkerSuffix};
    {
        QFile marker(remove_partial.marker);
        if (!marker.open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
            return false;
        }
        remove_partial.marked = true;
        if (marker.write(MarkerContents) != MarkerContents.size() || !marker.flush()) {
            return false;
        }
    }
    if (!WriteZip(partialPath, QStringList{chosenAbs, destAbs, partialPath, remove_partial.marker},
                  destAbs, dir, options, callback) || !HasEndRecord(partialPath)) {
        return false;
    }

    const std::filesystem::path stagingPath{partialPath.toStdU16String()};
    const std::filesystem::path destPath{destAbs.toStdU16String()};
    const auto status = std::filesystem::status(destPath, ec);
    if (!ec && std::filesystem::exists(status)) {
        bool copy_access = true;
#ifndef _WIN32
        auto permissions = status.permissions();
        struct stat target_stat {};
        if (stat(destPath.c_str(), &target_stat) != 0 ||
            chown(stagingPath.c_str(), static_cast<uid_t>(-1), target_stat.st_gid) != 0) {
            permissions &= std::filesystem::perms::owner_all;
            copy_access = false;
        }
#else
        const auto permissions = status.permissions();
#endif
        // Copy the access list while the staging file is still owner-only, so a group reader
        // cannot open it in the gap before the list is installed.
        if (copy_access && !CopyExistingAccess(destPath, stagingPath)) {
            RestoreStagingWrite(stagingPath);
            return false;
        }
        std::filesystem::permissions(stagingPath, permissions, ec);
        if (ec) {
            RestoreStagingWrite(stagingPath);
            return false;
        }
    } else if (status.type() == fs::file_type::not_found && created != fs::perms::unknown) {
        fs::permissions(stagingPath, created, ec);
        if (ec) {
            return false;
        }
    } else {
        return false;
    }
    fs::rename(stagingPath, destPath, ec);
    if (ec) {
        RestoreStagingWrite(stagingPath);
        return false;
    }
    remove_partial.installed = true;
    return true;
}

bool compressSubDir(QuaZip* zip, QString dir, QString origDir, const Options& options,
                    std::size_t total, std::size_t& progress, QtProgressCallback callback) {
    return compressSubDirImpl(zip, std::move(dir), std::move(origDir), options, total, progress,
                              callback, QStringList{}, QString{});
}

static bool compressSubDirImpl(QuaZip* zip, QString dir, QString origDir, const Options& options,
                               std::size_t total, std::size_t& progress,
                               const QtProgressCallback& callback, const QStringList& skipPaths,
                               const QString& destAbs) {
    // zip: object where to add the file
    // dir: current real directory
    // origDir: original real directory
    // (path(dir)-path(origDir)) = path inside the zip object

    if (!zip)
        return false;
    if (zip->getMode() != QuaZip::mdCreate && zip->getMode() != QuaZip::mdAppend &&
        zip->getMode() != QuaZip::mdAdd)
        return false;

    QDir directory(dir);
    if (!directory.exists())
        return false;

    QDir origDirectory(origDir);
    if (dir != origDir) {
        QuaZipFile dirZipFile(zip);
        std::unique_ptr<QuaZipNewInfo> qzni;
        qzni = std::make_unique<QuaZipNewInfo>(
            origDirectory.relativeFilePath(dir) + QLatin1String("/"), dir);
        if (!dirZipFile.open(QIODevice::WriteOnly, *qzni, nullptr, 0, 0)) {
            return false;
        }
        dirZipFile.close();
    }

    // For each subfolder
    QFileInfoList subfiles =
        directory.entryInfoList(QDir::AllDirs | QDir::NoDotAndDotDot | QDir::Hidden | QDir::Dirs);
    for (const auto& file : std::as_const(subfiles)) {
        if (!compressSubDirImpl(zip, file.absoluteFilePath(), origDir, options, total, progress,
                                callback, skipPaths, destAbs)) {
            return false;
        }
    }

    // For each file in directory
    QFileInfoList files = directory.entryInfoList(QDir::Hidden | QDir::Files);
    for (const auto& file : std::as_const(files)) {
        // If it's not a file or it's the compressed file being created or replaced
        const QString path = file.absoluteFilePath();
        bool skipped = !file.isFile() || path == zip->getZipName() ||
                       IsExportStagingFile(path, destAbs);
        for (const QString& skip : skipPaths) {
            skipped = skipped || path == skip;
            if (!file.isSymLink()) {
                skipped = skipped || SameExistingFile(path, skip);
            }
        }
        if (skipped)
            continue;

        // Create relative name for the compressed file
        QString filename = origDirectory.relativeFilePath(file.absoluteFilePath());

        // Compress the file
        if (!compressFile(zip, file.absoluteFilePath(), filename, options, total, progress,
                          callback)) {
            return false;
        }
    }

    return true;
}

bool compressFile(QuaZip* zip, QString fileName, QString fileDest, const Options& options,
                  std::size_t total, std::size_t& progress, QtCommon::QtProgressCallback callback) {
    // zip: object where to add the file
    // fileName: real file name
    // fileDest: file name inside the zip object

    if (!zip)
        return false;
    if (zip->getMode() != QuaZip::mdCreate && zip->getMode() != QuaZip::mdAppend &&
        zip->getMode() != QuaZip::mdAdd)
        return false;

    QuaZipFile outFile(zip);
    if (options.getDateTime().isNull()) {
        if (!outFile.open(QIODevice::WriteOnly, QuaZipNewInfo(fileDest, fileName), nullptr, 0,
                          options.getCompressionMethod(), options.getCompressionLevel()))
            return false;
    } else {
        if (!outFile.open(QIODevice::WriteOnly, QuaZipNewInfo(fileDest, fileName), nullptr, 0,
                          options.getCompressionMethod(), options.getCompressionLevel()))
            return false;
    }

    QFileInfo input(fileName);
    if (quazip_is_symlink(input)) {
        // Not sure if we should use any specialized codecs here.
        // After all, a symlink IS just a byte array. And
        // this is mostly for Linux, where UTF-8 is ubiquitous these days.
        QString path = quazip_symlink_target(input);
        QString relativePath = input.dir().relativeFilePath(path);
        outFile.write(QFile::encodeName(relativePath));
    } else {
        QFile inFile;
        inFile.setFileName(fileName);
        if (!inFile.open(QIODevice::ReadOnly)) {
            return false;
        }
        if (!copyData(inFile, outFile, total, progress, callback) ||
            outFile.getZipError() != UNZ_OK) {
            return false;
        }
        inFile.close();
    }

    outFile.close();
    return outFile.getZipError() == UNZ_OK;
}

bool copyData(QIODevice& inFile, QIODevice& outFile, std::size_t total, std::size_t& progress,
              QtProgressCallback callback) {
    while (!inFile.atEnd()) {
        char buf[4096];
        qint64 readLen = inFile.read(buf, 4096);
        if (readLen <= 0)
            return false;
        if (outFile.write(buf, readLen) != readLen)
            return false;

        progress += readLen;
        if (callback && !callback(total, progress)) {
            return false;
        }
    }
    return true;
}

QStringList extractDir(QString fileCompressed, QString dir, QtCommon::QtProgressCallback callback) {
    // Open zip
    QuaZip zip(fileCompressed);
    return extractDir(zip, dir, callback);
}

namespace {

// A symlink in an archive is only kept when it points inside the extraction folder, and a file is
// only written when the folder that will hold it really is inside it too. Otherwise an entry could
// link to a folder outside and a later entry would write through it.

bool IsInside(const QString& path, const QString& root) {
    // Only the root of a file system or a drive ends with a slash.
    return path == root ||
           path.startsWith(root.endsWith(QLatin1Char('/')) ? root : root + QLatin1Char('/'));
}

/// "dir/../x" depends on what "dir" really is; only allow ".." at the start of a link's target.
bool HasParentAfterName(const QString& target) {
    bool seen_name = false;
    for (const QString& part : target.split(QLatin1Char('/'), Qt::SkipEmptyParts)) {
        if (part == QLatin1String("..")) {
            if (seen_name) {
                return true;
            }
        } else if (part != QLatin1String(".")) {
            seen_name = true;
        }
    }
    return false;
}

/// The path without symlinks, or an empty string if it is not inside the extraction root. What does
/// not exist yet is appended to its nearest existing parent. A link to something that does not
/// exist yet is followed, as an archive can hold a link before what it leads to.
QString RealPathInside(QString path, const QString& root_canonical) {
    constexpr int MaxLinks = 40;
    QString missing;
    for (int links = 0; links <= MaxLinks;) {
        const QFileInfo info(path);
        if (info.exists()) {
            const QString canonical = info.canonicalFilePath();
            return IsInside(canonical, root_canonical)
                       ? QDir::cleanPath(canonical + QLatin1Char('/') + missing)
                       : QString();
        }
        if (info.isSymLink()) {
            // Read the target as it is written: symLinkTarget() cleans "dir/../x" up to "x".
            std::error_code ec;
            const auto raw =
                std::filesystem::read_symlink(std::filesystem::path{path.toStdU16String()}, ec);
            const QString target = QString::fromStdU16String(raw.generic_u16string());
            if (ec || HasParentAfterName(target)) {
                return QString();
            }
            // It counts from the folder the link is really in.
            const QDir parent(QFileInfo(info.path()).canonicalFilePath());
            path = QDir::cleanPath(parent.absoluteFilePath(target));
            ++links;
            continue;
        }
        if (info.path() == path) {
            return QString();
        }
        missing = info.fileName() + QLatin1Char('/') + missing;
        path = info.path();
    }
    return QString();
}

bool SymlinkTargetInside(const QString& resolved_parent, const QString& target,
                         const QString& root_canonical) {
    if (target.isEmpty() || QDir::isAbsolutePath(target) || HasParentAfterName(target)) {
        return false;
    }
    const QString resolved = QDir::cleanPath(resolved_parent + QLatin1Char('/') + target);
    return !RealPathInside(resolved, root_canonical).isEmpty();
}

/// Adds the folders missing above `path`, outermost first, then `path` if it is missing.
void NoteMissing(const QString& path, QStringList& created) {
    QStringList missing;
    for (QString cur = path;; cur = QFileInfo(cur).path()) {
        const QFileInfo info(cur);
        if (info.exists() || info.isSymLink() || info.path() == cur) {
            break;
        }
        missing.prepend(cur);
    }
    created += missing;
}

/// Removes what an extraction made, the contents of a folder before the folder.
void RemoveCreated(const QStringList& created) {
    for (auto it = created.crbegin(); it != created.crend(); ++it) {
        const QFileInfo info(*it);
        if (info.isDir() && !info.isSymLink()) {
            QDir().rmdir(*it);
        } else {
            QFile::remove(*it);
        }
    }
}

} // namespace

QStringList extractDir(QuaZip& zip, const QString& dir, QtCommon::QtProgressCallback callback) {
    if (!zip.open(QuaZip::mdUnzip)) {
        return QStringList();
    }
    QString cleanDir = QDir::cleanPath(dir);
    QDir directory(cleanDir);
    QString absCleanDir = directory.absolutePath();
    if (!absCleanDir.endsWith(QLatin1Char('/'))) // It only ends with / if it's the FS root.
        absCleanDir += QLatin1Char('/');
    QStringList extracted;
    if (!zip.goToFirstFile()) {
        return QStringList();
    }

    std::size_t total = 0;
    for (const QuaZipFileInfo64& info : zip.getFileInfoList64()) {
        total += info.uncompressedSize;
    }

    std::size_t progress = 0;
    callback(total, progress);

    QStringList created;
    const QString rootPath = QDir::cleanPath(absCleanDir);
    NoteMissing(rootPath, created);
    QDir().mkpath(absCleanDir);
    const QString rootCanonical = QDir(absCleanDir).canonicalPath();
    if (rootCanonical.isEmpty()) {
        RemoveCreated(created);
        return QStringList();
    }

    // Set at the end: a read-only folder would keep its own files from being written or removed.
    std::vector<std::pair<QString, QFile::Permissions>> folderPermissions;
    const auto extractEntry = [&](const QString& absFilePath, const QString& absCleanPath) {
        const QString resolvedParent =
            RealPathInside(QFileInfo(absCleanPath).path(), rootCanonical);
        // Also refuse to write over an existing symlink: opening it would follow it.
        if (resolvedParent.isEmpty() || QFileInfo(absCleanPath).isSymLink()) {
            return false;
        }
        QuaZipFileInfo64 entryInfo;
        if (zip.getCurrentFileInfo(&entryInfo) && entryInfo.isSymbolicLink()) {
            QuaZipFile linkFile(&zip);
            if (!linkFile.open(QIODevice::ReadOnly) || entryInfo.uncompressedSize > 4096 ||
                !SymlinkTargetInside(resolvedParent, QFile::decodeName(linkFile.readAll()),
                                     rootCanonical)) {
                return false;
            }
        }
        NoteMissing(absCleanPath, created);
        if (!extractFile(&zip, QLatin1String(""), absFilePath, total, progress, callback)) {
            return false;
        }
        if (absFilePath.endsWith(QLatin1Char('/')) && entryInfo.getPermissions() != 0) {
            folderPermissions.emplace_back(absCleanPath, entryInfo.getPermissions());
        }
        return true;
    };

    do {
        const QString name = zip.getCurrentFileName();
        const QString absCleanPath = QDir::cleanPath(directory.absoluteFilePath(name));
        if (absCleanPath == rootPath) {
            continue;
        }
        // A folder's entry ends with a slash, which cleanPath drops.
        const QString absFilePath =
            name.endsWith(QLatin1Char('/')) ? absCleanPath + QLatin1Char('/') : absCleanPath;
        if (!absCleanPath.startsWith(absCleanDir) || !extractEntry(absFilePath, absCleanPath)) {
            RemoveCreated(created);
            return QStringList();
        }
        extracted.append(absFilePath);
    } while (zip.goToNextFile());

    // Close zip
    zip.close();
    if (zip.getZipError() != 0) {
        RemoveCreated(created);
        return QStringList();
    }

    // The owner keeps access, or the folder could not be copied or deleted afterwards.
    for (const auto& [path, permissions] : folderPermissions) {
        QFile(path).setPermissions(permissions | QFile::ReadOwner | QFile::WriteOwner |
                                   QFile::ExeOwner);
    }

    return extracted;
}

bool extractFile(QuaZip* zip, QString fileName, QString fileDest, std::size_t total,
                 std::size_t& progress, QtCommon::QtProgressCallback callback) {
    // zip: object where to add the file
    // filename: real file name
    // fileincompress: file name of the compressed file

    if (!zip)
        return false;
    if (zip->getMode() != QuaZip::mdUnzip)
        return false;

    if (!fileName.isEmpty())
        zip->setCurrentFile(fileName);
    QuaZipFile inFile(zip);
    if (!inFile.open(QIODevice::ReadOnly) || inFile.getZipError() != UNZ_OK)
        return false;

    // Check existence of resulting file
    QDir curDir;
    if (fileDest.endsWith(QLatin1String("/"))) {
        if (!curDir.mkpath(fileDest)) {
            return false;
        }
    } else {
        if (!curDir.mkpath(QFileInfo(fileDest).absolutePath())) {
            return false;
        }
    }

    QuaZipFileInfo64 info;
    if (!zip->getCurrentFileInfo(&info))
        return false;

    QFile::Permissions srcPerm = info.getPermissions();
    if (fileDest.endsWith(QLatin1String("/")) && QFileInfo(fileDest).isDir()) {
        return true;
    }

    if (info.isSymbolicLink()) {
        QString target = QFile::decodeName(inFile.readAll());
        return QFile::link(target, fileDest);
    }

    // Open resulting file
    QFile outFile;
    outFile.setFileName(fileDest);
    if (!outFile.open(QIODevice::WriteOnly))
        return false;

    // Copy data
    if (!copyData(inFile, outFile, total, progress, callback) || inFile.getZipError() != UNZ_OK) {
        return false;
    }
    outFile.close();

    // Close file
    inFile.close();
    if (inFile.getZipError() != UNZ_OK) {
        return false;
    }

    if (srcPerm != 0) {
        outFile.setPermissions(srcPerm);
    }
    return true;
}

} // namespace QtCommon::Compress
