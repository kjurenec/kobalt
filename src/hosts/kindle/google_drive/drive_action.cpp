#include "drive_action.h"
#include "drive_sync.h"
#include "app/library/library_view.h"
#include "app/library/sort_sheet.h"
#include "hosts/kindle/window.h"
#include "hosts/shared/start_screen.h"
#include "support/main_thread.h"
#include "support/strings.h"
#include "ui/dialogs/modal_overlay.h"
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

const char *problem(Error error)
{
    switch (error) {
    case Error::SetupInvalid:
        return "google_drive.setup_invalid";
    case Error::Offline:
        return "google_drive.offline";
    case Error::KeyRejected:
        return "google_drive.key_rejected";
    case Error::FolderNotShared:
        return "google_drive.not_shared";
    case Error::ApiDisabled:
        return "google_drive.api_disabled";
    case Error::StorageFull:
        return "google_drive.storage_full";
    case Error::RecordDamaged:
        return "google_drive.record_damaged";
    // Only sleep reports this. Closing Kobalt needs no message.
    case Error::Cancelled:
        return "google_drive.slept";
    case Error::None:
    case Error::Failed:
        break;
    }
    return "google_drive.failed";
}

QString message(const Result &result)
{
    QStringList parts;
    if (result.added == 1)
        parts.append(strings::get("google_drive.added_one"));
    else if (result.added)
        parts.append(strings::get("google_drive.added").arg(result.added));
    if (result.error != Error::None)
        parts.append(strings::get(problem(result.error)));
    else if (result.failed)
        parts.append(strings::get("google_drive.some_failed"));
    else if (!result.added)
        parts.append(
                strings::get(result.found ? "google_drive.up_to_date" : "google_drive.no_books"));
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
                slept = slept || run || phase == Phase::Waiting;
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
        if (event->type() == QEvent::Close && object == parent()) {
            cancel();
        } else if (event->type() == QEvent::Hide && object != parent()) {
            // The user closed what a result was waiting for.
            object->removeEventFilter(this);
            QMetaObject::invokeMethod(this, [this] { report(); }, Qt::QueuedConnection);
        }
        return QObject::eventFilter(object, event);
    }

private:
    struct Run
    {
        std::atomic<bool> cancelled{ false }, paused{ false };
    };

    enum class Phase {
        Idle,
        Connecting,
        Transferring,
        // Paused until the user closes the book.
        Waiting,
        // The result is not shown yet.
        Finished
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
            if (phase == Phase::Idle)
                total = {};
            begin();
        }
        // The result can already be there when no connection was needed.
        if (run)
            show(strings::get("google_drive.syncing"), [] { });
    }

    void begin()
    {
        phase = Phase::Connecting;
        run = std::make_shared<Run>();
        run->paused = reading;
        network->prepare(false, [this, current = run](bool connected) {
            if (current->cancelled || run != current)
                return;
            if (!connected) {
                Result offline;
                offline.error = Error::Offline;
                finish(offline);
                return;
            }
            phase = Phase::Transferring;
            worker.start([this, current, setup = setup, root = root, endpoints = endpoints] {
                const auto result = sync(*current, setup, root, endpoints);
                QMetaObject::invokeMethod(
                        this, [this, result] { finish(result); }, Qt::QueuedConnection);
            });
        });
    }

    static Result sync(const Run &run, const QString &setup, const QString &root,
                       const Endpoints &endpoints)
    {
        mainthread::blocking("Read Google Drive setup");
        const auto key = parseKey(readSetup(setup + "key.json"));
        const auto folder = parseFolder(readSetup(setup + "folder.txt"));
        if (!key || !folder)
            return { Error::SetupInvalid };
        Client client(*key, *folder, [&run] { return run.cancelled.load(); }, endpoints);
        return drive::sync(
                client,
                { root, setup + "downloads.json", [&run] { return run.paused.load(); }, {} });
    }

    void finish(const Result &result)
    {
        const bool cancelled = run->cancelled;
        run.reset();
        network->release();
        total.found = result.found;
        total.added += result.added;
        total.failed = result.failed;
        total.error = cancelled ? Error::Cancelled : result.error;
        if (std::exchange(again, false)) {
            begin();
            return;
        }
        if (result.paused && !cancelled) {
            phase = Phase::Waiting;
            if (!reading)
                begin();
            return;
        }
        phase = Phase::Finished;
        report();
    }

    // The message, menu or question that covers the Library now.
    QWidget *shownOverlay() const
    {
        auto *view = start.library();
        for (auto *child : view->children()) {
            auto *widget = qobject_cast<QWidget *>(child);
            if (widget && widget->isVisibleTo(view)
                && (dynamic_cast<ui::ModalOverlay *>(widget)
                    || dynamic_cast<library::SortSheet *>(widget)))
                return widget;
        }
        return nullptr;
    }

    void show(const QString &text, std::function<void()> acknowledged = {})
    {
        start.library()->showNotice(strings::get("google_drive.title"), text,
                                    std::move(acknowledged));
        ownNotice = shownOverlay();
    }

    // Results wait until the user can see the Library and has closed anything
    // else on it, such as a menu or the reason why a book did not open.
    void report()
    {
        if (phase != Phase::Finished || reading || sleeping)
            return;
        auto *overlay = shownOverlay();
        if (overlay && overlay != ownNotice) {
            overlay->installEventFilter(this);
            return;
        }
        phase = Phase::Idle;
        auto *library = start.library();
        library->withdrawNotice();
        if (total.added)
            library->rescan();
        if (total.error != Error::Cancelled || slept)
            show(message(total));
    }

    void endReading()
    {
        reading = false;
        if (run)
            run->paused = false;
        else if (phase == Phase::Waiting)
            begin();
        else
            report();
    }

    void cancel()
    {
        again = false;
        if (phase == Phase::Waiting) {
            // Books from before the pause still belong in the Library.
            phase = Phase::Finished;
            total.error = Error::Cancelled;
        }
        if (!run || run->cancelled)
            return;
        run->cancelled = true;
        network->cancel();
        // Without a worker, nothing else reports the end of this sync.
        if (phase == Phase::Connecting)
            finish({});
    }

    shell::StartScreen &start;
    const QString setup, root;
    const Endpoints endpoints;
    std::unique_ptr<SyncNetwork> network;
    std::shared_ptr<Run> run;
    Result total;
    Phase phase = Phase::Idle;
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
