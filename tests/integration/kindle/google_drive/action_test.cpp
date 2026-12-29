#include "fake_drive.h"
#include "app/library/library_view.h"
#include "app/reader_window.h"
#include "hosts/kindle/dictionary.h"
#include "hosts/kindle/google_drive/drive_action.h"
#include "hosts/kindle/window.h"
#include "hosts/shared/start_screen.h"
#include "storage/reader_storage.h"
#include "support/book_fixtures.h"
#include "support/engine_fixtures.h"
#include "support/main_thread.h"
#include "support/reader_inputs.h"
#include "support/reading_density.h"
#include "support/strings.h"
#include "ui/style/fonts.h"
#include "ui/style/scale.h"
#include <QAbstractButton>
#include <QApplication>
#include <QDirIterator>
#include <QLabel>
#include <QPointer>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <fcntl.h>
#include <unistd.h>

using namespace kobalt;
using test::FakeDrive;

// The parts of the Kindle host that this test does not reach.
namespace kobalt::kindle {
std::unique_ptr<DictionaryService> installedDictionaries(const QString &, const QString &,
                                                         const QByteArray &)
{
    return {};
}
} // namespace kobalt::kindle

QByteArray kobalt::readerota::fetchFeed(const QUrl &)
{
    return {};
}

bool kobalt::readerota::downloadRelease(const Installation &, const QUrl &, const Release &,
                                        const Progress &)
{
    return false;
}

namespace {
struct Radio
{
    bool online = true;
    // Never finish connecting.
    bool held = false;
    int prepared = 0, interactive = 0, released = 0;
};

class FakeNetwork final : public SyncNetwork
{
public:
    explicit FakeNetwork(Radio &radio) : radio(radio) { }

    bool connected() const override { return radio.online; }

    void prepare(bool interactive, std::function<void(bool)> finished) override
    {
        ++radio.prepared;
        radio.interactive += interactive;
        if (!radio.held)
            finished(radio.online);
    }

    void cancel() override { }

    void release() override { ++radio.released; }

private:
    Radio &radio;
};
} // namespace

class DriveActionTests final : public QObject
{
    Q_OBJECT
private:
    std::unique_ptr<QTemporaryDir> directory;
    std::unique_ptr<FakeDrive> fake;
    std::unique_ptr<kindle::Window> window;
    Radio radio;
    QByteArray epub;

    QString documents() const { return directory->filePath("documents"); }

    QString setup(const char *name) const
    {
        return directory->filePath("profile/google-drive/") + name;
    }

