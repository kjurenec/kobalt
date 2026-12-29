#include "fake_drive.h"
#include "hosts/kindle/google_drive/drive_sync.h"
#include <QDir>
#include <QDirIterator>
#include <QTemporaryDir>
#include <QTest>

using namespace kobalt;
using namespace kobalt::kindle;
using test::FakeDrive;

class DriveSyncTests final : public QObject
{
    Q_OBJECT
private:
    std::unique_ptr<QTemporaryDir> directory;
    std::unique_ptr<FakeDrive> fake;
    qint64 available = 0;

    QString root() const { return directory->filePath("documents/Google Drive"); }

    QString record() const { return directory->filePath("data/downloads.json"); }

    drive::Result run(std::function<bool()> paused = {})
    {
        drive::Client client(*drive::parseKey(fake->keyFile()),
                             *drive::parseFolder(fake->folderFile()), {}, fake->endpoints());
        return drive::sync(client,
                           { root(), record(), std::move(paused), [this] { return available; } });
    }

    static QByteArray read(const QString &path)
    {
        QFile file(path);
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray("missing");
    }

    static void write(const QString &path, const QByteArray &data)
    {
        QDir().mkpath(QFileInfo(path).path());
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly) && file.write(data) == data.size());
    }

    // Everything below the books folder, including hidden partial downloads.
    QStringList local() const
    {
        QStringList found;
        QDirIterator files(root(), QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
        while (files.hasNext())
            found.append(QDir(root()).relativeFilePath(files.next()));
        found.sort();
        return found;
    }

private slots:

    void init()
    {
        directory = std::make_unique<QTemporaryDir>();
        fake = std::make_unique<FakeDrive>();
        fake->items = { { "book-id-0000001", "A.epub", FakeDrive::rootId, "first book" },
                        { "subs-id-0000001", "Sub", FakeDrive::rootId, {}, FakeDrive::folderMime },
                        { "book-id-0000002", "B.epub", "subs-id-0000001", "second book" } };
        available = 1024LL * 1024 * 1024;
    }

    // Drive names cannot leave the books folder or use characters FAT rejects.
    void safeNames()
    {
        QCOMPARE(drive::safePath("Sub/A.epub"), "Sub/A.epub");
        QCOMPARE(drive::safePath("a:b?.epub"), "a_b_.epub");
        QCOMPARE(drive::safePath(".hidden.epub"), "hidden.epub");
        QCOMPARE(drive::safePath("a\nb\\c.epub"), "a_b_c.epub");
        // FAT drops trailing dots and spaces from folder names.
        QCOMPARE(drive::safePath("Series. /A.epub"), "Series/A.epub");
        for (const char *path : { "../../etc/a.epub", "./a.epub", "/a.epub", "..//a.epub" }) {
            const auto safe = drive::safePath(path);
            QVERIFY2(QDir::isRelativePath(safe) && !safe.isEmpty(), path);
            QVERIFY2(QDir::cleanPath("/root/" + safe).startsWith("/root/"), path);
            QVERIFY2(safe.endsWith("a.epub"), path);
        }
        const auto name = drive::safePath(QString(300, QChar(0x017E)) + ".epub");
        QVERIFY(name.toUtf8().size() <= 200);
        QVERIFY(name.endsWith(".epub"));
        QVERIFY(!name.contains(QChar::ReplacementCharacter));
        // A long folder name has no extension to keep.
        const auto folder = drive::safePath(QString(300, 'a') + "/A.epub").section('/', 0, 0);
        QCOMPARE(folder, QString(200, 'a'));
        // A name that is only an extension still has to open as a book.
        QCOMPARE(drive::safePath("Sub/.epub"), "Sub/_.epub");
    }

    // A second sync finds nothing new and downloads nothing.
    void downloadsOnce()
    {
        const auto first = run();
        QCOMPARE(first.error, drive::Error::None);
        QCOMPARE(first.added, 2);
        QCOMPARE(first.found, 2);
        QCOMPARE(local(), QStringList({ "A.epub", "Sub/B.epub" }));
        QCOMPARE(read(root() + "/Sub/B.epub"), "second book");
        const auto second = run();
        QCOMPARE(second.error, drive::Error::None);
        QCOMPARE(second.added, 0);
        QCOMPARE(fake->downloads(), 2);
    }

    // Removing a book from the Kindle is a decision that a sync respects.
    void deletedBookStaysDeleted()
    {
        QCOMPARE(run().added, 2);
        QVERIFY(QFile::remove(root() + "/A.epub"));
        QCOMPARE(run().added, 0);
        QCOMPARE(local(), QStringList({ "Sub/B.epub" }));
    }

    // Files that were already there are kept as they are.
    void adoptsExistingFile()
    {
        write(root() + "/A.epub", "FIRST BOOK");
        write(root() + "/Sub/B.epub", "mine");
        QCOMPARE(run().added, 1);
        QCOMPARE(fake->downloads(), 1);
        QCOMPARE(read(root() + "/A.epub"), "FIRST BOOK");
        QCOMPARE(read(root() + "/Sub/B.epub"), "mine");
        QCOMPARE(read(root() + "/Sub/B (2).epub"), "second book");
    }

    // Drive allows equal names. FAT also ignores case. Both books must arrive.
    void duplicateNames()
    {
        fake->items = { { "book-id-0000001", "Book.epub", FakeDrive::rootId, "one 1" },
                        { "book-id-0000002", "book.epub", FakeDrive::rootId, "two 2" },
                        { "book-id-0000003", "Book.epub", FakeDrive::rootId, "three" } };
        QCOMPARE(run().added, 3);
        QCOMPARE(local().size(), 3);
        QSet<QByteArray> contents;
        QSet<QString> names;
        for (const auto &name : local()) {
            contents.insert(read(root() + '/' + name));
            names.insert(name.toLower());
        }
        QCOMPARE(contents, QSet<QByteArray>({ "one 1", "two 2", "three" }));
        QCOMPARE(names.size(), 3);
        QCOMPARE(run().added, 0);
    }

    // A broken transfer never looks like a book, and the next sync repairs it.
    void interruptedDownload()
    {
        fake->items.resize(1);
        fake->truncate = "book-id-0000001";
        QCOMPARE(run().error, drive::Error::Offline);
        QCOMPARE(local(), QStringList());
        fake->truncate.clear();
        fake->items[0].md5 = QByteArray(32, '0');
        const auto corrupt = run();
        QCOMPARE(corrupt.failed, 1);
        QCOMPARE(corrupt.added, 0);
        QCOMPARE(local(), QStringList());
        fake->items[0].md5.clear();
        // Power can fail before a partial file is removed.
        write(root() + "/.kobalt-import.part", "half");
        QCOMPARE(run().added, 1);
        QCOMPARE(local(), QStringList({ "A.epub" }));
    }

    // One bad book does not hold back the others.
    void oneBadBook()
    {
        fake->broken = "book-id-0000001";
        const auto result = run();
        QCOMPARE(result.error, drive::Error::None);
        QCOMPARE(result.failed, 1);
        QCOMPARE(result.added, 1);
        QCOMPARE(local(), QStringList({ "Sub/B.epub" }));
    }

    // Kobalt leaves room for its own saves.
    void storageFull()
    {
        available = 100 * 1024 * 1024 + 5;
        const auto result = run();
        QCOMPARE(result.error, drive::Error::StorageFull);
        QCOMPARE(fake->downloads(), 0);
        QCOMPARE(local(), QStringList());
    }

    // Without a usable record, deleted books could come back.
    void damagedRecord()
    {
        for (const QByteArray content :
             { "{broken", "{\"version\": 2, \"files\": {}}", "{\"version\": 1, \"files\": 3}" }) {
            write(record(), content);
            QCOMPARE(run().error, drive::Error::RecordDamaged);
            QCOMPARE(read(record()), content);
            QCOMPARE(local(), QStringList());
        }
        QCOMPARE(fake->requests.size(), 0);
    }

    // Opening a book lets the current download finish and leaves the rest.
    void pauses()
    {
        const auto result = run([this] { return fake->downloads() > 0; });
        QCOMPARE(result.added, 1);
        QVERIFY(result.paused);
        QCOMPARE(local(), QStringList({ "A.epub" }));
        const auto rest = run();
        QCOMPARE(rest.added, 1);
        QVERIFY(!rest.paused);
    }
};

QTEST_GUILESS_MAIN(DriveSyncTests)
#include "sync_test.moc"
