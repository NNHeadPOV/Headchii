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
#include <io.h>
#include <sddl.h>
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

#ifndef _WIN32
#include <fcntl.h>
#include <sys/file.h>
#if defined(__linux__)
#include <sys/syscall.h>
#elif defined(__APPLE__)
#include <stdio.h>
#endif
#endif

#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QLockFile>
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

// A marker in a shared directory must not hide somebody else's file.
static bool SameStagingOwner(QFile& marker, const QString& partial) {
#ifdef _WIN32
    PSID first = nullptr;
    PSID second = nullptr;
    PSECURITY_DESCRIPTOR a = nullptr;
    PSECURITY_DESCRIPTOR b = nullptr;
    const auto handle = reinterpret_cast<HANDLE>(_get_osfhandle(marker.handle()));
    auto path = QDir::toNativeSeparators(partial).toStdWString();
    const bool same =
        GetSecurityInfo(handle, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, &first, nullptr,
                        nullptr, nullptr, &a) == ERROR_SUCCESS &&
        GetNamedSecurityInfoW(path.data(), SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, &second,
                              nullptr, nullptr, nullptr, &b) == ERROR_SUCCESS &&
        first && second && EqualSid(first, second);
    LocalFree(a);
    LocalFree(b);
    return same;
#else
    struct stat first {};
    struct stat second {};
    return ::fstat(marker.handle(), &first) == 0 &&
           ::lstat(QFile::encodeName(partial).constData(), &second) == 0 &&
           S_ISREG(second.st_mode) && first.st_uid == second.st_uid;
#endif
}

// Give each staging file its own exclusive marker. Two interrupted exports must not
// overwrite each other's record, or any existing file beside the archive.
static const QString MarkerSuffix = QStringLiteral(".lichii-staging");
static const QString StagingBase = QStringLiteral(".lichii-export");
static const QByteArray LegacyMarker = QByteArrayLiteral("Lichii zip staging v1\n");

static QByteArray MarkerContents(const QFileInfo& dest) {
    QString name = dest.fileName();
#ifdef _WIN32
    name = name.toCaseFolded();
#endif
    return QByteArrayLiteral("Lichii zip staging v2\n") + name.toUtf8();
}

static bool IsExportStagingFile(const QString& path, const QString& destAbs) {
    if (destAbs.isEmpty()) {
        return false;
    }
    const QFileInfo file(path);
    QString name = file.fileName();
    if (name.endsWith(MarkerSuffix)) {
        name.chop(MarkerSuffix.size());
    }
#ifdef _WIN32
    constexpr auto comparison = Qt::CaseInsensitive;
#else
    constexpr auto comparison = Qt::CaseSensitive;
#endif
    if (name.size() <= 12 || name.at(name.size() - 12) != QLatin1Char('.') ||
        !name.endsWith(QStringLiteral(".part"))) {
        return false;
    }
    for (const QChar c : QStringView{name}.mid(name.size() - 11, 6)) {
        if (c.unicode() > 127 || !c.isLetterOrNumber()) {
            return false;
        }
    }
    const QString partial = file.absoluteDir().filePath(name);
    QFile marker(file.absoluteDir().filePath(name + MarkerSuffix));
    const QFileInfo info(marker);
    if (!info.isFile() || info.isSymLink() || QFileInfo(partial).isSymLink() ||
        !marker.open(QIODevice::ReadOnly) || !SameStagingOwner(marker, partial)) {
        return false;
    }
    // Another export may have been writing to a different basename in this tree.
    const QByteArray contents = marker.read(4097);
    const QByteArray prefix = QByteArrayLiteral("Lichii zip staging v2\n");
    return contents == LegacyMarker ||
           (name.left(name.size() - 12).compare(StagingBase, comparison) == 0 &&
            contents.startsWith(prefix) && contents.size() > prefix.size() &&
            contents.size() <= 4096 && !contents.contains('/') && !contents.contains('\0'));
}

