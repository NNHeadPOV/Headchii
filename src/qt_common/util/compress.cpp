// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "compress.h"
#include "quazipfileinfo.h"

#include <cerrno>
#include <cstring>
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
#include <fcntl.h>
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
#include <pwd.h>
#include <sys/file.h>
#include <cstdlib>
#if defined(__linux__)
#include <sys/syscall.h>
#elif defined(__APPLE__) || defined(__FreeBSD__)
#include <stdio.h>
#endif
#endif

#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QRandomGenerator>
#include <QStandardPaths>
#include <QStringList>
#include <QTemporaryDir>
#include <quazipfile.h>

/** This is a modified version of JlCompress **/
namespace QtCommon::Compress {

#ifndef _WIN32
// QFile normalizes names on macOS. Check the original bytes before conversion
// to a filesystem name so both composed and decomposed spellings are valid.
static QString CheckedUtf8Path(const QByteArray& bytes) {
    const auto path = QString::fromUtf8(bytes);
    return path.toUtf8() == bytes ? path : QString{};
}

QString PublicationHome() {
    // Keep unit tests out of the account's actual home, even with HOME unset.
    if (QStandardPaths::isTestModeEnabled()) {
        static const QTemporaryDir isolated;
        return isolated.path();
    }
    // The account, not an environment override, determines the guard location.
    struct passwd entry {};
    struct passwd* result = nullptr;
    for (std::vector<char> buffer(4096); buffer.size() <= 1024 * 1024;
         buffer.resize(buffer.size() * 2)) {
        const int error = ::getpwuid_r(::geteuid(), &entry, buffer.data(), buffer.size(), &result);
        if (error == ERANGE) {
            continue;
        }
        if (error || !result || !entry.pw_dir || entry.pw_dir[0] != '/') {
            return {};
        }
        return CheckedUtf8Path(QByteArray(entry.pw_dir));
    }
    return {};
}
#endif

static bool compressSubDirImpl(QuaZip* zip, QString dir, QString origDir, const Options& options,
                               std::size_t total, std::size_t& progress,
                               const QtCommon::QtProgressCallback& callback,
                               const QStringList& skipPaths, const QString& destAbs,
                               QStringList ancestors = {});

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
static bool SameStagingOwner(QFile& marker, const QString& partial,
                             [[maybe_unused]] bool private_dir) {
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
    if (::fstat(marker.handle(), &first) != 0 ||
        ::lstat(QFile::encodeName(partial).constData(), &second) != 0 ||
        !S_ISREG(second.st_mode)) {
        return false;
    }
    if (!private_dir) {
        return first.st_uid == second.st_uid;
    }
    // The ZIP may already have been assigned to the archive owner. Its enclosing
    // private directory and marker still belong to the exporter.
    struct stat parent {};
    return ::lstat(QFile::encodeName(QFileInfo(partial).absolutePath()).constData(), &parent) == 0 &&
           S_ISDIR(parent.st_mode) && (parent.st_mode & 0777) == 0700 &&
           first.st_uid == parent.st_uid && parent.st_uid == ::geteuid();
#endif
}

// Give each staging file its own exclusive marker. Two interrupted exports must not
// overwrite each other's record, or any existing file beside the archive.
static const QString MarkerSuffix = QStringLiteral(".lichii-staging");
static const QString StagingBase = QStringLiteral(".lichii-export");
static const QByteArray LegacyMarker = QByteArrayLiteral("Lichii zip staging v1\n");

static bool IsStagingId(QStringView id) {
    if (id.size() != 6) {
        return false;
    }
    for (const QChar c : id) {
        if (c.unicode() > 127 || !c.isLetterOrNumber()) {
            return false;
        }
    }
    return true;
}

static bool HasStagingSuffix(QStringView name) {
    return name.size() > 12 && name.at(name.size() - 12) == QLatin1Char('.') &&
           name.endsWith(QStringLiteral(".part")) && IsStagingId(name.mid(name.size() - 11, 6));
}

static QByteArray MarkerContents(const QFileInfo& dest) {
    QString name = dest.fileName();
#ifdef _WIN32
    name = name.toCaseFolded();
#endif
    return QByteArrayLiteral("Lichii zip staging v2\n") + name.toUtf8();
}

static bool IsExportStagingFile(const QString& path, const QString& destAbs,
                                bool private_dir = false) {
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
    if (!HasStagingSuffix(name)) {
        return false;
    }
    const QString partial = file.absoluteDir().filePath(name);
    QFile marker(file.absoluteDir().filePath(name + MarkerSuffix));
    const QFileInfo info(marker);
    if (!info.isFile() || info.isSymLink() || QFileInfo(partial).isSymLink() ||
        !marker.open(QIODevice::ReadOnly) || !SameStagingOwner(marker, partial, private_dir)) {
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

// Keep the original file open from exclusive creation through the final ZIP check and install.
// Never reopen an entry supplied by the destination directory to write or validate it.
struct StagedArchive {
    QFile file;
    QString path;
    QString marker;
    bool installed = false;
    int fd = -1;
#ifdef _WIN32
    HANDLE handle = INVALID_HANDLE_VALUE;

    bool Install(const QString& target, bool replace) {
        const auto name = QDir::toNativeSeparators(target).toStdWString();
        const auto bytes = name.size() * sizeof(wchar_t);
        std::vector<unsigned char> buffer(sizeof(FILE_RENAME_INFO) + bytes);
        auto* info = reinterpret_cast<FILE_RENAME_INFO*>(buffer.data());
        info->ReplaceIfExists = replace;
        info->FileNameLength = static_cast<DWORD>(bytes);
        std::memcpy(info->FileName, name.data(), bytes);
        return SetFileInformationByHandle(handle, FileRenameInfo, info,
                                          static_cast<DWORD>(buffer.size())) != 0;
    }
#else
    bool Matches(const std::filesystem::path& name) const {
        struct stat opened {}, named {};
        return ::fstat(fd, &opened) == 0 && ::lstat(name.c_str(), &named) == 0 &&
               S_ISREG(named.st_mode) && opened.st_dev == named.st_dev &&
               opened.st_ino == named.st_ino;
    }
#endif

    // Detect delayed write errors (including quota failures on network shares) while
    // the old archive is still in place. A successful read can come from the cache.
    bool Flush() {
        if (!file.flush()) {
            return false;
        }
#ifdef _WIN32
        return FlushFileBuffers(handle) != 0;
#else
        while (::fsync(fd) != 0) {
            if (errno != EINTR) {
                return errno == EINVAL || errno == ENOTSUP || errno == EOPNOTSUPP ||
                       errno == ENOSYS;
            }
        }
        return true;
#endif
    }

    ~StagedArchive() {
        file.close();
#ifdef _WIN32
        if (handle != INVALID_HANDLE_VALUE) {
            if (!installed) {
                FILE_DISPOSITION_INFO discard{TRUE};
                if (!SetFileInformationByHandle(handle, FileDispositionInfo, &discard,
                                                sizeof(discard))) {
                    marker.clear(); // Keep the marker beside an undeletable partial file.
                    // Do not leave the ZIP under a sampled DACL if deletion was refused.
                    if (SetFilePointerEx(handle, {}, nullptr, FILE_BEGIN)) {
                        SetEndOfFile(handle);
                    }
                }
            }
            if (fd >= 0) {
                ::_close(fd);
            } else {
                CloseHandle(handle);
            }
        }
#else
        if (fd >= 0) {
            if (!installed && Matches(std::filesystem::path{path.toStdU16String()})) {
                if (::unlink(QFile::encodeName(path).constData()) != 0) {
                    marker.clear(); // Keep a recognizable leftover with its marker.
                }
            }
            ::close(fd);
        }
#endif
        if (!marker.isEmpty()) {
            QFile::remove(marker);
        }
    }

    bool Create(const QString& base, bool replacing) {
        static constexpr char Alphabet[] =
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
        for (int attempt = 0; attempt < 128; ++attempt) {
            QString mid(6, QLatin1Char('A'));
            for (int i = 0; i < 6; ++i) {
                mid[i] = QLatin1Char(Alphabet[QRandomGenerator::global()->bounded(62)]);
            }
            path = base + QLatin1Char('.') + mid + QStringLiteral(".part");
#ifdef _WIN32
            // Deny data access and renames through the DACL transfer and the final check.
            PSECURITY_DESCRIPTOR descriptor = nullptr;
            if (replacing && !ConvertStringSecurityDescriptorToSecurityDescriptorW(
                                 L"D:P(A;;FA;;;OW)", SDDL_REVISION_1, &descriptor, nullptr)) {
                return false;
            }
            SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), descriptor, FALSE};
            const DWORD access = GENERIC_READ | GENERIC_WRITE | DELETE |
                                 (replacing ? WRITE_OWNER | WRITE_DAC : 0);
            handle = CreateFileW(QDir::toNativeSeparators(path).toStdWString().c_str(), access,
                                 0, &attributes, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            const DWORD error = GetLastError();
            LocalFree(descriptor);
            if (handle == INVALID_HANDLE_VALUE) {
                if (error == ERROR_FILE_EXISTS) {
                    continue;
                }
                return false;
            }
            fd = ::_open_osfhandle(reinterpret_cast<intptr_t>(handle),
                                   _O_BINARY | _O_RDWR | _O_NOINHERIT);
#else
            // A new archive inherits its normal creation permissions. This descriptor remains
            // readable and writable even when the umask removes the owner's access.
            fd = ::open(QFile::encodeName(path).constData(),
                        O_EXCL | O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW,
                        replacing ? 0600 : 0666);
            if (fd < 0 && errno == EEXIST) {
                continue;
            }
            if (replacing && fd >= 0 && ::fchmod(fd, 0600) != 0) {
                return false;
            }
#endif
            return fd >= 0 && file.open(fd, QIODevice::ReadWrite, QFileDevice::DontCloseHandle);
        }
        return false;
    }
};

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
        // A private DACL cannot preserve EFS encryption. Refuse an encrypted
        // target both before creating a staging file and on every publication recheck.
        handle = CreateFileW(path.c_str(), FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | READ_CONTROL,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                             OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (handle == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(handle, &identity) ||
            !GetFileInformationByHandleEx(handle, FileBasicInfo, &basic, sizeof(basic)) ||
            (basic.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_READONLY |
                                     FILE_ATTRIBUTE_ENCRYPTED))) {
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

// Hold this across the identity checks and rename. No callbacks run under it.
// This coordinates local exporters, not arbitrary writers in other programs.
struct PublicationGuard {
#ifdef _WIN32
    HANDLE guard = nullptr;

    bool Acquire(const ArchiveTarget& original) {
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
#else
    int guard = -1;
    QByteArray guard_path;
    bool held = false;

    ~PublicationGuard() {
        // Release the name only once publication is over. A contender that
        // already opened this inode must revalidate it after taking the lock.
        if (held) {
            ::unlink(guard_path.constData());
        }
        if (guard >= 0) {
            ::close(guard);
        }
    }

    bool Acquire(const ArchiveTarget& original) {
        // Exporters of one account coordinate across HOME and TMPDIR values. Other
        // accounts must not be able to reserve a lock in shared temporary storage.
        // Keep the guard independent of the target handle: SMB can require the
        // target to be closed before rename. Never fall back to a second lock path.
        const QString home = PublicationHome();
        if (!QDir::isAbsolutePath(home)) {
            return false;
        }
        const QDir folder(QDir(home).filePath(QStringLiteral(".lichii-locks")));
        const auto path = QFile::encodeName(folder.path());
        struct stat info {};
        if ((::mkdir(path.constData(), 0700) != 0 && errno != EEXIST) ||
            ::lstat(path.constData(), &info) != 0 || !S_ISDIR(info.st_mode) ||
            info.st_uid != ::geteuid() || (info.st_mode & 0077) != 0) {
            return false;
        }
        // A restrictive umask can remove owner permissions from mkdir. Repair
        // only a private directory we own, including after an interrupted start.
        if ((info.st_mode & 0700) != 0700 && ::chmod(path.constData(), 0700) != 0) {
            return false;
        }
        // The kernel releases this lock on exit. No PID file needs to be read
        // to recover from a crash, even if the first creator had umask 0777.
        const auto name = QStringLiteral("export-%1-%2.lock")
                              .arg(static_cast<qulonglong>(original.identity.st_dev))
                              .arg(static_cast<qulonglong>(original.identity.st_ino));
        guard_path = QFile::encodeName(folder.filePath(name));
        const auto* file = guard_path.constData();
        const auto private_file = [](const struct stat& item) {
            return S_ISREG(item.st_mode) && item.st_uid == ::geteuid() && item.st_nlink == 1;
        };
        constexpr int flags = O_CREAT | O_RDWR | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC;
        guard = ::open(file, flags, 0600);
        if (guard < 0 && errno == EACCES && ::lstat(file, &info) == 0 && private_file(info) &&
            ::chmod(file, 0600) == 0) {
            guard = ::open(file, flags, 0600);
        }
        struct stat opened {};
        if (guard < 0 || ::fstat(guard, &opened) != 0 || !private_file(opened) ||
            ((opened.st_mode & 0777) != 0600 && ::fchmod(guard, 0600) != 0) ||
            ::flock(guard, LOCK_EX | LOCK_NB) != 0 || ::lstat(file, &info) != 0 ||
            info.st_dev != opened.st_dev || info.st_ino != opened.st_ino) {
            return false;
        }
        held = true;
        return true;
    }
#endif
};

static bool CopyExistingAccess([[maybe_unused]] const ArchiveTarget& from,
                               [[maybe_unused]] const StagedArchive& archive,
                               [[maybe_unused]] bool& mode_from_acl) {
#ifdef _WIN32
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    PACL dacl = nullptr;
    PSID owner = nullptr;
    if (GetSecurityInfo(from.handle, SE_FILE_OBJECT,
                        OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner, nullptr,
                        &dacl, nullptr, &descriptor) != ERROR_SUCCESS) {
        return false;
    }
    // An owner-relative ACE would grant different rights after an ownership change.
    const HANDLE staged = archive.handle;
    if (!owner) {
        LocalFree(descriptor);
        return false;
    }
    const auto same_owner = [&] {
        PSID actual = nullptr;
        PSECURITY_DESCRIPTOR copy = nullptr;
        const bool same = GetSecurityInfo(staged, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION,
                                          &actual, nullptr, nullptr, nullptr, &copy) ==
                              ERROR_SUCCESS &&
                          actual && EqualSid(owner, actual);
        LocalFree(copy);
        return same;
    };
    SECURITY_DESCRIPTOR_CONTROL control = 0;
    DWORD revision = 0;
    if (!GetSecurityDescriptorControl(descriptor, &control, &revision) ||
        (!same_owner() &&
         (SetSecurityInfo(staged, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, owner, nullptr,
                          nullptr, nullptr) != ERROR_SUCCESS ||
          !same_owner()))) {
        LocalFree(descriptor);
        return false;
    }
    const SECURITY_INFORMATION info = DACL_SECURITY_INFORMATION |
        ((control & SE_DACL_PROTECTED) ? PROTECTED_DACL_SECURITY_INFORMATION
                                      : UNPROTECTED_DACL_SECURITY_INFORMATION);
    const DWORD set = SetSecurityInfo(staged, SE_FILE_OBJECT, info, nullptr, nullptr, dacl, nullptr);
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
        const bool cleared = acl_set_fd_np(archive.fd, empty, ACL_TYPE_EXTENDED) == 0;
        const int clear_error = errno;
        acl_free(empty);
        return cleared || clear_error == ENOENT || clear_error == ENOTSUP ||
               clear_error == EOPNOTSUPP;
    }
    const bool copied = acl_set_fd_np(archive.fd, acl, ACL_TYPE_EXTENDED) == 0;
    acl_free(acl);
    return copied;
#elif defined(__linux__)
    const ssize_t size = fgetxattr(from.handle, "system.posix_acl_access", nullptr, 0);
    if (size < 0) {
        if (errno != ENODATA && errno != ENOTSUP && errno != EOPNOTSUPP) {
            return false;
        }
        return fremovexattr(archive.fd, "system.posix_acl_access") == 0 || errno == ENODATA ||
               errno == ENOTSUP || errno == EOPNOTSUPP;
    }
    std::vector<char> acl(static_cast<std::size_t>(size));
    if (fgetxattr(from.handle, "system.posix_acl_access", acl.data(), acl.size()) != size) {
        return false;
    }
    return fsetxattr(archive.fd, "system.posix_acl_access", acl.data(), acl.size(), 0) == 0;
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
        const bool copied = acl_set_fd_np(archive.fd, nfs, ACL_TYPE_NFS4) == 0;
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
    const bool copied = acl_set_fd_np(archive.fd, acl, ACL_TYPE_ACCESS) == 0;
    acl_free(acl);
    return copied;
#else
    // Preserve the previous mode-only behavior on hosts without a list implementation.
    return true;
#endif
}

static bool WriteZip(QFile& file, const QStringList& skipPaths, const QString& destAbs,
                     const QString& dir, const Options& options,
                     const QtCommon::QtProgressCallback& callback) {
    QuaZip zip(&file);
    zip.setAutoClose(false);
    zip.setUtf8Enabled(true);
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
static bool HasEndRecord(QFile& file) {
    constexpr qint64 EndRecordSize = 22;
    return file.size() >= EndRecordSize && file.seek(file.size() - EndRecordSize) &&
           file.read(4) == QByteArrayLiteral("PK\x05\x06");
}

// Resolve the parent without following the last component, which may be a dangling link.
static QString DestinationEntry(const std::filesystem::path& target) {
    std::error_code ec;
    const auto parent = std::filesystem::canonical(target.parent_path(), ec);
    if (ec) {
        return {};
    }
    const auto resolved = parent / target.filename();
#ifdef _WIN32
    return QDir::fromNativeSeparators(QString::fromStdWString(resolved.native()));
#else
    return CheckedUtf8Path(QByteArray::fromStdString(resolved.native()));
#endif
}

bool compressDir(QString fileCompressed, QString dir, const Options& options,
                 QtCommon::QtProgressCallback callback, ReplacementFailure* failure) {
    const auto fail = [failure](ReplacementFailure reason) {
        if (failure) {
            *failure = reason;
        }
        return false;
    };
    if (failure) {
        *failure = ReplacementFailure::Unspecified;
    }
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
    QStringList skipPaths{chosenAbs};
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
                destAbs = DestinationEntry(target);
                if (destAbs.isEmpty()) {
                    return false;
                }
            }
            break;
        }
        const auto entry = DestinationEntry(target);
        if (entry.isEmpty()) {
            return false;
        }
        skipPaths.append(entry);
        const auto link = fs::read_symlink(target, ec);
        if (ec || link.empty()) {
            return false;
        }
        target = target.parent_path() / link;
    }
    QDir().mkpath(QFileInfo(destAbs).absolutePath());

    // Write into an exclusively created staging file so an earlier archive or unrelated .part
    // file stays untouched until the new archive is complete. A replacement stays owner-only
    // while it is written. A new archive is created as a normal file, so the system applies
    // the umask and any folder default access list.
    const QFileInfo destination(destAbs);
    const fs::path destPath{destAbs.toStdU16String()};
    const auto initial = fs::symlink_status(destPath, ec);
    const bool replacing = fs::is_regular_file(initial);
    ArchiveTarget original;
    if (replacing ? !original.Open(destPath) : initial.type() != fs::file_type::not_found) {
        return false;
    }
    // An open target can prevent another exporter from renaming its file on Windows
    // and on SMB mounts. Reopen and compare under the publication guard below.
    original.Close();
    QString stagingBase = destination.absoluteDir().filePath(StagingBase);
#ifndef _WIN32
    struct PrivateDirectory {
        QByteArray path;
        ~PrivateDirectory() {
            if (!path.isEmpty()) {
                ::rmdir(path.constData());
            }
        }
    } workspace;
    bool inherit_from_parent = false;
    if (replacing) {
        // Keep the replacement private even while installing the sampled access list.
        auto pattern = QFile::encodeName(stagingBase + QStringLiteral(".private.XXXXXX"));
        bool fallback = false;
        if (!::mkdtemp(pattern.data())) {
#ifdef __APPLE__
            // A macOS ACL can grant add_file but deny add_subdirectory. A private
            // workspace on the same volume still permits a single rename.
            if (errno != EACCES && errno != EPERM) {
                return fail(ReplacementFailure::Workspace);
            }
            pattern = QFile::encodeName(
                QDir::temp().filePath(StagingBase + QStringLiteral(".private.XXXXXX")));
            fallback = true;
            if (!::mkdtemp(pattern.data())) {
                return fail(ReplacementFailure::Workspace);
            }
#else
            return fail(ReplacementFailure::Workspace);
#endif
        }
        workspace.path = pattern;
#ifdef __APPLE__
        acl_t empty = acl_init(0);
        if (!empty) {
            return fail(ReplacementFailure::Workspace);
        }
        const bool cleared = acl_set_file(pattern.constData(), ACL_TYPE_EXTENDED, empty) == 0;
        const int error = errno;
        acl_free(empty);
        if (!cleared && error != ENOTSUP && error != EOPNOTSUPP && error != ENOENT) {
            return fail(ReplacementFailure::Workspace);
        }
#endif
        struct stat workspace_info {};
        if (::lstat(pattern.constData(), &workspace_info) != 0 ||
            !S_ISDIR(workspace_info.st_mode) || workspace_info.st_uid != ::geteuid() ||
            (fallback && workspace_info.st_dev != original.identity.st_dev)) {
            return fail(ReplacementFailure::Workspace);
        }
        if ((workspace_info.st_mode & 0777) != 0700) {
            // A successful chmod need not change the mode on a fixed-mask volume.
            struct stat updated {};
            if (::chmod(pattern.constData(), 0700 | (workspace_info.st_mode & S_ISGID)) != 0 ||
                ::lstat(pattern.constData(), &updated) != 0 || !S_ISDIR(updated.st_mode) ||
                updated.st_dev != workspace_info.st_dev || updated.st_ino != workspace_info.st_ino ||
                updated.st_uid != workspace_info.st_uid || (updated.st_mode & 0777) != 0700) {
                return fail(ReplacementFailure::Workspace);
            }
            // chmod can silently drop setgid for a non-member. Inherit the group
            // in the parent before writing any ZIP data.
            inherit_from_parent = (workspace_info.st_mode & S_ISGID) && !fallback;
        }
        if (!inherit_from_parent) {
            stagingBase = QDir(QFile::decodeName(pattern)).filePath(StagingBase);
        }
    }
#endif
    StagedArchive stage;
    if (!stage.Create(stagingBase, replacing)) {
        return false;
    }
#ifndef _WIN32
    if (inherit_from_parent) {
        const QString inside = QDir(QFile::decodeName(workspace.path))
                                   .filePath(QFileInfo(stage.path).fileName());
        if (::rename(QFile::encodeName(stage.path).constData(),
                     QFile::encodeName(inside).constData()) != 0) {
            return fail(ReplacementFailure::Workspace);
        }
        stage.path = inside;
    }
    const fs::path stagingPath{stage.path.toStdU16String()};
    if (!stage.Matches(stagingPath)) {
        return false;
    }
#endif
    {
        QFile marker(stage.path + MarkerSuffix);
        if (!marker.open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
            return false;
        }
        stage.marker = marker.fileName();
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
    skipPaths << destAbs << stage.path << stage.marker;
    if (!WriteZip(stage.file, skipPaths, destAbs, dir, options, callback) || !stage.Flush() ||
        !HasEndRecord(stage.file)) {
        return false;
    }

    PublicationGuard publication;
    if (replacing) {
        if (!publication.Acquire(original)) {
            return fail(ReplacementFailure::Lock);
        }
        ArchiveTarget current;
        if (!current.Open(destPath) || !original.Matches(current)) {
            return false;
        }
        bool mode_from_acl = false;
#ifndef _WIN32
        struct stat staged {};
        if (!stage.Matches(stagingPath) || ::fstat(stage.fd, &staged) != 0) {
            return false;
        }
        const auto& id = original.identity;
        if ((staged.st_uid != id.st_uid || staged.st_gid != id.st_gid) &&
            (::fchown(stage.fd, id.st_uid, id.st_gid) != 0 ||
             ::fstat(stage.fd, &staged) != 0 || staged.st_uid != id.st_uid ||
             staged.st_gid != id.st_gid)) {
            return fail(ReplacementFailure::Access);
        }
#endif
        if (!CopyExistingAccess(current, stage, mode_from_acl)) {
            return fail(ReplacementFailure::Access);
        }
#ifndef _WIN32
        if (!mode_from_acl && ::fchmod(stage.fd, id.st_mode & 0777) != 0) {
            return fail(ReplacementFailure::Access);
        }
#endif
        if (!original.Unchanged(destPath)) {
            return false;
        }
        current.Close();
    }
#ifdef _WIN32
    stage.installed = stage.Install(destAbs, replacing);
    return stage.installed;
#else
    if (!stage.Matches(stagingPath)) {
        return false;
    }
    if (replacing) {
        fs::rename(stagingPath, destPath, ec);
        if (ec) {
            return false;
        }
    } else {
        // The install itself must reject an existing name, even if it just appeared.
#if defined(__linux__) && defined(SYS_renameat2)
        constexpr unsigned no_replace = 1; // RENAME_NOREPLACE
        if (::syscall(SYS_renameat2, AT_FDCWD, stagingPath.c_str(), AT_FDCWD,
                      destPath.c_str(), no_replace) == 0) {
            stage.installed = true;
            return stage.Matches(destPath);
        }
        if (errno != ENOSYS && errno != EINVAL && errno != EOPNOTSUPP) {
            return false;
        }
#elif defined(__FreeBSD__) && defined(AT_RENAME_NOREPLACE)
        if (::renameat2(AT_FDCWD, stagingPath.c_str(), AT_FDCWD, destPath.c_str(),
                        AT_RENAME_NOREPLACE) == 0) {
            stage.installed = true;
            return stage.Matches(destPath);
        }
        if (errno != ENOSYS && errno != EINVAL && errno != EOPNOTSUPP) {
            return false;
        }
#elif defined(__APPLE__) && defined(RENAME_EXCL)
        if (::renamex_np(stagingPath.c_str(), destPath.c_str(), RENAME_EXCL) == 0) {
            stage.installed = true;
            return stage.Matches(destPath);
        }
        if (errno != ENOTSUP && errno != EINVAL) {
            return false;
        }
#endif
        // A hard link also creates only a new name. The guard drops the staging link.
        // If neither operation is supported we cannot safely publish a new archive.
        return ::link(stagingPath.c_str(), destPath.c_str()) == 0 && stage.Matches(destPath);
    }
    stage.installed = true;
    return stage.Matches(destPath);
#endif
}

bool compressSubDir(QuaZip* zip, QString dir, QString origDir, const Options& options,
                    std::size_t total, std::size_t& progress, QtProgressCallback callback) {
    return compressSubDirImpl(zip, std::move(dir), std::move(origDir), options, total, progress,
                              callback, QStringList{}, QString{});
}

// QDir returns an empty or partial list on failure. Only publish an archive if
// every directory could be opened and read through the end, including hidden entries.
static bool ListForExport(const QDir& directory, QStringList& names) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::directory_iterator entry{fs::path{directory.path().toStdU16String()}, ec};
    if (ec) {
        return false;
    }
    while (entry != fs::directory_iterator{}) {
        const auto filename = entry->path().filename();
#ifdef _WIN32
        names.append(QString::fromStdWString(filename.native()));
#else
        const auto name = CheckedUtf8Path(QByteArray::fromStdString(filename.native()));
        if (name.isEmpty()) {
            return false;
        }
        names.append(name);
#endif
        entry.increment(ec);
        if (ec) {
            return false;
        }
    }
    names.sort(Qt::CaseInsensitive);
    return true;
}

static bool compressSubDirImpl(QuaZip* zip, QString dir, QString origDir, const Options& options,
                               std::size_t total, std::size_t& progress,
                               const QtProgressCallback& callback, const QStringList& skipPaths,
                               const QString& destAbs, QStringList ancestors) {
    // zip: object where to add the file
    // dir: current real directory
    // origDir: original real directory
    // (path(dir)-path(origDir)) = path inside the zip object

    if (!zip)
        return false;
    if (zip->getMode() != QuaZip::mdCreate && zip->getMode() != QuaZip::mdAppend &&
        zip->getMode() != QuaZip::mdAdd)
        return false;

    const QDir directory(dir);
    // Reject cycles, but preserve independent paths to the same directory.
    const QString canonical = directory.canonicalPath();
    if (canonical.isEmpty() || ancestors.contains(canonical)) {
        return false;
    }
    ancestors.append(canonical);
    const QDir canonicalDir(canonical);
    QStringList entries;
    if (!ListForExport(directory, entries))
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

    // Visit subfolders first, then files from the same checked listing.
    QFileInfoList files;
    for (const auto& name : std::as_const(entries)) {
        const QFileInfo file(directory, name);
        // Every link to the unpublished ZIP in the selected chain can still be dangling.
        if (skipPaths.contains(file.absoluteFilePath()) ||
            skipPaths.contains(canonicalDir.filePath(name))) {
            continue;
        }
        if (!file.exists()) {
            return false;
        }
        if (!file.isDir()) {
            if (file.isFile()) {
                files.append(file);
            }
            continue;
        }
#ifndef _WIN32
        const QString prefix = StagingBase + QStringLiteral(".private.");
        if (!destAbs.isEmpty() && !file.isSymLink() && name.startsWith(prefix) &&
            IsStagingId(QStringView{name}.mid(prefix.size()))) {
            const QDir workspace(file.absoluteFilePath());
            QStringList contents;
            // Between mkdir and marker creation, or during cleanup, the workspace
            // may be empty or have just one entry. Never publish an ambiguous snapshot.
            if (!ListForExport(workspace, contents) || contents.isEmpty()) {
                return false;
            }
            QString part = contents.front();
            if (part.endsWith(MarkerSuffix)) {
                part.chop(MarkerSuffix.size());
            }
            const bool pair = contents.size() == 2 && contents[1] == part + MarkerSuffix;
            if ((contents.size() == 1 || pair) && part.size() == StagingBase.size() + 12 &&
                part.startsWith(StagingBase) && HasStagingSuffix(part)) {
                if (!IsExportStagingFile(workspace.filePath(part), destAbs, true)) {
                    return false;
                }
                continue;
            }
        }
#endif
        if (!compressSubDirImpl(zip, file.absoluteFilePath(), origDir, options, total, progress,
                                callback, skipPaths, destAbs, ancestors)) {
            return false;
        }
    }

    // For each file in directory
    for (const auto& file : std::as_const(files)) {
        // Leave out the compressed file being created or replaced.
        const QString path = file.absoluteFilePath();
        bool skipped = path == zip->getZipName() || IsExportStagingFile(path, destAbs);
        for (const QString& skip : skipPaths) {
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