    static void write(const QString &path, const QByteArray &data)
    {
        QVERIFY(QDir().mkpath(QFileInfo(path).path()));
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly) && file.write(data) == data.size());
    }

    QByteArray script(const QString &name, const QByteArray &body) const
    {
        const auto path = directory->filePath(name);
        write(path, "#!/bin/sh\n" + body + '\n');
        QFile::setPermissions(path, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        return path.toUtf8();
    }

    void show(bool install = true)
    {
        window = std::make_unique<kindle::Window>(
                storage::Paths{ directory->filePath("profile/config") }, test::readerFonts(),
                test::readerPlaceholder(), documents(), readerota::Installation{}, QUrl{});
        if (install)
            kindle::drive::install(
                    *window, directory->filePath("profile"), documents(),
                    { [this] { return std::make_unique<FakeNetwork>(radio); }, fake->endpoints() });
        window->resize(1072, 1448);
        window->show();
        window->startDeviceLifecycle();
        QVERIFY(QTest::qWaitForWindowExposed(window.get()));
        QTRY_VERIFY(!view()->isScanning());
    }

    library::LibraryView *view() const
    {
        return window->findChild<shell::StartScreen *>()->library();
    }

    QAbstractButton *button(const char *name) const
    {
        return view()->findChild<QAbstractButton *>(name);
    }

    void openMenu() const
    {
        view()->dismiss();
        button("libraryMore")->click();
    }

    void tapSync() const
    {
        openMenu();
        QVERIFY(button("libraryMoreGoogleDrive"));
        button("libraryMoreGoogleDrive")->click();
    }

    bool says(const QString &text) const
    {
        for (const auto *label : view()->findChildren<QLabel *>())
            if (label->isVisible() && label->text() == text)
                return true;
        return false;
    }

    static QString text(const char *key) { return strings::get(key); }

    // Files in the download folder, including partial ones.
    QStringList downloaded() const
    {
        QStringList names;
        QDirIterator files(documents() + "/Google Drive", QDir::Files | QDir::Hidden,
                           QDirIterator::Subdirectories);
        while (files.hasNext()) {
            files.next();
            names.append(files.fileName());
        }
        names.sort();
        return names;
    }

    // An open file would keep the USB storage busy.
    bool holdsDownload() const
    {
        const auto root = QFileInfo(documents()).canonicalFilePath() + "/Google Drive";
        for (int fd = 0; fd < 1024; ++fd) {
#ifdef __APPLE__
            char path[PATH_MAX] = {};
            if (::fcntl(fd, F_GETPATH, path) != 0)
                continue;
            const auto name = QFile::decodeName(path);
#else
            const auto name = QFile::symLinkTarget(QStringLiteral("/proc/self/fd/%1").arg(fd));
#endif
            if (name.startsWith(root))
                return true;
        }
        return false;
    }

    void openBook()
    {
        QSignalSpy opened(window.get(), &kindle::Window::bookOpened);
        emit window->findChild<shell::StartScreen *>()->bookRequested(documents() + "/text.epub");
        QTRY_COMPARE_WITH_TIMEOUT(opened.count(), 1, 30000);
    }

    // Leaves a book open with an import of four books on hold.
    void pauseInBook()
    {
        for (int i = 2; i < 5; ++i)
            fake->items.append({ QString("book-id-000000%1").arg(i), QString("Drive%1.epub").arg(i),
                                 FakeDrive::rootId, epub });
        show();
        openBook();
        window->closeBook();
        QTRY_VERIFY(window->idle());
        tapSync();
        openBook();
        QTRY_COMPARE(radio.released, 1);
    }

    // Leaves an import in the middle of a download that does not continue.
    void stallDownload()
    {
        fake->stall = true;
        show();
        tapSync();
        QTRY_COMPARE(downloaded().size(), 1);
    }

private slots:

    void init()
    {
        directory = std::make_unique<QTemporaryDir>(QDir::tempPath() + "/kobalt-drive-XXXXXX");
        fake = std::make_unique<FakeDrive>();
        radio = {};
        QVERIFY(QDir().mkpath(documents()));
        QVERIFY(test::writeBook(documents(), "text.epub", test::engineBook()));
        QFile book(documents() + "/text.epub");
        QVERIFY(book.open(QIODevice::ReadOnly));
        epub = book.readAll();
        fake->items = { { "book-id-0000001", "Drive.epub", FakeDrive::rootId, epub } };
        write(setup("key.json"), fake->keyFile());
        write(setup("folder.txt"), fake->folderFile());
        qputenv("KOBALT_KINDLE_TEST_LIPC_GET",
                script("lipc-get",
                       "case \"$*\" in *powerd*state*) echo active;; *) echo 1;; esac"));
        qputenv("KOBALT_KINDLE_POWER_BRIDGE",
                script("power-bridge", "echo ready; exec cat > /dev/null"));
    }

    void cleanup()
    {
        if (window) {
            window->closeBook();
            QTRY_VERIFY(window->idle());
        }
        window.reset();
        fake.reset();
        directory.reset();
    }

    // Hosts without Google Drive keep their menu as it was.
    void menuNeedsHost()
    {
        show(false);
        openMenu();
        QVERIFY(button("libraryMoreRescan"));
        QVERIFY(!button("libraryMoreGoogleDrive"));
        view()->dismiss();
        window.reset();
        show(false);
        int calls = 0;
        view()->syncGoogleDrive = [&] { ++calls; };
        openMenu();
        auto *item = button("libraryMoreGoogleDrive");
        QVERIFY(item && item->isVisible());
        item->click();
        QTRY_COMPARE(calls, 1);
    }

    // Without both setup files, the feature stays out of the way.
    void hiddenWithoutSetup()
    {
        for (const char *missing : { "key.json", "folder.txt" }) {
            const auto path = setup(missing);
            QVERIFY(QFile::rename(path, path + ".away"));
            show();
            openMenu();
            QVERIFY(!button("libraryMoreGoogleDrive"));
            window.reset();
            QVERIFY(QFile::rename(path + ".away", path));
        }
    }

    // Startup, sleep, waking and reading never contact Google.
    void neverStartsAlone()
    {
        show();
        window->simulatePowerEvent("goingToScreenSaver");
        window->simulatePowerEvent("outOfScreenSaver");
        openBook();
        window->closeBook();
        QTRY_VERIFY(window->idle());
        QTRY_VERIFY(!view()->isScanning());
        QCOMPARE(radio.prepared, 0);
        QCOMPARE(fake->requests.size(), 0);
    }

    // One tap connects, adds the new book to the Library and disconnects.
    void syncAddsBooks()
    {
        show();
        tapSync();
        QVERIFY(says(text("google_drive.syncing")));
        QTRY_VERIFY(says(text("google_drive.added_one")));
        QCOMPARE(radio.prepared, 1);
        QCOMPARE(radio.interactive, 0);
        QCOMPARE(radio.released, 1);
        QCOMPARE(downloaded(), QStringList({ "Drive.epub" }));
        QTRY_VERIFY(window->libraryContains(documents() + "/Google Drive/Drive.epub"));
        tapSync();
        QTRY_VERIFY(says(text("google_drive.up_to_date")));
    }

    // Problems name something that the user can check.
    void explainsProblems()
    {
        show();
        radio.online = false;
        tapSync();
        QTRY_VERIFY(says(text("google_drive.offline")));
        QCOMPARE(fake->requests.size(), 0);
        radio.online = true;
        // Google also answers this way when the Kindle's clock is wrong.
        fake->tokenStatus = 400;
        tapSync();
        QTRY_VERIFY(says(text("google_drive.key_rejected")));
        fake->tokenStatus = 200;
        fake->folderShared = false;
        tapSync();
        QTRY_VERIFY(says(text("google_drive.not_shared")));
        fake->folderShared = true;
        fake->items.append({ "book-id-0000002", "Bad.epub", FakeDrive::rootId, epub });
        fake->broken = "book-id-0000002";
        tapSync();
        QTRY_VERIFY(says(text("google_drive.added_one") + ' ' + text("google_drive.some_failed")));
        write(setup("folder.txt"), "https://example.com/");
        tapSync();
        QTRY_VERIFY(says(text("google_drive.setup_invalid")));
        QCOMPARE(radio.released, radio.prepared);
    }

    // An impatient second tap joins the sync that is already running.
    void secondTap()
    {
        fake->stall = true;
        show();
        tapSync();
        QTRY_COMPARE(fake->downloads(), 1);
        tapSync();
        QVERIFY(says(text("google_drive.syncing")));
        QTest::qWait(50);
        QCOMPARE(fake->count("/token"), 1);
        QCOMPARE(radio.prepared, 1);
    }

    // Reading gets the device to itself. The rest follows in the Library.
    void pausesForBook()
    {
        pauseInBook();
        QVERIFY(!QTest::currentTestFailed());
        const auto before = fake->downloads();
        QVERIFY2(before < 4, "The sync must not finish while a book is open");
        QTest::qWait(50);
        QCOMPARE(fake->downloads(), before);
        window->closeBook();
        QTRY_COMPARE(downloaded().size(), 4);
        QTRY_VERIFY(says(text("google_drive.added").arg(4)));
        QCOMPARE(radio.released, 2);
    }

    // Leaving Kobalt from a book ends the sync instead of resuming it.
    void exitEndsPausedSync()
    {
        pauseInBook();
        QVERIFY(!QTest::currentTestFailed());
        window->close();
        QTRY_VERIFY(!window->isVisible());
        QCOMPARE(radio.prepared, 1);
    }

    void sleepAndExit_data()
    {
        QTest::addColumn<QByteArray>("event");
        QTest::newRow("sleep") << QByteArray("goingToScreenSaver");
        QTest::newRow("usb") << QByteArray("userstoreIsLikelyToUnMount");
    }

    // Sleep and USB export stop a stalled download and leave nothing open.
    void sleepAndExit()
    {
        QFETCH(QByteArray, event);
        stallDownload();
        QVERIFY(!QTest::currentTestFailed());
        QVERIFY(holdsDownload());
        window->simulatePowerEvent(event);
        QTRY_VERIFY_WITH_TIMEOUT(!holdsDownload(), 1000);
        QCOMPARE(downloaded(), QStringList());
        if (event == "goingToScreenSaver") {
            window->simulatePowerEvent("outOfScreenSaver");
            QTRY_VERIFY(!says(text("google_drive.syncing")));
            QTRY_COMPARE(radio.released, 1);
            fake->stall = false;
            tapSync();
            QTRY_VERIFY(says(text("google_drive.added_one")));
        } else {
            QTRY_VERIFY(!window->isVisible());
        }
    }

    // Sleep and closing also end a sync that is still waiting for Wi-Fi.
    void endsWhileConnecting()
    {
        radio.held = true;
        show();
        tapSync();
        QVERIFY(says(text("google_drive.syncing")));
        window->simulatePowerEvent("goingToScreenSaver");
        window->simulatePowerEvent("outOfScreenSaver");
        QTRY_VERIFY(!says(text("google_drive.syncing")));
        QCOMPARE(radio.released, 1);
        tapSync();
        QCOMPARE(radio.prepared, 2);
        // The screens go first, then the sync.
        window.reset();
        QCOMPARE(fake->requests.size(), 0);
    }

    // The Library is built again when the interface text size changes.
    void keepsMenuAfterTextSize()
    {
        show();
        auto *start = window->findChild<shell::StartScreen *>();
        const QPointer<library::LibraryView> before = view();
        auto preferences = view()->readerPreferences();
        preferences["interface_text_size"] = 125;
        start->applyLibraryTheme(preferences, test::readerFonts());
        QVERIFY(view() != before);
        tapSync();
        QTRY_VERIFY(says(text("google_drive.added_one")));
    }

    // A folder can hold only books that Kobalt cannot read.
    void explainsEmptyFolder()
    {
        fake->items = { { "book-id-0000001", "Book.azw3", FakeDrive::rootId, epub } };
        show();
        tapSync();
        QTRY_VERIFY(says(text("google_drive.no_books")));
        fake->forbidden = "accessNotConfigured";
        tapSync();
        QTRY_VERIFY(says(text("google_drive.api_disabled")));
    }

    // After waking, the user learns that the import is not complete.
    void explainsSleep()
    {
        stallDownload();
        QVERIFY(!QTest::currentTestFailed());
        window->simulatePowerEvent("goingToScreenSaver");
        QTRY_COMPARE(radio.released, 1);
        window->simulatePowerEvent("outOfScreenSaver");
        QTRY_VERIFY(says(text("google_drive.slept")));
    }

    // A tap right after waking counts, even while the old transfer still ends.
    void tapWhileStopping()
    {
        stallDownload();
        QVERIFY(!QTest::currentTestFailed());
        fake->stall = false;
        window->simulatePowerEvent("goingToScreenSaver");
        window->simulatePowerEvent("outOfScreenSaver");
        QCOMPARE(radio.released, 0);
        tapSync();
        QTRY_VERIFY(says(text("google_drive.added_one")));
        QCOMPARE(radio.prepared, 2);
    }

    // An import result waits until the user has read another message.
    void keepsOtherNotices()
    {
        show();
        tapSync();
        view()->dismiss();
        view()->showNotice("Another title", "Another message", [] { });
        QTRY_COMPARE(radio.released, 1);
        QTest::qWait(50);
        QVERIFY(says("Another message"));
        view()->dismiss();
        QTRY_VERIFY(says(text("google_drive.added_one")));
    }

    // Nor does a result close a menu that the user is choosing from.
    void keepsOpenMenu()
    {
        show();
        tapSync();
        openMenu();
        QTRY_COMPARE(radio.released, 1);
        QTest::qWait(50);
        const QPointer<QWidget> menu = view()->findChild<QWidget *>("libraryMoreSheet");
        QVERIFY(menu && menu->isVisible());
        view()->dismiss();
        QTRY_VERIFY(says(text("google_drive.added_one")));
    }

    // Destroying the window in the middle of a transfer waits for its worker.
    void closesDuringTransfer()
    {
        stallDownload();
        QVERIFY(!QTest::currentTestFailed());
        window.reset();
        QCOMPARE(downloaded(), QStringList());
    }
};

int main(int argc, char **argv)
{
    qputenv("QT_QPA_PLATFORM", "minimal:enable_fonts:freetype");
    QApplication app(argc, argv);
    app.setApplicationVersion(QStringLiteral("v1.1"));
    app.setStyle("Fusion");
    app.setQuitOnLastWindowClosed(false);
    auto &assets = test::readerAssets();
    if (!assets.available() || !ui::initializeInterfaceFonts(assets))
        return 2;
    ui::setDensity(300);
    readingPpi.store(300);
    app.setFont(ui::interfaceFont());
    DriveActionTests tests;
    QTimer::singleShot(0, &app, [&] {
        mainthread::checkEventsOnly(true);
        app.exit(QTest::qExec(&tests, argc, argv));
    });
    return app.exec();
}

#include "action_test.moc"