static void RestoreStagingWrite(const std::filesystem::path& stagingPath) {
    std::error_code perm_ec;
    std::filesystem::permissions(stagingPath, std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::add, perm_ec);
}

static bool CreateNewStagingFile(const QString& base, QString& partialPath,
                                 std::filesystem::perms& created, [[maybe_unused]] bool replacing) {
    static constexpr char Alphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
    for (int attempt = 0; attempt < 128; ++attempt) {
        QString mid(6, QLatin1Char('A'));
        for (int i = 0; i < 6; ++i) {
            mid[i] = QLatin1Char(Alphabet[QRandomGenerator::global()->bounded(62)]);
        }
        const QString path = base + QLatin1Char('.') + mid + QStringLiteral(".part");
#ifdef _WIN32
        if (replacing) {
            // Start with a protected owner-only DACL. Tightening it after creation could
            // leave readers with handles opened under the directory's inherited access.
            PSECURITY_DESCRIPTOR descriptor = nullptr;
            if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
                    L"D:P(A;;FA;;;OW)", SDDL_REVISION_1, &descriptor, nullptr)) {
                return false;
            }
            SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), descriptor, FALSE};
            const HANDLE file = CreateFileW(QDir::toNativeSeparators(path).toStdWString().c_str(),
                                            GENERIC_WRITE, 0, &attributes, CREATE_NEW,
                                            FILE_ATTRIBUTE_NORMAL, nullptr);
            const DWORD error = GetLastError();
            LocalFree(descriptor);
            if (file == INVALID_HANDLE_VALUE) {
                if (error == ERROR_FILE_EXISTS) {
                    continue;
                }
                return false;
            }
            CloseHandle(file);
            partialPath = path;
            return true;
        }
