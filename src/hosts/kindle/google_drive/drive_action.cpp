#include "drive_action.h"
#include "drive_sync.h"
#include "app/library/library_view.h"
#include "hosts/kindle/window.h"
#include "hosts/shared/start_screen.h"
#include "support/main_thread.h"
#include "support/strings.h"
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QPointer>
#include <QThreadPool>
#include <QWidget>
#include <atomic>
#include <memory>
#include <optional>
#include <utility>

namespace kobalt::kindle::drive {
namespace {
QByteArray readSetup(const QString &path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.read(64 * 1024) : QByteArray();
}

QString message(const Result &result)
{
    QStringList parts;
    if (result.added == 1)
        parts.append(strings::get("google_drive.added_one"));
    else if (result.added)
        parts.append(strings::get("google_drive.added").arg(result.added));
    switch (result.error) {
    case Error::None:
        if (result.failed)
            parts.append(strings::get("google_drive.some_failed"));
        else if (!result.added)
            parts.append(strings::get(result.found ? "google_drive.up_to_date"
                                                   : "google_drive.no_books"));
        break;
    case Error::Offline:
        parts.append(strings::get("google_drive.offline"));
        break;
    case Error::KeyRejected:
        parts.append(strings::get("google_drive.key_rejected"));
        break;
    case Error::FolderNotShared:
        parts.append(strings::get("google_drive.not_shared"));
        break;
    case Error::StorageFull:
        parts.append(strings::get("google_drive.storage_full"));
        break;
    case Error::RecordDamaged:
        parts.append(strings::get("google_drive.record_damaged"));
        break;
    case Error::Failed:
        parts.append(strings::get("google_drive.failed"));
        break;
    case Error::ApiDisabled:
        parts.append(strings::get("google_drive.api_disabled"));
        break;
    // Only sleep reports this. Closing Kobalt needs no message.
    case Error::Cancelled:
        parts.append(strings::get("google_drive.slept"));
        break;
    }
    return parts.join(' ');
}

// Runs at most one sync. It lives as long as the window and ends its worker
// before the process exits, so the launcher can hand storage over to USB.
class Action final : public QObject
{
public:
    Action(Window &window, shell::StartScreen &start, const QString &profile,
           const QString &libraryRoot, Services services)
        : QObject(&window),
          start(start),
          setup(profile + "/google-drive/"),
          root(QFileInfo(libraryRoot).absoluteFilePath() + "/Google Drive"),
          endpoints(std::move(services.endpoints)),
          network(services.network())
    {
        worker.setMaxThreadCount(1);
        const auto addToMenu = [this] {
            this->start.library()->syncGoogleDrive = [this] { tap(); };
        };
        addToMenu();
        // A new interface text size builds another Library.
        connect(&start, &shell::StartScreen::libraryThemeApplied, this, addToMenu);
        const auto beginReading = [this] {
            reading = true;
            if (run)
                run->paused = true;
        };
        connect(&start, &shell::StartScreen::bookRequested, this, beginReading);
        connect(&start, &shell::StartScreen::passageRequested, this, beginReading);
        connect(&window, &Window::bookOpened, this, beginReading);
        connect(&window, &Window::bookClosed, this, &Action::endReading);
        connect(&window, &Window::bookFailed, this, &Action::endReading);
        connect(&window, &Window::deviceSleeping, this, [this](bool value) {
            sleeping = value;
            if (sleeping) {
                slept = slept || run || waiting;
                cancel();
            } else {
                report();
            }
        });
        window.installEventFilter(this);
    }

    ~Action() override
    {
        // The window has already destroyed its screens. Report nothing.
        if (run)
            run->cancelled = true;
        network->cancel();
        mainthread::blocking("Stop Google Drive sync");
        worker.waitForDone();
    }

    bool eventFilter(QObject *object, QEvent *event) override
    {
        if (event->type() == QEvent::Close)
            cancel();
        return QObject::eventFilter(object, event);
    }

private:
    struct Run
    {
        std::atomic<bool> cancelled{ false }, paused{ false };
    };

    struct Outcome
    {
        Result result;
        bool setupValid = true;
    };

    void tap()
    {
        reading = false;
        slept = false;
        if (run && run->cancelled) {
            // The device just woke up and the old transfer is still ending.
            again = true;
        } else if (run) {
            run->paused = false;
        } else {
            if (!waiting && !finished)
                total = {};
            finished = false;
            begin();
        }
        // The result can already be there when no connection was needed.
        if (run)
            show(strings::get("google_drive.syncing"), [] { });
    }

