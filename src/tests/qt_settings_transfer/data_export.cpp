// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <QDir>
#include <QFile>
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