#endif
        QFile file(path);
        if (file.open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
            // umask 0222 would otherwise leave a 0444 file that WriteZip cannot reopen.
            std::error_code ec;
            const std::filesystem::path native{path.toStdU16String()};
            created = std::filesystem::status(native, ec).permissions();
#ifndef _WIN32
            constexpr auto required = std::filesystem::perms::owner_read |
                                      std::filesystem::perms::owner_write;
            if (!ec && (created & required) != required) {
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

// Require the same file-level write access as a direct export, without truncating the
// old archive. Remember its identity across callbacks and check again before publication.
struct ArchiveTarget {
    ArchiveTarget() = default;
    ArchiveTarget(const ArchiveTarget&) = delete;
    ArchiveTarget& operator=(const ArchiveTarget&) = delete;

#ifdef _WIN32
    HANDLE handle = INVALID_HANDLE_VALUE;
    BY_HANDLE_FILE_INFORMATION identity{};
    FILE_BASIC_INFO basic{};

    void Close() {
        if (handle != INVALID_HANDLE_VALUE) {
            CloseHandle(handle);
            handle = INVALID_HANDLE_VALUE;
        }
    }

    ~ArchiveTarget() {
        Close();
    }

    bool Open(const std::filesystem::path& path) {
        handle = CreateFileW(path.c_str(), FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | READ_CONTROL,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                             OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (handle == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(handle, &identity) ||
            !GetFileInformationByHandleEx(handle, FileBasicInfo, &basic, sizeof(basic)) ||
            (basic.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_READONLY))) {
            return false;
        }
        if (basic.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
            FILE_ATTRIBUTE_TAG_INFO tag{};
            return GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &tag, sizeof(tag)) &&
                   !IsReparseTagNameSurrogate(tag.ReparseTag);
        }
        return true;
    }

    bool Matches(const ArchiveTarget& other) const {
        return identity.dwVolumeSerialNumber == other.identity.dwVolumeSerialNumber &&
               identity.nFileIndexHigh == other.identity.nFileIndexHigh &&
               identity.nFileIndexLow == other.identity.nFileIndexLow &&
               identity.nFileSizeHigh == other.identity.nFileSizeHigh &&
               identity.nFileSizeLow == other.identity.nFileSizeLow &&
               CompareFileTime(&identity.ftLastWriteTime, &other.identity.ftLastWriteTime) == 0 &&
               basic.ChangeTime.QuadPart == other.basic.ChangeTime.QuadPart;
    }
#else
    int handle = -1;
    struct stat identity {};

    void Close() {
        if (handle >= 0) {
            ::close(handle);
            handle = -1;
        }
    }

    ~ArchiveTarget() {
        Close();
    }

    bool Open(const std::filesystem::path& path) {
        handle = ::open(path.c_str(), O_WRONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        return handle >= 0 && ::fstat(handle, &identity) == 0 && S_ISREG(identity.st_mode);
    }

    bool Matches(const ArchiveTarget& other) const {
        const auto& now = other.identity;
        return identity.st_dev == now.st_dev && identity.st_ino == now.st_ino &&
               identity.st_mode == now.st_mode && identity.st_uid == now.st_uid &&
               identity.st_gid == now.st_gid && identity.st_ctime == now.st_ctime &&
#ifdef __APPLE__
               identity.st_ctimespec.tv_nsec == now.st_ctimespec.tv_nsec;
#else
               identity.st_ctim.tv_nsec == now.st_ctim.tv_nsec;
#endif
    }
#endif

    bool Unchanged(const std::filesystem::path& path) const {
        ArchiveTarget current;
        return current.Open(path) && Matches(current);
    }
};

// Hold this across the identity checks, handle close and rename. No callbacks run under it.
// This coordinates local exporters, not arbitrary writers in other programs.
struct PublicationGuard {
#ifdef _WIN32
    HANDLE guard = nullptr;

    bool Acquire(const ArchiveTarget& original, const std::filesystem::path&) {
        const auto& id = original.identity;
        const auto name = QStringLiteral("Global\\LichiiExport-%1-%2-%3")
                              .arg(id.dwVolumeSerialNumber)
                              .arg(id.nFileIndexHigh)
                              .arg(id.nFileIndexLow)
                              .toStdWString();
        guard = CreateMutexW(nullptr, FALSE, name.c_str());
        return guard && GetLastError() != ERROR_ALREADY_EXISTS;
    }

    ~PublicationGuard() {
        if (guard) {
            CloseHandle(guard);
        }
    }
#elif defined(LOCK_EX) && defined(LOCK_NB)
    int directory = -1;

    bool Acquire(const ArchiveTarget&, const std::filesystem::path& parent) {
        directory = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        return directory >= 0 && ::flock(directory, LOCK_EX | LOCK_NB) == 0;
    }

    ~PublicationGuard() {
        if (directory >= 0) {
            ::close(directory);
        }
    }
#else
    std::unique_ptr<QLockFile> lock;

    bool Acquire(const ArchiveTarget& original, const std::filesystem::path&) {
        lock = std::make_unique<QLockFile>(QDir::temp().filePath(
            QStringLiteral("lichii-export-%1-%2.lock")
                .arg(static_cast<qulonglong>(original.identity.st_dev))
                .arg(static_cast<qulonglong>(original.identity.st_ino))));
        lock->setStaleLockTime(0);
        return lock->tryLock();
    }
#endif
};

static bool CopyExistingAccess([[maybe_unused]] const ArchiveTarget& from,
                               [[maybe_unused]] const std::filesystem::path& to,
                               [[maybe_unused]] bool& mode_from_acl) {
#ifdef _WIN32
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    PACL dacl = nullptr;
    if (GetSecurityInfo(from.handle, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr,
                        &dacl, nullptr, &descriptor) != ERROR_SUCCESS) {
        return false;
    }
    SECURITY_DESCRIPTOR_CONTROL control = 0;
    DWORD revision = 0;
    if (!GetSecurityDescriptorControl(descriptor, &control, &revision)) {
        LocalFree(descriptor);
        return false;
    }
    const SECURITY_INFORMATION info = DACL_SECURITY_INFORMATION |
        ((control & SE_DACL_PROTECTED) ? PROTECTED_DACL_SECURITY_INFORMATION
                                      : UNPROTECTED_DACL_SECURITY_INFORMATION);
    std::wstring dest = to.wstring();
    const DWORD set =
        SetNamedSecurityInfoW(dest.data(), SE_FILE_OBJECT, info, nullptr, nullptr, dacl, nullptr);
    LocalFree(descriptor);
    return set == ERROR_SUCCESS;
#elif defined(__APPLE__)
    acl_t acl = acl_get_fd_np(from.handle, ACL_TYPE_EXTENDED);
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
    const ssize_t size = fgetxattr(from.handle, "system.posix_acl_access", nullptr, 0);
    if (size < 0) {
        if (errno != ENODATA && errno != ENOTSUP && errno != EOPNOTSUPP) {
            return false;
        }
        return removexattr(to.c_str(), "system.posix_acl_access") == 0 || errno == ENODATA ||
               errno == ENOTSUP || errno == EOPNOTSUPP;
    }
    std::vector<char> acl(static_cast<std::size_t>(size));
    if (fgetxattr(from.handle, "system.posix_acl_access", acl.data(), acl.size()) != size) {
        return false;
    }
    return setxattr(to.c_str(), "system.posix_acl_access", acl.data(), acl.size(), 0) == 0;
#elif defined(__DragonFly__)
    // The native file systems use mode bits.
    return true;
#elif defined(__FreeBSD__) || defined(__NetBSD__)
#if defined(ACL_TYPE_NFS4)
    const auto copy_nfs4 = [&] {
        // Install the NFSv4 list last. chmod after this can rewrite named grants and denials.
        acl_t nfs = acl_get_fd_np(from.handle, ACL_TYPE_NFS4);
        if (!nfs) {
            return false;
        }
        const bool copied = acl_set_file(to.c_str(), ACL_TYPE_NFS4, nfs) == 0;
        acl_free(nfs);
        mode_from_acl = copied;
        return copied;
    };
#if defined(_PC_ACL_NFS4)
    if (fpathconf(from.handle, _PC_ACL_NFS4) > 0) {
        return copy_nfs4();
    }
#endif
#endif
    acl_t acl = acl_get_fd_np(from.handle, ACL_TYPE_ACCESS);
    if (!acl) {
#if defined(ACL_TYPE_NFS4)
        if (errno == EINVAL) {
            return copy_nfs4();
        }
#endif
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
    const QFileInfo destination(destAbs);
    const fs::path destPath{destAbs.toStdU16String()};
    const auto initial = fs::symlink_status(destPath, ec);
    const bool replacing = fs::is_regular_file(initial);
    ArchiveTarget original;
    if (replacing ? !original.Open(destPath) : initial.type() != fs::file_type::not_found) {
        return false;
    }
#ifdef _WIN32
    // Even a delete-sharing handle can prevent another exporter from renaming its file.
    original.Close();
#endif
    const QString stagingBase = destination.absoluteDir().filePath(StagingBase);
#ifndef _WIN32
    if (replacing) {
        QTemporaryFile partial(stagingBase + QStringLiteral(".XXXXXX.part"));
        if (!partial.open()) {
            return false;
        }
        if (::fchmod(partial.handle(), S_IRUSR | S_IWUSR) != 0) {
            return false;
        }
        partialPath = QFileInfo(partial.fileName()).absoluteFilePath();
        partial.setAutoRemove(false);
    } else
#endif
    if (!CreateNewStagingFile(stagingBase, partialPath, created, replacing)) {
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
#ifndef _WIN32
        struct stat attributes {};
        constexpr auto required = S_IRUSR | S_IWUSR;
        if (::fstat(marker.handle(), &attributes) != 0 ||
            ((attributes.st_mode & 0777) != required && ::fchmod(marker.handle(), required) != 0)) {
            return false;
        }
#endif
        const QByteArray contents = MarkerContents(destination);
        if (marker.write(contents) != contents.size() || !marker.flush()) {
            return false;
        }
    }
    if (!WriteZip(partialPath, QStringList{chosenAbs, destAbs, partialPath, remove_partial.marker},
                  destAbs, dir, options, callback) || !HasEndRecord(partialPath)) {
        return false;
    }

    const std::filesystem::path stagingPath{partialPath.toStdU16String()};
    PublicationGuard publication;
    if (replacing) {
        if (!publication.Acquire(original, destPath.parent_path())) {
            return false;
        }
#ifdef _WIN32
        ArchiveTarget current;
        if (!current.Open(destPath) || !original.Matches(current)) {
            return false;
        }
#else
        auto& current = original;
        if (!original.Unchanged(destPath)) {
            return false;
        }
#endif
        bool mode_from_acl = false;
#ifdef _WIN32
        const auto permissions = initial.permissions();
#else
        const auto permissions = static_cast<fs::perms>(original.identity.st_mode & 0777);
        // Do not transfer control of a replacement to a different user. A group writer
        // may have write access to the archive without permission to preserve its owner.
        struct stat staged {};
        if (::lstat(stagingPath.c_str(), &staged) != 0 || !S_ISREG(staged.st_mode) ||
            staged.st_uid != original.identity.st_uid ||
            (staged.st_gid != original.identity.st_gid &&
             ::chown(stagingPath.c_str(), static_cast<uid_t>(-1), original.identity.st_gid) != 0)) {
            return false;
        }
#endif
        // Copy the access list while the staging file is still owner-only, so a group reader
        // cannot open it in the gap before the list is installed.
        if (!CopyExistingAccess(current, stagingPath, mode_from_acl)) {
            RestoreStagingWrite(stagingPath);
            return false;
        }
        if (!mode_from_acl) {
            fs::permissions(stagingPath, permissions, ec);
        }
        if (ec || !original.Unchanged(destPath)) {
            RestoreStagingWrite(stagingPath);
            return false;
        }
        // Do not keep our own handle open across the replacement.
        current.Close();
        fs::rename(stagingPath, destPath, ec);
        if (ec) {
            RestoreStagingWrite(stagingPath);
            return false;
        }
    } else {
        constexpr auto required = fs::perms::owner_read | fs::perms::owner_write;
        if ((created & required) != required) {
            fs::permissions(stagingPath, created, ec);
            if (ec) {
                return false;
            }
        }
        // The install itself must reject an existing name, even if it just appeared.
#ifdef _WIN32
        if (!MoveFileExW(stagingPath.c_str(), destPath.c_str(), 0)) {
            return false;
        }
#else
#if defined(__linux__) && defined(SYS_renameat2)
        constexpr unsigned no_replace = 1; // RENAME_NOREPLACE
        if (::syscall(SYS_renameat2, AT_FDCWD, stagingPath.c_str(), AT_FDCWD,
                      destPath.c_str(), no_replace) == 0) {
            remove_partial.installed = true;
            return true;
        }
        if (errno != ENOSYS && errno != EINVAL && errno != EOPNOTSUPP) {
            return false;
        }
#elif defined(__APPLE__) && defined(RENAME_EXCL)
        if (::renamex_np(stagingPath.c_str(), destPath.c_str(), RENAME_EXCL) == 0) {
            remove_partial.installed = true;
            return true;
        }
        if (errno != ENOTSUP && errno != EINVAL) {
            return false;
        }
#endif
        // A hard link also creates only a new name. RemovePartial drops the staging link.
        return ::link(stagingPath.c_str(), destPath.c_str()) == 0;
#endif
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
