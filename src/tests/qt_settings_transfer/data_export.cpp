// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <aclapi.h>
#else
#include <algorithm>
#include <cerrno>
#include <vector>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#include <quazip.h>
#include "qt_common/util/compress.h"

class DataExportTest : public QObject {
    Q_OBJECT

#ifndef _WIN32
    QString test_home;
#endif

private slots:
    void initTestCase() {
#ifndef _WIN32
        QStandardPaths::setTestModeEnabled(true);
        test_home = QtCommon::Compress::PublicationHome();
        QVERIFY(QDir::isAbsolutePath(test_home));
#endif
    }

    void cleanupTestCase() {
#ifndef _WIN32
        QStandardPaths::setTestModeEnabled(false);
#endif
    }

    void KeepsEarlierExportWithoutAFolder() {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const QString archive = directory.filePath(QStringLiteral("backup.zip"));
        const QByteArray earlier{"an earlier export"};
        QFile file(archive);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write(earlier), earlier.size());
        file.close();

        const auto export_folder = [&](const QString& folder) {
            return QtCommon::Compress::compressDir(archive, folder, QtCommon::Compress::Options(),
                                                   [](std::size_t, std::size_t) { return true; });
        };
        QVERIFY(!export_folder(directory.filePath(QStringLiteral("missing"))));
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), earlier);
        file.close();

        const QString folder = directory.filePath(QStringLiteral("save"));
        QVERIFY(QDir().mkpath(folder));
        QVERIFY(export_folder(folder));
        QVERIFY(file.open(QIODevice::ReadOnly));
        QVERIFY(file.readAll() != earlier);
    }

    void KeepsEarlierExportWhenSubdirectoryCannotBeRead() {
#ifdef _WIN32
        QSKIP("This test denies directory listing with POSIX permissions");
#else
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const auto archive = directory.filePath(QStringLiteral("backup.zip"));
        const auto folder = directory.filePath(QStringLiteral("save"));
        const auto game = folder + QStringLiteral("/game");
        QVERIFY(QDir().mkpath(game));
        QVERIFY(WriteFile(game + QStringLiteral("/data"), "original save"));
        QVERIFY(QtCommon::Compress::compressDir(archive, folder));
        const auto earlier = ReadFile(archive);
        QVERIFY(!earlier.isEmpty());
        const auto path = QFile::encodeName(game);
        QVERIFY(::chmod(path.constData(), 0000) == 0);
        const bool can_read = ::access(path.constData(), R_OK) == 0;
        const bool exported = !can_read && QtCommon::Compress::compressDir(archive, folder);
        QVERIFY(::chmod(path.constData(), 0700) == 0);
        if (can_read) {
            QSKIP("This account can list directories even without read permission");
        }
        QVERIFY(!exported);
        QCOMPARE(ReadFile(archive), earlier);
#endif
    }

    void ExportsAComposedUnicodeName_data() {
        QTest::addColumn<QString>("name");
        QTest::newRow("composed") << QStringLiteral("caf\u00e9.dat");
        QTest::newRow("decomposed") << QStringLiteral("cafe\u0301.dat");
    }

    void ExportsAComposedUnicodeName() {
        QFETCH(QString, name);
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const auto archive = directory.filePath(QStringLiteral("backup.zip"));
        const auto folder = directory.filePath(QStringLiteral("save"));
        QVERIFY(QDir().mkpath(folder));
        QVERIFY(WriteFile(QDir(folder).filePath(name), "save"));
        QVERIFY(QtCommon::Compress::compressDir(archive, folder));
        // ZIP local header, general purpose flag bit 11. A locale round trip alone
        // would miss an unmarked UTF-8 filename on a UTF-8 host.
        const auto header = ReadFile(archive).left(8);
        QCOMPARE(header.size(), 8);
        QVERIFY((header.at(7) & 0x08) != 0);
        QuaZip zip(archive);
        QVERIFY(zip.open(QuaZip::mdUnzip));
        const auto names = zip.getFileNameList();
        QCOMPARE(names.size(), 1);
        QCOMPARE(names.front().normalized(QString::NormalizationForm_C),
                 name.normalized(QString::NormalizationForm_C));
    }

    void ExportsAnEmptySubdirectory() {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const auto archive = directory.filePath(QStringLiteral("backup.zip"));
        const auto folder = directory.filePath(QStringLiteral("save"));
        QVERIFY(QDir().mkpath(folder + QStringLiteral("/game")));
        QVERIFY(WriteFile(archive, "an earlier export"));
        QVERIFY(QtCommon::Compress::compressDir(archive, folder));
        QuaZip zip(archive);
        QVERIFY(zip.open(QuaZip::mdUnzip));
        QCOMPARE(zip.getFileNameList(), QStringList{QStringLiteral("game/")});
    }

    void KeepsEarlierExportWhenCancelled() {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const QString folder = directory.filePath(QStringLiteral("save"));
        const QString archive = directory.filePath(QStringLiteral("backup.zip"));
        QVERIFY(QDir().mkpath(folder));
        QVERIFY(WriteFile(folder + QStringLiteral("/a"), QByteArray(20000, 'a')));
        QVERIFY(WriteFile(archive, "an earlier export"));

        // The first call only tells the total size; the next one is made while a file is copied.
        int calls = 0;
        QVERIFY(!QtCommon::Compress::compressDir(
            archive, folder, QtCommon::Compress::Options(),
            [&calls](std::size_t, std::size_t) { return ++calls < 3; }));
        QCOMPARE(calls, 3);
        QCOMPARE(ReadFile(archive), QByteArray("an earlier export"));
        QCOMPARE(QDir(directory.path()).entryList(QDir::Files | QDir::Hidden),
                 QStringList{QStringLiteral("backup.zip")});
    }

    void LeavesItselfOutOfTheZip() {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const QString folder = QDir(directory.path()).absolutePath();
        const QString archive = folder + QStringLiteral("/backup.zip");
        QVERIFY(WriteFile(folder + QStringLiteral("/a"), "a save"));
        QVERIFY(WriteFile(archive, "an earlier export"));

        QVERIFY(QtCommon::Compress::compressDir(archive, folder, QtCommon::Compress::Options(),
                                                [](std::size_t, std::size_t) { return true; }));
        QuaZip zip(archive);
        QVERIFY(zip.open(QuaZip::mdUnzip));
        QCOMPARE(zip.getFileNameList(), QStringList{QStringLiteral("a")});
    }

    void HonorsCancellationOnInitialCallback() {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const QString folder = directory.filePath(QStringLiteral("save"));
        const QString archive = directory.filePath(QStringLiteral("backup.zip"));
        QVERIFY(QDir().mkpath(folder));
        QVERIFY(WriteFile(folder + QStringLiteral("/empty"), QByteArray()));
        QVERIFY(WriteFile(archive, "an earlier export"));

        int calls = 0;
        QVERIFY(!QtCommon::Compress::compressDir(
            archive, folder, QtCommon::Compress::Options(),
            [&calls](std::size_t, std::size_t) {
                ++calls;
                return false;
            }));
        QCOMPARE(calls, 1);
        QCOMPARE(ReadFile(archive), QByteArray("an earlier export"));
        QCOMPARE(QDir(directory.path()).entryList(QDir::Files | QDir::Hidden),
                 QStringList{QStringLiteral("backup.zip")});
    }

    void PreservesUnrelatedPartFile() {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const QString folder = directory.filePath(QStringLiteral("save"));
        const QString archive = directory.filePath(QStringLiteral("backup.zip"));
        const QString unrelated = archive + QStringLiteral(".part");
        QVERIFY(QDir().mkpath(folder));
        QVERIFY(WriteFile(folder + QStringLiteral("/a"), "a save"));
        QVERIFY(WriteFile(archive, "an earlier export"));
        QVERIFY(WriteFile(unrelated, "other file"));

        QVERIFY(!QtCommon::Compress::compressDir(
            archive, folder, QtCommon::Compress::Options(),
            [](std::size_t, std::size_t) { return false; }));
        QCOMPARE(ReadFile(unrelated), QByteArray("other file"));
        QCOMPARE(ReadFile(archive), QByteArray("an earlier export"));

        QVERIFY(QtCommon::Compress::compressDir(archive, folder, QtCommon::Compress::Options(),
                                                [](std::size_t, std::size_t) { return true; }));
        QCOMPARE(ReadFile(unrelated), QByteArray("other file"));
    }

    void LeavesItselfOutWhenThePathSpellingDiffers() {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const QString folder = directory.filePath(QStringLiteral("save"));
        QVERIFY(QDir().mkpath(folder));
        QVERIFY(WriteFile(folder + QStringLiteral("/a"), "a save"));
#ifdef _WIN32
        const QString archive = folder + QStringLiteral("/BACKUP.ZIP");
        QVERIFY(WriteFile(folder + QStringLiteral("/backup.zip"), "an earlier export"));
        const QString export_folder = folder.toUpper();
#else
        const QString archive = folder + QStringLiteral("/backup.zip");
        QVERIFY(WriteFile(archive, "an earlier export"));
        const QString link = directory.filePath(QStringLiteral("save-link"));
        QVERIFY(QFile::link(folder, link));
        const QString export_folder = link;
#endif
        QVERIFY(QtCommon::Compress::compressDir(
            archive, export_folder, QtCommon::Compress::Options(),
            [](std::size_t, std::size_t) { return true; }));
        QuaZip zip(folder + QStringLiteral("/backup.zip"));
        QVERIFY(zip.open(QuaZip::mdUnzip));
        QCOMPARE(zip.getFileNameList(), QStringList{QStringLiteral("a")});
    }

    void LeavesAbandonedStagingOutOfTheZip() {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const QString folder = directory.filePath(QStringLiteral("save"));
        const QString archive = folder + QStringLiteral("/backup.zip");
        const QString leftover = folder + QStringLiteral("/backup.zip.ABCDEF.part");
        const QString unrelated = folder + QStringLiteral("/backup.zip.GHIJKL.part");
        QVERIFY(QDir().mkpath(folder));
        QVERIFY(WriteFile(folder + QStringLiteral("/a"), "a save"));
        QVERIFY(WriteFile(archive, "an earlier export"));
        QVERIFY(WriteFile(leftover, "an unfinished export"));
        QVERIFY(WriteFile(unrelated, "a user file"));
        const QString second = archive + QStringLiteral(".MNOPQR.part");
        const QString suffix = QStringLiteral(".lichii-staging");
        QVERIFY(WriteFile(second, "another interrupted export"));
        QVERIFY(WriteFile(leftover + suffix, "Lichii zip staging v1\n"));
        QVERIFY(WriteFile(second + suffix, "Lichii zip staging v1\n"));
        const QString bounded = folder + QStringLiteral("/.lichii-export.123456.part");
        QVERIFY(WriteFile(bounded, "interrupted export with a short name"));
        QVERIFY(WriteFile(bounded + suffix, "Lichii zip staging v2\nbackup.zip"));
        const QString other = folder + QStringLiteral("/.lichii-export.AB1234.part");
        QVERIFY(WriteFile(other, "unfinished second archive"));
        QVERIFY(WriteFile(other + suffix, "Lichii zip staging v2\nother.zip"));
        const QString legacy = folder + QStringLiteral("/other.zip.QRSTUV.part");
        QVERIFY(WriteFile(legacy, "older export"));
        QVERIFY(WriteFile(legacy + suffix, "Lichii zip staging v1\n"));
        QVERIFY(WriteFile(archive + suffix, "user metadata"));
#ifndef _WIN32
        const QString workspace = folder + QStringLiteral("/.lichii-export.private.ABCD01");
        QVERIFY(QDir().mkpath(workspace));
        QVERIFY(::chmod(QFile::encodeName(workspace).constData(), 0700) == 0);
        const QString staged = workspace + QStringLiteral("/.lichii-export.012345.part");
        QVERIFY(WriteFile(staged, "private replacement"));
        QVERIFY(WriteFile(staged + suffix, "Lichii zip staging v2\nbackup.zip"));
#endif
        for (int pass = 0; pass < 2; ++pass) {
            QVERIFY(QtCommon::Compress::compressDir(
                archive, folder, QtCommon::Compress::Options(),
                [](std::size_t, std::size_t) { return true; }));
            QuaZip zip(archive);
            QVERIFY(zip.open(QuaZip::mdUnzip));
            QStringList names = zip.getFileNameList();
            names.sort();
            QCOMPARE(names, (QStringList{QStringLiteral("a"),
                                         QStringLiteral("backup.zip.GHIJKL.part"),
                                         QStringLiteral("backup.zip.lichii-staging")}));
            QCOMPARE(ReadFile(archive + suffix), QByteArray("user metadata"));
        }
        QCOMPARE(ReadFile(leftover), QByteArray("an unfinished export"));
        QCOMPARE(ReadFile(unrelated), QByteArray("a user file"));
    }

    void RefusesIncompleteWorkspacesAndKeepsUserFolders() {
#ifdef _WIN32
        QSKIP("Private replacement directories are a POSIX check");
#else
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const auto archive = directory.filePath(QStringLiteral("backup.zip"));
        const auto folder = directory.filePath(QStringLiteral("save"));
        const QString name = QStringLiteral(".lichii-export.private.A1b2C3");
        const auto workspace = QDir(folder).filePath(name);
        QVERIFY(QDir().mkpath(workspace));
        QVERIFY(::chmod(QFile::encodeName(workspace).constData(), 0700) == 0);
        QVERIFY(WriteFile(archive, "old"));
        const auto part = QDir(workspace).filePath(QStringLiteral(".lichii-export.123456.part"));
        const auto marker = part + QStringLiteral(".lichii-staging");
        const auto refused = [&] {
            return !QtCommon::Compress::compressDir(archive, folder) &&
                   ReadFile(archive) == QByteArray("old");
        };
        QVERIFY(refused()); // Created but still empty
        QVERIFY(WriteFile(part, {}));
        QVERIFY(refused());
        QVERIFY(WriteFile(marker, {}));
        QVERIFY(refused()); // Marker not yet written
        QVERIFY(WriteFile(marker, "Lichii zip staging v2\nanother.zip"));
        QVERIFY(QFile::remove(part));
        QVERIFY(refused()); // Installed but marker not yet removed
        QVERIFY(QFile::remove(marker));

        QVERIFY(WriteFile(QDir(workspace).filePath(QStringLiteral("save.dat")), "save"));
        const QString similar = QStringLiteral(".lichii-export.private.A1b-C3");
        QVERIFY(QDir(folder).mkdir(similar));
        QVERIFY(QtCommon::Compress::compressDir(archive, folder));
        QuaZip zip(archive);
        QVERIFY(zip.open(QuaZip::mdUnzip));
        const auto names = zip.getFileNameList();
        QCOMPARE(names.size(), 3);
        QVERIFY(names.contains(name + QStringLiteral("/")));
        QVERIFY(names.contains(name + QStringLiteral("/save.dat")));
        QVERIFY(names.contains(similar + QStringLiteral("/")));
#endif
    }

    void LeavesAnActiveExportToAnotherDestinationOut() {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const QString first = directory.filePath(QStringLiteral("first.zip"));
        const QString second = directory.filePath(QStringLiteral("second.zip"));
        QVERIFY(WriteFile(directory.filePath(QStringLiteral("a")), "save"));
        bool exported = false;
        const QtCommon::Compress::Options options;
        QVERIFY(!QtCommon::Compress::compressDir(
            first, directory.path(), options, [&](std::size_t, std::size_t) {
                exported = QtCommon::Compress::compressDir(
                    second, directory.path(), options,
                    [](std::size_t, std::size_t) { return true; });
                return false;
            }));
        QVERIFY(exported);
        QuaZip zip(second);
        QVERIFY(zip.open(QuaZip::mdUnzip));
        QCOMPARE(zip.getFileNameList(), QStringList{QStringLiteral("a")});
    }

    void IgnoresForeignMarkerAndKeepsArchiveOwner() {
#ifdef _WIN32
        QSKIP("POSIX ownership check");
#else
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const QString archive = directory.filePath(QStringLiteral("backup.zip"));
        const QString name = QStringLiteral(".lichii-export.AB1234.part");
        const QString part = directory.filePath(name);
        const QString marker = part + QStringLiteral(".lichii-staging");
        QVERIFY(WriteFile(part, "user data"));
        QVERIFY(WriteFile(marker, "Lichii zip staging v2\nbackup.zip"));
        const uid_t other = ::geteuid() == 0 ? 1 : 0;
        if (::chown(QFile::encodeName(marker).constData(), other, static_cast<gid_t>(-1)) != 0) {
            QSKIP("Changing a file's owner requires privileges");
        }
        const auto run = [](std::size_t, std::size_t) { return true; };
        QVERIFY(QtCommon::Compress::compressDir(archive, directory.path(),
                                                QtCommon::Compress::Options(), run));
        QuaZip zip(archive);
        QVERIFY(zip.open(QuaZip::mdUnzip));
        QVERIFY(zip.getFileNameList().contains(name));
        zip.close();
        QVERIFY(::chown(QFile::encodeName(archive).constData(), other, static_cast<gid_t>(-1)) == 0);
        QVERIFY(QtCommon::Compress::compressDir(archive, directory.path(),
                                                QtCommon::Compress::Options(), run));
        struct stat published {};
        QVERIFY(::stat(QFile::encodeName(archive).constData(), &published) == 0);
        QCOMPARE(published.st_uid, other);
#endif
    }

    void ReplacementRespectsTheExistingArchiveLock() {
#ifdef _WIN32
        QSKIP("POSIX archive lock");
#else
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const QString source = directory.filePath(QStringLiteral("source"));
        const QString archive = directory.filePath(QStringLiteral("backup.zip"));
        QVERIFY(QDir().mkpath(source));
        QVERIFY(WriteFile(source + QStringLiteral("/a"), "data"));
        QVERIFY(WriteFile(archive, "old"));
        struct stat id {};
        QVERIFY(::stat(QFile::encodeName(archive).constData(), &id) == 0);
        const QDir locks(QDir(test_home).filePath(QStringLiteral(".lichii-locks")));
        const auto path = QFile::encodeName(locks.path());
        QVERIFY(::mkdir(path.constData(), 0700) == 0 || errno == EEXIST);
        const auto name = QStringLiteral("export-%1-%2.lock")
                              .arg(static_cast<qulonglong>(id.st_dev))
                              .arg(static_cast<qulonglong>(id.st_ino));
        const auto guard = QFile::encodeName(locks.filePath(name));
        QFile competing(locks.filePath(name));
        QVERIFY(competing.open(QIODevice::ReadWrite));
        QVERIFY(::flock(competing.handle(), LOCK_EX | LOCK_NB) == 0);
        using Failure = QtCommon::Compress::ReplacementFailure;
        Failure reason = Failure::Unspecified;
        const auto replace = [&] {
            return QtCommon::Compress::compressDir(
                archive, source, QtCommon::Compress::Options(),
                [](std::size_t, std::size_t) { return true; }, &reason);
        };
        const auto old = qgetenv("TMPDIR");
        const auto old_home = qgetenv("HOME");
        QVERIFY(qputenv("TMPDIR", QFile::encodeName(directory.path())));
        QStandardPaths::setTestModeEnabled(false);
        const auto account = QtCommon::Compress::PublicationHome();
        const bool moved = qputenv("HOME", QFile::encodeName(directory.path()));
        const auto after = QtCommon::Compress::PublicationHome();
        QStandardPaths::setTestModeEnabled(true);
        const bool published = replace();
        if (old_home.isNull()) {
            qunsetenv("HOME");
        } else {
            qputenv("HOME", old_home);
        }
        if (old.isNull()) {
            qunsetenv("TMPDIR");
        } else {
            qputenv("TMPDIR", old);
        }
        QVERIFY(moved);
        QCOMPARE(after, account);
        QVERIFY(!published);
        QVERIFY(reason == Failure::Lock);
        competing.close();
        // Simulate a crash after the lock was created under a restrictive mask.
        QVERIFY(::chmod(guard.constData(), 0000) == 0);
        QCOMPARE(ReadFile(archive), QByteArray("old"));
        QVERIFY(replace());
        QVERIFY(reason == Failure::Unspecified);
        QVERIFY(!QFileInfo::exists(locks.filePath(name)));
#endif
    }

    void ReplacementDoesNotRequireListingTheDestination() {
#ifdef _WIN32
        QSKIP("POSIX directory access check");
#else
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const QString source = directory.filePath(QStringLiteral("save"));
        const QString dest = directory.filePath(QStringLiteral("out"));
        const QString archive = dest + QStringLiteral("/backup.zip");
        QVERIFY(QDir().mkpath(source));
        QVERIFY(QDir().mkpath(dest));
        QVERIFY(WriteFile(source + QStringLiteral("/a"), "save"));
        QVERIFY(WriteFile(archive, "old"));
        const auto path = QFile::encodeName(dest);
        QVERIFY(::chmod(path.constData(), 0300) == 0);
        const bool listed = ::access(path.constData(), R_OK) == 0;
        using Failure = QtCommon::Compress::ReplacementFailure;
        Failure reason = Failure::Access;
        const bool ok = QtCommon::Compress::compressDir(
            archive, source, QtCommon::Compress::Options(),
            [](std::size_t, std::size_t) { return true; }, &reason);
        QVERIFY(::chmod(path.constData(), 0700) == 0);
        if (listed) {
            QSKIP("This user can list the destination despite its mode");
        }
        QVERIFY(ok);
        QVERIFY(reason == Failure::Unspecified);
        QuaZip zip(archive);
        QVERIFY(zip.open(QuaZip::mdUnzip));
        QCOMPARE(zip.getFileNameList(), QStringList{QStringLiteral("a")});
#endif
    }

    void KeepsTheStagedFileOpenThroughValidation() {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const QString folder = directory.filePath(QStringLiteral("save"));
        const QString archive = directory.filePath(QStringLiteral("backup.zip"));
        QVERIFY(QDir().mkpath(folder));
        QVERIFY(WriteFile(folder + QStringLiteral("/file"), "data"));
        for (bool replacing : {false, true}) {
            if (replacing) {
                QVERIFY(WriteFile(archive, "old"));
            }
            QString part;
            bool checked = false;
            const bool ok = QtCommon::Compress::compressDir(
                archive, folder, QtCommon::Compress::Options(), [&](std::size_t, std::size_t) {
                    if (!part.isEmpty()) {
                        return true;
                    }
                    QDir workspace(directory.path());
#ifndef _WIN32
                    if (replacing) {
                        const auto dirs = workspace.entryList(
                            {QStringLiteral(".lichii-export.private.*")}, QDir::Dirs | QDir::Hidden);
                        if (dirs.size() != 1 || !workspace.cd(dirs.front())) {
                            return false;
                        }
                    }
#endif
                    const auto parts = workspace.entryList({QStringLiteral("*.part")},
                                                           QDir::Files | QDir::Hidden);
                    if (parts.size() != 1) {
                        return false;
                    }
                    part = workspace.filePath(parts.front());
#ifdef _WIN32
                    QFile reader(part);
                    const auto moved = directory.filePath(QStringLiteral("moved"));
                    checked = !reader.open(QIODevice::ReadOnly) &&
                              !MoveFileW(QDir::toNativeSeparators(part).toStdWString().c_str(),
                                         QDir::toNativeSeparators(moved).toStdWString().c_str());
#else
                    const QByteArray empty_zip = QByteArrayLiteral("PK\x05\x06") + QByteArray(18, 0);
                    checked = QFile::rename(part, directory.filePath(QStringLiteral("moved"))) &&
                              WriteFile(part, empty_zip);
#endif
                    return checked;
                });
            QVERIFY(checked);
#ifdef _WIN32
            QVERIFY(ok);
            QuaZip zip(archive);
            QVERIFY(zip.open(QuaZip::mdUnzip));
            QCOMPARE(zip.getFileNameList(), QStringList{QStringLiteral("file")});
            zip.close();
#else
            QVERIFY(!ok);
            QVERIFY(QFileInfo::exists(part));
            QVERIFY(QFile::remove(directory.filePath(QStringLiteral("moved"))));
            if (replacing) {
                QCOMPARE(ReadFile(archive), QByteArray("old"));
            } else {
                QVERIFY(!QFileInfo::exists(archive));
            }
#endif
        }
    }

    void ReplacesAnArchiveOnTheSameVolume() {
        // Run with a temporary directory on the filesystem under test, including FAT32.
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const auto archive = directory.filePath(QStringLiteral("backup.zip"));
        const auto folder = directory.filePath(QStringLiteral("save"));
        QVERIFY(QDir().mkpath(folder));
        QVERIFY(WriteFile(folder + QStringLiteral("/first"), "save"));
        QVERIFY(QtCommon::Compress::compressDir(archive, folder));
        QVERIFY(QFile::rename(folder + QStringLiteral("/first"),
                              folder + QStringLiteral("/second")));
        using Failure = QtCommon::Compress::ReplacementFailure;
        Failure reason = Failure::Unspecified;
#ifndef _WIN32
        // Some volumes acknowledge chmod but keep the mount's directory mask.
        const auto probe = QFile::encodeName(directory.filePath(QStringLiteral("probe")));
        QVERIFY(::mkdir(probe.constData(), 0700) == 0);
        (void)::chmod(probe.constData(), 0700);
        struct stat actual {};
        QVERIFY(::lstat(probe.constData(), &actual) == 0);
        QVERIFY(::rmdir(probe.constData()) == 0);
        if ((actual.st_mode & 0777) != 0700) {
            const auto before = ReadFile(archive);
            QVERIFY(!before.isEmpty());
            bool started = false;
            QVERIFY(!QtCommon::Compress::compressDir(
                archive, folder, QtCommon::Compress::Options(),
                [&](std::size_t, std::size_t) {
                    started = true;
                    return true;
                },
                &reason));
            QVERIFY(reason == Failure::Workspace);
            QVERIFY(!started);
            QCOMPARE(ReadFile(archive), before);
            return;
        }
#endif
        const bool replaced = QtCommon::Compress::compressDir(
            archive, folder, QtCommon::Compress::Options(), {}, &reason);
        QVERIFY2(replaced,
                 reason == Failure::Access ? "Access transfer failed" : "Replacement failed");
        QuaZip zip(archive);
        QVERIFY(zip.open(QuaZip::mdUnzip));
        QCOMPARE(zip.getFileNameList(), QStringList{QStringLiteral("second")});
    }

    void RefusesEncryptedReplacementBeforeWriting() {
#ifdef _WIN32
        // An EFS temporary directory provides an encrypted fixture without
        // provisioning an encryption key or changing the account's settings.
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const auto archive = directory.filePath(QStringLiteral("backup.zip"));
        const auto folder = directory.filePath(QStringLiteral("save"));
        QVERIFY(QDir().mkpath(folder));
        QVERIFY(WriteFile(folder + QStringLiteral("/a"), "save"));
        QVERIFY(WriteFile(archive, "old"));
        const auto path = QDir::toNativeSeparators(archive).toStdWString();
        const auto attributes = GetFileAttributesW(path.c_str());
        QVERIFY(attributes != INVALID_FILE_ATTRIBUTES);
        if (!(attributes & FILE_ATTRIBUTE_ENCRYPTED)) {
            QSKIP("Requires a temporary directory with EFS enabled");
        }
        bool started = false;
        QVERIFY(!QtCommon::Compress::compressDir(
            archive, folder, QtCommon::Compress::Options(), [&](std::size_t, std::size_t) {
                started = true;
                return true;
            }));
        QVERIFY(!started);
        QCOMPARE(ReadFile(archive), QByteArray("old"));
        QCOMPARE(GetFileAttributesW(path.c_str()), attributes);
#else
        QSKIP("Windows EFS check");
#endif
    }

    void ReplacementStartsWithPrivateAccess() {
#ifdef _WIN32
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const QString archive = directory.filePath(QStringLiteral("backup.zip"));
        QVERIFY(WriteFile(archive, "old"));
        bool restricted = false;
        QVERIFY(!QtCommon::Compress::compressDir(
            archive, directory.path(), QtCommon::Compress::Options(),
            [&](std::size_t, std::size_t) {
                const auto parts = QDir(directory.path()).entryInfoList(
                    {QStringLiteral("*.part")}, QDir::Hidden | QDir::Files);
                if (parts.size() != 1) {
                    return false;
                }
                auto path = QDir::toNativeSeparators(parts.front().absoluteFilePath())
                                .toStdWString();
                PSECURITY_DESCRIPTOR descriptor = nullptr;
                PACL acl = nullptr;
                SECURITY_DESCRIPTOR_CONTROL control = 0;
                DWORD revision = 0;
                void* entry = nullptr;
                restricted = GetNamedSecurityInfoW(path.data(), SE_FILE_OBJECT,
                                                   DACL_SECURITY_INFORMATION, nullptr, nullptr,
                                                   &acl, nullptr, &descriptor) == ERROR_SUCCESS &&
                             GetSecurityDescriptorControl(descriptor, &control, &revision) &&
                             (control & SE_DACL_PROTECTED) && acl && acl->AceCount == 1 &&
                             GetAce(acl, 0, &entry) &&
                             IsWellKnownSid(&static_cast<ACCESS_ALLOWED_ACE*>(entry)->SidStart,
                                            WinCreatorOwnerRightsSid);
                LocalFree(descriptor);
                return false;
            }));
        QVERIFY(restricted);
        QCOMPARE(ReadFile(archive), QByteArray("old"));
#else
        QSKIP("Windows DACL check");
#endif
    }

    void KeepsTheWinnerOfTwoExports() {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const QString folder = directory.filePath(QStringLiteral("save"));
        const QString archive = directory.filePath(QStringLiteral("backup.zip"));
        QVERIFY(QDir().mkpath(folder));
        QVERIFY(WriteFile(folder + QStringLiteral("/a"), "winner"));
        for (const bool replace : {false, true}) {
            if (replace) {
                QVERIFY(WriteFile(archive, "old"));
            }
            bool published = false;
            const QtCommon::Compress::Options options;
            QVERIFY(!QtCommon::Compress::compressDir(
                archive, directory.path(), options, [&](std::size_t, std::size_t) {
                    if (!published) {
                        published = QtCommon::Compress::compressDir(
                            archive, folder, options,
                            [](std::size_t, std::size_t) { return true; });
                    }
                    return published;
                }));
            QVERIFY(published);
            QuaZip zip(archive);
            QVERIFY(zip.open(QuaZip::mdUnzip));
            QCOMPARE(zip.getFileNameList(), QStringList{QStringLiteral("a")});
        }
    }

    void SkipsOnlyTheDanglingDestinationInsideTheSource() {
#ifdef _WIN32
        QSKIP("Relative symbolic links are a POSIX check");
#else
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const auto folder = directory.filePath(QStringLiteral("save"));
        const auto archive = directory.filePath(QStringLiteral("backup.zip"));
        const auto link = folder + QStringLiteral("/selected.zip");
        const auto middle = folder + QStringLiteral("/middle.zip");
        QVERIFY(QDir().mkpath(folder));
        QVERIFY(WriteFile(folder + QStringLiteral("/a"), "save"));
        QVERIFY(::symlink("middle.zip", QFile::encodeName(link).constData()) == 0);
        QVERIFY(::symlink("../backup.zip", QFile::encodeName(middle).constData()) == 0);
        QVERIFY(QtCommon::Compress::compressDir(link, folder));
        QVERIFY(QFileInfo(link).isSymLink());
        QVERIFY(QFileInfo(middle).isSymLink());
        QuaZip zip(archive);
        QVERIFY(zip.open(QuaZip::mdUnzip));
        QCOMPARE(zip.getFileNameList(), QStringList{QStringLiteral("a")});
        zip.close();
        const auto earlier = ReadFile(archive);
        QVERIFY(!earlier.isEmpty());
        const auto other = folder + QStringLiteral("/other");
        QVERIFY(::symlink("../missing", QFile::encodeName(other).constData()) == 0);
        QVERIFY(!QtCommon::Compress::compressDir(link, folder));
        QCOMPARE(ReadFile(archive), earlier);
#endif
    }

    void RejectsDirectoryCyclesButKeepsIndependentAliases() {
#ifdef _WIN32
        QSKIP("Relative symbolic links are a POSIX check");
#else
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const auto folder = directory.filePath(QStringLiteral("save"));
        const auto archive = directory.filePath(QStringLiteral("backup.zip"));
        const auto real = folder + QStringLiteral("/real");
        const auto alias = folder + QStringLiteral("/alias");
        QVERIFY(QDir().mkpath(real));
        QVERIFY(WriteFile(real + QStringLiteral("/a"), "save"));
        QVERIFY(::symlink("real", QFile::encodeName(alias).constData()) == 0);
        QVERIFY(QtCommon::Compress::compressDir(archive, folder));
        QuaZip zip(archive);
        QVERIFY(zip.open(QuaZip::mdUnzip));
        const QStringList expected{QStringLiteral("alias/"), QStringLiteral("alias/a"),
                                   QStringLiteral("real/"), QStringLiteral("real/a")};
        QCOMPARE(zip.getFileNameList(), expected);
        zip.close();
        const auto earlier = ReadFile(archive);
        QVERIFY(!earlier.isEmpty());
        const auto loop = real + QStringLiteral("/loop");
        QVERIFY(::symlink("..", QFile::encodeName(loop).constData()) == 0);
        QVERIFY(!QtCommon::Compress::compressDir(archive, folder));
        QCOMPARE(ReadFile(archive), earlier);
#endif
    }

    void FollowsALinkedArchive() {
#ifdef _WIN32
        QSKIP("Linked archive replacement is a POSIX check");
#else
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const QString folder = directory.filePath(QStringLiteral("save"));
        const QString real = directory.filePath(QStringLiteral("real.zip"));
        const QString link = directory.filePath(QStringLiteral("backup.zip"));
        QVERIFY(QDir().mkpath(folder));
        QVERIFY(WriteFile(folder + QStringLiteral("/a"), "a save"));
        QVERIFY(WriteFile(real, "an earlier export"));
        const QString middle = directory.filePath(QStringLiteral("middle.zip"));
        QVERIFY(QFile::link(real, middle));
        QVERIFY(QFile::link(middle, link));

        QVERIFY(QtCommon::Compress::compressDir(link, folder, QtCommon::Compress::Options(),
                                                [](std::size_t, std::size_t) { return true; }));
        QVERIFY(QFileInfo(link).isSymLink());
        QVERIFY(QFileInfo(middle).isSymLink());
        QuaZip zip(real);
        QVERIFY(zip.open(QuaZip::mdUnzip));
        QCOMPARE(zip.getFileNameList(), QStringList{QStringLiteral("a")});

        const QString missing = directory.filePath(QStringLiteral("missing.zip"));
        const QString dangling = directory.filePath(QStringLiteral("dangling.zip"));
        const QString next = directory.filePath(QStringLiteral("next.zip"));
        QVERIFY(QFile::link(missing, next));
        QVERIFY(QFile::link(next, dangling));
        QVERIFY(QtCommon::Compress::compressDir(dangling, folder, QtCommon::Compress::Options(),
                                                [](std::size_t, std::size_t) { return true; }));
        QVERIFY(QFileInfo(dangling).isSymLink());
        QVERIFY(QFileInfo(next).isSymLink());
        QuaZip created(missing);
        QVERIFY(created.open(QuaZip::mdUnzip));
        QCOMPARE(created.getFileNameList(), QStringList{QStringLiteral("a")});
#endif
    }

    void StagingNamesDoNotGrowWithTheDestination() {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const QString folder = directory.filePath(QStringLiteral("save"));
        qsizetype length = 235;
#ifdef _WIN32
        length = qMin(length, 245 - directory.path().size());
        if (length < 1) {
            QSKIP("The temporary path is already too long");
        }
#endif
        const QString archive =
            directory.filePath(QString(length, QLatin1Char('a')) + QStringLiteral(".zip"));
        QVERIFY(QDir().mkpath(folder));
        QVERIFY(WriteFile(folder + QStringLiteral("/a"), "save"));
        if (!WriteFile(archive, "old")) {
            QSKIP("The destination itself exceeds this filesystem's path limit");
        }
        const auto run = [](std::size_t, std::size_t) { return true; };
        QVERIFY(QtCommon::Compress::compressDir(archive, folder, QtCommon::Compress::Options(), run));
        QVERIFY(QFile::remove(archive));
        QVERIFY(QtCommon::Compress::compressDir(archive, folder, QtCommon::Compress::Options(), run));
        QuaZip zip(archive);
        QVERIFY(zip.open(QuaZip::mdUnzip));
        QCOMPARE(zip.getFileNameList(), QStringList{QStringLiteral("a")});
    }

    void KeepsAnArchiveCreatedDuringExport() {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const QString archive = directory.filePath(QStringLiteral("backup.zip"));
        const QString folder = directory.filePath(QStringLiteral("save"));
        QVERIFY(QDir().mkpath(folder));
        bool created = false;
        QVERIFY(!QtCommon::Compress::compressDir(
            archive, folder, QtCommon::Compress::Options(), [&](std::size_t, std::size_t) {
                created = created || WriteFile(archive, "another export");
                return created;
            }));
        QVERIFY(created);
        QCOMPARE(ReadFile(archive), QByteArray("another export"));
    }

    void KeepsAReplacementMadeDuringExport() {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const QString archive = directory.filePath(QStringLiteral("backup.zip"));
        const QString moved = directory.filePath(QStringLiteral("older.zip"));
        const QString folder = directory.filePath(QStringLiteral("save"));
        QVERIFY(QDir().mkpath(folder));
        QVERIFY(WriteFile(archive, "old"));
        bool changed = false;
        QVERIFY(!QtCommon::Compress::compressDir(
            archive, folder, QtCommon::Compress::Options(), [&](std::size_t, std::size_t) {
                changed = changed || (QFile::rename(archive, moved) && WriteFile(archive, "new"));
                return changed;
            }));
        QVERIFY(changed);
        QCOMPARE(ReadFile(archive), QByteArray("new"));
        QCOMPARE(ReadFile(moved), QByteArray("old"));
    }

    void RejectsChangedAccessDuringExport() {
#ifdef _WIN32
        QSKIP("Mode changes are a POSIX check");
#else
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const QString archive = directory.filePath(QStringLiteral("backup.zip"));
        const QString folder = directory.filePath(QStringLiteral("save"));
        QVERIFY(QDir().mkpath(folder));
        QVERIFY(WriteFile(archive, "old"));
        const auto native = QFile::encodeName(archive);
        QVERIFY(::chmod(native.constData(), 0644) == 0);
        bool changed = false;
        QVERIFY(!QtCommon::Compress::compressDir(
            archive, folder, QtCommon::Compress::Options(), [&](std::size_t, std::size_t) {
                changed = changed || ::chmod(native.constData(), 0600) == 0;
                return changed;
            }));
        QVERIFY(changed);
        QCOMPARE(ReadFile(archive), QByteArray("old"));
        QVERIFY(!QFile::permissions(archive).testFlag(QFile::ReadOther));
#endif
    }

    void RespectsWriteAccessThroughALink() {
#ifdef _WIN32
        QSKIP("This test uses a POSIX symlink");
#else
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const QString archive = directory.filePath(QStringLiteral("original.zip"));
        const QString link = directory.filePath(QStringLiteral("backup.zip"));
        const QString folder = directory.filePath(QStringLiteral("save"));
        QVERIFY(QDir().mkpath(folder));
        QVERIFY(WriteFile(archive, "old"));
        QVERIFY(QFile::link(archive, link));
        QVERIFY(::chmod(QFile::encodeName(archive).constData(), 0400) == 0);
        if (::access(QFile::encodeName(archive).constData(), W_OK) == 0) {
            QSKIP("This user can still write the file");
        }
        QVERIFY(!QtCommon::Compress::compressDir(
            link, folder, QtCommon::Compress::Options(), [](std::size_t, std::size_t) { return true; }));
        QVERIFY(QFileInfo(link).isSymLink());
        QCOMPARE(ReadFile(archive), QByteArray("old"));
#endif
    }

    void ReplacementSurvivesRestrictiveMasks() {
#ifdef _WIN32
        QSKIP("Creation masks are a POSIX check");
#else
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const QString archive = directory.filePath(QStringLiteral("backup.zip"));
        const QString folder = directory.filePath(QStringLiteral("save"));
        QVERIFY(QDir().mkpath(folder));
        QVERIFY(WriteFile(archive, "old"));
        QVERIFY(::chmod(QFile::encodeName(archive).constData(), 0600) == 0);
        for (const auto mask : {0222, 0444}) {
            const QString locks = QDir(test_home).filePath(QStringLiteral(".lichii-locks"));
            if (QFileInfo::exists(locks)) {
                QVERIFY(QDir().rmdir(locks));
            }
            const auto old = umask(mask);
            const bool ok = QtCommon::Compress::compressDir(
                archive, folder, QtCommon::Compress::Options(),
                [](std::size_t, std::size_t) { return true; });
            umask(old);
            QVERIFY(ok);
            QVERIFY(QFile::permissions(archive).testFlag(QFile::ReadOwner));
            QVERIFY(QFile::permissions(archive).testFlag(QFile::WriteOwner));
        }
#endif
    }

    void ReplacementKeepsInheritedDirectoryGroup_data() {
        QTest::addColumn<bool>("nonmember");
        QTest::newRow("ordinary") << false;
        QTest::newRow("nonmember") << true;
    }

    void ReplacementKeepsInheritedDirectoryGroup() {
#ifndef __linux__
        QSKIP("Linux setgid directory inheritance");
#else
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const QString archive = directory.filePath(QStringLiteral("backup.zip"));
        const QString folder = directory.filePath(QStringLiteral("save"));
        QVERIFY(QDir().mkpath(folder));
        QVERIFY(WriteFile(folder + QStringLiteral("/file"), "data"));
        QVERIFY(WriteFile(archive, "old"));
        const auto root = QFile::encodeName(directory.path());
        struct stat parent {};
        QFETCH(bool, nonmember);
        QVERIFY(::stat(root.constData(), &parent) == 0);
        if (nonmember) {
            // Run with TMPDIR under a setgid directory whose group the user cannot assign.
            const int count = ::getgroups(0, nullptr);
            QVERIFY(count >= 0);
            std::vector<gid_t> groups(count);
            QVERIFY(::getgroups(count, groups.data()) == count);
            if (::geteuid() == 0 || ::getegid() == parent.st_gid ||
                std::find(groups.begin(), groups.end(), parent.st_gid) != groups.end()) {
                QSKIP("Requires a temporary directory inheriting a non-member group");
            }
        }
        if (!(parent.st_mode & S_ISGID)) {
            QVERIFY(::chmod(root.constData(), 02700) == 0);
            QVERIFY(::stat(root.constData(), &parent) == 0);
        }
        if (!(parent.st_mode & S_ISGID)) {
            QSKIP("The filesystem did not retain setgid");
        }
        for (const auto mask : {0022, 0222}) {
            bool inherited = false;
            const auto old = umask(mask);
            const bool ok = QtCommon::Compress::compressDir(
                archive, folder, QtCommon::Compress::Options(), [&](std::size_t, std::size_t) {
                    const auto dirs = QDir(directory.path()).entryInfoList(
                        {QStringLiteral(".lichii-export.private.*")}, QDir::Dirs | QDir::Hidden);
                    if (dirs.size() != 1) {
                        return false;
                    }
                    const auto parts = QDir(dirs.front().filePath()).entryInfoList(
                        {QStringLiteral("*.part")}, QDir::Files | QDir::Hidden);
                    struct stat workspace {};
                    const auto path = QFile::encodeName(dirs.front().filePath());
                    inherited = parts.size() == 1 && parts.front().groupId() == parent.st_gid &&
                                ::stat(path.constData(), &workspace) == 0 &&
                                (workspace.st_mode & 0777) == 0700;
                    return true;
                });
            umask(old);
            QVERIFY(ok);
            QVERIFY(inherited);
            QCOMPARE(QFileInfo(archive).groupId(), parent.st_gid);
        }
#endif
    }

    void StagingMarkerRemainsReadable() {
#ifdef _WIN32
        QSKIP("Creation masks are a POSIX check");
#else
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const QString archive = directory.filePath(QStringLiteral("backup.zip"));
        const QString folder = directory.filePath(QStringLiteral("save"));
        QVERIFY(QDir().mkpath(folder));
        bool owner_readable = false;
        const auto old = umask(0444);
        const bool exported = QtCommon::Compress::compressDir(
            archive, folder, QtCommon::Compress::Options(), [&](std::size_t, std::size_t) {
                const auto markers = QDir(directory.path()).entryInfoList(
                    {QStringLiteral("*.lichii-staging")}, QDir::Hidden | QDir::Files);
                owner_readable = markers.size() == 1 &&
                                 markers.front().permissions().testFlag(QFile::ReadOwner);
                return true;
            });
        umask(old);
        QVERIFY(exported);
        QVERIFY(owner_readable);
        QVERIFY(!QFile::permissions(archive).testFlag(QFile::ReadOwner));
#endif
    }

    void FollowsRelativeLinkInAliasedFolder() {
#ifdef _WIN32
        QSKIP("Relative link traversal is a POSIX check");
#else
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const auto folder = directory.filePath(QStringLiteral("save"));
        const auto real = directory.filePath(QStringLiteral("disk/folder"));
        const auto alias = directory.filePath(QStringLiteral("alias"));
        QVERIFY(QDir().mkpath(real));
        QVERIFY(QDir().mkpath(folder));
        QVERIFY(WriteFile(folder + QStringLiteral("/a"), "save"));
        QVERIFY(QFile::link(real, alias));
        const QString link = alias + QStringLiteral("/backup.zip");
        QVERIFY(::symlink("../real.zip", QFile::encodeName(link).constData()) == 0);
        const auto run = [](std::size_t, std::size_t) { return true; };
        const QtCommon::Compress::Options options;
        QVERIFY(QtCommon::Compress::compressDir(link, folder, options, run));
        QVERIFY(QFileInfo(link).isSymLink());
        QVERIFY(QFileInfo::exists(directory.filePath(QStringLiteral("disk/real.zip"))));
        QVERIFY(!QFileInfo::exists(directory.filePath(QStringLiteral("real.zip"))));
        const auto loop = directory.filePath(QStringLiteral("loop.zip"));
        QVERIFY(::symlink("loop.zip", QFile::encodeName(loop).constData()) == 0);
        QVERIFY(!QtCommon::Compress::compressDir(loop, folder, options, run));
        QVERIFY(QFileInfo(loop).isSymLink());
#endif
    }

    void InvalidTargetEncodingDoesNotThrow() {
#ifndef __linux__
        QSKIP("This test creates a Linux filename with invalid UTF-8");
#else
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const auto folder = directory.filePath(QStringLiteral("save"));
        const auto link = directory.filePath(QStringLiteral("backup.zip"));
        QVERIFY(QDir().mkpath(folder));
        QVERIFY(::symlink("old-\xe9.zip", QFile::encodeName(link).constData()) == 0);
        QVERIFY(!QtCommon::Compress::compressDir(
            link, folder, QtCommon::Compress::Options(),
            [](std::size_t, std::size_t) { return true; }));
        QVERIFY(QFileInfo(link).isSymLink());
#endif
    }

    void NewArchiveUsesCreatePermissions() {
#ifdef _WIN32
        QSKIP("Create permission bits are a POSIX check");
#else
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const QString folder = directory.filePath(QStringLiteral("save"));
        const QString archive = directory.filePath(QStringLiteral("backup.zip"));
        const QString sample = directory.filePath(QStringLiteral("sample"));
        QVERIFY(QDir().mkpath(folder));
        QVERIFY(WriteFile(folder + QStringLiteral("/a"), "a save"));
        QVERIFY(WriteFile(sample, "sample"));

        QVERIFY(QtCommon::Compress::compressDir(archive, folder, QtCommon::Compress::Options(),
                                                [](std::size_t, std::size_t) { return true; }));
        QCOMPARE(QFile::permissions(archive) & (QFile::ReadGroup | QFile::WriteGroup |
                                                QFile::ReadOther | QFile::WriteOther),
                 QFile::permissions(sample) & (QFile::ReadGroup | QFile::WriteGroup |
                                               QFile::ReadOther | QFile::WriteOther));
#endif
    }

    void NewArchiveSurvivesReadOnlyCreationMode() {
#ifdef _WIN32
        QSKIP("File creation mask is a POSIX check");
#else
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const QString folder = directory.filePath(QStringLiteral("save"));
        const QString archive = directory.filePath(QStringLiteral("backup.zip"));
        QVERIFY(QDir().mkpath(folder));
        QVERIFY(WriteFile(folder + QStringLiteral("/a"), "a save"));
        const auto old = umask(0222);
        const bool ok = QtCommon::Compress::compressDir(
            archive, folder, QtCommon::Compress::Options(),
            [](std::size_t, std::size_t) { return true; });
        umask(old);
        QVERIFY(ok);
        QVERIFY(!QFile::permissions(archive).testFlag(QFile::WriteOwner));
#endif
    }

    void PreservesExistingArchivePermissions() {
#ifdef _WIN32
        QSKIP("Archive permission bits are a POSIX check");
#else
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const QString folder = directory.filePath(QStringLiteral("save"));
        const QString archive = directory.filePath(QStringLiteral("backup.zip"));
        QVERIFY(QDir().mkpath(folder));
        QVERIFY(WriteFile(folder + QStringLiteral("/a"), "a save"));
        QVERIFY(WriteFile(archive, "an earlier export"));
        QVERIFY(QFile::setPermissions(archive, QFile::ReadOwner | QFile::WriteOwner));

        QVERIFY(QtCommon::Compress::compressDir(archive, folder, QtCommon::Compress::Options(),
                                                [](std::size_t, std::size_t) { return true; }));
        const auto perms = QFile::permissions(archive);
        QCOMPARE(perms & (QFile::ReadGroup | QFile::WriteGroup | QFile::ExeGroup |
                          QFile::ReadOther | QFile::WriteOther | QFile::ExeOther),
                 QFile::Permissions{});
        QVERIFY(perms.testFlag(QFile::ReadOwner));
        QVERIFY(perms.testFlag(QFile::WriteOwner));
#endif
    }

private:
    static bool WriteFile(const QString& path, const QByteArray& contents) {
        QFile file(path);
        return file.open(QIODevice::WriteOnly) && file.write(contents) == contents.size();
    }

    static QByteArray ReadFile(const QString& path) {
        QFile file(path);
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
    }
};

QTEST_GUILESS_MAIN(DataExportTest)
#include "data_export.moc"