    void begin()
    {
        waiting = false;
        run = std::make_shared<Run>();
        run->paused = reading;
        network->prepare(false, [this, current = run](bool connected) {
            if (current->cancelled || run != current)
                return;
            if (!connected) {
                Outcome offline;
                offline.result.error = Error::Offline;
                finish(offline);
                return;
            }
            transferring = true;
            worker.start([this, current, setup = setup, root = root, endpoints = endpoints] {
                const auto outcome = sync(*current, setup, root, endpoints);
                QMetaObject::invokeMethod(
                        this, [this, outcome] { finish(outcome); }, Qt::QueuedConnection);
            });
        });
    }

    static Outcome sync(const Run &run, const QString &setup, const QString &root,
                        const Endpoints &endpoints)
    {
        mainthread::blocking("Read Google Drive setup");
        const auto key = parseKey(readSetup(setup + "key.json"));
        const auto folder = parseFolder(readSetup(setup + "folder.txt"));
        if (!key || !folder)
            return { {}, false };
        const auto cancelled = [&run] { return run.cancelled.load(); };
        Client client(*key, *folder, cancelled, endpoints);
        return { drive::sync(client,
                             { root,
                               setup + "downloads.json",
                               cancelled,
                               [&run] { return run.paused.load(); },
                               {} }) };
    }

    void finish(const Outcome &outcome)
    {
        const bool cancelled = run->cancelled;
        run.reset();
        transferring = false;
        network->release();
        total.found = outcome.result.found;
        total.added += outcome.result.added;
        total.failed = outcome.result.failed;
        total.error = cancelled ? Error::Cancelled : outcome.result.error;
        setupValid = outcome.setupValid;
        if (std::exchange(again, false)) {
            begin();
            return;
        }
        if (outcome.result.paused && !cancelled) {
            waiting = true;
            if (!reading)
                begin();
            return;
        }
        finished = true;
        report();
    }

    // The button of the message that the Library shows now.
    QWidget *shownNotice() const
    {
        auto *library = start.library();
        for (auto *button : library->findChildren<QWidget *>("libraryNoticeOk"))
            if (button->isVisibleTo(library))
                return button;
        return nullptr;
    }

    void show(const QString &text, std::function<void()> acknowledged = {})
    {
        start.library()->showNotice(strings::get("google_drive.title"), text,
                                    std::move(acknowledged));
        ownNotice = shownNotice();
    }

    // Results wait until the user can see the Library and has read any other
    // message, such as why a book did not open.
    void report()
    {
        if (!finished || reading || sleeping)
            return;
        auto *notice = shownNotice();
        if (notice && notice != ownNotice) {
            connect(notice, &QObject::destroyed, this, &Action::report, Qt::QueuedConnection);
            return;
        }
        finished = false;
        auto *library = start.library();
        library->withdrawNotice();
        if (total.added)
            library->rescan();
        if (!setupValid)
            show(strings::get("google_drive.setup_invalid"));
        else if (total.error != Error::Cancelled || slept)
            show(message(total));
    }

    void endReading()
    {
        reading = false;
        if (run)
            run->paused = false;
        else if (waiting)
            begin();
        else
            report();
    }

    void cancel()
    {
        again = false;
        if (waiting) {
            // Books from before the pause still belong in the Library.
            waiting = false;
            finished = true;
            total.error = Error::Cancelled;
        }
        if (!run || run->cancelled)
            return;
        run->cancelled = true;
        network->cancel();
        // Without a worker, nothing else reports the end of this sync.
        if (!transferring)
            finish({});
    }

    shell::StartScreen &start;
    const QString setup, root;
    const Endpoints endpoints;
    std::unique_ptr<SyncNetwork> network;
    std::shared_ptr<Run> run;
    Result total;
    bool transferring = false, waiting = false, finished = false, setupValid = true;
    bool reading = false, sleeping = false, slept = false, again = false;
    QPointer<QWidget> ownNotice;
    QThreadPool worker;
};
} // namespace

void install(Window &window, const QString &profile, const QString &libraryRoot, Services services)
{
    const auto setup = profile + "/google-drive/";
    auto *start = window.findChild<shell::StartScreen *>();
    if (!start || !QFileInfo::exists(setup + "key.json")
        || !QFileInfo::exists(setup + "folder.txt"))
        return;
    if (!services.network)
        services.network = window.downloadNetwork();
    if (services.network)
        new Action(window, *start, profile, libraryRoot, std::move(services));
}
} // namespace kobalt::kindle::drive
