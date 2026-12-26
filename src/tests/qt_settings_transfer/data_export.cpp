// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QTest>
#include <quazip.h>
#include "qt_common/util/compress.h"

class DataExportTest : public QObject {
    Q_OBJECT

private slots:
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
        QCOMPARE(QDir(directory.path()).entryList(QDir::Files),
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
        QCOMPARE(QDir(directory.path()).entryList(QDir::Files),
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
        QVERIFY(QDir().mkpath(folder));
        QVERIFY(WriteFile(folder + QStringLiteral("/a"), "a save"));
        QVERIFY(WriteFile(archive, "an earlier export"));
        QVERIFY(WriteFile(leftover, "an unfinished export"));

        QVERIFY(QtCommon::Compress::compressDir(archive, folder, QtCommon::Compress::Options(),
                                                [](std::size_t, std::size_t) { return true; }));
        QuaZip zip(archive);
        QVERIFY(zip.open(QuaZip::mdUnzip));
        QCOMPARE(zip.getFileNameList(), QStringList{QStringLiteral("a")});
        QCOMPARE(ReadFile(leftover), QByteArray("an unfinished export"));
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
        QVERIFY(QFile::link(real, link));

        QVERIFY(QtCommon::Compress::compressDir(link, folder, QtCommon::Compress::Options(),
                                                [](std::size_t, std::size_t) { return true; }));
        QVERIFY(QFileInfo(link).isSymLink());
        QuaZip zip(real);
        QVERIFY(zip.open(QuaZip::mdUnzip));
        QCOMPARE(zip.getFileNameList(), QStringList{QStringLiteral("a")});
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
